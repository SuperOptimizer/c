// cm_licm.c — loop-invariant code motion (docs/06 §6.7).
//
// For each natural loop (cm_analysis LOOPINFO), hoist loop-invariant,
// side-effect-free computations into the loop preheader. CORRECTNESS-FIRST:
//
//   * An instruction is hoisted only if every operand is defined outside the
//     loop (or is itself an already-hoisted invariant) — computed to a fixpoint.
//   * Side-effecting / memory / terminator / phi insts are never hoisted.
//   * A possibly-faulting op (load, integer div/rem) is hoisted ONLY when it is
//     guaranteed to execute on every loop iteration (its block dominates every
//     loop-exiting block) OR an applicable assumption authorizes speculation:
//       - load past the guard: CM_UB_DELETE_NULL_DEREF + CM_UB_DEFINED_OOB_NONE
//       - signed division (INT_MIN/-1 case): CM_UB_INT_DIV_NONNEG_OK
//     (docs/06 §6.7; each gate is a per-site cm_assume_active check, §10-I1.)
//   * Non-faulting pure invariants that are guaranteed-to-execute hoist
//     unconditionally; speculatable non-faulting pure invariants also hoist
//     (moving a pure value earlier never changes defined behavior).
//
// Preheader handling: LOOPINFO reports preheader == NONE in v1. We materialize a
// dedicated preheader ONLY in the simple, always-sound case where the header has
// exactly one predecessor outside the loop (single entry edge): we splice a new
// block on that edge. If the header has multiple out-of-loop predecessors we
// conservatively skip the loop (a merged preheader would require phi value
// merging; deferred — never miscompile).
//
// Preserves LOOPINFO + DOMTREE (it does not change loop membership; the new
// preheader is outside every loop). Pure C23, deterministic (loops in LOOPINFO
// order, blocks/insts in IR order).
#include <string.h>

#include "cm_analysis.h"
#include "cm_arena.h"
#include "cm_opt_cfg.h"
#include "cm_pass.h"
#include "cm_passes.h"

// Per-loop scratch: membership predicate keyed by block id.
typedef struct {
    cm_pass_ctx      *ctx;
    cm_func          *f;
    const cm_domtree *dt;
    const cm_loopinfo*li;
    const cm_aliasinfo *ai;        // the alias oracle (for load-hoist gating)
    bool             *in_loop;     // by block id
    uint32_t          dim;         // size of id-indexed arrays
} licm_state;

static bool block_in_loop(const licm_state *s, uint32_t bid) {
    return bid < s->dim && s->in_loop[bid];
}

// Is value `v` defined outside loop `lp`? Constants/args/globals are outside.
static bool value_invariant_base(const licm_state *s, const cm_value *v) {
    if (!v) return true;
    if (cm_value_kind(v) != CM_VAL_INST) return true;   // const/arg/global/bparam
    const cm_inst *def = v->u.inst;
    if (!def || !def->parent) return true;
    return !block_in_loop(s, def->parent->id);
}

// True if instruction `i` (in the loop) computes a pure value movable by LICM.
static bool is_pure_movable(const cm_inst *i) {
    if (!i->result) return false;
    if (i->flags & CM_FLAG_VOLATILE) return false;
    switch (cm_inst_op(i)) {
        case CM_OP_ADD: case CM_OP_SUB: case CM_OP_MUL:
        case CM_OP_AND: case CM_OP_OR: case CM_OP_XOR:
        case CM_OP_SHL: case CM_OP_LSHR: case CM_OP_ASHR:
        case CM_OP_ICMP: case CM_OP_FCMP:
        case CM_OP_FADD: case CM_OP_FSUB: case CM_OP_FMUL: case CM_OP_FNEG:
        case CM_OP_TRUNC: case CM_OP_ZEXT: case CM_OP_SEXT:
        case CM_OP_FPTRUNC: case CM_OP_FPEXT:
        case CM_OP_FPTOUI: case CM_OP_FPTOSI: case CM_OP_UITOFP: case CM_OP_SITOFP:
        case CM_OP_PTRTOINT: case CM_OP_INTTOPTR:
        case CM_OP_BITCAST: case CM_OP_ADDRSPACECAST:
        case CM_OP_EXTRACTVALUE: case CM_OP_INSERTVALUE:
        case CM_OP_EXTRACTELEMENT: case CM_OP_INSERTELEMENT: case CM_OP_SHUFFLEVECTOR:
        case CM_OP_SELECT: case CM_OP_GEP:
            return true;     // total, deterministic, non-faulting
        case CM_OP_SDIV: case CM_OP_UDIV: case CM_OP_SREM: case CM_OP_UREM:
        case CM_OP_FDIV: case CM_OP_FREM:
            return true;     // movable but faulting: caller gates
        case CM_OP_LOAD:
            // A LOAD is a hoist *candidate* (its address-invariance is checked by
            // the operand-invariance fixpoint, its fault-safety by may_hoist).
            // CORRECTNESS: hoisting is sound only if NO store anywhere in the loop
            // may-alias the loaded location — checked per-site by load_safe_to_hoist
            // against the real alias oracle before the inst is chosen. A volatile
            // load was already rejected above. (This was hard-disabled after a
            // -O2 miscompile when no alias gate existed — see
            // tests/diff/repros/o2_miscompile_cs36.c; it is now re-enabled behind
            // that gate.)
            return true;
        default:
            return false;
    }
}

