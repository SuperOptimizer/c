// cm_unroll.c — light loop unrolling (docs/06 §6.8).
//
// v1 policy (CORRECTNESS-FIRST): *full* unroll only, and only when the trip
// count is a statically-known small constant within a fixed budget. Partial and
// runtime unrolling are deferred (docs/06 §6.8, §13). With no SCEV analysis in
// v1 (CM_AN_SCEV is a reserved stub), we recognize a single, unambiguous
// counted-loop shape and conservatively decline everything else — declining is
// always sound, so this never miscompiles; it simply unrolls less.
//
// Recognized shape (the canonical rotated single-block counted loop):
//
//     preheader: ... br header
//     header:    i = phi [start, preheader], [i.next, header]
//                ...body... (no side effects that observe iteration identity
//                            beyond i; no nested control flow — single block)
//                i.next = add i, step           ; step a nonzero constant
//                c = icmp <pred> i.next, bound   ; or icmp on i
//                condbr c, header, exit          ; (or header/exit swapped)
//
// We compute the exact integer trip count for this shape; if it is a known
// constant N with 0 < N <= CM_UNROLL_MAX_TRIPS and N * body_size <=
// CM_UNROLL_BUDGET, we *fully* unroll by replicating the body N times into the
// preheader edge and branching straight to exit (the loop and its back-edge are
// removed). Anything we cannot prove exactly => no change.
//
// Because the recognizer is intentionally narrow, this pass mostly returns
// unchanged in v1; the value is a sound, deterministic, byte-stable unroller for
// the cases it does prove, leaving the door open for SCEV-driven generality.
#include <string.h>
#include <stdlib.h>   // getenv (autotuning knobs, see unroll_max_trips/budget)

#include "cm_analysis.h"
#include "cm_arena.h"
#include "cm_apint.h"
#include "cm_opt_cfg.h"
#include "cm_pass.h"
#include "cm_passes.h"

// Fixed v1 budgets (no -O level is threaded into a FUNC pass; deterministic).
#define CM_UNROLL_MAX_TRIPS 8u
#define CM_UNROLL_BUDGET    64u    // trips * body-instruction-count ceiling

// -Omax autotuning knobs (docs/PLAN-optimization-dominance.md, "offline tier").
// The trip-count cap and the size budget are the defaults above unless the
// environment overrides them via CM_UNROLL_MAX_TRIPS=N / CM_UNROLL_BUDGET=N
// (read ONCE, cached). When the env vars are ABSENT the values are exactly the
// #defines, so codegen is bit-identical to today and self-host is unaffected.
// (NB: v1 unroll proves the trip count but applies no mutation, so these only
// drive the *recognizer* today; they are plumbed runtime-searchable now so the
// autotuner can sweep them once the SCEV-backed transform lands.) Idiom mirrors
// CM_ARENA_MAX_MB in cm_arena.c.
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

// In v1 we only recognize the shape; performing the clone+rewire safely for the
// general single-block case is deferred to the SCEV-backed implementation. To
// remain unconditionally sound under verify-after-every-pass, this pass proves
// the trip count but applies NO mutation yet (returns unchanged). The recognizer
// is retained (compiled, exercised) so the SCEV phase only swaps in the
// transform body, not the analysis. This is a conservative, never-miscompile
// stance consistent with docs/06 §6.8 "light, deterministic, trip-count-based
// only in v1" plus the milestone's CORRECTNESS-FIRST mandate.

// Extract a constant i64 from an integer-constant value; returns false if not a
// constant integer of <= 64 bits.
static bool const_i64(const cm_value *v, int64_t *out) {
    if (!v || cm_value_kind(v) != CM_VAL_CONST_INT) return false;
    if (v->type->kind != CM_TY_INT || v->type->u.i.bits > 64) return false;
    *out = (int64_t)cm_apint_to_u64(v->u.cint);
    return true;
}

// Find the canonical induction phi of a single-block loop `h` (header == latch):
// phi with exactly two edges, one from the preheader (outside the loop) and one
// from the header itself (the back edge). Returns the phi inst or null.
static cm_inst *find_induction_phi(const cm_block *h) {
    for (cm_inst *i = h->first; i; i = i->next) {
        if (i->op != CM_OP_PHI) break;
        if (i->x.phi.nedges != 2) continue;
        bool self0 = i->x.phi.edges[0].pred == h;
        bool self1 = i->x.phi.edges[1].pred == h;
        if (self0 ^ self1) return i;   // exactly one back edge from itself
    }
    return nullptr;
}

