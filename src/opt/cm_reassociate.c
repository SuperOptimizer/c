// cm_reassociate.c — integer reassociation (docs/06 §6, scalar SSA).
//
// Canonicalizes trees of an associative + commutative INTEGER op (+, *, &, |,
// ^) so that constants are grouped and folded and the non-constant leaves are
// placed in a deterministic order. The effect is to expose redundancy to the
// downstream gvn/cse passes: e.g.
//
//     t0 = a + 1            t0 = a + b        (after instcombine folds the
//     t1 = b + 2     ==>    R  = t0 + 3        grouped 1+2 -> 3 constant)
//     R  = t0 + t1
//
// CORRECTNESS / UB POLICY
// -----------------------
// For CMIR's defined two's-complement WRAPPING integer semantics, the five ops
// handled here are fully associative and commutative regardless of signedness:
// reassociating them is value-preserving with NO assumption required. The one
// hazard is the NSW/NUW poison-generating flags: a reassociated tree may compute
// the same final value via different intermediate values whose individual
// overflow behavior differs, so we DROP the NSW/NUW flags on every node we
// rewrite (dropping a poison flag is always conservatively sound — it only ever
// admits MORE defined behavior). Floating-point reassociation is NOT done here
// (it is unsound without fast-math); FADD/FMUL are never touched.
//
// SCOPE / SHAPE
// -------------
// We only reassociate a maximal tree of a single op whose every INTERIOR node
// (the root's same-op operands, transitively) is SINGLE-USE within the function.
// That guarantees we can reuse the existing interior instructions as the nodes
// of the rebuilt left-leaning tree WITHOUT creating or deleting any SSA value
// (no insert-point juggling, no id churn) and WITHOUT changing the meaning of
// any other use. Leaves are collected, constant leaves are folded into a single
// constant (placed last), the remaining variable leaves are ordered by a stable
// key (value id), and the interior nodes are re-wired into a canonical
// left-leaning chain. Instruction count never increases (it decreases when >=2
// constant leaves fold); the root's result value is unchanged so all external
// uses stay valid.
//
// DETERMINISM
// -----------
// Roots are visited in block-layout / instruction-list order. Leaf ordering is
// by ascending value id (a dense, stable per-function key); constants compare
// after all variables and are merged, so the emitted tree is a pure function of
// the input IR.
#include "cm_passes.h"

#include "cm_apint.h"
#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_opt_internal.h"
#include "cm_pass.h"

// Max leaves we will gather for one root (deterministic bail on pathological
// trees — they are rare and not worth unbounded work).
#define RA_MAX_LEAVES 256u

static bool is_const_int(const cm_value *v) {
    return v && v->kind == CM_VAL_CONST_INT;
}

// The five associative + commutative integer opcodes we canonicalize.
static bool is_reassoc_op(cm_opcode op) {
    return op == CM_OP_ADD || op == CM_OP_MUL || op == CM_OP_AND ||
           op == CM_OP_OR  || op == CM_OP_XOR;
}

// Identity element of `op` at width `bits`: 0 for +,|,^ ; 1 for * ; all-ones
// for & . Used when a fully-folded tree leaves no variable leaves.
static cm_apint ra_identity(cm_opcode op, uint16_t bits) {
    cm_apint z = cm_apint_zero(bits, false);
    switch (op) {
        case CM_OP_MUL: return cm_apint_from_u64(1, bits, false);
        case CM_OP_AND: return cm_apint_not(z);          // all ones
        default:        return z;                        // ADD/OR/XOR
    }
}

// Fold two constants under `op` (defined two's-complement wrap; no overflow
// observation needed — the result is masked to width).
static cm_apint ra_fold(cm_opcode op, cm_apint a, cm_apint b) {
    bool ovf = false;
    switch (op) {
        case CM_OP_ADD: return cm_apint_add(a, b, &ovf);
        case CM_OP_MUL: return cm_apint_mul(a, b, &ovf);
        case CM_OP_AND: return cm_apint_and(a, b);
        case CM_OP_OR:  return cm_apint_or(a, b);
        case CM_OP_XOR: return cm_apint_xor(a, b);
        default:        return a;   // unreachable
    }
}

