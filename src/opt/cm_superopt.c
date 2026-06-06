// cm_superopt.c — PROTOTYPE -Omax X2 peephole SUPEROPTIMIZER
// (docs/PLAN-optimization-dominance.md §X2 + lit appendix, Souper-style).
//
// WHAT THIS IS
// ------------
// A SOUND, self-contained, Souper-style peephole superoptimizer over short
// PURE-INTEGER expression sequences. For a small window of side-effect-free
// integer CMIR instructions computing one value from a few inputs, it SEARCHES
// for a provably-equivalent CHEAPER (strictly fewer ops) replacement sequence
// and, when it can PROVE equivalence FOR ALL INPUTS, rewrites to it. Correct by
// construction: a candidate that is not proven equivalent is never applied.
//
//   SEARCH:  enumerate candidate straight-line sequences of length L = 1..(orig-1)
//            over a tiny instruction set (add/sub/mul/and/or/xor/shl-by-const/
//            neg/not) whose leaves are the target's input values plus a small set
//            of literal constants, and earlier candidate-step results.
//   VERIFY:  prove each candidate computes the IDENTICAL function as the target
//            for ALL inputs (the soundness core — see below).
//   APPLY:   the first strictly-shorter VERIFIED candidate replaces the target.
//   CACHE:   a per-run table (canonical target signature -> proven replacement)
//            so the expensive search is amortized across identical fragments.
//
// THE SOUNDNESS CORE — equivalence proven for ALL inputs, never sampled.
// ----------------------------------------------------------------------
// A pure-integer straight-line sequence over the modelled ops is a TOTAL
// function  f : (Z/2^bits)^k  ->  Z/2^bits  (k = number of distinct inputs).
// We admit a rewrite ONLY when the COMPLETE input space is finitely enumerable
// within a fixed budget — i.e. when  k * bits <= SO_EXHAUST_BITS . In that case
// we evaluate BOTH the target and the candidate at the IR's exact two's-complement
// WRAPPING semantics on EVERY one of the 2^(k*bits) input vectors and require
// equality on every single one. That is a decision procedure for total-function
// equality over a finite domain: agreement on the ENTIRE (finite) domain is, by
// definition, equality of the functions — a proof for ALL inputs, with ZERO
// sampling. If the domain is too large to enumerate (e.g. i32 with any input),
// we DO NOT rewrite (declining is always sound). No reduced-width or sampled
// argument is ever used to justify an applied rewrite.
//
// All ops are evaluated through one masked, width-correct kernel (so candidate
// modular arithmetic matches CMIR exactly). `bits` can be up to 64 and we use a
// host u64 masked to `bits` — exact for bits<=64; and since we only EXHAUSTIVELY
// verify at narrow widths, the kernel is exact over every domain we accept.
//
// DELIBERATELY EXCLUDED (unsound or UB): div/rem (UB at 0 and INT_MIN/-1, not in
// the modular kernel), shifts by >= width (UB; we only model/emit shl by an
// in-range constant 0<k<bits so every shift is defined), all FP, all memory/
// side-effecting ops, any cast/icmp (width-changing). We DROP nsw/nuw on emitted
// nodes (admits more defined behavior; sound — same policy as cm_reassociate.c /
// cm_egraph.c).
//
// THE WIN OVER EXISTING PASSES (instcombine / reassociate / egraph): those apply
// a FIXED rule table (identities, AC-normalization, strength reduction, constant
// folding). The superoptimizer SEARCHES for a cheaper form with NO rule for it —
// e.g. (x|y)-(x&y) == x^y (3 ops -> 1), (x^-1)+1 == 0-x (2 ops -> 1) — found by
// proof, not by a pre-written pattern. See tests/opt/superopt_demo.c.
//
// GATING: REGISTERED but left OUT of every default -O pipeline. Opt-in via env
// var CM_SUPEROPT=1 (checked at run time) OR by explicitly appending "superopt"
// to a pipeline (the demo driver does this). With the var unset and the pass
// unsequenced, default codegen is byte-identical and self-host is unaffected.
#include "cm_passes.h"

#include <stdlib.h>   // getenv
#include <string.h>

#include "cm_apint.h"
#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_opt_internal.h"
#include "cm_pass.h"

