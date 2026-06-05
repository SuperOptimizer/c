// cm_unroll.c — full loop unrolling (docs/06 §6.8).
//
// Policy (CORRECTNESS-FIRST): *full* unroll only, and only when the trip count
// is a statically-known small constant within a fixed budget. Partial and
// runtime unrolling are deferred (docs/06 §6.8, §13). We recognize the canonical
// rotated counted loop the frontend actually emits and conservatively decline
// everything else — declining is always sound, so this never miscompiles; it
// simply unrolls less.
//
// Recognized shape (the rotated, multi-block natural loop the lowerer emits):
//
//     preheader:  ... br header
//     header(H):  i = phi [start, preheader], [i.next, latch]   ; basic IV phi
//                 (possibly other header phis — loop-carried values)
//                 ...exit test computing c...
//                 condbr c, body_in_loop, exit                  ; the SOLE exit
//     body...:    acyclic chain of in-loop blocks (a reducible loop body)
//     latch(Lt):  i.next = add i, step                          ; step const != 0
//                 br header                                      ; the SOLE back-edge
//
// Requirements proved before firing (any miss => no change):
//   * single back-edge (one latch -> header), single preheader, single loop exit
//     (only H leaves the loop, to a single exit block X);
//   * a basic IV phi in H with constant start/step and a "< bound" header test
//     giving an exact constant trip count N;
//   * 0 < N <= CM_UNROLL_MAX_TRIPS and N*body_size <= CM_UNROLL_BUDGET.
//
// When proved, we FULLY unroll: replicate every loop block N times into the
// preheader edge as straight-line code, threading each header phi from the
// previous copy's back-edge value (the IV's concrete per-copy value
// start + k*step falls out of this naturally), branch the last copy straight to
// X, and remove the original loop blocks (the loop + its back-edge are gone).
// Values live out of the loop (used after it, via X's phis) resolve to the LAST
// copy's definitions — exactly what the final phi/IV would have held.
//
// Determinism: blocks/phis/edges walked in array order; a per-copy linear value
// map (no hash/pointer iteration); fresh blocks appended in iteration order.
#include <stdlib.h>   // getenv (autotuning knobs, see unroll_max_trips/budget)

#include "cm_analysis.h"
#include "cm_arena.h"
#include "cm_apint.h"
#include "cm_irbuilder.h"
#include "cm_opt_cfg.h"
#include "cm_pass.h"
#include "cm_passes.h"

// Fixed budgets (no -O level is threaded into a FUNC pass; deterministic).
#define CM_UNROLL_MAX_TRIPS 8u
#define CM_UNROLL_BUDGET    64u    // trips * body-instruction-count ceiling

// -Omax autotuning knobs (docs/PLAN-optimization-dominance.md, "offline tier").
// The trip-count cap and the size budget are the defaults above unless the
// environment overrides them via CM_UNROLL_MAX_TRIPS=N / CM_UNROLL_BUDGET=N
// (read ONCE, cached). When the env vars are ABSENT the values are exactly the
// #defines, so codegen is bit-identical to today and self-host is unaffected.
// Idiom mirrors CM_ARENA_MAX_MB in cm_arena.c.
static uint32_t env_u32(const char *name, uint32_t dflt) {
    const char *e = getenv(name);
    if (!e || !*e) return dflt;
    unsigned long v = 0; bool any = false;
    for (const char *p = e; *p >= '0' && *p <= '9'; p++) {
        v = v*10 + (unsigned long)(*p - '0'); any = true;
    }
    if (!any) return dflt;
    return (v > 0xffffffffUL) ? 0xffffffffu : (uint32_t)v;
}
static uint32_t unroll_max_trips(void) {
    static uint32_t cached = 0;
    if (cached == 0) cached = env_u32("CM_UNROLL_MAX_TRIPS", CM_UNROLL_MAX_TRIPS);
    return cached;
}
static uint32_t unroll_budget(void) {
    static uint32_t cached = 0;
    if (cached == 0) cached = env_u32("CM_UNROLL_BUDGET", CM_UNROLL_BUDGET);
    return cached;
}