// Find the cm_block* with the given id in `f` (linear; functions are small).
static cm_block *block_by_id(cm_func *f, uint32_t bid) {
    for (uint32_t i = 0; i < f->nblocks; i++)
        if (f->blocks[i]->id == bid) return f->blocks[i];
    return nullptr;
}

// CORRECTNESS GATE for hoisting a LOAD out of loop `lp`: return true ONLY if no
// memory operation anywhere in the loop may modify the loaded location. We scan
// every loop block and reject if any of:
//   - a STORE whose destination may-alias the loaded pointer (oracle != NO),
//   - a CALL (may write through any escaped/global pointer — we cannot prove it
//     does not touch this location without interprocedural mod-ref),
//   - an INLINE_ASM (opaque; may clobber memory),
//   - a volatile memory op anywhere reachable (treated conservatively via the
//     above; a volatile LOAD itself is already non-movable).
// SOUNDNESS: any uncertainty -> false (do not hoist). The oracle's NO answers
// are provably disjoint, so a load with no may-aliasing store is loop-invariant
// in memory and safe to compute once in the preheader.
static bool load_safe_to_hoist(licm_state *s, const cm_inst *ld) {
    const cm_value *lptr = cm_inst_operand(ld, 0);
    const cm_type  *lty  = ld->x.mem.ty;
    for (uint32_t k = 0; k < s->dim; k++) {
        if (!s->in_loop[k]) continue;
        cm_block *blk = block_by_id(s->f, k);
        if (!blk) continue;
        for (const cm_inst *in = blk->first; in; in = in->next) {
            switch (cm_inst_op(in)) {
                case CM_OP_STORE: {
                    const cm_value *sptr = cm_inst_operand(in, 1);
                    const cm_type  *sty  = in->x.mem.ty;
                    cm_alias_kind ak =
                        cm_alias_query(s->ai, lptr, lty, sptr, sty);
                    if (ak != CM_ALIAS_NO) return false;   // may clobber
                    break;
                }
                case CM_OP_CALL:
                case CM_OP_INLINE_ASM:
                    // Opaque memory effect: cannot prove it leaves the location
                    // unchanged. Refuse to hoist.
                    return false;
                default:
                    break;
            }
        }
    }
    return true;
}

// Does `bb` dominate every loop-exiting block of `lp`? (guaranteed execution).
// A loop-exiting block is a loop block with a successor outside the loop.
static bool dominates_all_exits(licm_state *s, const cm_loop *lp, uint32_t bb) {
    uint32_t smax = cm_optcfg_max_succs(s->f);
    if (smax == 0) smax = 1;
    cm_block **sbuf = CM_ARENA_NEW_N(s->ctx->arena, cm_block *, smax);
    for (uint32_t k = 0; k < lp->nblocks; k++) {
        uint32_t bid = lp->blocks[k];
        if (bid >= s->dim) continue;
        // find the block object
        cm_block *blk = nullptr;
        for (uint32_t i = 0; i < s->f->nblocks; i++)
            if (s->f->blocks[i]->id == bid) { blk = s->f->blocks[i]; break; }
        if (!blk) continue;
        uint32_t ns = cm_optcfg_succs(blk, sbuf, smax);
        bool exiting = false;
        for (uint32_t e = 0; e < ns; e++)
            if (!block_in_loop(s, sbuf[e]->id)) { exiting = true; break; }
        if (exiting && !cm_dom_dominates(s->dt, bb, bid)) return false;
    }
    return true;
}