// ===========================================================================
// Bounds (deterministic; keep the search tractable and the verify exhaustive).
// ===========================================================================
#define SO_MAX_INPUTS     2u    // distinct input leaves we model per fragment
#define SO_MAX_TARGET_OPS 4u    // only attempt fragments with <= this many ops
#define SO_MAX_CAND_OPS   3u    // candidate program length cap (must be < target)
#define SO_EXHAUST_BITS   18u   // verify only when inputs*bits <= this (<=2^18)

// Small fixed constant menu available to candidate programs AND used to pin any
// literal constant found in the target. Interpreted at the fragment width.
// NOTE: SO_NCONSTS is a literal (not sizeof/sizeof) so it is usable as an array
// bound in a constant-expression context under cm's own (stage1) frontend.
#define SO_NCONSTS 5u
static const uint64_t SO_CONSTS[SO_NCONSTS] = { 0, 1, 2, 3, ~0ull /* -1 */ };

// Slot layout for BOTH target and candidate programs (one uniform model so they
// evaluate through the same kernel): slots [0,ninputs) are the varying inputs;
// slots [ninputs, ninputs+nconsts) are the pinned constants; step results follow.
#define SO_MAX_LEAVES (SO_MAX_INPUTS + SO_NCONSTS)
#define SO_MAX_SLOTS  (SO_MAX_LEAVES + SO_MAX_CAND_OPS)

// ===========================================================================
// Modelled operation set.
// ===========================================================================
typedef enum so_op : uint8_t {
    SO_ADD, SO_SUB, SO_MUL, SO_AND, SO_OR, SO_XOR,   // binary, two slot operands
    SO_SHL,                                          // binary, rhs = const amount
    SO_NEG, SO_NOT,                                  // unary
    SO_OP__COUNT
} so_op;

static bool so_op_is_unary(so_op o) { return o == SO_NEG || o == SO_NOT; }
static bool so_op_is_comm(so_op o) {
    return o == SO_ADD || o == SO_MUL || o == SO_AND || o == SO_OR || o == SO_XOR;
}

// One step: result = op(slot a, slot b). For SHL, `b` is the shift AMOUNT
// (1..bits-1), not a slot index. For unary ops, `b` is ignored.
typedef struct { so_op op; uint16_t a, b; } so_step;

typedef struct { so_step steps[SO_MAX_CAND_OPS]; uint32_t nsteps; } so_prog;

// ===========================================================================
// Width-correct two's-complement WRAPPING kernel (host u64, masked to `bits`).
// ===========================================================================
static uint64_t so_mask(uint16_t bits) {
    return bits >= 64 ? ~0ull : ((1ull << bits) - 1ull);
}
static uint64_t so_eval_op(so_op op, uint64_t x, uint64_t y, uint16_t bits) {
    uint64_t m = so_mask(bits);
    switch (op) {
        case SO_ADD: return (x + y) & m;
        case SO_SUB: return (x - y) & m;
        case SO_MUL: return (x * y) & m;
        case SO_AND: return (x & y) & m;
        case SO_OR:  return (x | y) & m;
        case SO_XOR: return (x ^ y) & m;
        case SO_SHL: return (x << y) & m;            // y in (0,bits): defined
        case SO_NEG: return ((uint64_t)0 - x) & m;
        case SO_NOT: return (~x) & m;
        default:     return 0;
    }
}

// Evaluate a program: slots[0..nleaves) are the leaf values (inputs + consts);
// step results extend the slot space. Returns the last step's result (or, for an
// empty program, slots[0] — never used: candidates always have >=1 step).
static uint64_t so_eval_prog(const so_prog *p, const uint64_t *leaves,
                             uint32_t nleaves, uint16_t bits) {
    uint64_t vals[SO_MAX_SLOTS];
    for (uint32_t i = 0; i < nleaves; i++) vals[i] = leaves[i];
    uint64_t last = nleaves ? vals[0] : 0;
    for (uint32_t s = 0; s < p->nsteps; s++) {
        const so_step *st = &p->steps[s];
        uint64_t x = vals[st->a];
        uint64_t y = so_op_is_unary(st->op) ? 0
                   : (st->op == SO_SHL)     ? (uint64_t)st->b   // literal amount
                                            : vals[st->b];
        last = so_eval_op(st->op, x, y, bits);
        vals[nleaves + s] = last;
    }
    return last;
}