// Extract a constant i64 from an integer-constant value; returns false if not a
// constant integer of <= 64 bits.
static bool const_i64(const cm_value *v, int64_t *out) {
    if (!v || cm_value_kind(v) != CM_VAL_CONST_INT) return false;
    if (v->type->kind != CM_TY_INT || v->type->u.i.bits > 64) return false;
    *out = (int64_t)cm_apint_to_u64(v->u.cint);
    return true;
}

// ---------------------------------------------------------------------------
// Recognized-loop descriptor (filled by recognize_loop).
// ---------------------------------------------------------------------------
typedef struct {
    cm_block  *header;      // H (the loop entry; holds the IV phi + exit test)
    cm_block  *latch;       // Lt (the sole block with the back-edge to H)
    cm_block  *preheader;   // the sole out-of-loop predecessor of H
    cm_block  *exit;        // X (the sole out-of-loop successor, off H's condbr)
    cm_block  *body_entry;  // H's in-loop condbr target (start of the body chain)
    cm_inst   *iv_phi;      // the basic induction phi in H
    const cm_value *iv_next;// i.next value carried on the back-edge
    uint32_t   trips;       // proven exact constant trip count
} loop_rec;

// Is block id `bid` a member of loop `lp`?
static bool in_loop(const cm_loop *lp, uint32_t bid) {
    for (uint32_t i = 0; i < lp->nblocks; i++) if (lp->blocks[i] == bid) return true;
    return false;
}

static cm_block *block_by_id(const cm_func *f, uint32_t id) {
    for (uint32_t i = 0; i < f->nblocks; i++)
        if (f->blocks[i]->id == id) return f->blocks[i];
    return nullptr;
}

// Find the basic induction phi of header `h`: a 2-edge phi whose self/back edge
// value is `add(phi, const-step)` and whose other edge is a loop-invariant
// constant start. Latch is the predecessor carrying the back edge. Returns the
// phi (and fills *next_v, *start_v, *step) or null.
static cm_inst *find_iv_phi(const cm_block *h, const cm_block *latch,
                            const cm_value **next_v, const cm_value **start_v,
                            int64_t *step_out) {
    for (cm_inst *i = h->first; i; i = i->next) {
        if (i->op != CM_OP_PHI) break;
        if (i->x.phi.nedges != 2) continue;
        const cm_value *nv = nullptr, *sv = nullptr;
        for (uint32_t e = 0; e < 2; e++) {
            if (i->x.phi.edges[e].pred == latch) nv = i->x.phi.edges[e].value;
            else                                 sv = i->x.phi.edges[e].value;
        }
        if (!nv || !sv) continue;
        int64_t start;
        if (!const_i64(sv, &start)) continue;
        if (cm_value_kind(nv) != CM_VAL_INST) continue;
        const cm_inst *add = nv->u.inst;
        if (!add || add->op != CM_OP_ADD || add->num_operands != 2) continue;
        int64_t step = 0;
        if      (add->operands[0] == i->result && const_i64(add->operands[1], &step)) {}
        else if (add->operands[1] == i->result && const_i64(add->operands[0], &step)) {}
        else continue;
        if (step == 0) continue;
        *next_v = nv; *start_v = sv; *step_out = step;
        return i;
    }
    return nullptr;
}

