// cm_jumpthread.c — jump threading (simplifycfg-adjacent CFG cleanup).
//
// Classic, conservative jump threading: when a conditional branch in a block B
// tests a value that is KNOWN-CONSTANT on a particular incoming edge, redirect
// that predecessor edge directly to the branch's resolved target, bypassing the
// redundant test in B.
//
// v1 recognizes two provably-sound shapes for B (B is not the entry block):
//
//   (a) B = { phis } ; condbr cond, T, F
//       where `cond` is one of B's own phis (an i1 phi).
//
//   (b) B = { phis } ; c = icmp pred (phi_B, K) ; condbr c, T, F
//       where `phi_B` is one of B's phis, K is an integer constant, the icmp is
//       the ONLY non-phi/non-terminator instruction in B, and the icmp result is
//       used ONLY by the condbr (so skipping it on a threaded edge loses nothing).
//
// For a predecessor P whose incoming value to the deciding phi is a constant
// integer, the branch outcome is statically known, so the edge P->B is threaded
// to the resolved target R (T or F):
//
//   * P's terminator edge  P->B  is redirected to R.
//   * R's phis gain a new incoming edge from P. The value on that edge is the
//     value R's phi carried on the (pre-existing) B->R edge, EXCEPT if that
//     value is itself one of B's phis — then it is the phi's own incoming value
//     from P (on the threaded P->R path B's phis are never evaluated; we
//     substitute the value they would have carried for P). If R's phi references
//     ANY other value defined in B (it cannot, given shapes (a)/(b)), we bail.
//   * B's phis drop their incoming edge from P (B loses P as a predecessor).
//
// Because B contains nothing P needs other than the branch decision (and values
// for R's phis, which we patch), threading P past B is a pure CFG edge move with
// exact phi bookkeeping — sound with NO UB assumption.
//
// Safety guards (any failure => that edge is skipped, never miscompiled):
//   * Only thread a predecessor P that reaches B via EXACTLY ONE successor edge.
//   * Never thread when R == B (would re-create the edge) or P == B.
//   * The deciding phi value for P must be a constant integer.
//   * For shape (b), the icmp's other operand must be a constant integer and the
//     icmp result must be used only by the condbr.
//   * A bounded number of threading rounds; deterministic block/edge order.
//
// Determinism: blocks visited in f->blocks layout order; phi edges scanned and
// appended in array order. No hash/pointer iteration. After any structural
// change we re-establish RPO and report CFG/DOM/LOOP as not preserved.
#include "cm_passes.h"

#include <string.h>

#include "cm_apint.h"
#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_opt_cfg.h"
#include "cm_opt_internal.h"
#include "cm_pass.h"

// Bounded rounds so a pathological CFG cannot loop unboundedly.
#define JT_MAX_ROUNDS 8u

static bool is_const_int(const cm_value *v) {
    return v && v->kind == CM_VAL_CONST_INT;
}

// Is value `v` a phi defined in block `b`?
static bool is_phi_in(const cm_value *v, const cm_block *b) {
    return v && v->kind == CM_VAL_INST && v->u.inst &&
           v->u.inst->op == CM_OP_PHI && v->u.inst->parent == b;
}

// Look up the incoming value of phi-instruction `phi` for predecessor `pred`.
static const cm_value *phi_value_for_pred(const cm_inst *phi, const cm_block *pred) {
    for (uint32_t e = 0; e < phi->x.phi.nedges; e++)
        if (phi->x.phi.edges[e].pred == pred) return phi->x.phi.edges[e].value;
    return nullptr;
}

// Append one incoming edge (pred, value) to phi-instruction `phi`, growing both
// the edge and operand arrays in sync. Arena-allocated; never frees.
static void phi_append_edge(cm_arena *a, cm_inst *phi, cm_block *pred,
                            const cm_value *value) {
    uint32_t n = phi->x.phi.nedges;
    cm_phi_edge *ne = CM_ARENA_NEW_N(a, cm_phi_edge, n + 1);
    const cm_value **no = CM_ARENA_NEW_N(a, const cm_value *, n + 1);
    for (uint32_t e = 0; e < n; e++) { ne[e] = phi->x.phi.edges[e]; no[e] = phi->operands[e]; }
    ne[n] = (cm_phi_edge){ .value = value, .pred = pred };
    no[n] = value;
    phi->x.phi.edges = ne;
    phi->operands = no;
    phi->x.phi.nedges = n + 1;
    phi->num_operands = n + 1;
}

// Drop EVERY incoming edge whose pred == `pred` from phi-instruction `phi`.
static void phi_drop_pred(cm_inst *phi, const cm_block *pred) {
    uint32_t w = 0;
    for (uint32_t e = 0; e < phi->x.phi.nedges; e++) {
        if (phi->x.phi.edges[e].pred == pred) continue;
        if (w != e) {
            ((cm_phi_edge *)phi->x.phi.edges)[w] = phi->x.phi.edges[e];
            phi->operands[w] = phi->operands[e];
        }
        w++;
    }
    phi->x.phi.nedges = w;
    phi->num_operands = w;
}

