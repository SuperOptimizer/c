// cm_gvn.c — global value numbering + redundant-load elimination (docs/06 §6.4).
//
// GVN does two things:
//   (1) Global, dominator-based scalar value numbering (a superset of cse's
//       local form): a pure instruction is replaced by a congruent computation
//       whose definition DOMINATES it. Purely identical SSA-value merges are
//       unconditional and need no UB assumption.
//   (2) Redundant-load elimination: a load is replaced by the value of a prior
//       load-of-the-same-location or the value most recently stored there, when
//       it can be PROVEN no intervening memory operation clobbers the location.
//
// CORRECTNESS OVER COVERAGE (the brief): load elimination here is performed
// only along a *clobber-free* run that we can verify. v1 verifies this within a
// single basic block (a straight-line region): we scan instructions in order,
// maintain a small table of available memory values keyed by pointer value, and
// invalidate any entry the alias oracle says a store/call MAY clobber. When the
// oracle answers MAY (unknown), we conservatively invalidate — we never forward
// across a possible alias. Cross-block load elimination (which needs full memory
// SSA / path-clobber proof) is intentionally deferred; doing it unsoundly is a
// prime csmith-diff miscompile source.
//
// Requires CM_AN_DOMTREE (scalar GVN) and CM_AN_ALIAS (load elimination).
// Preserves CFG + DOMTREE (no CFG edits; only value-producing instructions are
// removed and their uses rewired).
//
// TBAA note (docs/06 §6.4, §13 §06-Q4): type-based disambiguation is sound only
// under CM_UB_STRICT_ALIASING. The alias oracle already gates its TBAA "NO" on
// that flag (it reads the effective assumption set at compute time), so relying
// on the oracle's answer is automatically flag-gated. Store-to-load forwarding
// additionally requires the access TYPES to match exactly (no type punning), so
// the forwarded bits are unambiguous regardless of the flag.
#include <string.h>

#include "cm_arena.h"
#include "cm_opt_internal.h"
#include "cm_pass.h"
#include "cm_valuenum.h"

// ---- value -> value-number side map (same shape as cse) -------------------
typedef struct {
    const cm_value **val;
    uint32_t        *vn;
    uint32_t         n;
    uint32_t         cap;
    cm_arena        *arena;
} val2vn;

static void v2v_put(val2vn *m, const cm_value *v, uint32_t vn) {
    if (m->n == m->cap) {
        uint32_t nc = m->cap ? m->cap * 2 : 16;
        const cm_value **nv = CM_ARENA_NEW_N(m->arena, const cm_value *, nc);
        uint32_t *nn = CM_ARENA_NEW_N(m->arena, uint32_t, nc);
        if (m->n) { memcpy(nv, m->val, m->n * sizeof(*nv));
                    memcpy(nn, m->vn, m->n * sizeof(*nn)); }
        m->val = nv; m->vn = nn; m->cap = nc;
    }
    m->val[m->n] = v; m->vn[m->n] = vn; m->n++;
}
static bool v2v_get(const val2vn *m, const cm_value *v, uint32_t *out) {
    for (uint32_t i = 0; i < m->n; i++)
        if (m->val[i] == v) { *out = m->vn[i]; return true; }
    return false;
}
static uint32_t operand_vn(cm_vn_table *t, val2vn *m, const cm_value *v) {
    uint32_t vn;
    if (v2v_get(m, v, &vn)) return vn;
    vn = cm_vn_leaf(t, v);
    v2v_put(m, v, vn);
    return vn;
}

static bool value_def_block(const cm_value *v, uint32_t *bid) {
    if (v->kind == CM_VAL_INST && v->u.inst && v->u.inst->parent) {
        *bid = v->u.inst->parent->id;
        return true;
    }
    return false;
}

// ---- available memory values (block-local, straight-line) -----------------
// Each entry: a pointer SSA value, its access type, and the SSA value currently
// held at that location (from a load result or a stored value). Entries are
// killed when a clobbering store/call is seen.
typedef struct {
    const cm_value *ptr;
    const cm_type  *ty;
    const cm_value *val;   // the available value at *ptr
} mem_avail;