// Decide whether instruction `i` (invariant, in `lp`) may be hoisted: returns
// true and may consume an assumption gate. `guaranteed` = its block dominates
// all loop exits.
static bool may_hoist(licm_state *s, const cm_inst *i, bool guaranteed) {
    if (!cm_optcfg_may_fault(i)) {
        // pure, non-faulting: always safe to speculate earlier.
        // (fdiv/frem are non-faulting in IEEE default but may raise FP flags; we
        // only move them when guaranteed-to-execute unless trapping math is off)
        if (cm_inst_op(i) == CM_OP_FDIV || cm_inst_op(i) == CM_OP_FREM) {
            if (guaranteed) return true;
            return cm_assume_active(s->ctx, CM_UB_NO_TRAPPING_MATH);
        }
        return true;
    }
    if (guaranteed) return true;   // executes on every iteration anyway
    // speculative hoist of a faulting op: gate per kind.
    switch (cm_inst_op(i)) {
        case CM_OP_LOAD:
            return cm_assume_active(s->ctx, CM_UB_DELETE_NULL_DEREF) &&
                   cm_assume_active(s->ctx, CM_UB_DEFINED_OOB_NONE);
        case CM_OP_SDIV: case CM_OP_SREM:
            return cm_assume_active(s->ctx, CM_UB_INT_DIV_NONNEG_OK);
        case CM_OP_UDIV: case CM_OP_UREM:
            // unsigned div traps only on div-by-zero; no assumption sanctions
            // speculating that away in v1 — only hoist if guaranteed.
            return false;
        default:
            return false;
    }
}

// Materialize a dedicated preheader for loop `lp` if hoistable work exists.
// Returns the preheader block, or null if we conservatively skip this loop.
static cm_block *get_or_make_preheader(licm_state *s, const cm_loop *lp) {
    // find header block object
    cm_block *header = nullptr;
    for (uint32_t i = 0; i < s->f->nblocks; i++)
        if (s->f->blocks[i]->id == lp->header) { header = s->f->blocks[i]; break; }
    if (!header) return nullptr;

    // collect out-of-loop predecessors of the header.
    uint32_t smax = cm_optcfg_max_succs(s->f);
    if (smax == 0) smax = 1;
    cm_block **sbuf = CM_ARENA_NEW_N(s->ctx->arena, cm_block *, smax);
    cm_block *entry_pred = nullptr;
    uint32_t  n_entry_preds = 0;
    for (uint32_t i = 0; i < s->f->nblocks; i++) {
        cm_block *p = s->f->blocks[i];
        if (block_in_loop(s, p->id)) continue;
        uint32_t ns = cm_optcfg_succs(p, sbuf, smax);
        for (uint32_t e = 0; e < ns; e++)
            if (sbuf[e] == header) { entry_pred = p; n_entry_preds++; break; }
    }
    // Conservative: require exactly one out-of-loop entry edge so no header phi
    // value merge is needed (we just splice a block on that single edge).
    if (n_entry_preds != 1 || !entry_pred) return nullptr;

    // New preheader block: entry_pred -> preheader -> header. The preheader holds
    // only an unconditional branch to the header (plus whatever LICM hoists).
    cm_block *ph = cm_block_create(s->f, nullptr);

    // Build the preheader terminator: br header. We construct the terminator
    // inst by hand (the builder always appends at end, which is fine for an
    // empty block, but we need a terminator object we can keep in place).
    cm_inst *br = CM_ARENA_NEW(s->f->module->arena, cm_inst);
    *br = (cm_inst){ .op = CM_OP_BR, .parent = ph, .loc = CM_LOC_NONE };
    br->x.br.dest = header;
    cm_optcfg_append(ph, br);

    // Redirect entry_pred's edge header -> preheader.
    cm_optcfg_redirect_edge(entry_pred, header, ph);
    // The header's phis: the incoming edge from entry_pred now arrives via ph.
    cm_optcfg_phi_rename_pred(header, entry_pred, ph);

    return ph;
}