typedef struct {
    cm_func   *f;
    cm_module *m;
    // Scratch reused per root.
    const cm_value **leaves;   // variable (non-constant) leaves, RA_MAX_LEAVES
    cm_inst       **interior;  // reusable interior nodes, RA_MAX_LEAVES
} ra_ctx;

// Single-use test: is `v` (an instruction result) used exactly once across the
// whole function? CMIR keeps no use-list, so we count operand / phi / switch
// uses in a deterministic full scan. We early-out at 2.
static bool used_exactly_once(cm_func *f, const cm_value *v) {
    uint32_t n = 0;
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        for (cm_inst *i = f->blocks[bi]->first; i; i = i->next) {
            for (uint32_t o = 0; o < i->num_operands; o++)
                if (i->operands[o] == v && ++n > 1) return false;
            if (i->op == CM_OP_PHI) {
                for (uint32_t e = 0; e < i->x.phi.nedges; e++)
                    if (i->x.phi.edges[e].value == v && ++n > 1) return false;
            } else if (i->op == CM_OP_SWITCH) {
                for (uint32_t c = 0; c < i->x.sw.ncases; c++)
                    if (i->x.sw.cases[c].cval == v && ++n > 1) return false;
            }
        }
    }
    return n == 1;
}

// Is `v` an interior node we may absorb into `root`'s tree: an instruction of
// the SAME op, same type, single-use, in the same function? (Same-block is not
// required: SSA dominance already holds for an operand, and we only re-wire
// existing values, never move a computation across blocks.)
static bool is_absorbable(ra_ctx *c, cm_opcode op, const cm_type *ty,
                          const cm_value *v) {
    if (!v || v->kind != CM_VAL_INST) return false;
    cm_inst *d = v->u.inst;
    if (!d || d->op != op || d->result->type != ty) return false;
    return used_exactly_once(c->f, v);
}

// Flatten the tree rooted at `root` into leaves[] and record interior nodes.
// Returns false if it overflows the scratch caps (caller skips the root).
static bool flatten(ra_ctx *c, cm_inst *root, uint32_t *nleaves_out,
                    uint32_t *ninterior_out) {
    cm_opcode op = root->op;
    const cm_type *ty = root->result->type;
    uint32_t nleaves = 0, ninterior = 0;

    // Worklist over absorbed interior nodes; process operands of each. The root
    // itself is interior node 0 (it is reused as the final tree node).
    c->interior[ninterior++] = root;
    for (uint32_t wi = 0; wi < ninterior; wi++) {
        cm_inst *node = c->interior[wi];
        for (uint32_t o = 0; o < 2; o++) {
            const cm_value *opnd = node->operands[o];
            if (is_absorbable(c, op, ty, opnd)) {
                if (ninterior >= RA_MAX_LEAVES) return false;
                c->interior[ninterior++] = opnd->u.inst;
            } else {
                if (nleaves >= RA_MAX_LEAVES) return false;
                c->leaves[nleaves++] = opnd;
            }
        }
    }
    *nleaves_out = nleaves;
    *ninterior_out = ninterior;
    return true;
}