typedef struct {
    mem_avail *e;
    uint32_t   n;
    uint32_t   cap;
    cm_arena  *arena;
} mem_table;

static void mem_clear(mem_table *mt) { mt->n = 0; }

static void mem_add(mem_table *mt, const cm_value *ptr, const cm_type *ty,
                    const cm_value *val) {
    // Replace an exact (ptr,ty) entry if present.
    for (uint32_t i = 0; i < mt->n; i++)
        if (mt->e[i].ptr == ptr && mt->e[i].ty == ty) {
            mt->e[i].val = val; return;
        }
    if (mt->n == mt->cap) {
        uint32_t nc = mt->cap ? mt->cap * 2 : 8;
        mem_avail *ne = CM_ARENA_NEW_N(mt->arena, mem_avail, nc);
        if (mt->n) memcpy(ne, mt->e, mt->n * sizeof(mem_avail));
        mt->e = ne; mt->cap = nc;
    }
    mt->e[mt->n++] = (mem_avail){ .ptr = ptr, .ty = ty, .val = val };
}

// Find an available value for an exact-type load of `ptr`. Requires MUST-alias
// (same pointer SSA value here; the oracle reports MUST for identical values)
// and identical access type so the bits are unambiguous.
static const cm_value *mem_lookup(const mem_table *mt, const cm_value *ptr,
                                  const cm_type *ty) {
    for (uint32_t i = 0; i < mt->n; i++)
        if (mt->e[i].ptr == ptr && mt->e[i].ty == ty) return mt->e[i].val;
    return nullptr;
}

// Remove entries that the alias oracle says the write to (wptr,wty) MAY/ MUST
// alias. NO (provably disjoint) entries survive. A null wptr means an unknown
// clobber (e.g. a call) and kills everything.
static void mem_kill(mem_table *mt, const cm_aliasinfo *ai,
                     const cm_value *wptr, const cm_type *wty) {
    if (!wptr) { mt->n = 0; return; }
    uint32_t w = 0;
    for (uint32_t i = 0; i < mt->n; i++) {
        cm_alias_kind k = cm_alias_query(ai, mt->e[i].ptr, mt->e[i].ty,
                                         wptr, wty);
        if (k == CM_ALIAS_NO) {            // provably disjoint: keep
            mt->e[w++] = mt->e[i];
        }
        // MAY / MUST: drop (conservative; never forward across a possible alias)
    }
    mt->n = w;
}