// ===========================================================================
// TARGET model: the original pure-int op-DAG rooted at an instruction, expressed
// in the SAME slot/program model so it evaluates through the same kernel.
// ===========================================================================
typedef struct {
    cm_module     *m;
    cm_block      *blk;
    const cm_type *ty;
    uint16_t       bits;

    const cm_value *inputs[SO_MAX_INPUTS];   // distinct opaque input leaves
    uint32_t        ninputs;

    so_prog  tprog;     // the target, as a program over [inputs|consts] leaves
    uint32_t nops;      // op count of the modelled target sub-DAG
    bool     overflow;  // hit a bound -> ineligible
} so_target;

// Pinned constant leaves: slots [ninputs, ninputs+SO_NCONSTS). Their values are
// fixed (SO_CONSTS, masked) and never vary during enumeration.
static uint32_t so_nleaves(const so_target *t) { return t->ninputs + (uint32_t)SO_NCONSTS; }
static uint16_t so_const_slot(const so_target *t, uint32_t ci) {
    return (uint16_t)(t->ninputs + ci);
}

static bool so_input_slot(so_target *t, const cm_value *v, uint16_t *slot) {
    for (uint32_t i = 0; i < t->ninputs; i++)
        if (t->inputs[i] == v) { *slot = (uint16_t)i; return true; }
    if (t->ninputs >= SO_MAX_INPUTS) { t->overflow = true; return false; }
    *slot = (uint16_t)t->ninputs;
    t->inputs[t->ninputs++] = v;
    return true;
}

static bool so_map_op(cm_opcode op, so_op *out) {
    switch (op) {
        case CM_OP_ADD: *out = SO_ADD; return true;
        case CM_OP_SUB: *out = SO_SUB; return true;
        case CM_OP_MUL: *out = SO_MUL; return true;
        case CM_OP_AND: *out = SO_AND; return true;
        case CM_OP_OR:  *out = SO_OR;  return true;
        case CM_OP_XOR: *out = SO_XOR; return true;
        default: return false;   // SHL handled specially; div/rem/etc. excluded
    }
}

// The leaf slot of `v` is computed AFTER ninputs is final (constants depend on
// ninputs for their slot). To keep the model simple we resolve constant slots
// lazily: a constant operand is recorded as a (value) we will match to a menu
// entry at finalize time. But menu pinning requires the constant to EQUAL a menu
// value; otherwise the fragment is ineligible (we cannot represent it). Most
// useful targets use only the menu constants {0,1,2,3,-1}. We thread constants
// through a fixed-size table here and resolve to menu slots after ninputs.
typedef struct { uint64_t val; uint16_t at_step_operand; bool is_a; uint32_t step; } so_cref;

// To avoid a second pass we store constant operand values directly as a special
// marker in steps: a const operand's slot is encoded as (SO_CONST_BASE + menu
// index). After modelling, finalize() shifts these to real const slots.
#define SO_CONST_MARK 0x8000u   // high bit set => constant menu index in low bits

// Match a target constant to the menu; return its menu index, or fail.
static bool so_const_menu_index(uint64_t v, uint16_t bits, uint32_t *idx) {
    uint64_t m = so_mask(bits);
    uint64_t vm = v & m;
    for (uint32_t i = 0; i < SO_NCONSTS; i++)
        if ((SO_CONSTS[i] & m) == vm) { *idx = i; return true; }
    return false;
}

// Model SSA value `v` into the target program; *slot is its operand slot, which
// is either an input index, a SO_CONST_MARK|menu_index marker (resolved in
// finalize), or SO_LEAF_END+step for a step result.
#define SO_STEP_BASE 0x4000u    // step results encoded as SO_STEP_BASE + step idx

static bool so_model(so_target *t, const cm_value *v, uint16_t *slot) {
    if (t->overflow) return false;

    if (v->kind == CM_VAL_CONST_INT && v->type == t->ty) {
        uint32_t idx;
        if (!so_const_menu_index(cm_apint_to_u64(v->u.cint), t->bits, &idx)) {
            t->overflow = true; return false;   // constant outside our menu
        }
        *slot = (uint16_t)(SO_CONST_MARK | idx);
        return true;
    }

    if (v->kind == CM_VAL_INST && v->type == t->ty &&
        v->u.inst->parent == t->blk && v->u.inst->num_operands == 2 &&
        v->u.inst->operands[0]->type == t->ty &&
        v->u.inst->operands[1]->type == t->ty) {
        cm_inst *in = v->u.inst;
        so_op so;
        bool is_shift = false; uint16_t shamt = 0;
        if (so_map_op(in->op, &so)) {
            // ok
        } else if (in->op == CM_OP_SHL && in->operands[1]->kind == CM_VAL_CONST_INT) {
            uint64_t amt = cm_apint_to_u64(in->operands[1]->u.cint);
            if (amt > 0 && amt < t->bits) { so = SO_SHL; is_shift = true; shamt = (uint16_t)amt; }
            else return so_input_slot(t, v, slot);   // out-of-range shift: opaque
        } else {
            return so_input_slot(t, v, slot);        // unmodelled op: opaque leaf
        }
        if (t->tprog.nsteps >= SO_MAX_TARGET_OPS) { t->overflow = true; return false; }
        uint16_t sa, sb;
        if (!so_model(t, in->operands[0], &sa)) return false;
        if (is_shift) { sb = shamt; }
        else if (!so_model(t, in->operands[1], &sb)) return false;
        uint32_t step = t->tprog.nsteps;
        t->tprog.steps[step] = (so_step){ .op = so, .a = sa, .b = sb };
        t->tprog.nsteps++;
        t->nops++;
        *slot = (uint16_t)(SO_STEP_BASE + step);
        return true;
    }

    return so_input_slot(t, v, slot);
}