// Try to reassociate one root. Returns true if the IR changed.
static bool reassociate_root(ra_ctx *c, cm_inst *root) {
    cm_opcode op = root->op;
    const cm_type *ty = root->result->type;
    uint16_t bits = (uint16_t)ty->u.i.bits;

    // Both root operands must be present, integer, 2-operand (verifier holds).
    if (root->num_operands != 2) return false;

    // Need at least one absorbable child for reassociation to do anything; a
    // bare `a op b` (no nesting) is left to instcombine's commutative-canon.
    if (!is_absorbable(c, op, ty, root->operands[0]) &&
        !is_absorbable(c, op, ty, root->operands[1]))
        return false;

    uint32_t nleaves = 0, ninterior = 0;
    if (!flatten(c, root, &nleaves, &ninterior)) return false;

    // A valid flattened tree of `ninterior` binary interior nodes has exactly
    // ninterior + 1 leaves.
    if (nleaves != ninterior + 1) return false;

    // Partition leaves into variables and a single folded constant.
    cm_apint acc = ra_identity(op, bits);
    bool have_const = false;
    uint32_t nvars = 0;
    const cm_value **vars = c->leaves;   // compact variables in place
    for (uint32_t i = 0; i < nleaves; i++) {
        const cm_value *lf = c->leaves[i];
        if (is_const_int(lf)) {
            // Normalize to the canonical (bits, unsigned) form so the apint
            // arithmetic (which panics on width/signedness mismatch) is well-
            // defined. IR iN has no signedness; two's-complement wrap makes the
            // unsigned bit-pattern the canonical representative.
            bool ovf = false;
            cm_apint cv = cm_apint_cast(lf->u.cint, bits, false, &ovf);
            acc = ra_fold(op, acc, cv);
            have_const = true;
        } else {
            vars[nvars++] = lf;
        }
    }

    // Deterministic order of variable leaves: ascending value id. (Stable,
    // dense, independent of pointer/hash order.) Simple insertion sort — leaf
    // counts are small in practice.
    for (uint32_t i = 1; i < nvars; i++) {
        const cm_value *key = vars[i];
        uint32_t j = i;
        while (j > 0 && vars[j - 1]->id > key->id) { vars[j] = vars[j - 1]; j--; }
        vars[j] = key;
    }

    // Build the ordered final operand sequence: variables (sorted) then, if any
    // constant leaves existed, the single folded constant. Total operands:
    const cm_value *cval = nullptr;
    uint32_t nterms = nvars;
    if (have_const) {
        cval = cm_const_int(c->m, ty, acc);
        nterms++;
    }
    // We must have exactly nterms == ninterior + 1 for the chain to fit the
    // reused interior nodes. Folding multiple constants reduces the term count;
    // in that case the chain has SPARE interior nodes which we drop (unlink).
    // We need at least one term; with a single term the whole tree collapses to
    // that term (replace root, unlink all interior).
    if (nterms == 0) {
        // Degenerate (e.g. x ^ x patterns won't reach here since leaves differ);
        // fall back: leave a single constant term.
        cval = cm_const_int(c->m, ty, acc);
        nterms = 1;
    }

    // Gather the term list into a contiguous array (vars..., cval?).
    // Reuse interior[] tail region is risky; use a small stack array via leaves
    // overflow space is already consumed, so allocate from arena.
    cm_arena *a = c->f->module->arena;
    const cm_value **terms = CM_ARENA_NEW_N(a, const cm_value *, nterms);
    for (uint32_t i = 0; i < nvars; i++) terms[i] = vars[i];
    if (have_const) terms[nvars] = cval;

    // Case 1: a single term — the tree is just `terms[0]`. Replace every use of
    // the root result with it and unlink ALL interior nodes.
    if (nterms == 1) {
        cm_opt_replace_all_uses(c->f, root->result, terms[0]);
        for (uint32_t i = 0; i < ninterior; i++)
            cm_opt_inst_unlink(c->interior[i]);
        return true;
    }

    // Case 2: build a left-leaning chain reusing interior nodes. A chain over
    // `nterms` terms needs (nterms - 1) binary nodes. We have `ninterior`
    // available; nterms-1 <= ninterior always (since nterms <= nleaves =
    // ninterior+1). The ROOT (interior[0]) must remain the final node so its
    // result value (with all external uses) stays the tree's output.
    uint32_t nodes_needed = nterms - 1;     // binary nodes for the chain

    // The ROOT (interior[0]) stays at its physical position and produces the
    // final value (so all external uses of root->result remain valid). The
    // (nodes_needed - 1) INNER nodes are reused from interior[1..] and must be
    // physically RE-ORDERED to sit immediately before the root, in chain order,
    // so the def-before-use SSA invariant holds (an inner node feeds the next).
    //
    // chain: acc0 = terms[0]
    //   node_k computes  acc_{k-1} op terms[k]   for k = 1..nterms-1
    //   node_{nterms-1} == root (outermost).
    //
    // Pull every non-root interior node OUT of the instruction list first; the
    // ones the chain needs are re-inserted before the root in order, the spares
    // (freed when constants folded terms away) stay unlinked (dead).
    for (uint32_t i = 1; i < ninterior; i++)
        cm_opt_inst_unlink(c->interior[i]);

    const cm_value *acc_val = terms[0];
    uint32_t inner_used = 0;                 // index into interior[1..]
    for (uint32_t k = 1; k < nterms; k++) {
        cm_inst *node;
        if (k == nterms - 1) {
            node = c->interior[0];           // the root (already in place)
        } else {
            node = c->interior[1 + inner_used++];
            // Re-insert this inner node immediately before the root, after any
            // earlier inner nodes already placed there (insert_before keeps
            // chain order since we place them in increasing k).
            cm_opt_insert_before(node, c->interior[0]);
        }
        // Re-wire to compute (acc_val op terms[k]). Drop NSW/NUW (a reassociated
        // intermediate may overflow where the original did not; dropping the
        // poison flag only ever admits more defined behavior — always sound).
        node->operands[0] = acc_val;
        node->operands[1] = terms[k];
        node->flags &= ~(uint32_t)(CM_FLAG_NSW | CM_FLAG_NUW);
        acc_val = node->result;
    }
    (void)nodes_needed;

    return true;
}