// Compute the exact trip count from the header exit test. We require H's
// terminator to be a condbr testing (directly or through an i1<-i32 zext/cmp-ne
// chain the frontend emits) `icmp slt <iv-phi>, <const bound>`, the true edge
// staying in the loop and the false edge being the single exit. Returns true and
// sets *trips on a known constant count.
static bool exact_trip_count(const loop_rec *r, const cm_loop *lp,
                             int64_t start, int64_t step, uint32_t *trips) {
    cm_inst *term = r->header->last;
    if (!term || term->op != CM_OP_CONDBR) return false;
    // Resolve the i1 condition back to the governing integer icmp, peeling the
    // `zext i1 -> i32 ; icmp ne <z>, 0` idiom the lowerer emits for `< bound`.
    const cm_value *cond = term->operands[0];
    const cm_inst *cmp = nullptr;
    for (int hop = 0; hop < 4 && cond && cm_value_kind(cond) == CM_VAL_INST; hop++) {
        const cm_inst *ci = cond->u.inst;
        if (ci->op == CM_OP_ICMP) {
            // `icmp ne (zext c), 0`  ==>  follow to c; else this IS the test.
            if (ci->x.icmp.pred == CM_ICMP_NE && ci->num_operands == 2) {
                int64_t z;
                const cm_value *a = ci->operands[0], *b = ci->operands[1];
                if (const_i64(b, &z) && z == 0 &&
                    cm_value_kind(a) == CM_VAL_INST &&
                    a->u.inst->op == CM_OP_ZEXT) {
                    cond = a->u.inst->operands[0];
                    continue;
                }
            }
            cmp = ci; break;
        }
        if (ci->op == CM_OP_ZEXT) { cond = ci->operands[0]; continue; }
        break;
    }
    if (!cmp || cmp->op != CM_OP_ICMP || cmp->num_operands != 2) return false;

    const cm_value *lhs = cmp->operands[0], *rhs = cmp->operands[1];
    int64_t bound;
    if (lhs != r->iv_phi->result) return false;     // compare on the phi (pre-inc)
    if (!const_i64(rhs, &bound)) return false;
    if (cmp->x.icmp.pred != CM_ICMP_SLT) return false;
    if (step <= 0) return false;

    // The TRUE edge must stay in the loop and the FALSE edge must be the exit.
    if (!in_loop(lp, term->x.condbr.t->id)) return false;
    if (term->x.condbr.f != r->exit) return false;

    if (bound <= start) { *trips = 0; return true; }
    int64_t span = bound - start;
    int64_t n = (span + step - 1) / step;
    if (n <= 0) return false;
    *trips = (uint32_t)n;
    return true;
}

// Recognize the rotated counted-loop shape for loop `lp`; on success fill *r.
// Conservative: any structural deviation => false (no change).
static bool recognize_loop(cm_func *f, const cm_loop *lp, loop_rec *r) {
    *r = (loop_rec){0};
    cm_block *h = block_by_id(f, lp->header);
    if (!h) return false;
    r->header = h;

    // Identify the single back-edge predecessor (latch) and the single out-of-
    // loop predecessor (preheader) of H by scanning all blocks' successors.
    cm_arena *a = f->module->arena;
    uint32_t smax = cm_optcfg_max_succs(f); if (smax == 0) smax = 1;
    cm_block **sbuf = CM_ARENA_NEW_N(a, cm_block *, smax);

    cm_block *latch = nullptr, *preheader = nullptr;
    uint32_t nlatch = 0, npre = 0;
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_block *b = f->blocks[bi];
        uint32_t ns = cm_optcfg_succs(b, sbuf, smax);
        bool to_h = false;
        for (uint32_t e = 0; e < ns; e++) if (sbuf[e] == h) to_h = true;
        if (!to_h) continue;
        if (in_loop(lp, b->id)) { latch = b; nlatch++; }
        else                    { preheader = b; npre++; }
    }
    if (nlatch != 1 || npre != 1) return false;        // exactly one of each
    // The latch's terminator must be an unconditional br to H (sole back-edge).
    if (!latch->last || latch->last->op != CM_OP_BR ||
        latch->last->x.br.dest != h) return false;
    r->latch = latch; r->preheader = preheader;

    // The ONLY exit of the loop must be H's condbr: every loop block's successors
    // stay in-loop, except H which has exactly one out-of-loop successor (X).
    // While scanning, also enforce that the loop contains NO phis outside the
    // header (a nested inner loop would have inner-header phis we do not clone),
    // and that every HEADER phi has exactly the {preheader, latch} predecessors.
    // These keep the value-threading model (header-phis-only) sound regardless
    // of pass ordering — anything richer is declined (never miscompiled).
    cm_block *exit = nullptr;
    for (uint32_t i = 0; i < lp->nblocks; i++) {
        cm_block *b = block_by_id(f, lp->blocks[i]);
        if (!b) return false;
        for (cm_inst *in = b->first; in && in->op == CM_OP_PHI; in = in->next) {
            if (b != h) return false;                  // phi only in the header
            if (in->x.phi.nedges != 2) return false;
            bool from_pre = false, from_latch = false;
            for (uint32_t e = 0; e < 2; e++) {
                if (in->x.phi.edges[e].pred == preheader) from_pre = true;
                else if (in->x.phi.edges[e].pred == latch) from_latch = true;
            }
            if (!from_pre || !from_latch) return false;
        }
        // Decline bodies with stack allocation or inline asm: cloning their
        // payload-side operands / per-iteration stack lifetime needs dedicated
        // handling. Declining is sound (we simply unroll less).
        for (cm_inst *in = b->first; in; in = in->next)
            if (in->op == CM_OP_ALLOCA || in->op == CM_OP_INLINE_ASM) return false;
        uint32_t ns = cm_optcfg_succs(b, sbuf, smax);
        for (uint32_t e = 0; e < ns; e++) {
            if (in_loop(lp, sbuf[e]->id)) continue;
            if (b != h) return false;                  // exit only from H
            if (exit && exit != sbuf[e]) return false; // single exit target
            exit = sbuf[e];
        }
    }
    if (!exit) return false;
    r->exit = exit;

    // H must end in a condbr; one target in-loop (body entry), the other == exit.
    cm_inst *term = h->last;
    if (!term || term->op != CM_OP_CONDBR) return false;
    if (in_loop(lp, term->x.condbr.t->id) && term->x.condbr.f == exit)
        r->body_entry = term->x.condbr.t;
    else
        return false;   // require canonical true=continue / false=exit

    // Basic IV + exact trip count.
    const cm_value *next_v = nullptr, *start_v = nullptr; int64_t step = 0;
    cm_inst *phi = find_iv_phi(h, latch, &next_v, &start_v, &step);
    if (!phi) return false;
    r->iv_phi = phi; r->iv_next = next_v;
    int64_t start; (void)const_i64(start_v, &start);
    if (!exact_trip_count(r, lp, start, step, &r->trips)) return false;
    return true;
}

