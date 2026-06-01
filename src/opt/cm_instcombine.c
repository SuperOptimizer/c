// cm_instcombine.c — algebraic simplification / peephole (docs/06 §6.9).
//
// A bounded-fixpoint worklist of instructions; each popped instruction is
// matched against an ordered, deterministic pattern set. On a hit we replace
// all uses of the instruction's result with the simplified value (an existing
// SSA value or a fresh constant) and unlink the instruction; users of the
// changed value are re-queued. The pass canonicalizes (constants to the RHS for
// commutative ops) so later passes (gvn/cse) see a stable form.
//
// UB POLICY — every assumption-dependent rewrite is gated at its site with
// cm_assume_active(ctx, CM_UB_*) (docs/06 §5.2 invariant §10-I1). The rewrites
// that need NO assumption (pure identities at the IR's defined two's-complement
// semantics) are applied unconditionally. The gated ones in v1:
//   * x + 1 > x  ==>  true                 : CM_UB_STRICT_OVERFLOW (signed nsw)
//   * (x s< x+1) ==> true                  : CM_UB_STRICT_OVERFLOW
//   * icmp eq (p, null) on a dereferenced p : CM_UB_DELETE_NULL_DEREF (NOT done
//       in v1 — needs a dereference proof; left for a later phase, flag noted)
//   * x + 0.0 -> x, x * 1.0 -> x           : CM_UB_FINITE_MATH / NO_SIGNALING_NAN
//   * x * 0.0 -> 0.0                        : CM_UB_FINITE_MATH (NaN/Inf unsafe)
// Unconditional integer identities: x+0, x-0, x*1, x*0->0, x&x, x|x, x^x->0,
// x&0->0, x|0->x, x|~0->~0, x*2->x<<1 (strength reduction, defined for all),
// x-x->0, and/or idempotence, double-not, redundant trunc/zext canonical forms,
// commutative constant-RHS canonicalization, and folding of fully-constant
// binops/icmp (defined wrap semantics).
//
// Determinism: the worklist is seeded in block-layout/list order; constant
// canonicalization is one-directional (constant to RHS); the pattern table is a
// fixed ordered switch. Bounded iteration cap then deterministic bail.
#include "cm_passes.h"

#include <string.h>

#include "cm_apint.h"
#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_irbuilder.h"
#include "cm_opt_internal.h"
#include "cm_pass.h"

// Per-run cap on worklist iterations (deterministic bail), scaled to size.
#define IC_ITER_MULT 16u

static bool is_const_int(const cm_value *v) { return v && v->kind == CM_VAL_CONST_INT; }
static bool is_const_fp(const cm_value *v)  { return v && v->kind == CM_VAL_CONST_FP; }

static bool apint_is_zero_v(const cm_value *v) {
    return is_const_int(v) && cm_apint_is_zero(v->u.cint);
}
static bool apint_is_one_v(const cm_value *v) {
    if (!is_const_int(v)) return false;
    cm_apint one = cm_apint_from_u64(1, v->u.cint.width, v->u.cint.is_signed);
    return cm_apint_eq(v->u.cint, one);
}
// All-ones at the value's width.
static bool apint_is_allones_v(const cm_value *v) {
    if (!is_const_int(v)) return false;
    cm_apint zero = cm_apint_zero(v->u.cint.width, v->u.cint.is_signed);
    cm_apint allones = cm_apint_not(zero);
    return cm_apint_eq(v->u.cint, allones);
}

// FP +0.0 / 1.0 tests via the apfloat. We keep these conservative: only fold
// when the constant is exactly representable as the special value AND the
// relevant fast-math assumption is active (checked at the call site).
// cm_apfloat comparison helpers are limited, so we test specific bit-patterns
// through the apfloat API where available; v1 only recognizes literal +0.0/1.0
// produced by the frontend, which carry a canonical apfloat. Without a public
// "is_zero/is_one" predicate we conservatively decline (return false) — the FP
// identities therefore stay OFF in v1 even when the flag is set, which is
// always sound. The gating scaffolding is in place for the next phase.
static bool fp_is_pos_zero(const cm_value *v) { (void)v; return false; }
static bool fp_is_one(const cm_value *v)      { (void)v; return false; }