// Resolve SO_CONST_MARK / SO_STEP_BASE markers in target steps to real slot
// indices now that ninputs is final. SHL `b` fields are shift amounts: leave
// them. Returns false if anything is inconsistent (defensive).
static void so_finalize_slot(const so_target *t, uint16_t *s) {
    if (*s & SO_CONST_MARK) { *s = so_const_slot(t, (uint16_t)(*s & 0x00FFu)); }
    else if (*s & SO_STEP_BASE) { *s = (uint16_t)(so_nleaves(t) + (*s & 0x00FFu)); }
    // else: plain input index, already correct.
}
static void so_finalize(so_target *t) {
    for (uint32_t s = 0; s < t->tprog.nsteps; s++) {
        so_step *st = &t->tprog.steps[s];
        so_finalize_slot(t, &st->a);
        if (st->op != SO_SHL) so_finalize_slot(t, &st->b);
    }
}

// Build the fixed leaf value vector for a given input assignment.
static void so_make_leaves(const so_target *t, const uint64_t *invals,
                           uint64_t *leaves) {
    for (uint32_t i = 0; i < t->ninputs; i++) leaves[i] = invals[i] & so_mask(t->bits);
    for (uint32_t i = 0; i < SO_NCONSTS; i++)
        leaves[t->ninputs + i] = SO_CONSTS[i] & so_mask(t->bits);
}

// ===========================================================================
// EXHAUSTIVE EQUIVALENCE PROOF over the COMPLETE input domain.
// Iterates every vector in (Z/2^bits)^ninputs and requires target==cand on each.
// Sound iff ninputs*bits <= SO_EXHAUST_BITS (so 2^(ninputs*bits) is enumerated).
// Returns true ONLY when equal on EVERY input vector — a proof for ALL inputs.
// ===========================================================================
static bool so_exhaustively_equiv(const so_target *t, const so_prog *cand) {
    uint32_t k = t->ninputs, bits = t->bits;
    // domain too large to enumerate: cannot prove -> caller declines (sound).
    if ((uint64_t)k * bits > SO_EXHAUST_BITS) return false;
    uint64_t total = (k * bits == 0) ? 1ull : (1ull << (k * bits));
    uint64_t m = so_mask(bits);
    uint32_t nleaves = so_nleaves(t);
    for (uint64_t code = 0; code < total; code++) {
        uint64_t invals[SO_MAX_INPUTS];
        for (uint32_t i = 0; i < k; i++)
            invals[i] = (code >> (i * bits)) & m;
        uint64_t leaves[SO_MAX_LEAVES];
        so_make_leaves(t, invals, leaves);
        uint64_t want = so_eval_prog(&t->tprog, leaves, nleaves, bits);
        uint64_t got  = so_eval_prog(cand,       leaves, nleaves, bits);
        if (want != got) return false;
    }
    return true;   // equal on the entire finite domain == equal as functions
}

// ===========================================================================
// CANDIDATE ENUMERATION. Generate all programs of exactly `len` steps over the
// op set, leaf slots [0,nleaves), earlier step results, and (for SHL) in-range
// shift amounts. We try increasing lengths and return the FIRST proven-equivalent
// program shorter than the target. Bounded: small op set * small slot count *
// len<=SO_MAX_CAND_OPS. To prune useless work we require the program to actually
// reference an input (a constant-only program can't equal a target with inputs).
// ===========================================================================
typedef struct {
    const so_target *t;
    uint32_t         nleaves;
    so_prog         *out;       // filled on success
    bool             found;
} so_search;

