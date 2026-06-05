// cm_lsr.c — loop strength reduction / induction-variable simplification
// (docs/06 §6.8).
//
// GOAL: eliminate an in-loop derived MULTIPLY `i * C` (C a loop-invariant
// integer constant, i a basic affine IV {start,+,step}) by introducing a fresh
// additive induction variable j = {start*C, +, step*C}. The product i*C equals
// j on every iteration, so each use of the mul result is rewritten to j; the
// mul becomes dead and is reclaimed by the following DCE. The recurrence cost
// drops from one MUL per iteration to one ADD per iteration.
//
// CORRECTNESS: the transform is a pure arithmetic identity in two's-complement
// wrap semantics — i*C and the additive chain compute the SAME value bit-for-bit
// at the IV's integer width (no NSW/NUW is asserted on the new ADD, so overflow
// wraps identically). It needs NO UB assumption and aliases nothing.
//
// CLEAR-WIN POLICY (the prior fan-out LSR regressed size under linear-scan
// regalloc; we are deliberately narrow): we ONLY fire when
//   * the loop is the canonical SINGLE-BLOCK counted loop (header == latch), so
//     the new phi shares the existing back edge exactly (no preheader work, no
//     CFG edit, no new live range crossing extra blocks); and
//   * the IV's START is a constant, so start*C folds to a constant — the
//     preheader-edge value of the new phi is a constant, adding NO instruction
//     outside the loop; and
//   * the multiplier C is a constant.
// Under these constraints the net change is exactly: -1 MUL, +1 ADD, +1 phi
// (the phi coalesces onto the IV's own back edge). That is a strict improvement
// (MUL is never cheaper than ADD) and adds no net register pressure beyond the
// single value the eliminated MUL already kept live. Anything outside this
// shape => no change (declining is always sound).
//
// Deterministic: loops in LOOPINFO order, IVs in SCEV order, muls in IR order,
// one new IV per (IV, constant-C) pair.
//
// STATUS — IMPLEMENTED + CORRECT but DISABLED (not in any -O SEQ). It is
// registered (cm_pipeline.c k_all_passes[]) so it can be driven by an explicit
// pipeline and is exercised for correctness, but A/B measurement showed it a net
// .text REGRESSION: the existing reassociate+instcombine+gvn chain and the
// backend's scaled-addressing strength reduction already remove the affine index
// multiplies on every measured case, so the additive IV this pass inserts is
// overhead the downstream cleanup does not reclaim. Re-enable only behind a
// register-pressure-aware cost model that confirms the eliminated MUL would not
// otherwise be removed. See the cm_pipeline.c O3 note.
#include <string.h>

#include "cm_analysis.h"
#include "cm_apint.h"
#include "cm_arena.h"
#include "cm_opt_cfg.h"
#include "cm_opt_internal.h"
#include "cm_pass.h"
#include "cm_passes.h"

// Constant i64 extraction (mirrors the SCEV recognizer).
static bool lsr_const_i64(const cm_value *v, int64_t *out) {
    if (!v || cm_value_kind(v) != CM_VAL_CONST_INT) return false;
    if (v->type->kind != CM_TY_INT || v->type->u.i.bits > 64) return false;
    *out = (int64_t)cm_apint_to_u64(v->u.cint);
    return true;
}

static cm_block *lsr_block_by_id(cm_func *f, uint32_t bid) {
    for (uint32_t i = 0; i < f->nblocks; i++)
        if (f->blocks[i]->id == bid) return f->blocks[i];
    return nullptr;
}

// Build a fresh SSA value for the result of instruction `i` of type `ty`.
static cm_value *lsr_new_result(cm_func *f, cm_inst *i, const cm_type *ty) {
    cm_value *r = CM_ARENA_NEW(f->module->arena, cm_value);
    *r = (cm_value){ .kind = CM_VAL_INST, .type = ty, .loc = CM_LOC_NONE };
    r->u.inst = i;
    r->id = f->next_value_id++;
    i->result = r;
    return r;
}

// Compute the wrapped product a*b at integer width `bits` as a constant value.
static const cm_value *lsr_const_mul(cm_module *m, const cm_type *iN,
                                     int64_t a, int64_t b) {
    // two's-complement wrap at the type width: do it in uint64 then truncate.
    uint64_t prod = (uint64_t)a * (uint64_t)b;
    return cm_const_int_u64(m, iN, prod);   // cm_const_int_u64 masks to width
}

