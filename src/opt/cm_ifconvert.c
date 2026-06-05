// cm_ifconvert.c — if-conversion / branch-to-select (cmov/csel) (docs/06 §6).
//
// Converts a simple, fully-empty control-flow DIAMOND
//
//     B: ... condbr cond, T, F
//     T: br J                     (T's ONLY instruction)
//     F: br J                     (F's ONLY instruction)
//     J: x = phi [a, T], [b, F]   ...  (J's only preds are T and F)
//
// into the branchless data-flow form
//
//     B: ... x = select cond, a, b ; br J
//     J: ...   (the phis are gone; J now has the single pred B)
//
// The CMIR `select` is lowered by isel to a conditional move (cmov on x86-64,
// csel on arm64), removing a hard-to-predict branch. This is a pure
// control->data conversion: it changes NO observable behavior and needs NO UB
// assumption, because:
//   * Both arms are EMPTY (only a `br J`). There is nothing to speculate — no
//     load that could fault on the not-taken path, no side effect, no trapping
//     op. We never move work across the branch; we only delete the branch and
//     turn the merge phi into a select. Both phi inputs were already evaluated
//     before B's terminator (they dominate B, being live across the diamond),
//     so the select operands are available where the select is placed.
//   * A phi `[a,T],[b,F]` is by definition `cond ? a : b` for this diamond
//     shape, which is EXACTLY `select cond, a, b`.
//
// SAFETY RESTRICTIONS (correctness strictly over code quality):
//   * Diamond only: T and F are distinct blocks, each with B as sole pred, each
//     containing nothing but `br J` to a common J. (The triangle form — one arm
//     is J itself — is NOT handled in v1; it is sound but kept out to keep the
//     CFG surgery trivially correct.)
//   * J's ONLY predecessors are T and F (so collapsing them to B is exact and
//     no other edge feeds J's phis).
//   * Every value-producing thing in J that depends on the arms is a phi with
//     exactly the two edges {T,F}; we rewrite each such phi to a select.
//   * RESULT TYPE GATE: only integer / pointer phis are converted. Float and
//     aggregate/vector selects are declined — the arm64 backend lowers SELECT
//     through GPR scratch + csel, which is only correct for GPR-class values.
//     Integers and pointers are GPR-class on both targets; floats are not.
//   * The select operands (a, b) must be available at B's terminator. They are:
//     each is either a constant, an arg, or an instruction/param that dominates
//     B (it is a phi input from a block that B dominates and that post-B merges,
//     so its def dominates B). To stay provably safe without a domtree query we
//     additionally require each operand to NOT be defined inside T or F (T/F are
//     empty anyway) — trivially satisfied here.
//
// Determinism: blocks are visited in layout order; within a converted diamond
// the phis are rewritten in J's instruction-list order; the select is appended
// before B's (rebuilt) terminator in that same order. No hashing / pointer-order
// iteration. Idempotent: after conversion the diamond is gone so a re-run is a
// no-op.
#include "cm_passes.h"

#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_irbuilder.h"
#include "cm_opt_internal.h"

// A block is a "pure forwarder to J" iff its single instruction is `br J`.
// Returns J on success, else null.
static cm_block *forwarder_target(const cm_block *b) {
    cm_inst *first = b->first;
    if (!first) return nullptr;
    if (first->op != CM_OP_BR) return nullptr;     // must be exactly one inst
    if (first->next != nullptr) return nullptr;     // ...and nothing else
    if (b->nparams != 0) return nullptr;            // no block params to honor
    return first->x.br.dest;
}

// Count predecessors of `target` across the whole function by scanning every
// block's terminator successors. (We do not trust the lazy preds cache.) Also
// reports, via out-params, whether the only predecessors are exactly {pa, pb}.
static bool only_preds_are(const cm_func *f, const cm_block *target,
                           const cm_block *pa, const cm_block *pb) {
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        const cm_block *b = f->blocks[bi];
        const cm_inst *t = cm_block_terminator(b);
        if (!t) continue;
        cm_block *succs[2] = { nullptr, nullptr };
        uint32_t ns = 0;
        switch (t->op) {
            case CM_OP_BR: succs[ns++] = t->x.br.dest; break;
            case CM_OP_CONDBR: succs[ns++] = t->x.condbr.t; succs[ns++] = t->x.condbr.f; break;
            case CM_OP_SWITCH: {
                if (t->x.sw.default_dest == target) return false; // unmodeled pred
                for (uint32_t c = 0; c < t->x.sw.ncases; c++)
                    if (t->x.sw.cases[c].dest == target) return false;
                continue;
            }
            default: continue;
        }
        for (uint32_t s = 0; s < ns; s++) {
            if (succs[s] != target) continue;
            if (b != pa && b != pb) return false;   // an outside pred -> bail
        }
    }
    return true;
}