// ---------------------------------------------------------------------------
// Per-copy value map (cloned value -> this-copy value). Linear, deterministic.
// ---------------------------------------------------------------------------
typedef struct { const cm_value *from; const cm_value *to; } vmap_ent;
typedef struct { vmap_ent *e; uint32_t n; uint32_t cap; } vmap;

static void vmap_put(vmap *m, const cm_value *from, const cm_value *to) {
    for (uint32_t i = 0; i < m->n; i++)
        if (m->e[i].from == from) { m->e[i].to = to; return; }
    m->e[m->n].from = from; m->e[m->n].to = to; m->n++;
}
static const cm_value *vmap_get(const vmap *m, const cm_value *from) {
    for (uint32_t i = 0; i < m->n; i++) if (m->e[i].from == from) return m->e[i].to;
    return from;   // constants/globals/values defined outside the loop pass through
}

// Clone a single non-terminator instruction `src` into block `dst`, remapping
// operands through `vm`. Returns the cloned instruction.
static cm_inst *clone_inst_into(cm_func *f, const cm_inst *src, vmap *vm,
                                cm_block *dst) {
    cm_arena *a = f->module->arena;
    cm_inst *ni = CM_ARENA_NEW(a, cm_inst);
    *ni = *src;                       // opcode/flags/payload (x union)
    ni->parent = nullptr; ni->prev = ni->next = nullptr; ni->result = nullptr;
    if (src->num_operands) {
        ni->operands = CM_ARENA_NEW_N(a, const cm_value *, src->num_operands);
        for (uint32_t o = 0; o < src->num_operands; o++)
            ni->operands[o] = vmap_get(vm, src->operands[o]);
        ni->num_operands = src->num_operands;
    } else { ni->operands = nullptr; ni->num_operands = 0; }
    if (src->result) {
        cm_value *rv = CM_ARENA_NEW(a, cm_value);
        *rv = (cm_value){ .kind = CM_VAL_INST, .type = src->result->type,
                          .id = f->next_value_id++, .name = nullptr,
                          .loc = src->result->loc };
        rv->u.inst = ni;
        ni->result = rv;
    }
    cm_optcfg_append(dst, ni);
    return ni;
}