cm_pass_result cm_gvn_run(cm_pass_ctx *ctx, cm_func *f) {
    if (f->nblocks == 0) return cm_unchanged();
    const cm_domtree   *dt = cm_pm_domtree(ctx, f);
    const cm_aliasinfo *ai = cm_pm_alias(ctx, f);
    cm_arena *a = ctx->arena;

    uint32_t span = f->next_value_id ? f->next_value_id : 8;
    cm_vn_table *vt = cm_vn_new(a, span);
    val2vn m = { .arena = a };
    cm_opt_redirect *redir = cm_opt_redirect_new(a, span);
    mem_table mt = { .arena = a };

    for (uint32_t k = 0; k < dt->nreachable; k++) {
        uint32_t bid = dt->rpo_order[k];
        cm_block *b = nullptr;
        for (uint32_t bi = 0; bi < f->nblocks; bi++)
            if (f->blocks[bi]->id == bid) { b = f->blocks[bi]; break; }
        if (!b) continue;

        // Memory-availability is block-local (straight-line) for soundness: a
        // predecessor's stores/loads may not hold on every path into this block.
        mem_clear(&mt);

        for (cm_inst *i = b->first; i; i = i->next) {
            // ---- memory ops: redundant-load elimination + clobbering ----
            if (i->op == CM_OP_LOAD) {
                const cm_value *ptr = i->operands[0];
                const cm_type  *ty  = i->x.mem.ty;
                if (!(i->flags & CM_FLAG_VOLATILE)) {
                    const cm_value *avail = mem_lookup(&mt, ptr, ty);
                    if (avail && avail->type == i->result->type) {
                        cm_opt_redirect_add(redir, i->result, avail);
                        // The replaced load contributes no new availability; its
                        // value-number is the available value's.
                        uint32_t vn;
                        if (!v2v_get(&m, avail, &vn)) {
                            vn = cm_vn_leaf(vt, avail); v2v_put(&m, avail, vn);
                        }
                        v2v_put(&m, i->result, vn);
                        continue;
                    }
                    // Not available: this load now makes the value available.
                    uint32_t vn = cm_vn_leaf(vt, i->result);
                    v2v_put(&m, i->result, vn);
                    mem_add(&mt, ptr, ty, i->result);
                } else {
                    // volatile load: opaque, and it may observe/clobber — kill all
                    uint32_t vn = cm_vn_leaf(vt, i->result);
                    v2v_put(&m, i->result, vn);
                    mem_kill(&mt, ai, nullptr, nullptr);
                }
                continue;
            }
            if (i->op == CM_OP_STORE) {
                const cm_value *val = i->operands[0];
                const cm_value *ptr = i->operands[1];
                const cm_type  *ty  = i->x.mem.ty;
                // A store clobbers aliasing entries, THEN makes `val` available
                // at (ptr,ty) for store-to-load forwarding.
                mem_kill(&mt, ai, ptr, ty);
                if (!(i->flags & CM_FLAG_VOLATILE) && val->type == ty)
                    mem_add(&mt, ptr, ty, val);
                continue;
            }
            if (i->op == CM_OP_CALL) {
                // Unknown memory effects: kill everything (conservative).
                mem_kill(&mt, ai, nullptr, nullptr);
                if (i->result) {
                    uint32_t vn = cm_vn_leaf(vt, i->result);
                    v2v_put(&m, i->result, vn);
                }
                continue;
            }
            if (i->op == CM_OP_ALLOCA) {
                if (i->result) {
                    uint32_t vn = cm_vn_leaf(vt, i->result);
                    v2v_put(&m, i->result, vn);
                }
                continue;
            }
            if (i->op == CM_OP_INLINE_ASM) {
                // Opaque target effects (atomic RMW / MMIO / "memory" clobber):
                // kill all available memory so no load is forwarded across it.
                mem_kill(&mt, ai, nullptr, nullptr);
                if (i->result) {
                    uint32_t vn = cm_vn_leaf(vt, i->result);
                    v2v_put(&m, i->result, vn);
                }
                continue;
            }

            // ---- scalar global value numbering ----
            if (!cm_opt_inst_is_pure_vn_candidate(i)) {
                if (i->result) {
                    uint32_t vn = cm_vn_leaf(vt, i->result);
                    v2v_put(&m, i->result, vn);
                }
                continue;
            }
            uint32_t nops = i->num_operands;
            uint32_t opv[4];
            bool too_many = nops > 4;
            if (!too_many)
                for (uint32_t o = 0; o < nops; o++)
                    opv[o] = operand_vn(vt, &m, i->operands[o]);

            bool is_new = false;
            uint32_t vn = too_many ? cm_vn_leaf(vt, i->result)
                                   : cm_vn_expr(vt, i, opv, &is_new);
            v2v_put(&m, i->result, vn);
            if (too_many || is_new) continue;

            const cm_value *leader = cm_vn_leader(vt, vn);
            if (!leader || leader == i->result) continue;
            uint32_t ldb;
            if (!value_def_block(leader, &ldb)) continue;
            if (cm_dom_dominates(dt, ldb, bid))
                cm_opt_redirect_add(redir, i->result, leader);
        }
    }

    if (cm_opt_redirect_count(redir) == 0) return cm_unchanged();
    cm_opt_redirect_apply(redir, f);

    return (cm_pass_result){ .changed = true,
                             .preserved = CM_AN_BIT(CM_AN_CFG) |
                                          CM_AN_BIT(CM_AN_DOMTREE) |
                                          CM_AN_BIT(CM_AN_POSTDOM) |
                                          CM_AN_BIT(CM_AN_LOOPINFO) };
}
