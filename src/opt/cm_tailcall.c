// cm_tailcall.c — tail-call optimization (self-recursive tail call -> loop).
//
// SCOPE (v1, the provably-safe subset): SELF-recursive tail calls are turned
// into a loop back to the function entry. This is the highest-value TCO case
// (deep recursion -> O(1) stack) and is ABI-trivial: the frame is REUSED, no
// callee-saved/stack-arg cleanup question arises because we never emit a call
// or a return for the recursive edge — we branch within the same function.
//
// We deliberately do NOT do GENERAL tail-call-to-jump here: a general tail call
// to *another* function requires the backend to emit a tail (`jmp`) sequence
// with exact x86-64 SysV / arm64 AAPCS stack-arg shuffling, callee-saved
// restore, and frame teardown BEFORE the jump — getting any of that wrong is a
// silent miscompile. The mid-level SSA pass has no view of the lowered frame,
// so general TCO is left to a (future) backend tail-marker. Self-recursion is
// the subset we can do soundly with only CFG/SSA edits the verifier accepts.
//
// THE TRANSFORM (classic tail-recursion elimination, LLVM-style):
//   A self-call C in tail position (immediately followed by `ret C` for a
//   scalar function, or by `ret void` for a void function) is replaced by a
//   branch back to a header block. The function's parameters (CM_VAL_ARG) are
//   turned into phis at the header that merge the original argument (on the
//   pre-header entry edge) with the recursive call's argument (on each back
//   edge). Concretely:
//     1. Create a new pre-header entry block E' that simply `br`s to the old
//        entry Eold, and rotate it to f->blocks[0] so it is the entry.
//     2. For each parameter p_k, insert a phi at the front of Eold with one
//        edge per predecessor (E' + every tail-call block). RAUW p_k -> phi_k
//        across the body, THEN set the E' edge of phi_k to the original p_k and
//        each back edge to that site's call argument.
//     3. Replace each tail call + its `ret` with `br Eold`, unlinking both.
//
// SAFETY GATES (bail to a no-op on any doubt — correctness strictly over size):
//   * function is a scalar- or void-returning definition (NO sret/aggregate
//     return: the by-value-aggregate ABI flows through a caller pointer and is
//     not worth the risk here);
//   * the self-call's fnty is non-variadic and exactly the function signature
//     (fixed arg count == nparams);
//   * NO alloca anywhere in the function: turning recursion into a loop REUSES
//     the frame, so a local whose address escapes into the recursive args would
//     change pointer identity across iterations. Bailing on any alloca is the
//     simple, always-sound rule (mem2reg, which runs earlier, has already
//     promoted the promotable ones);
//   * the call has no unwind target;
//   * the call result (scalar case) is used by NOTHING except the immediately
//     following ret (so reusing the frame cannot expose a stale value).
//
// DETERMINISM: blocks are scanned in layout order; phi edges are emitted in
// (pre-header, then tail-site-in-layout-order) order; no pointer/hash ordering
// influences the emitted IR. The verifier (-fverify-each) accepts the output
// (single def per phi, phi operands flow on predecessor edges).
#include "cm_passes.h"

#include <string.h>

#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_opt_internal.h"
#include "cm_pass.h"

// Is `inst` a self-recursive call (callee global names this function, signature
// matches, non-variadic, no unwind)?
static bool is_self_call(const cm_func *f, const cm_inst *i) {
    if (i->op != CM_OP_CALL) return false;
    if (i->x.call.unwind_to) return false;
    if (i->num_operands == 0) return false;
    const cm_value *callee = i->operands[0];
    if (!callee || callee->kind != CM_VAL_GLOBAL || !callee->u.global) return false;
    if (!callee->u.global->name || !f->name) return false;
    if (strcmp(callee->u.global->name, f->name) != 0) return false;
    const cm_type *fnty = i->x.call.fnty;
    if (!fnty || fnty->kind != CM_TY_FUNC) return false;
    if (fnty != f->type) return false;            // exact signature identity
    if (fnty->u.fn.variadic) return false;
    // arg count must equal nparams exactly (operands[0] is callee).
    if (i->num_operands != f->nparams + 1u) return false;
    return true;
}