// Evaluate icmp `pred` over two integer constants. Mirrors instcombine's fold.
static bool eval_icmp_const(cm_icmp_pred p, const cm_apint *x, const cm_apint *y) {
    bool is_signed = (p == CM_ICMP_SGT || p == CM_ICMP_SGE ||
                      p == CM_ICMP_SLT || p == CM_ICMP_SLE);
    bool ovf = false;
    cm_apint aa = cm_apint_cast(*x, x->width, is_signed, &ovf);
    cm_apint bb = cm_apint_cast(*y, y->width, is_signed, &ovf);
    int cmp = cm_apint_cmp(aa, bb);
    switch (p) {
        case CM_ICMP_EQ:  return cmp == 0;
        case CM_ICMP_NE:  return cmp != 0;
        case CM_ICMP_UGT: case CM_ICMP_SGT: return cmp > 0;
        case CM_ICMP_UGE: case CM_ICMP_SGE: return cmp >= 0;
        case CM_ICMP_ULT: case CM_ICMP_SLT: return cmp < 0;
        case CM_ICMP_ULE: case CM_ICMP_SLE: return cmp <= 0;
        default: return false;
    }
}

// Decided-branch descriptor: which phi in B decides the branch, and how to turn
// that phi's constant incoming value into a taken/not-taken outcome.
typedef struct {
    cm_inst        *cb;          // the condbr terminator of B
    cm_inst        *decider;     // the phi in B whose constant value decides
    bool            via_icmp;    // false: decider is the i1 cond directly
    cm_icmp_pred    pred;        // (via_icmp) the comparison predicate
    const cm_value *icmp_other;  // (via_icmp) the constant compared against
    bool            other_is_lhs;// (via_icmp) icmp(other, phi) vs icmp(phi, other)
    cm_inst        *icmp_inst;   // (via_icmp) the icmp instruction in B (else null)
} jt_decision;

// True if instruction `q` (in block b) is used only by `only` within the
// function (a conservative full scan; CMIR keeps no use list).
static bool used_only_by(cm_func *f, const cm_inst *q, const cm_inst *only) {
    if (!q->result) return true;
    const cm_value *r = q->result;
    for (uint32_t bi = 0; bi < f->nblocks; bi++)
        for (cm_inst *i = f->blocks[bi]->first; i; i = i->next) {
            if (i == only) continue;
            for (uint32_t o = 0; o < i->num_operands; o++)
                if (i->operands[o] == r) return false;
        }
    return true;
}

// Analyze block `b`; on success fill `*out` and return true. Recognizes shapes
// (a) and (b). `b` must lead with phis; the first non-phi must be the condbr
// (shape a) or a single icmp then the condbr (shape b).
static bool analyze_block(cm_func *f, cm_block *b, jt_decision *out) {
    cm_inst *i = b->first;
    while (i && i->op == CM_OP_PHI) i = i->next;
    if (!i) return false;

    // Shape (a): the first non-phi is the condbr.
    if (i->op == CM_OP_CONDBR && i->next == nullptr) {
        const cm_value *cond = i->operands[0];
        if (!is_phi_in(cond, b)) return false;
        *out = (jt_decision){ .cb = i, .decider = cond->u.inst, .via_icmp = false };
        return true;
    }
    // Shape (b): icmp then condbr, icmp is the only non-phi non-terminator.
    if (i->op == CM_OP_ICMP && i->next && i->next->op == CM_OP_CONDBR &&
        i->next->next == nullptr) {
        cm_inst *ic = i;
        cm_inst *cb = i->next;
        if (cb->operands[0] != ic->result) return false;
        const cm_value *l = ic->operands[0], *r = ic->operands[1];
        cm_inst *decider = nullptr;
        const cm_value *other = nullptr;
        bool other_is_lhs = false;
        if (is_phi_in(l, b) && is_const_int(r)) {
            decider = l->u.inst; other = r; other_is_lhs = false;
        } else if (is_const_int(l) && is_phi_in(r, b)) {
            decider = r->u.inst; other = l; other_is_lhs = true;
        } else {
            return false;
        }
        // The icmp result must be consumed only by the condbr (so threading past
        // it loses no observable value).
        if (!used_only_by(f, ic, cb)) return false;
        *out = (jt_decision){ .cb = cb, .decider = decider, .via_icmp = true,
                              .pred = ic->x.icmp.pred, .icmp_other = other,
                              .other_is_lhs = other_is_lhs, .icmp_inst = ic };
        return true;
    }
    return false;
}

