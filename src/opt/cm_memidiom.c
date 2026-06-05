// cm_memidiom.c — memory-idiom recognition (memset / memcpy / memcmp).
//
// Detect a simple counted loop that implements memset / memcpy / memcmp over a
// contiguous, known-direction range and (eventually) replace it with a call to
// the cmlibc builtin. This is the loop-idiom analogue of LLVM's LoopIdiom pass.
//
// CORRECTNESS-FIRST v1 STANCE (mirrors cm_unroll.c verbatim in spirit):
//   The mutation here — deleting a loop and substituting an external memcpy/
//   memset/memcmp call — is high-risk CFG surgery (exit-phi fixup, byte-count
//   materialization, aliasing/overlap proof, observable-result equivalence for
//   memcmp). The byte count is the loop trip count times the element size; an
//   exact trip count needs SCEV, which is a reserved stub in v1 (CM_AN_SCEV).
//   Without an exact, proven trip count and a proven no-overlap / no-volatile /
//   contiguous / single-direction access pattern, performing the rewrite could
//   introduce an off-by-one or an overlap miscompile — and the milestone rule is
//   that a pass which introduces ANY miscompile is DROPPED.
//
//   Therefore, exactly like cm_unroll.c in v1, this pass RECOGNIZES the idiom
//   (precisely, deterministically, and conservatively) but applies NO mutation:
//   it always returns cm_unchanged(). Declining to transform is unconditionally
//   sound, so this pass can never miscompile and never perturbs self-host byte
//   output. The recognizer is fully compiled and exercised so the SCEV-backed
//   phase only has to swap in the transform body, not the analysis.
//
// Recognized shape (the canonical rotated single-block counted loop, identical
// to the shape cm_unroll.c proves):
//
//     preheader: ... br header
//     header:    i   = phi [start, preheader], [i.next, header]
//                p   = gep base, i              ; contiguous, stride = elt size
//                ... store c, p                 ; memset (c loop-invariant const)
//                ... or: v = load q ; store v,p ; memcpy (q = gep src, i)
//                i.next = add i, step           ; step == +1
//                cnd = icmp slt i, bound        ; counted, known direction
//                condbr cnd, header, exit
//
// The recognizer is intentionally narrow: any deviation => not an idiom => no
// change. Determinism: loops in LOOPINFO order, blocks/insts in IR order; no
// pointer-/hash-order dependence.
#include "cm_analysis.h"
#include "cm_apint.h"
#include "cm_arena.h"
#include "cm_opt_cfg.h"
#include "cm_pass.h"
#include "cm_passes.h"

// The classified idiom kind for a recognized loop.
typedef enum {
    CM_MEMIDIOM_NONE = 0,
    CM_MEMIDIOM_MEMSET,   // store of a loop-invariant value to base[i]
    CM_MEMIDIOM_MEMCPY,   // load src[i]; store to dst[i]
    CM_MEMIDIOM_MEMCMP,   // compare src[i] vs dst[i] with an early-exit
} cm_memidiom_kind;

// Extract a constant i64 from an integer-constant value; false if not a <=64-bit
// integer constant. (Same contract as cm_unroll.c's const_i64.)
static bool mi_const_i64(const cm_value *v, int64_t *out) {
    if (!v || cm_value_kind(v) != CM_VAL_CONST_INT) return false;
    if (v->type->kind != CM_TY_INT || v->type->u.i.bits > 64) return false;
    *out = (int64_t)cm_apint_to_u64(v->u.cint);
    return true;
}

// The canonical induction phi of a single-block loop `h` (header == latch): a
// two-edge phi with exactly one self (back) edge. (Same as cm_unroll.c.)
static cm_inst *mi_induction_phi(const cm_block *h) {
    for (cm_inst *i = h->first; i; i = i->next) {
        if (i->op != CM_OP_PHI) break;
        if (i->x.phi.nedges != 2) continue;
        bool self0 = i->x.phi.edges[0].pred == h;
        bool self1 = i->x.phi.edges[1].pred == h;
        if (self0 ^ self1) return i;
    }
    return nullptr;
}