cm_pass_result cm_pass_licm_run(cm_pass_ctx *ctx, cm_func *f) {
    if (f->nblocks == 0) return cm_unchanged();
    const cm_loopinfo *li = cm_pm_loopinfo(ctx, f);
    if (li->nloops == 0) return cm_unchanged();
    const cm_domtree *dt = cm_pm_domtree(ctx, f);
    const cm_aliasinfo *ai = cm_pm_alias(ctx, f);   // load-hoist alias gate

    bool changed = false;
    uint32_t dim = li->nblocks ? li->nblocks : 1;
    licm_state s = { .ctx = ctx, .f = f, .dt = dt, .li = li, .ai = ai,
                     .in_loop = CM_ARENA_NEW_N(ctx->arena, bool, dim),
                     .dim = dim };

    // Process innermost-first (descending depth) so inner invariants migrate out
    // before the enclosing loop considers them. Deterministic tie-break: loop
    // index ascending (header-id order).
    uint32_t maxdepth = 0;
    for (uint32_t i = 0; i < li->nloops; i++)
        if (li->loops[i].depth > maxdepth) maxdepth = li->loops[i].depth;

    for (uint32_t d = maxdepth; d >= 1; d--) {
        for (uint32_t lidx = 0; lidx < li->nloops; lidx++) {
            const cm_loop *lp = &li->loops[lidx];
            if (lp->depth != d) continue;

            memset(s.in_loop, 0, (size_t)dim * sizeof(bool));
            for (uint32_t k = 0; k < lp->nblocks; k++)
                if (lp->blocks[k] < dim) s.in_loop[lp->blocks[k]] = true;

            // First, find candidate hoistable instructions to a fixpoint without
            // mutating, so we only build a preheader if work exists.
            // We sweep loop blocks in IR order repeatedly; an inst is invariant
            // when all operands are invariant (defined outside / already chosen).
            // `chosen[bid]`-free: we mark invariance on the value via a set of
            // chosen inst pointers (small linear set, deterministic).
            cm_inst **chosen = CM_ARENA_NEW_N(ctx->arena, cm_inst *,
                                              64);   // grown below if needed
            uint32_t nchosen = 0, cap_chosen = 64;

            bool added = true;
            while (added) {
                added = false;
                for (uint32_t k = 0; k < lp->nblocks; k++) {
                    uint32_t bid = lp->blocks[k];
                    cm_block *blk = nullptr;
                    for (uint32_t i = 0; i < f->nblocks; i++)
                        if (f->blocks[i]->id == bid) { blk = f->blocks[i]; break; }
                    if (!blk) continue;
                    for (cm_inst *in = blk->first; in; in = in->next) {
                        if (in->op == CM_OP_PHI) continue;
                        if (!is_pure_movable(in)) continue;
                        // already chosen?
                        bool already = false;
                        for (uint32_t c = 0; c < nchosen; c++)
                            if (chosen[c] == in) { already = true; break; }
                        if (already) continue;
                        // all operands invariant?
                        bool inv = true;
                        for (uint32_t o = 0; o < in->num_operands; o++) {
                            const cm_value *v = in->operands[o];
                            if (value_invariant_base(&s, v)) continue;
                            // operand defined in loop: invariant iff its def is chosen
                            bool opc = false;
                            if (cm_value_kind(v) == CM_VAL_INST && v->u.inst)
                                for (uint32_t c = 0; c < nchosen; c++)
                                    if (chosen[c] == v->u.inst) { opc = true; break; }
                            if (!opc) { inv = false; break; }
                        }
                        if (!inv) continue;
                        bool guaranteed = cm_dom_dominates(dt, bid, lp->header) ||
                                          dominates_all_exits(&s, lp, bid);
                        if (!may_hoist(&s, in, guaranteed)) continue;
                        // A LOAD is additionally gated on the memory-dependence
                        // check: refuse if any in-loop store/call/asm may write
                        // the loaded location (correctness — see the canary
                        // repros tests/diff/repros/{o2_miscompile_cs36,
                        // licm_load_hoist_alias}.c).
                        if (cm_inst_op(in) == CM_OP_LOAD &&
                            !load_safe_to_hoist(&s, in)) continue;
                        if (nchosen == cap_chosen) {
                            uint32_t nc = cap_chosen * 2;
                            cm_inst **n2 = CM_ARENA_NEW_N(ctx->arena, cm_inst *, nc);
                            memcpy(n2, chosen, nchosen * sizeof *n2);
                            chosen = n2; cap_chosen = nc;
                        }
                        chosen[nchosen++] = in;
                        added = true;
                    }
                }
            }

            if (nchosen == 0) continue;

            cm_block *ph = get_or_make_preheader(&s, lp);
            if (!ph) continue;   // could not form a sound preheader: skip loop

            // Hoist chosen insts in the order discovered (operands-before-uses is
            // guaranteed because a use is only chosen after its in-loop def was
            // chosen). Insert before the preheader terminator.
            cm_inst *term = cm_block_terminator(ph);
            for (uint32_t c = 0; c < nchosen; c++) {
                cm_optcfg_move_before(chosen[c], term);
                changed = true;
            }
        }
        if (d == 1) break;   // unsigned underflow guard
    }

    if (!changed) return cm_unchanged();
    // We materialized a preheader (a new CFG block), which changes the dominator
    // tree (the header's idom is now the preheader) and the CFG shape. Per §10-I5
    // (analysis honesty) we must NOT over-claim preservation: invalidate every
    // analysis for this function. (LOOPINFO loop *membership* is unchanged, but a
    // recompute is cheap and avoids any stale-preheader hazard.) Keep f->blocks[]
    // in valid RPO so the verifier's dominance recomputation stays sound.
    cm_optcfg_reorder_rpo(f);
    return (cm_pass_result){ .changed = true, .preserved = CM_AN_NONE };
}