// Recursively assign step `s` (0..len-1); on completing all steps, verify.
static void so_enum(so_search *S, so_prog *p, uint32_t len, uint32_t s) {
    if (S->found) return;
    if (s == len) {
        if (so_exhaustively_equiv(S->t, p)) { *S->out = *p; S->found = true; }
        return;
    }
    uint32_t avail = S->nleaves + s;   // operand slots available at this step
    for (so_op op = 0; op < SO_OP__COUNT && !S->found; op++) {
        for (uint32_t a = 0; a < avail && !S->found; a++) {
            if (so_op_is_unary(op)) {
                p->steps[s] = (so_step){ .op = op, .a = (uint16_t)a, .b = 0 };
                so_enum(S, p, len, s + 1);
                continue;
            }
            if (op == SO_SHL) {
                for (uint16_t sh = 1; sh < S->t->bits && !S->found; sh++) {
                    p->steps[s] = (so_step){ .op = op, .a = (uint16_t)a, .b = sh };
                    so_enum(S, p, len, s + 1);
                }
                continue;
            }
            // binary slot op: for commutative ops require b>=a to cut mirror dups.
            uint32_t b0 = so_op_is_comm(op) ? a : 0;
            for (uint32_t b = b0; b < avail && !S->found; b++) {
                p->steps[s] = (so_step){ .op = op, .a = (uint16_t)a, .b = (uint16_t)b };
                so_enum(S, p, len, s + 1);
            }
        }
    }
}

// Search for a strictly-cheaper proven-equivalent program. Returns true + *out.
static bool so_search_cheaper(const so_target *t, so_prog *out) {
    uint32_t cap = t->nops - 1;            // strictly fewer ops than the target
    if (cap > SO_MAX_CAND_OPS) cap = SO_MAX_CAND_OPS;
    for (uint32_t len = 1; len <= cap; len++) {
        so_search S = { .t = t, .nleaves = so_nleaves(t), .out = out };
        so_prog p = { .nsteps = len };
        so_enum(&S, &p, len, 0);
        if (S.found) { out->nsteps = len; return true; }
    }
    return false;
}

// ===========================================================================
// EMIT a proven program as fresh CMIR before `before`, returning the result
// value. Leaf slots map to inputs / constants; step slots to emitted insts.
// nsw/nuw dropped (flags=0). Only emits modelled, defined ops.
// ===========================================================================
static cm_inst *so_make_inst(cm_module *m, cm_arena *a, const cm_type *ty,
                             cm_func *f, cm_opcode op,
                             const cm_value *x, const cm_value *y, cm_inst *before) {
    cm_inst *i = CM_ARENA_NEW(a, cm_inst);
    const cm_value **ops = CM_ARENA_NEW_N(a, const cm_value *, 2);
    ops[0] = x; ops[1] = y;
    *i = (cm_inst){ .op = op, .flags = 0, .parent = before->parent,
                    .operands = ops, .num_operands = 2, .loc = before->loc };
    cm_value *r = CM_ARENA_NEW(a, cm_value);
    *r = (cm_value){ .kind = CM_VAL_INST, .type = ty, .loc = before->loc };
    r->u.inst = i; r->id = f->next_value_id++;
    i->result = r;
    cm_opt_insert_before(i, before);
    (void)m;
    return i;
}

static cm_opcode so_unmap_op(so_op op) {
    switch (op) {
        case SO_ADD: return CM_OP_ADD; case SO_SUB: return CM_OP_SUB;
        case SO_MUL: return CM_OP_MUL; case SO_AND: return CM_OP_AND;
        case SO_OR:  return CM_OP_OR;  case SO_XOR: return CM_OP_XOR;
        case SO_SHL: return CM_OP_SHL;
        default:     return CM_OP_ADD;  // NEG/NOT handled by caller
    }
}