// Prove the canonical "while (i < bound) { body; i += 1; }" counted shape on the
// single-block loop header `h`. On success fills *iv_phi (the induction phi) and
// *step. Conservative: any deviation => false. (Trip count itself is NOT taken as
// a constant here — the recognizer is the same one cm_unroll uses, but the
// transform that would consume an exact constant trip count is deferred to SCEV.)
static bool mi_counted_shape(const cm_block *h, cm_inst **iv_phi, int64_t *step) {
    cm_inst *phi = mi_induction_phi(h);
    if (!phi) return false;

    const cm_value *start_v = nullptr, *next_v = nullptr;
    for (uint32_t e = 0; e < 2; e++) {
        if (phi->x.phi.edges[e].pred == h) next_v = phi->x.phi.edges[e].value;
        else                                start_v = phi->x.phi.edges[e].value;
    }
    // start must be a known constant (a known base offset); next must be in-block.
    int64_t start = 0;
    if (!mi_const_i64(start_v, &start)) return false;
    if (!next_v || cm_value_kind(next_v) != CM_VAL_INST) return false;

    // i.next = add phi, step (step a nonzero constant on either side).
    const cm_inst *add = next_v->u.inst;
    if (!add || add->op != CM_OP_ADD || add->num_operands != 2) return false;
    const cm_value *a0 = add->operands[0], *a1 = add->operands[1];
    int64_t st = 0;
    if (a0 == phi->result && mi_const_i64(a1, &st)) { /* ok */ }
    else if (a1 == phi->result && mi_const_i64(a0, &st)) { /* ok */ }
    else return false;
    // memcpy/memset/memcmp require a unit, forward stride: step must be +1 so the
    // visited indices are exactly the contiguous range [start, bound).
    if (st != 1) return false;

    // exit test: condbr on `icmp slt iv, bound`, true edge re-enters header.
    cm_inst *term = h->last;
    if (!term || term->op != CM_OP_CONDBR) return false;
    const cm_value *cond = term->operands[0];
    if (cm_value_kind(cond) != CM_VAL_INST) return false;
    const cm_inst *cmp = cond->u.inst;
    if (!cmp || cmp->op != CM_OP_ICMP || cmp->num_operands != 2) return false;
    const cm_value *lhs = cmp->operands[0], *rhs = cmp->operands[1];
    int64_t bound = 0;
    if (!mi_const_i64(rhs, &bound)) return false;   // mirrored form not handled
    bool cmp_on_phi = (lhs == phi->result);
    if (!cmp_on_phi || cmp->x.icmp.pred != CM_ICMP_SLT) return false;
    if (!(term->x.condbr.t == h)) return false;     // true edge continues

    *iv_phi = phi;
    *step   = st;
    return true;
}

// Is GEP `g` of the form `gep base, iv` (a single index equal to the induction
// value)? Fills *base with the base pointer operand. Conservative.
static bool mi_gep_is_indexed_by(const cm_inst *g, const cm_value *iv,
                                 const cm_value **base) {
    if (!g || g->op != CM_OP_GEP || g->num_operands < 2) return false;
    // operand[0] is the base pointer; the last index must be the IV. We require a
    // simple two-operand contiguous GEP (base, iv) so the stride is exactly the
    // GEP source element size — anything else is not a flat contiguous walk.
    if (g->num_operands != 2) return false;
    if (g->operands[1] != iv) return false;
    *base = g->operands[0];
    return true;
}