// Does any instruction OTHER THAN `ret_inst` use `val` anywhere in `f`?
static bool used_elsewhere(const cm_func *f, const cm_value *val,
                           const cm_inst *ret_inst) {
    for (uint32_t bi = 0; bi < f->nblocks; bi++)
        for (cm_inst *i = f->blocks[bi]->first; i; i = i->next) {
            if (i == ret_inst) continue;
            for (uint32_t o = 0; o < i->num_operands; o++)
                if (i->operands[o] == val) return true;
            if (i->op == CM_OP_PHI) {
                for (uint32_t e = 0; e < i->x.phi.nedges; e++)
                    if (i->x.phi.edges[e].value == val) return true;
            }
        }
    return false;
}

// A recorded tail-recursion site: the call block, the call, and the ret.
typedef struct {
    cm_block *block;
    cm_inst  *call;
    cm_inst  *ret;
} tail_site;

// Is the call `c` in tail position: c is immediately followed by a ret that,
// for a scalar function, returns exactly c's result; for a void function, is
// `ret void`. Returns the ret instruction or null.
static cm_inst *tail_ret_for(const cm_func *f, cm_inst *c) {
    cm_inst *nx = c->next;
    if (!nx || nx->op != CM_OP_RET) return nullptr;
    const cm_type *rt = f->type->u.fn.ret;
    if (rt->kind == CM_TY_VOID) {
        // void: call has no result and ret has no operand.
        if (c->result) return nullptr;
        if (nx->num_operands != 0) return nullptr;
        return nx;
    }
    // scalar: ret returns exactly the call result.
    if (!c->result) return nullptr;
    if (nx->num_operands != 1 || nx->operands[0] != c->result) return nullptr;
    return nx;
}

// Make a phi at the front of `b` (after existing phis) with `npreds` slots, all
// initialized to undef-of-`ty`; preds are filled by the caller. Returns the phi.
static cm_inst *tc_make_phi(cm_func *f, cm_block *b, const cm_type *ty,
                            uint32_t npreds, cm_block **preds) {
    cm_arena *a = f->module->arena;
    cm_module *m = f->module;
    const cm_value *u = cm_undef(m, ty);

    cm_inst *i = CM_ARENA_NEW(a, cm_inst);
    *i = (cm_inst){ .op = CM_OP_PHI, .loc = CM_LOC_NONE };
    i->operands = CM_ARENA_NEW_N(a, const cm_value *, npreds ? npreds : 1);
    cm_phi_edge *edges = CM_ARENA_NEW_N(a, cm_phi_edge, npreds ? npreds : 1);
    for (uint32_t e = 0; e < npreds; e++) {
        i->operands[e] = u;
        edges[e] = (cm_phi_edge){ .value = u, .pred = preds[e] };
    }
    i->num_operands = npreds;
    i->x.phi.edges = edges;
    i->x.phi.nedges = npreds;

    cm_value *r = CM_ARENA_NEW(a, cm_value);
    *r = (cm_value){ .kind = CM_VAL_INST, .type = ty, .loc = CM_LOC_NONE };
    r->u.inst = i;
    r->id = f->next_value_id++;
    i->result = r;

    cm_opt_insert_after_phis(b, i);
    return i;
}

// Build a `br dest` terminator instruction (not yet linked).
static cm_inst *tc_make_br(cm_func *f, cm_block *dest) {
    cm_arena *a = f->module->arena;
    cm_inst *i = CM_ARENA_NEW(a, cm_inst);
    *i = (cm_inst){ .op = CM_OP_BR, .loc = CM_LOC_NONE };
    i->operands = nullptr;
    i->num_operands = 0;
    i->x.br.dest = dest;
    return i;
}

// Append `i` as the terminator (last instruction) of `b`.
static void tc_append(cm_block *b, cm_inst *i) {
    i->parent = b;
    i->prev = b->last;
    i->next = nullptr;
    if (b->last) b->last->next = i; else b->first = i;
    b->last = i;
}