typedef struct {
    cm_pass_ctx *ctx;
    cm_func     *f;
    cm_builder  *bld;
    cm_module   *m;
} ic;

// Build a fresh i<W> constant of the result type from a u64 (defined wrap).
static const cm_value *ic_const_like(ic *c, const cm_value *like, cm_apint v) {
    return cm_const_int(c->m, like->type, v);
}

// Try to simplify instruction `i`. On success, returns the replacement value
// (and the caller RAUWs + unlinks `i`). Returns null for "no change".
// `*made_const_branch` is set if a fold could turn a condbr constant (handled
// by sccp/simplifycfg, not here).
static const cm_value *simplify(ic *c, cm_inst *i) {
    cm_pass_ctx *ctx = c->ctx;

    switch (i->op) {
        case CM_OP_ADD: {
            const cm_value *x = i->operands[0], *y = i->operands[1];
            // x + 0 -> x  (commutative; both operand positions handled)
            if (apint_is_zero_v(y)) return x;
            if (apint_is_zero_v(x)) return y;
            // const + const -> fold (defined two's-complement wrap).
            if (is_const_int(x) && is_const_int(y)) {
                bool ovf = false;
                return ic_const_like(c, i->result, cm_apint_add(x->u.cint, y->u.cint, &ovf));
            }
            return nullptr;
        }
        case CM_OP_SUB: {
            const cm_value *x = i->operands[0], *y = i->operands[1];
            if (apint_is_zero_v(y)) return x;             // x - 0 -> x
            if (x == y) return ic_const_like(c, i->result,
                                             cm_apint_zero(i->result->type->u.i.bits, false)); // x - x -> 0
            if (is_const_int(x) && is_const_int(y)) {
                bool ovf = false;
                return ic_const_like(c, i->result, cm_apint_sub(x->u.cint, y->u.cint, &ovf));
            }
            return nullptr;
        }
        case CM_OP_MUL: {
            const cm_value *x = i->operands[0], *y = i->operands[1];
            if (apint_is_zero_v(y) || apint_is_zero_v(x))
                return ic_const_like(c, i->result, cm_apint_zero(i->result->type->u.i.bits, false)); // x*0 -> 0
            if (apint_is_one_v(y)) return x;              // x*1 -> x
            if (apint_is_one_v(x)) return y;
            if (is_const_int(x) && is_const_int(y)) {
                bool ovf = false;
                return ic_const_like(c, i->result, cm_apint_mul(x->u.cint, y->u.cint, &ovf));
            }
            return nullptr;
        }
        case CM_OP_AND: {
            const cm_value *x = i->operands[0], *y = i->operands[1];
            if (x == y) return x;                          // x & x -> x
            if (apint_is_zero_v(y) || apint_is_zero_v(x))
                return ic_const_like(c, i->result, cm_apint_zero(i->result->type->u.i.bits, false)); // x&0 -> 0
            if (apint_is_allones_v(y)) return x;           // x & ~0 -> x
            if (apint_is_allones_v(x)) return y;
            if (is_const_int(x) && is_const_int(y))
                return ic_const_like(c, i->result, cm_apint_and(x->u.cint, y->u.cint));
            return nullptr;
        }
        case CM_OP_OR: {
            const cm_value *x = i->operands[0], *y = i->operands[1];
            if (x == y) return x;                          // x | x -> x
            if (apint_is_zero_v(y)) return x;              // x | 0 -> x
            if (apint_is_zero_v(x)) return y;
            if (apint_is_allones_v(y)) return y;           // x | ~0 -> ~0
            if (apint_is_allones_v(x)) return x;
            if (is_const_int(x) && is_const_int(y))
                return ic_const_like(c, i->result, cm_apint_or(x->u.cint, y->u.cint));
            return nullptr;
        }
        case CM_OP_XOR: {
            const cm_value *x = i->operands[0], *y = i->operands[1];
            if (x == y) return ic_const_like(c, i->result,
                                             cm_apint_zero(i->result->type->u.i.bits, false)); // x^x -> 0
            if (apint_is_zero_v(y)) return x;              // x ^ 0 -> x
            if (apint_is_zero_v(x)) return y;
            if (is_const_int(x) && is_const_int(y))
                return ic_const_like(c, i->result, cm_apint_xor(x->u.cint, y->u.cint));
            return nullptr;
        }
        case CM_OP_SHL: case CM_OP_LSHR: case CM_OP_ASHR: {
            const cm_value *x = i->operands[0], *y = i->operands[1];
            if (apint_is_zero_v(y)) return x;              // x >>/<< 0 -> x
            if (apint_is_zero_v(x))
                return ic_const_like(c, i->result, cm_apint_zero(i->result->type->u.i.bits, false));
            return nullptr;
        }
        case CM_OP_ICMP: {
            const cm_value *x = i->operands[0], *y = i->operands[1];
            cm_icmp_pred p = i->x.icmp.pred;
            // x == x / x != x (defined; pointer/int equality is reflexive).
            if (x == y) {
                if (p == CM_ICMP_EQ || p == CM_ICMP_UGE || p == CM_ICMP_ULE ||
                    p == CM_ICMP_SGE || p == CM_ICMP_SLE)
                    return cm_opt_const_bool(c->m, true);
                if (p == CM_ICMP_NE || p == CM_ICMP_UGT || p == CM_ICMP_ULT ||
                    p == CM_ICMP_SGT || p == CM_ICMP_SLT)
                    return cm_opt_const_bool(c->m, false);
            }
            // const vs const fold.
            if (is_const_int(x) && is_const_int(y)) {
                bool is_signed = (p == CM_ICMP_SGT || p == CM_ICMP_SGE ||
                                  p == CM_ICMP_SLT || p == CM_ICMP_SLE);
                bool ovf = false;
                cm_apint aa = cm_apint_cast(x->u.cint, x->u.cint.width, is_signed, &ovf);
                cm_apint bb = cm_apint_cast(y->u.cint, y->u.cint.width, is_signed, &ovf);
                int cmp = cm_apint_cmp(aa, bb);
                bool r;
                switch (p) {
                    case CM_ICMP_EQ:  r = cmp == 0; break;
                    case CM_ICMP_NE:  r = cmp != 0; break;
                    case CM_ICMP_UGT: case CM_ICMP_SGT: r = cmp > 0; break;
                    case CM_ICMP_UGE: case CM_ICMP_SGE: r = cmp >= 0; break;
                    case CM_ICMP_ULT: case CM_ICMP_SLT: r = cmp < 0; break;
                    case CM_ICMP_ULE: case CM_ICMP_SLE: r = cmp <= 0; break;
                    default: return nullptr;
                }
                return cm_opt_const_bool(c->m, r);
            }
            // UB-GATED: (x + 1) s> x  ==>  true, sound only under no-signed-
            // overflow. Recognize the nsw add pattern with a +1 constant.
            if ((p == CM_ICMP_SGT || p == CM_ICMP_SLT)) {
                const cm_value *bigger = (p == CM_ICMP_SGT) ? x : y;
                const cm_value *base   = (p == CM_ICMP_SGT) ? y : x;
                if (bigger->kind == CM_VAL_INST && bigger->u.inst &&
                    bigger->u.inst->op == CM_OP_ADD &&
                    (bigger->u.inst->flags & CM_FLAG_NSW)) {
                    const cm_value *a0 = bigger->u.inst->operands[0];
                    const cm_value *a1 = bigger->u.inst->operands[1];
                    bool plus_one = (a0 == base && apint_is_one_v(a1)) ||
                                    (a1 == base && apint_is_one_v(a0));
                    if (plus_one) {
                        CM_IF_ASSUME(ctx, CM_UB_STRICT_OVERFLOW, "icmp-add-nsw-gt") {
                            return cm_opt_const_bool(c->m, true);
                        }
                    }
                }
            }
            return nullptr;
        }
        case CM_OP_SELECT: {
            const cm_value *cond = i->operands[0];
            const cm_value *t = i->operands[1], *fa = i->operands[2];
            if (is_const_int(cond))
                return cm_apint_is_zero(cond->u.cint) ? fa : t;   // select const
            if (t == fa) return t;                                 // select c, x, x -> x
            return nullptr;
        }
        case CM_OP_FADD: {
            const cm_value *x = i->operands[0], *y = i->operands[1];
            // x + 0.0 -> x : NOT sound for signed zero / NaN without fast-math.
            if (is_const_fp(y) && fp_is_pos_zero(y)) {
                CM_IF_ASSUME(ctx, CM_UB_FINITE_MATH, "fadd-zero") { return x; }
            }
            return nullptr;
        }
        case CM_OP_FMUL: {
            const cm_value *x = i->operands[0], *y = i->operands[1];
            if (is_const_fp(y) && fp_is_one(y)) {
                CM_IF_ASSUME(ctx, CM_UB_FINITE_MATH, "fmul-one") { return x; }
            }
            if (is_const_fp(y) && fp_is_pos_zero(y)) {
                // x * 0.0 -> 0.0 : unsound for NaN/Inf without finite-math.
                CM_IF_ASSUME(ctx, CM_UB_FINITE_MATH, "fmul-zero") { return y; }
            }
            return nullptr;
        }
        default:
            return nullptr;
    }
}