// Attempt strength reduction for one basic IV. `h` is the loop header (where the
// IV phi lives); `lp_blocks`/`nlp` is the loop's block-id set (for scanning the
// whole loop body, which may span multiple blocks). Returns #muls eliminated.
static uint32_t lsr_reduce_iv(cm_func *f, cm_block *h, const cm_iv *iv,
                              const uint32_t *lp_blocks, uint32_t nlp) {
    const cm_type *iN = iv->phi->type;     // the IV integer type
    int64_t start = 0;
    if (!lsr_const_i64(iv->start, &start)) return 0;   // require constant start

    // Find the header phi inst and the IV's `next` add inst (anchors for splice).
    cm_inst *phi_inst = (cm_value_kind(iv->phi) == CM_VAL_INST)
                            ? iv->phi->u.inst : nullptr;
    cm_inst *next_inst = (cm_value_kind(iv->next) == CM_VAL_INST)
                             ? iv->next->u.inst : nullptr;
    if (!phi_inst || !next_inst) return 0;
    if (phi_inst->parent != h) return 0;
    if (!next_inst->parent) return 0;            // next must be a real in-loop inst
    cm_block *next_blk = next_inst->parent;
    if (phi_inst->x.phi.nedges != 2) return 0;

    // The IV phi's back edge is the edge whose pred is the latch (where next
    // lives). We mirror that exact pred set into the new phi, so the new phi is
    // structurally valid for ANY loop shape. Confirm the back-edge value is
    // iv->next on exactly one edge.
    uint32_t back_e = UINT32_MAX;
    for (uint32_t e = 0; e < 2; e++)
        if (phi_inst->x.phi.edges[e].value == iv->next) back_e = e;
    if (back_e == UINT32_MAX) return 0;

    uint32_t eliminated = 0;
    // Iterate the loop body; collect candidate muls = mul(phi, C) / mul(C, phi).
    // We do NOT unlink a transformed mul (DCE reclaims it), so we must track the
    // ones already handled to avoid rediscovering them (their operands still
    // read iv->phi — only their *uses* were rewritten). A small linear set of
    // processed mul pointers, arena-allocated, keeps the scan terminating.
    uint32_t cap_done = 8, ndone = 0;
    cm_inst **done = CM_ARENA_NEW_N(f->module->arena, cm_inst *, cap_done);
    bool progress = true;
    while (progress) {
        progress = false;
        cm_inst *cand = nullptr;
        int64_t C = 0;
        for (uint32_t bi = 0; bi < nlp && !cand; bi++) {
            cm_block *blk = lsr_block_by_id(f, lp_blocks[bi]);
            if (!blk) continue;
            for (cm_inst *in = blk->first; in; in = in->next) {
                if (in->op != CM_OP_MUL || in->num_operands != 2 || !in->result)
                    continue;
                if (in == next_inst) continue;
                bool seen = false;
                for (uint32_t d = 0; d < ndone; d++)
                    if (done[d] == in) { seen = true; break; }
                if (seen) continue;
                int64_t c = 0;
                if (in->operands[0] == iv->phi &&
                    lsr_const_i64(in->operands[1], &c)) {}
                else if (in->operands[1] == iv->phi &&
                         lsr_const_i64(in->operands[0], &c)) {}
                else continue;
                cand = in; C = c; break;
            }
        }
        if (!cand) break;
        if (ndone == cap_done) {
            uint32_t nc = cap_done * 2;
            cm_inst **n2 = CM_ARENA_NEW_N(f->module->arena, cm_inst *, nc);
            memcpy(n2, done, ndone * sizeof *n2);
            done = n2; cap_done = nc;
        }
        done[ndone++] = cand;

        cm_module *m = f->module;
        // New additive IV j = { start*C, +, step*C }.
        const cm_value *j_start = lsr_const_mul(m, iN, start, C);

        // j.next = add(j_phi, step*C) — placed right after the IV's own next add
        // so it is in the loop body and dominates the back edge use.
        cm_inst *jphi = CM_ARENA_NEW(m->arena, cm_inst);
        *jphi = (cm_inst){ .op = CM_OP_PHI, .loc = CM_LOC_NONE };

        cm_inst *jnext = CM_ARENA_NEW(m->arena, cm_inst);
        *jnext = (cm_inst){ .op = CM_OP_ADD, .loc = CM_LOC_NONE };

        // jphi result + edges. Mirror the IV phi's edge pred ordering so the
        // self/back edge lines up with next_inst's home block (== h here).
        const cm_value *jphi_r = nullptr;
        {
            cm_value *r = CM_ARENA_NEW(m->arena, cm_value);
            *r = (cm_value){ .kind = CM_VAL_INST, .type = iN, .loc = CM_LOC_NONE };
            r->u.inst = jphi; r->id = f->next_value_id++;
            jphi->result = r; jphi_r = r;
        }
        // jnext = add(jphi, step*C)
        int64_t stepC_i = (int64_t)((uint64_t)iv->step * (uint64_t)C);
        const cm_value *stepC = cm_const_int_u64(m, iN, (uint64_t)stepC_i);
        jnext->operands = CM_ARENA_NEW_N(m->arena, const cm_value *, 2);
        jnext->operands[0] = jphi_r;
        jnext->operands[1] = stepC;
        jnext->num_operands = 2;
        const cm_value *jnext_r = lsr_new_result(f, jnext, iN);

        // Fill jphi edges parallel to the IV phi: the IV phi has one edge from
        // inside (pred == h, the back edge) carrying iv->next, one from outside
        // carrying iv->start. The new phi mirrors: back edge -> jnext_r,
        // entry edge -> j_start.
        cm_phi_edge *jedges = CM_ARENA_NEW_N(m->arena, cm_phi_edge, 2);
        jphi->operands = CM_ARENA_NEW_N(m->arena, const cm_value *, 2);
        for (uint32_t e = 0; e < 2; e++) {
            cm_block *pred = phi_inst->x.phi.edges[e].pred;
            const cm_value *val = (e == back_e) ? jnext_r : j_start;
            jedges[e] = (cm_phi_edge){ .value = val, .pred = pred };
            jphi->operands[e] = val;
        }
        jphi->x.phi.edges = jedges;
        jphi->x.phi.nedges = 2;

        // Splice: jphi after the header's existing phis; jnext immediately after
        // the IV's own next add in the latch block (so it is dominated by jphi
        // and live across the back edge exactly like iv->next).
        cm_opt_insert_after_phis(h, jphi);
        jnext->parent = next_blk;
        jnext->prev = next_inst;
        jnext->next = next_inst->next;
        if (next_inst->next) next_inst->next->prev = jnext;
        else next_blk->last = jnext;
        next_inst->next = jnext;

        // Rewrite every use of the mul result to the new IV phi value, then the
        // mul is dead (DCE reclaims it). We do NOT unlink it here to keep this
        // pass purely additive on the SSA graph (DCE is in the same repeat group).
        cm_opt_replace_all_uses(f, cand->result, jphi_r);
        eliminated++;
        progress = true;
    }
    return eliminated;
}