// Convertible result types: GPR-class (integer or pointer) only. Float and
// aggregate/vector selects are declined for backend-lowering safety.
static bool type_ok_for_select(const cm_type *ty) {
    return ty && (ty->kind == CM_TY_INT || ty->kind == CM_TY_PTR);
}

// For phi `p` in join block J (preds T,F), return the incoming value from
// pred `which`, or null if `p` lacks an edge from `which`.
static const cm_value *phi_value_from(const cm_inst *p, const cm_block *which) {
    for (uint32_t e = 0; e < p->x.phi.nedges; e++)
        if (p->x.phi.edges[e].pred == which) return p->x.phi.edges[e].value;
    return nullptr;
}

// Try to convert the diamond rooted at `b` (whose terminator is `cb`, a CONDBR).
// Returns true if it converted (and mutated the function). `bld` is positioned
// freshly per call.
static bool try_convert(cm_func *f, cm_builder *bld, cm_block *b, cm_inst *cb) {
    cm_block *T = cb->x.condbr.t;
    cm_block *F = cb->x.condbr.f;
    if (T == F) return false;                  // degenerate (cond is dead)
    if (T == b || F == b) return false;        // self loop — not a diamond

    cm_block *jT = forwarder_target(T);
    cm_block *jF = forwarder_target(F);
    if (!jT || jT != jF) return false;         // both arms must forward to same J
    cm_block *J = jT;
    if (J == b || J == T || J == F) return false;

    // J's only predecessors must be exactly T and F (no other edge feeds its
    // phis). T and F must each be reached only from B (they are pure arms).
    if (!only_preds_are(f, J, T, F)) return false;
    if (!only_preds_are(f, T, b, b)) return false;   // T's sole pred is B
    if (!only_preds_are(f, F, b, b)) return false;   // F's sole pred is B

    // Every phi in J must be over exactly {T,F} and of a select-safe type;
    // otherwise we cannot soundly collapse the merge.
    for (cm_inst *p = J->first; p && p->op == CM_OP_PHI; p = p->next) {
        if (p->x.phi.nedges != 2) return false;
        const cm_value *vt = phi_value_from(p, T);
        const cm_value *vf = phi_value_from(p, F);
        if (!vt || !vf) return false;
        if (!p->result || !type_ok_for_select(p->result->type)) return false;
        // Don't try to select a value defined inside the (about-to-vanish) arm.
        // Arms are empty, so this can only be a block param of T/F — already
        // excluded by forwarder_target (nparams==0) — but guard defensively.
        if (vt->kind == CM_VAL_INST && vt->u.inst->parent == T) return false;
        if (vf->kind == CM_VAL_INST && vf->u.inst->parent == F) return false;
        if (vt->kind == CM_VAL_INST && vt->u.inst->parent == F) return false;
        if (vf->kind == CM_VAL_INST && vf->u.inst->parent == T) return false;
    }

    const cm_value *cond = cb->operands[0];

    // --- Commit. Build a select per phi, placed in B before its terminator. ---
    // Insert point: append into B (currently ends with `cb`); we unlink cb first,
    // append the selects, then a fresh `br J`.
    cm_opt_inst_unlink(cb);
    cm_builder_set_insert(bld, b);

    // Rewrite each J phi to a select; collect (phi-result, select) to RAUW.
    for (cm_inst *p = J->first; p && p->op == CM_OP_PHI; ) {
        cm_inst *next = p->next;
        const cm_value *vt = phi_value_from(p, T);
        const cm_value *vf = phi_value_from(p, F);
        // select cond, <true=T-arm value>, <false=F-arm value>
        cm_value *sel = cm_build_select(bld, cond, vt, vf);
        cm_opt_replace_all_uses(f, p->result, sel);
        cm_opt_inst_unlink(p);
        p = next;
    }

    // B now branches straight to J.
    cm_build_br(bld, J);
    return true;
}

cm_pass_result cm_pass_ifconvert_run(cm_pass_ctx *ctx, cm_func *f) {
    (void)ctx;
    if (f->nblocks == 0 || !f->is_definition) return cm_unchanged();

    cm_builder *bld = cm_builder_new(f);
    bool changed = false;

    // Visit blocks in layout order. We snapshot the count up front; conversion
    // only unlinks instructions and detaches arm blocks (handled by a later
    // simplifycfg "remove unreachable") — it never appends blocks, so the index
    // walk stays valid. We re-fetch the terminator each iteration.
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_block *b = f->blocks[bi];
        if (!b || b->parent != f) continue;
        cm_inst *t = cm_block_terminator(b);
        if (!t || t->op != CM_OP_CONDBR) continue;
        if (try_convert(f, bld, b, t)) changed = true;
    }

    if (!changed) return cm_unchanged();
    // We removed CFG edges (T,F now unreachable) and deleted phis -> the CFG /
    // dominance / loop structure changed. Preserve nothing; the following
    // simplifycfg pass reclaims the now-dead arm blocks.
    return (cm_pass_result){ .changed = true, .preserved = CM_AN_NONE };
}