// Is block `b` one of the (about-to-be-removed) original loop blocks?
static bool is_original_loop_block(cm_block *b, cm_block **lblocks, uint32_t nlb) {
    for (uint32_t i = 0; i < nlb; i++) if (lblocks[i] == b) return true;
    return false;
}

// Replace every use of an original-loop value with its live-out (last-copy)
// value across the whole function, EXCEPT inside the original loop blocks (which
// are removed). Also fixes phi predecessor pointers that named the original
// latch to name the last latch clone. `liveout` maps original value -> its
// resolved last-copy value; values not in the map are left unchanged.
static void replace_liveout_uses(cm_func *f, const vmap *liveout,
                                 cm_block **lblocks, uint32_t nlb,
                                 cm_block *orig_latch, cm_block *last_latch) {
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_block *b = f->blocks[bi];
        if (is_original_loop_block(b, lblocks, nlb)) continue;
        for (cm_inst *i = b->first; i; i = i->next) {
            for (uint32_t o = 0; o < i->num_operands; o++)
                i->operands[o] = vmap_get(liveout, i->operands[o]);
            if (i->op == CM_OP_PHI)
                for (uint32_t e = 0; e < i->x.phi.nedges; e++) {
                    ((cm_phi_edge *)i->x.phi.edges)[e].value =
                        vmap_get(liveout, i->x.phi.edges[e].value);
                    if (i->x.phi.edges[e].pred == orig_latch)
                        ((cm_phi_edge *)i->x.phi.edges)[e].pred = last_latch;
                }
        }
    }
}