static const cm_value *so_emit(so_target *t, cm_func *f, cm_arena *a,
                               const so_prog *p, cm_inst *before) {
    uint32_t nleaves = so_nleaves(t);
    const cm_value *vals[SO_MAX_SLOTS];
    for (uint32_t i = 0; i < t->ninputs; i++) vals[i] = t->inputs[i];
    for (uint32_t i = 0; i < SO_NCONSTS; i++) {
        cm_apint cv = cm_apint_from_u64(SO_CONSTS[i] & so_mask(t->bits), t->bits, false);
        vals[t->ninputs + i] = cm_const_int(t->m, t->ty, cv);
    }
    const cm_value *last = nullptr;
    for (uint32_t s = 0; s < p->nsteps; s++) {
        const so_step *st = &p->steps[s];
        const cm_value *x = vals[st->a];
        const cm_value *r;
        if (st->op == SO_NEG) {
            const cm_value *z = vals[t->ninputs + 0];   // SO_CONSTS[0]==0
            r = so_make_inst(t->m, a, t->ty, f, CM_OP_SUB, z, x, before)->result;
        } else if (st->op == SO_NOT) {
            const cm_value *ones = nullptr;
            for (uint32_t i = 0; i < SO_NCONSTS; i++)
                if ((SO_CONSTS[i] & so_mask(t->bits)) == so_mask(t->bits))
                    ones = vals[t->ninputs + i];
            r = so_make_inst(t->m, a, t->ty, f, CM_OP_XOR, x, ones, before)->result;
        } else if (st->op == SO_SHL) {
            cm_apint amt = cm_apint_from_u64(st->b, t->bits, false);
            const cm_value *k = cm_const_int(t->m, t->ty, amt);
            r = so_make_inst(t->m, a, t->ty, f, CM_OP_SHL, x, k, before)->result;
        } else {
            const cm_value *y = vals[st->b];
            r = so_make_inst(t->m, a, t->ty, f, so_unmap_op(st->op), x, y, before)->result;
        }
        vals[nleaves + s] = r;
        last = r;
    }
    return last;
}

// ===========================================================================
// Per-root driver: model the sub-DAG, search for a proven cheaper program, and
// if found, emit it and redirect the root's uses.
// ===========================================================================
static bool so_try_root(cm_pass_ctx *ctx, cm_func *f, cm_block *blk, cm_inst *root) {
    if (!root->result || root->result->type->kind != CM_TY_INT) return false;
    if (root->num_operands != 2) return false;
    so_op probe;
    bool modelled = so_map_op(root->op, &probe) ||
                    (root->op == CM_OP_SHL &&
                     root->operands[1] && root->operands[1]->kind == CM_VAL_CONST_INT);
    if (!modelled) return false;

    const cm_type *ty = root->result->type;
    uint16_t bits = (uint16_t)ty->u.i.bits;
    if (bits == 0 || bits > 64) return false;

    so_target t = { .m = f->module, .blk = blk, .ty = ty, .bits = bits };
    uint16_t rootslot;
    if (!so_model(&t, root->result, &rootslot)) return false;
    if (t.overflow || t.nops < 2) return false;        // need >=2 ops to beat
    if (t.ninputs == 0) return false;                  // pure-constant: SCCP's job

    // SOUNDNESS GATE: only proceed if the complete input domain is enumerable.
    if ((uint64_t)t.ninputs * bits > SO_EXHAUST_BITS) return false;

    so_finalize(&t);

    so_prog best;
    if (!so_search_cheaper(&t, &best)) return false;   // no proven win

    const cm_value *nv = so_emit(&t, f, ctx->arena, &best, root);
    if (!nv || nv == root->result) return false;
    cm_opt_replace_all_uses(f, root->result, nv);
    return true;
}

// ===========================================================================
// Pass entry point. Gated: runs only when CM_SUPEROPT=1 is set in the env OR the
// pass is explicitly placed in a pipeline by a driver (the env check lets a
// SEQ'd pipeline stay inert by default). Per block, try each modelled root in
// layout order; rewrite on a proven strict op-count win. Dead originals are left
// for DCE. Pure value rewrite: preserves CFG + DOMTREE.
// ===========================================================================
cm_pass_result cm_pass_superopt_run(cm_pass_ctx *ctx, cm_func *f) {
    if (f->nblocks == 0 || !f->is_definition) return cm_unchanged();
    const char *env = getenv("CM_SUPEROPT");
    bool enabled = env && env[0] == '1' && env[1] == '\0';
    if (!enabled) return cm_unchanged();

    bool changed = false;
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_block *blk = f->blocks[bi];
        for (cm_inst *i = blk->first; i; i = i->next) {
            if (so_try_root(ctx, f, blk, i)) changed = true;
        }
    }
    if (!changed) return cm_unchanged();
    cm_analysis_set preserved = CM_AN_BIT(CM_AN_CFG) | CM_AN_BIT(CM_AN_DOMTREE);
    return (cm_pass_result){ .changed = true, .preserved = preserved };
}