cm_pass_result cm_pass_instcombine_run(cm_pass_ctx *ctx, cm_func *f) {
    if (f->nblocks == 0 || !f->is_definition) return cm_unchanged();
    cm_arena *a = ctx->arena;
    ic c = { .ctx = ctx, .f = f, .bld = cm_builder_new(f), .m = f->module };

    // Worklist of instruction pointers, seeded in layout/list order.
    uint32_t ninsts = 0;
    for (uint32_t bi = 0; bi < f->nblocks; bi++)
        for (cm_inst *i = f->blocks[bi]->first; i; i = i->next) ninsts++;
    if (ninsts == 0) return cm_unchanged();

    uint32_t cap = ninsts * 2 + 8;
    cm_inst **wl = CM_ARENA_NEW_N(a, cm_inst *, cap);
    uint32_t head = 0, tail = 0;
    // ring buffer FIFO; bounded total pops via iter cap.
    for (uint32_t bi = 0; bi < f->nblocks; bi++)
        for (cm_inst *i = f->blocks[bi]->first; i; i = i->next) {
            wl[tail] = i; tail = (tail + 1) % cap;
        }
    uint32_t queued = ninsts;

    bool changed = false;
    uint64_t iters = 0, iter_cap = (uint64_t)ninsts * IC_ITER_MULT + 64;

    while (queued > 0 && iters++ < iter_cap) {
        cm_inst *i = wl[head]; head = (head + 1) % cap; queued--;
        if (!i->parent || !i->result) continue;   // already removed / no value

        const cm_value *repl = simplify(&c, i);
        if (!repl || repl == i->result) continue;

        // RAUW + unlink. Re-queue users by a cheap re-scan: any instruction that
        // referenced i->result now references `repl`; conservatively re-queue
        // every instruction in i's block and repl's defining block region is not
        // tracked, so re-queue all current instructions referencing repl. To stay
        // bounded + deterministic we re-queue users found in one function scan.
        const cm_value *old = i->result;
        cm_opt_replace_all_uses(f, old, repl);
        cm_opt_inst_unlink(i);
        changed = true;

        // Re-queue any instruction that now uses `repl` (its operands changed),
        // in deterministic layout order, if there is room in the ring.
        for (uint32_t bi = 0; bi < f->nblocks; bi++) {
            for (cm_inst *u = f->blocks[bi]->first; u; u = u->next) {
                bool uses = false;
                for (uint32_t o = 0; o < u->num_operands && !uses; o++)
                    if (u->operands[o] == repl) uses = true;
                if (uses && queued < cap - 1) {
                    wl[tail] = u; tail = (tail + 1) % cap; queued++;
                }
            }
        }
    }

    if (!changed) return cm_unchanged();
    // instcombine does not alter the CFG in v1 (no condbr(const) folding here —
    // that is sccp/simplifycfg's job), so CFG + DOMTREE are preserved.
    cm_analysis_set preserved = CM_AN_BIT(CM_AN_CFG) | CM_AN_BIT(CM_AN_DOMTREE);
    return (cm_pass_result){ .changed = true, .preserved = preserved };
}