// Perform the full unroll of recognized loop `r` (loop `lp`). Returns true on a
// successful mutation.
static bool unroll_loop(cm_func *f, const cm_loop *lp, const loop_rec *r) {
    cm_arena *a = f->module->arena;
    uint32_t N = r->trips;

    // Loop blocks in a deterministic order: header first, then the remaining loop
    // blocks in ascending block-id order (lp->blocks is already ascending). We
    // clone them in this order per copy so output is byte-stable.
    uint32_t nlb = lp->nblocks;
    cm_block **lblocks = CM_ARENA_NEW_N(a, cm_block *, nlb);
    uint32_t k = 0;
    lblocks[k++] = r->header;
    for (uint32_t i = 0; i < lp->nblocks; i++) {
        cm_block *b = block_by_id(f, lp->blocks[i]);
        if (b == r->header) continue;
        lblocks[k++] = b;
    }

    // Upper bound for the per-copy value map: every header phi + every loop inst.
    uint32_t loop_insts = 0, header_phis = 0;
    for (uint32_t i = 0; i < nlb; i++)
        for (cm_inst *in = lblocks[i]->first; in; in = in->next) {
            loop_insts++;
            if (lblocks[i] == r->header && in->op == CM_OP_PHI) header_phis++;
        }
    uint32_t vcap = loop_insts + header_phis + 1u;

    // For each copy, freshly created blocks (parallel to lblocks). copy_blocks[c]
    // maps original loop block -> the copy's block. Built as we go.
    // Track, per copy, the value map (so the next copy can read this copy's
    // back-edge values) and the cloned header/latch blocks for wiring.
    cm_block **prev_blocks = nullptr;   // cloned blocks of the previous copy
    vmap prev_vm = {0};                 // value map of the previous copy
    cm_block *first_header_clone = nullptr;
    cm_block *last_latch_clone = nullptr;
    vmap last_vm = {0};

    for (uint32_t c = 0; c < N; c++) {
        // Fresh clone block for each loop block.
        cm_block **cb = CM_ARENA_NEW_N(a, cm_block *, nlb);
        for (uint32_t i = 0; i < nlb; i++)
            cb[i] = cm_block_create(f, lblocks[i]->name);

        vmap vm = { .e = CM_ARENA_NEW_N(a, vmap_ent, vcap), .n = 0, .cap = vcap };

        // Seed header phis -> their concrete value for THIS copy.
        for (cm_inst *p = r->header->first; p && p->op == CM_OP_PHI; p = p->next) {
            const cm_value *incoming = nullptr;
            for (uint32_t e = 0; e < p->x.phi.nedges; e++) {
                if (c == 0) {
                    // First copy: value from the preheader edge.
                    if (p->x.phi.edges[e].pred == r->preheader)
                        incoming = p->x.phi.edges[e].value;
                } else {
                    // Later copy: value the back-edge carried, resolved in the
                    // PREVIOUS copy's value space.
                    if (p->x.phi.edges[e].pred == r->latch)
                        incoming = vmap_get(&prev_vm, p->x.phi.edges[e].value);
                }
            }
            // incoming may legitimately be a constant/outer value (c==0) or a
            // previous-copy def (c>0). Map the phi result to it.
            vmap_put(&vm, p->result, incoming ? incoming : p->result);
        }

        // Clone every non-phi, non-terminator instruction of each loop block into
        // its copy, in block then instruction order, remapping operands.
        for (uint32_t i = 0; i < nlb; i++) {
            for (cm_inst *in = lblocks[i]->first; in; in = in->next) {
                if (in->op == CM_OP_PHI) continue;
                if (cm_opcode_is_terminator(in->op)) continue;
                cm_inst *ni = clone_inst_into(f, in, &vm, cb[i]);
                if (in->result && ni->result) vmap_put(&vm, in->result, ni->result);
            }
        }

        // Wire intra-copy terminators. For each loop block, recreate its
        // terminator in the copy, mapping in-loop targets to this copy's blocks.
        // The header's condbr becomes an unconditional br to this copy's body
        // entry (the exit edge is proven not taken for iterations 0..N-1). The
        // latch's br to header is left for inter-copy wiring below.
        for (uint32_t i = 0; i < nlb; i++) {
            cm_block *src = lblocks[i];
            cm_block *dstb = cb[i];
            cm_inst *t = src->last;
            cm_builder *bld = cm_builder_new(f);
            cm_builder_set_insert(bld, dstb);
            if (src == r->header) {
                // Unconditional branch to this copy's body entry.
                cm_block *be = nullptr;
                for (uint32_t j = 0; j < nlb; j++)
                    if (lblocks[j] == r->body_entry) { be = cb[j]; break; }
                cm_build_br(bld, be);
            } else if (src == r->latch) {
                // Placeholder: real target wired inter-copy (next header / exit).
                // Temporarily branch to this copy's header clone; fixed below.
                cm_build_br(bld, cb[0]);
            } else {
                // Generic in-loop terminator: clone, remap targets to this copy.
                if (t->op == CM_OP_BR) {
                    cm_block *d = nullptr;
                    for (uint32_t j = 0; j < nlb; j++)
                        if (lblocks[j] == t->x.br.dest) { d = cb[j]; break; }
                    cm_build_br(bld, d ? d : t->x.br.dest);
                } else if (t->op == CM_OP_CONDBR) {
                    cm_block *tt = nullptr, *ff = nullptr;
                    for (uint32_t j = 0; j < nlb; j++) {
                        if (lblocks[j] == t->x.condbr.t) tt = cb[j];
                        if (lblocks[j] == t->x.condbr.f) ff = cb[j];
                    }
                    cm_build_condbr(bld, vmap_get(&vm, t->operands[0]),
                                    tt ? tt : t->x.condbr.t,
                                    ff ? ff : t->x.condbr.f);
                } else {
                    return false;   // unexpected in-loop terminator => bail
                }
            }
        }

        if (c == 0) first_header_clone = cb[0];
        // Wire previous copy's latch -> this copy's header.
        if (c > 0) {
            // prev latch clone branches to this header clone.
            cm_block *plat = nullptr;
            for (uint32_t i = 0; i < nlb; i++)
                if (lblocks[i] == r->latch) { plat = prev_blocks[i]; break; }
            // Replace its terminator's target with this copy's header.
            cm_optcfg_redirect_edge(plat, prev_blocks[0], cb[0]);
        }

        // Remember this copy's latch clone and vm for the next iteration / exit.
        for (uint32_t i = 0; i < nlb; i++)
            if (lblocks[i] == r->latch) last_latch_clone = cb[i];
        prev_blocks = cb;
        prev_vm = vm;
        last_vm = vm;
    }

    // Final copy's latch -> exit. The latch clone currently branches to the last
    // copy's header clone (its placeholder target). Point it straight at X.
    {
        cm_inst *t = last_latch_clone->last;
        if (t && t->op == CM_OP_BR) t->x.br.dest = r->exit;
    }

    // Build the live-out map: for every value defined in the original loop, the
    // value that flows OUT after the final iteration.
    //   * a header phi resolves to the value its BACK-EDGE carried, evaluated in
    //     the last copy (what the phi would hold after the last iteration);
    //   * any other loop instruction resolves to its last-copy clone.
    // (For the basic IV phi this is start + N*step — exactly correct.)
    vmap liveout = { .e = CM_ARENA_NEW_N(a, vmap_ent, vcap), .n = 0, .cap = vcap };
    for (cm_inst *p = r->header->first; p && p->op == CM_OP_PHI; p = p->next) {
        const cm_value *backedge = nullptr;
        for (uint32_t e = 0; e < p->x.phi.nedges; e++)
            if (p->x.phi.edges[e].pred == r->latch)
                backedge = p->x.phi.edges[e].value;
        if (p->result && backedge)
            vmap_put(&liveout, p->result, vmap_get(&last_vm, backedge));
    }
    for (uint32_t i = 0; i < nlb; i++)
        for (cm_inst *in = lblocks[i]->first; in; in = in->next) {
            if (in->op == CM_OP_PHI || cm_opcode_is_terminator(in->op)) continue;
            if (in->result)
                vmap_put(&liveout, in->result, vmap_get(&last_vm, in->result));
        }

    // Rewrite every out-of-loop use of a loop value to its live-out value, and
    // fix exit-phi predecessor pointers (original latch -> last latch clone).
    replace_liveout_uses(f, &liveout, lblocks, nlb, r->latch, last_latch_clone);

    // Preheader now jumps to the first copy's header clone instead of original H.
    cm_optcfg_redirect_edge(r->preheader, r->header, first_header_clone);

    // Remove the original loop blocks (now unreachable). Their internal edges are
    // dangling but nothing references them anymore.
    for (uint32_t i = 0; i < nlb; i++)
        cm_optcfg_remove_block(f, lblocks[i]);

    cm_optcfg_reorder_rpo(f);
    return true;
}

