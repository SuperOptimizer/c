// cm_cse.c — common-subexpression elimination via dominator value numbering
// (docs/06 §6.4). `cse` is the cheap, always-sound form: it eliminates a pure
// instruction whose congruent computation is already available on a DOMINATING
// path. It performs NO memory (load) reasoning and exploits NO UB assumption —
// purely identical SSA-value computations are merged unconditionally (§6.4
// "purely identical SSA-value CSE is unconditional").
//
// Requires CM_AN_DOMTREE. Preserves CFG + DOMTREE (it never changes the CFG; it
// only deletes redundant value-producing instructions and rewires their uses).
//
// Determinism (docs/06 §4.8): blocks are visited in RPO order (a dominator-
// respecting linear order), instructions in list order; the value-number table
// buckets structurally but assigns numbers in this stable walk order.
#include <string.h>

#include "cm_arena.h"
#include "cm_opt_internal.h"
#include "cm_pass.h"
#include "cm_valuenum.h"

// Map an SSA value to its current value number. Operands are either leaves
// (consts/args/globals/params/loads/phis/opaque) or earlier-numbered pure
// results. We look the value up as a leaf; pure-result values were registered
// as leaders of their expression VN AND also numbered, so a second leaf lookup
// would mint a fresh number — to avoid that we keep a side map value->vn for
// every instruction result we number.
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

// Resolve an operand value to a VN: use the side map if we have numbered it
// (instruction result), else treat as a leaf.
static uint32_t operand_vn(cm_vn_table *t, val2vn *m, const cm_value *v) {
    uint32_t vn;
    if (v2v_get(m, v, &vn)) return vn;
    vn = cm_vn_leaf(t, v);
    v2v_put(m, v, vn);
    return vn;
}

// The block id of a value's definition (for dominance checks). Leaders are
// always instruction results here; their parent block id is the def site.
static bool value_def_block(const cm_value *v, uint32_t *bid) {
    if (v->kind == CM_VAL_INST && v->u.inst && v->u.inst->parent) {
        *bid = v->u.inst->parent->id;
        return true;
    }
    return false;
}

cm_pass_result cm_cse_run(cm_pass_ctx *ctx, cm_func *f) {
    if (f->nblocks == 0) return cm_unchanged();
    const cm_domtree *dt = cm_pm_domtree(ctx, f);
    cm_arena *a = ctx->arena;

    uint32_t span = f->next_value_id ? f->next_value_id : 8;
    cm_vn_table *vt = cm_vn_new(a, span);
    val2vn m = { .arena = a };
    cm_opt_redirect *redir = cm_opt_redirect_new(a, span);

    // dense id->block for dominance lookups against leaders.
    // Walk blocks in RPO order (dominator-respecting).
    for (uint32_t k = 0; k < dt->nreachable; k++) {
        uint32_t bid = dt->rpo_order[k];
        // find the block object with this id.
        cm_block *b = nullptr;
        for (uint32_t bi = 0; bi < f->nblocks; bi++)
            if (f->blocks[bi]->id == bid) { b = f->blocks[bi]; break; }
        if (!b) continue;

        for (cm_inst *i = b->first; i; i = i->next) {
            if (!cm_opt_inst_is_pure_vn_candidate(i)) {
                // Still number its result (if any) as an opaque leaf so later
                // uses resolve consistently.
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

            if (too_many || is_new) continue;   // first occurrence: it's the leader

            // Congruent expression already interned. Reuse iff its leader's def
            // dominates this use. (Leaders are instruction results.)
            const cm_value *leader = cm_vn_leader(vt, vn);
            if (!leader || leader == i->result) continue;
            uint32_t ldb;
            if (!value_def_block(leader, &ldb)) continue;
            if (cm_dom_dominates(dt, ldb, bid)) {
                cm_opt_redirect_add(redir, i->result, leader);
            }
            // If the existing leader does NOT dominate this use we keep the
            // existing leader (sound: we simply don't CSE this occurrence). A
            // future occurrence dominated by `leader` still benefits.
        }
    }

    if (cm_opt_redirect_count(redir) == 0) return cm_unchanged();
    cm_opt_redirect_apply(redir, f);

    // CSE never alters the CFG or dominator tree.
    return (cm_pass_result){ .changed = true,
                             .preserved = CM_AN_BIT(CM_AN_CFG) |
                                          CM_AN_BIT(CM_AN_DOMTREE) |
                                          CM_AN_BIT(CM_AN_POSTDOM) |
                                          CM_AN_BIT(CM_AN_LOOPINFO) };
}