// Classify the body of the recognized counted loop `h` into a memory idiom.
// `iv` is the induction phi result. Returns the kind; CM_MEMIDIOM_NONE if the
// body is anything other than a clean, single-store (memset), load+store
// (memcpy). memcmp (compare-with-early-exit) is multi-block and not matched by
// this single-block recognizer in v1.
//
// "Clean" means: no volatile access, the only memory op(s) are the recognized
// load/store through gep(base, iv), and the rest of the body is just the IV
// recurrence + the exit test (no other side effects that could observe a
// different result if the loop were replaced by a bulk operation).
static cm_memidiom_kind mi_classify_body(const cm_block *h, const cm_value *iv,
                                         const cm_inst *iv_next_add) {
    const cm_inst *the_store = nullptr;
    const cm_inst *the_load  = nullptr;

    for (const cm_inst *in = h->first; in; in = in->next) {
        switch (in->op) {
            case CM_OP_PHI:
            case CM_OP_GEP:
            case CM_OP_ICMP:
            case CM_OP_CONDBR:
                continue;                       // structural / address / test
            case CM_OP_ADD:
                if (in == iv_next_add) continue;   // the IV increment
                return CM_MEMIDIOM_NONE;           // stray arithmetic side channel
            case CM_OP_LOAD:
                if (in->flags & CM_FLAG_VOLATILE) return CM_MEMIDIOM_NONE;
                if (the_load) return CM_MEMIDIOM_NONE;   // at most one load
                the_load = in;
                continue;
            case CM_OP_STORE:
                if (in->flags & CM_FLAG_VOLATILE) return CM_MEMIDIOM_NONE;
                if (the_store) return CM_MEMIDIOM_NONE;  // at most one store
                the_store = in;
                continue;
            default:
                // any other op (call, div, second arithmetic, etc.) means the
                // body does observable work beyond the bulk-memory pattern.
                return CM_MEMIDIOM_NONE;
        }
    }

    if (!the_store) return CM_MEMIDIOM_NONE;     // memcmp has no store; not matched

    // The store destination must be gep(dst, iv).
    // STORE operand layout (cm_irbuilder): operand[0]=value, operand[1]=pointer.
    if (the_store->num_operands < 2) return CM_MEMIDIOM_NONE;
    const cm_value *stval = the_store->operands[0];
    const cm_value *stptr = the_store->operands[1];
    if (cm_value_kind(stptr) != CM_VAL_INST) return CM_MEMIDIOM_NONE;
    const cm_value *dstbase = nullptr;
    if (!mi_gep_is_indexed_by(stptr->u.inst, iv, &dstbase))
        return CM_MEMIDIOM_NONE;

    if (!the_load) {
        // memset: stored value must be loop-invariant (defined outside the loop,
        // i.e. not an in-block instruction). Constants/args/globals qualify.
        if (cm_value_kind(stval) == CM_VAL_INST &&
            stval->u.inst && stval->u.inst->parent == h)
            return CM_MEMIDIOM_NONE;             // value varies per iteration
        return CM_MEMIDIOM_MEMSET;
    }

    // memcpy: the stored value must be exactly the loaded value, and the load's
    // source must be gep(src, iv).
    if (stval != the_load->result) return CM_MEMIDIOM_NONE;
    if (the_load->num_operands < 1) return CM_MEMIDIOM_NONE;
    const cm_value *ldptr = the_load->operands[0];
    if (cm_value_kind(ldptr) != CM_VAL_INST) return CM_MEMIDIOM_NONE;
    const cm_value *srcbase = nullptr;
    if (!mi_gep_is_indexed_by(ldptr->u.inst, iv, &srcbase))
        return CM_MEMIDIOM_NONE;
    (void)dstbase; (void)srcbase;   // overlap proof is part of the deferred xform
    return CM_MEMIDIOM_MEMCPY;
}

cm_pass_result cm_pass_memidiom_run(cm_pass_ctx *ctx, cm_func *f) {
    if (f->nblocks == 0) return cm_unchanged();
    const cm_loopinfo *li = cm_pm_loopinfo(ctx, f);
    if (li->nloops == 0) return cm_unchanged();
    (void)cm_pm_domtree(ctx, f);    // declared dependency (§7)
    (void)cm_pm_alias(ctx, f);      // declared dependency: overlap proof consumer

    // Recognize memset/memcpy idioms in single-block counted loops. v1 proves the
    // shape but applies NO mutation (see file header): declining is always sound,
    // so this never miscompiles and never perturbs self-host byte output. The
    // walk is deterministic so the (currently no-op) decision is byte-stable and
    // the recognizer is exercised by every -O2/-O3 compile.
    for (uint32_t lidx = 0; lidx < li->nloops; lidx++) {
        const cm_loop *lp = &li->loops[lidx];
        if (lp->nblocks != 1) continue;          // single-block loops only

        cm_block *h = nullptr;
        for (uint32_t i = 0; i < f->nblocks; i++)
            if (f->blocks[i]->id == lp->header) { h = f->blocks[i]; break; }
        if (!h) continue;

        cm_inst *iv_phi = nullptr;
        int64_t  step   = 0;
        if (!mi_counted_shape(h, &iv_phi, &step)) continue;

        // Locate the IV increment add (the self-edge value of the phi) so the
        // body classifier can exempt it.
        const cm_value *next_v = nullptr;
        for (uint32_t e = 0; e < iv_phi->x.phi.nedges; e++)
            if (iv_phi->x.phi.edges[e].pred == h)
                next_v = iv_phi->x.phi.edges[e].value;
        const cm_inst *iv_next_add =
            (next_v && cm_value_kind(next_v) == CM_VAL_INST) ? next_v->u.inst
                                                             : nullptr;

        cm_memidiom_kind kind = mi_classify_body(h, iv_phi->result, iv_next_add);
        if (kind == CM_MEMIDIOM_NONE) continue;

        // Proven memset/memcpy idiom. v1 stops here (no rewrite yet); the SCEV-
        // backed phase materializes the byte count and substitutes the cmlibc
        // call after an overlap/contiguity proof. No IR change => no invalidation.
        (void)kind;
    }

    return cm_unchanged();
}