cm_pass_result cm_pass_unroll_run(cm_pass_ctx *ctx, cm_func *f) {
    if (f->nblocks == 0 || !f->is_definition) return cm_unchanged();
    const cm_loopinfo *li = cm_pm_loopinfo(ctx, f);
    if (li->nloops == 0) return cm_unchanged();
    (void)cm_pm_domtree(ctx, f);   // declared dependency (§7)
    (void)cm_pm_scev(ctx, f);      // SCEV available for IV reasoning (§7)

    // Fire on the FIRST loop we can fully prove + unroll within budget, then
    // report the change (loop structure is invalidated; the pass manager
    // recomputes analyses before the next loop). Deterministic: loops in
    // LOOPINFO order (inner loops appear after their parents but we take the
    // first provable one). Innermost-first would need a re-run; the pass is in a
    // repeat() block in the pipeline, so subsequent rounds catch nested loops.
    for (uint32_t lidx = 0; lidx < li->nloops; lidx++) {
        const cm_loop *lp = &li->loops[lidx];

        loop_rec r;
        if (!recognize_loop(f, lp, &r)) continue;
        if (r.trips == 0 || r.trips > unroll_max_trips()) continue;

        uint32_t body = 0;
        for (uint32_t i = 0; i < lp->nblocks; i++) {
            cm_block *b = block_by_id(f, lp->blocks[i]);
            for (const cm_inst *in = b->first; in; in = in->next) body++;
        }
        if (r.trips * body > unroll_budget()) continue;

        if (unroll_loop(f, lp, &r))
            return (cm_pass_result){ .changed = true, .preserved = CM_AN_NONE };
    }

    return cm_unchanged();
}