cm_pass_result cm_pass_reassociate_run(cm_pass_ctx *ctx, cm_func *f) {
    if (f->nblocks == 0 || !f->is_definition) return cm_unchanged();
    cm_arena *a = ctx->arena;

    ra_ctx c = {
        .f = f, .m = f->module,
        .leaves   = CM_ARENA_NEW_N(a, const cm_value *, RA_MAX_LEAVES),
        .interior = CM_ARENA_NEW_N(a, cm_inst *, RA_MAX_LEAVES),
    };

    bool changed = false;
    // Visit roots in deterministic block/list order. A root is any reassoc-op
    // instruction; we only act when it has an absorbable child (so we always
    // process the OUTERMOST node of a tree first — its children, now unlinked or
    // re-wired, will be skipped because their parent pointer is cleared or they
    // are no longer reassoc roots with absorbable children). To keep it simple
    // and robust we re-scan to a bounded fixpoint over the function.
    uint32_t rounds = 0, round_cap = 8;
    bool round_changed = true;
    while (round_changed && rounds++ < round_cap) {
        round_changed = false;
        for (uint32_t bi = 0; bi < f->nblocks; bi++) {
            for (cm_inst *i = f->blocks[bi]->first; i; i = i->next) {
                if (!i->parent || !i->result) continue;
                if (!is_reassoc_op(i->op)) continue;
                if (reassociate_root(&c, i)) {
                    round_changed = true;
                    changed = true;
                    // `i` may have been re-wired (still valid) or, if it became a
                    // single-term collapse, unlinked. If unlinked, stop walking
                    // this block's stale `next` chain and restart the block.
                    if (!i->parent) break;
                }
            }
        }
    }

    if (!changed) return cm_unchanged();
    // Pure scalar value rewrite: no CFG edge or block changed, dominance intact.
    cm_analysis_set preserved = CM_AN_BIT(CM_AN_CFG) | CM_AN_BIT(CM_AN_DOMTREE);
    return (cm_pass_result){ .changed = true, .preserved = preserved };
}