// Count how many of P's successor edges point at B (we only thread when == 1).
static uint32_t succ_edges_to(cm_func *f, cm_block *p, const cm_block *b) {
    uint32_t smax = cm_optcfg_max_succs(f);
    if (smax == 0) smax = 1;
    cm_block **sbuf = CM_ARENA_NEW_N(f->module->arena, cm_block *, smax);
    uint32_t ns = cm_optcfg_succs(p, sbuf, smax);
    uint32_t cnt = 0;
    for (uint32_t e = 0; e < ns; e++) if (sbuf[e] == b) cnt++;
    return cnt;
}

// Resolve the branch outcome (taken => true) for a constant decider value `iv`
// under decision `d`. Returns true on success and writes `*taken`.
static bool resolve_outcome(const jt_decision *d, const cm_value *iv, bool *taken) {
    if (!is_const_int(iv)) return false;
    if (!d->via_icmp) {
        *taken = !cm_apint_is_zero(iv->u.cint);
        return true;
    }
    const cm_apint *phi_ap = &iv->u.cint;
    const cm_apint *k_ap = &d->icmp_other->u.cint;
    if (d->other_is_lhs) *taken = eval_icmp_const(d->pred, k_ap, phi_ap);
    else                 *taken = eval_icmp_const(d->pred, phi_ap, k_ap);
    return true;
}

// Try to thread one predecessor edge into block B per decision `d`.
// Returns true if an edge was threaded.
static bool thread_one(cm_func *f, cm_block *b, const jt_decision *d) {
    cm_arena *a = f->module->arena;
    cm_block *t = d->cb->x.condbr.t;
    cm_block *fa = d->cb->x.condbr.f;
    cm_inst *decider = d->decider;

    for (uint32_t e = 0; e < decider->x.phi.nedges; e++) {
        cm_block *p = decider->x.phi.edges[e].pred;
        const cm_value *iv = decider->x.phi.edges[e].value;
        if (!p || p == b) continue;

        bool taken;
        if (!resolve_outcome(d, iv, &taken)) continue;
        cm_block *r = taken ? t : fa;
        if (r == b) continue;
        if (succ_edges_to(f, p, b) != 1) continue;
        // If P already reaches R by some other edge, threading would give R two
        // incoming edges from P (and need two matching phi entries with possibly
        // different values). Skip to keep phi bookkeeping unambiguous and sound.
        if (succ_edges_to(f, p, r) != 0) continue;

        // Every phi in R must carry a B edge whose value is either a value not
        // defined in B, or one of B's phis (substitutable). Verify first.
        bool ok = true;
        for (cm_inst *rp = r->first; rp && rp->op == CM_OP_PHI; rp = rp->next) {
            const cm_value *bval = phi_value_for_pred(rp, b);
            if (bval == nullptr) { ok = false; break; }
            if (is_phi_in(bval, b)) {
                if (phi_value_for_pred(bval->u.inst, p) == nullptr) { ok = false; break; }
            } else if (bval->kind == CM_VAL_INST && bval->u.inst &&
                       bval->u.inst->parent == b) {
                // References a non-phi value computed in B -> cannot thread.
                ok = false; break;
            }
        }
        if (!ok) continue;

        // Commit: append P edges to R's phis with substituted values.
        for (cm_inst *rp = r->first; rp && rp->op == CM_OP_PHI; rp = rp->next) {
            const cm_value *bval = phi_value_for_pred(rp, b);
            const cm_value *pval = is_phi_in(bval, b)
                                       ? phi_value_for_pred(bval->u.inst, p)
                                       : bval;
            phi_append_edge(a, rp, p, pval);
        }
        // Redirect P's edge B -> R and drop P from B's phis.
        cm_optcfg_redirect_edge(p, b, r);
        for (cm_inst *bp = b->first; bp && bp->op == CM_OP_PHI; bp = bp->next)
            phi_drop_pred(bp, p);
        return true;
    }
    return false;
}

cm_pass_result cm_pass_jumpthread_run(cm_pass_ctx *ctx, cm_func *f) {
    (void)ctx;
    if (f->nblocks == 0 || !f->is_definition) return cm_unchanged();

    bool changed = false;
    for (uint32_t round = 0; round < JT_MAX_ROUNDS; round++) {
        bool round_changed = false;
        // Skip entry (index 0): it has no CFG predecessors to thread.
        for (uint32_t bi = 1; bi < f->nblocks; bi++) {
            cm_block *b = f->blocks[bi];
            jt_decision d;
            if (!analyze_block(f, b, &d)) continue;
            while (thread_one(f, b, &d)) {
                round_changed = true;
                changed = true;
                // Re-analyze: B's structure (phi arity) changed; the decider phi
                // and condbr are unchanged in identity but re-derive defensively.
                if (!analyze_block(f, b, &d)) break;
            }
        }
        if (!round_changed) break;
    }

    if (!changed) return cm_unchanged();
    cm_optcfg_reorder_rpo(f);
    return (cm_pass_result){ .changed = true, .preserved = CM_AN_NONE };
}