cm_pass_result cm_pass_tailcall_run(cm_pass_ctx *ctx, cm_func *f) {
    (void)ctx;
    if (!f->is_definition || f->nblocks == 0) return cm_unchanged();

    const cm_type *rt = f->type->u.fn.ret;
    // Only scalar (non-aggregate) or void returns: avoid the sret ABI path.
    if (rt->kind == CM_TY_STRUCT || rt->kind == CM_TY_ARRAY)
        return cm_unchanged();

    // Bail on ANY alloca: frame reuse across the loop is unsafe if an address
    // could escape into the recursive arguments. (Conservative + always sound.)
    for (uint32_t bi = 0; bi < f->nblocks; bi++)
        for (cm_inst *i = f->blocks[bi]->first; i; i = i->next)
            if (i->op == CM_OP_ALLOCA) return cm_unchanged();

    // Collect tail-recursion sites (deterministic: block layout, then list order).
    cm_arena *a = f->module->arena;
    uint32_t nb = f->nblocks;
    tail_site *sites = CM_ARENA_NEW_N(a, tail_site, nb ? nb : 1);
    uint32_t nsites = 0;
    bool capacity_ok = true;

    for (uint32_t bi = 0; bi < nb && capacity_ok; bi++) {
        cm_block *b = f->blocks[bi];
        for (cm_inst *i = b->first; i; i = i->next) {
            if (!is_self_call(f, i)) continue;
            cm_inst *ret = tail_ret_for(f, i);
            if (!ret) continue;
            // scalar: the call result must be used by NOTHING but this ret.
            if (i->result && used_elsewhere(f, i->result, ret)) continue;
            if (nsites == nb) { capacity_ok = false; break; }  // one tail call/block max
            sites[nsites++] = (tail_site){ .block = b, .call = i, .ret = ret };
            break;  // at most one tail-recursive site per block (the last before ret)
        }
    }
    if (nsites == 0) return cm_unchanged();

    cm_block *eold = f->blocks[0];

    // 1. New pre-header entry E' -> br eold. cm_block_create appends at the end;
    //    we rotate it to index 0 afterwards.
    cm_block *epre = cm_block_create(f, "tailcall.preheader");
    tc_append(epre, tc_make_br(f, eold));

    // Predecessor list for the header phis, in deterministic order:
    //   [0] = E' (the pre-header), [1..] = each tail-call block in site order.
    uint32_t npreds = 1u + nsites;
    cm_block **preds = CM_ARENA_NEW_N(a, cm_block *, npreds);
    preds[0] = epre;
    for (uint32_t s = 0; s < nsites; s++) preds[1 + s] = sites[s].block;

    // 2. One header phi per parameter. Insert all phis FIRST (so RAUW does not
    //    rewrite a later phi's pre-header edge), record them, then RAUW each
    //    param -> its phi, then wire the edge values.
    uint32_t np = f->nparams;
    cm_inst **phis = np ? CM_ARENA_NEW_N(a, cm_inst *, np) : nullptr;
    for (uint32_t k = 0; k < np; k++) {
        const cm_value *p = f->params[k];
        phis[k] = tc_make_phi(f, eold, p->type, npreds, preds);
    }
    // RAUW params -> phis across the whole function (body uses now read the phi).
    for (uint32_t k = 0; k < np; k++)
        cm_opt_replace_all_uses(f, f->params[k], phis[k]->result);

    // Wire the phi edge VALUES (after RAUW so the pre-header value stays the raw
    // param and the back-edge value is the recursive call's argument).
    for (uint32_t k = 0; k < np; k++) {
        cm_inst *phi = phis[k];
        cm_phi_edge *edges = (cm_phi_edge *)phi->x.phi.edges;
        // pre-header edge: original parameter value.
        phi->operands[0] = f->params[k];
        edges[0].value  = f->params[k];
        edges[0].pred   = epre;
        // back edges: arg (k) of each tail call (operands[1 + k]).
        for (uint32_t s = 0; s < nsites; s++) {
            const cm_value *arg = sites[s].call->operands[1 + k];
            phi->operands[1 + s] = arg;
            edges[1 + s].value   = arg;
            edges[1 + s].pred    = sites[s].block;
        }
    }

    // 3. Replace each tail call + ret with `br eold`. Unlink both, append a br.
    for (uint32_t s = 0; s < nsites; s++) {
        cm_opt_inst_unlink(sites[s].ret);
        cm_opt_inst_unlink(sites[s].call);
        tc_append(sites[s].block, tc_make_br(f, eold));
    }

    // Rotate E' (currently last) to f->blocks[0] so it is the entry. Shift the
    // existing blocks right by one; this preserves relative order of the rest.
    {
        cm_block *last = f->blocks[f->nblocks - 1];   // == epre
        for (uint32_t i = f->nblocks - 1; i > 0; i--) f->blocks[i] = f->blocks[i - 1];
        f->blocks[0] = last;
    }

    // We rewired the CFG (new block, new edges, removed call/ret): invalidate
    // CFG / DOMTREE / LOOPINFO by preserving nothing.
    return (cm_pass_result){ .changed = true, .preserved = CM_AN_NONE };
}