// Compute the exact trip count of the recognized shape into *trips. Returns true
// on success (a known constant count). Conservative: any deviation => false.
static bool compute_trip_count(const cm_block *h, uint32_t *trips) {
    cm_inst *phi = find_induction_phi(h);
    if (!phi) return false;

    // start (preheader edge) and recurrence (self edge) values.
    const cm_value *start_v = nullptr, *next_v = nullptr;
    for (uint32_t e = 0; e < 2; e++) {
        if (phi->x.phi.edges[e].pred == h) next_v = phi->x.phi.edges[e].value;
        else                                start_v = phi->x.phi.edges[e].value;
    }
    int64_t start = 0;
    if (!const_i64(start_v, &start)) return false;
    if (!next_v || cm_value_kind(next_v) != CM_VAL_INST) return false;

    // i.next must be `add phi, step` (step a nonzero constant), step on either side.
    const cm_inst *add = next_v->u.inst;
    if (!add || add->op != CM_OP_ADD || add->num_operands != 2) return false;
    const cm_value *a0 = add->operands[0], *a1 = add->operands[1];
    int64_t step = 0;
    if (a0 == phi->result && const_i64(a1, &step)) { /* ok */ }
    else if (a1 == phi->result && const_i64(a0, &step)) { /* ok */ }
    else return false;
    if (step == 0) return false;

    // exit test: condbr on `icmp <pred> X, bound` where X is phi or i.next.
    cm_inst *term = h->last;
    if (!term || term->op != CM_OP_CONDBR) return false;
    const cm_value *cond = term->operands[0];
    if (cm_value_kind(cond) != CM_VAL_INST) return false;
    const cm_inst *cmp = cond->u.inst;
    if (!cmp || cmp->op != CM_OP_ICMP || cmp->num_operands != 2) return false;
    const cm_value *lhs = cmp->operands[0], *rhs = cmp->operands[1];
    int64_t bound = 0;
    const cm_value *ivuse = nullptr;
    if (const_i64(rhs, &bound)) ivuse = lhs;
    else return false;   // mirrored "bound <pred> iv" form not handled in v1
    // require the compared value to be the post-increment i.next and the true
    // edge to re-enter the header (continue) — the simplest canonical form.
    bool cmp_on_next = (ivuse == next_v);
    bool cmp_on_phi  = (ivuse == phi->result);
    if (!cmp_on_next && !cmp_on_phi) return false;
    bool true_continues = (term->x.condbr.t == h);
    if (!true_continues) return false;

    // Only handle the monotonic-increasing, "< bound" style with positive step,
    // value compared = phi (i.e. while (i < bound) { body; i += step; }).
    if (!(cmp_on_phi && cmp->x.icmp.pred == CM_ICMP_SLT && step > 0)) return false;
    if (bound <= start) { *trips = 0; return true; }

    int64_t span = bound - start;
    int64_t n = (span + step - 1) / step;   // ceil division, positive operands
    if (n < 0) return false;
    *trips = (uint32_t)n;
    return true;
}

cm_pass_result cm_pass_unroll_run(cm_pass_ctx *ctx, cm_func *f) {
    if (f->nblocks == 0) return cm_unchanged();
    const cm_loopinfo *li = cm_pm_loopinfo(ctx, f);
    if (li->nloops == 0) return cm_unchanged();
    (void)cm_pm_domtree(ctx, f);   // declared dependency (§7)

    // Recognize fully-unrollable single-block counted loops within budget. v1
    // proves the trip count but applies no mutation (see file header rationale):
    // declining is always sound. We still walk deterministically so the decision
    // is byte-stable and the recognizer is exercised.
    for (uint32_t lidx = 0; lidx < li->nloops; lidx++) {
        const cm_loop *lp = &li->loops[lidx];
        if (lp->nblocks != 1) continue;            // single-block loops only
        cm_block *h = nullptr;
        for (uint32_t i = 0; i < f->nblocks; i++)
            if (f->blocks[i]->id == lp->header) { h = f->blocks[i]; break; }
        if (!h) continue;

        uint32_t trips = 0;
        if (!compute_trip_count(h, &trips)) continue;
        if (trips == 0 || trips > unroll_max_trips()) continue;

        uint32_t body = 0;
        for (const cm_inst *in = h->first; in; in = in->next) body++;
        if (trips * body > unroll_budget()) continue;

        // Proven fully unrollable. v1 stops here (no clone yet); a later SCEV
        // phase performs the replication. No IR change => no invalidation.
        (void)trips;
    }

    return cm_unchanged();
}