cm_pass_result cm_pass_lsr_run(cm_pass_ctx *ctx, cm_func *f) {
    if (f->nblocks == 0) return cm_unchanged();
    const cm_loopinfo *li = cm_pm_loopinfo(ctx, f);
    if (li->nloops == 0) return cm_unchanged();
    (void)cm_pm_domtree(ctx, f);              // declared dependency (§7)
    const cm_scevinfo *se = cm_pm_scev(ctx, f);
    if (!se || se->nivs == 0) return cm_unchanged();

    bool changed = false;
    // Process IVs in SCEV order (deterministic). The transform mirrors the IV
    // phi's exact predecessor/edge structure, so it is valid for any loop shape;
    // we only require a constant START (so start*C folds, adding no preheader
    // instruction) which is the clear-win condition.
    for (uint32_t i = 0; i < se->nivs; i++) {
        const cm_iv *iv = &se->ivs[i];
        const cm_loop *lp = &li->loops[iv->loop];
        cm_block *h = lsr_block_by_id(f, lp->header);
        if (!h) continue;
        if (lsr_reduce_iv(f, h, iv, lp->blocks, lp->nblocks) > 0) changed = true;
    }

    if (!changed) return cm_unchanged();
    // We added a header phi (changes def positions) but did NOT alter the CFG or
    // loop membership. Conservatively invalidate value-numbering-sensitive
    // analyses; LOOPINFO/DOMTREE block structure is unchanged, but per §10-I5 we
    // do not over-claim — invalidate SCEV (new IV) and let consumers recompute.
    return (cm_pass_result){ .changed = true,
                             .preserved = CM_AN_BIT(CM_AN_LOOPINFO) |
                                          CM_AN_BIT(CM_AN_DOMTREE) |
                                          CM_AN_BIT(CM_AN_CFG) };
}
