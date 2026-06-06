// cm_inline.c — function inlining (docs/06 §6.5, MODULE pass).
//
// Cost-model-driven, deterministic, static (no profiles — docs/13 §06-Q5).
// CORRECTNESS-FIRST restricted v1 inliner: we inline a call only when the callee
// is a *single straight-line basic block* ending in `ret` (no intra-callee
// control flow, no phis). This is exactly the tiny-leaf-function shape the cost
// model favors and lets us clone the body without block/phi remapping — sound
// under verify-after-every-pass. Any callee that does not match is declined
// (declining never miscompiles). General multi-block inlining is a later phase.
//
// Cost model (integer-only, deterministic): inline when the callee body
// instruction count <= CM_INLINE_THRESHOLD, OR the callee has exactly one call
// site in the whole module (always-inline single-use). After inlining, an
// internal callee left with zero remaining call sites is handed to globaldce
// (we do not delete here; §6.10 owns removal).
//
// Assumption fidelity (docs/06 §5.4 / §10-I7, §13 §06-Q3): CMIR carries an
// assumption set only at function (and module) granularity — there is no
// per-region metadata in v1. The §06-Q3 fallback is to DOWNGRADE the spliced
// region to the INTERSECTION of caller+callee when the sets differ. In v1, where
// flags (nsw/nuw/inbounds/exact/fast-math) are baked onto individual
// instructions and the verifier (§11.6) rejects an nsw/nuw whose governing
// STRICT_OVERFLOW is not active for the function, the *strongest* sound
// realization of that fallback is: when caller and callee effective sets differ,
// DECLINE the inline entirely (never create heterogeneous code under a single
// function-level set). When the sets are equal, the spliced code trivially keeps
// its assumptions. This is conservative (it inlines less) but never miscompiles
// and never produces IR the verifier would reject — the milestone's
// CORRECTNESS-FIRST mandate. A precise per-region representation (Q3 option a/b)
// can later relax this without touching the cost model.
//
// Bottom-up, deterministic traversal (functions in module order; calls in IR
// order). Recursion is declined (callee == caller).
#include <string.h>
#include <stdlib.h>   // getenv (autotuning knob, see inline_threshold)

#include "cm_analysis.h"
#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_opt_cfg.h"
#include "cm_pass.h"
#include "cm_passes.h"
#include "cm_pgo.h"   // PGO USE consumer 2: hot-call-site inline bias (X7)

#define CM_INLINE_THRESHOLD 16u    // callee body inst count ceiling (fixed v1)

// -Omax autotuning knob (docs/PLAN-optimization-dominance.md, "offline tier").
// The inline cost ceiling is the default CM_INLINE_THRESHOLD unless the
// environment overrides it via CM_INLINE_THRESHOLD=N (read ONCE, cached). When
// the env var is ABSENT the value is exactly CM_INLINE_THRESHOLD, so codegen is
// bit-identical to today and self-host is unaffected. This makes the knob
// runtime-searchable by the autotuner (tests/bench/autotune.sh) without changing
// any default -O behavior. Idiom mirrors CM_ARENA_MAX_MB in cm_arena.c.
static uint32_t inline_threshold(void) {
    static uint32_t cached = 0;          // 0 = not yet computed
    if (cached == 0) {
        cached = CM_INLINE_THRESHOLD;
        const char *e = getenv("CM_INLINE_THRESHOLD");
        if (e && *e) {
            unsigned long v = 0; bool any = false;
            for (const char *p = e; *p >= '0' && *p <= '9'; p++) {
                v = v*10 + (unsigned long)(*p - '0'); any = true;
            }
            if (any) cached = (v > 0xffffffffUL) ? 0xffffffffu : (uint32_t)v;
        }
    }
    return cached;
}

// A small ordered value map (callee value -> cloned caller value). Linear scan;
// deterministic; sized to the callee value count upper bound.
typedef struct { const cm_value *from; const cm_value *to; } vmap_ent;
typedef struct { vmap_ent *e; uint32_t n; uint32_t cap; } vmap;

static void vmap_put(vmap *m, const cm_value *from, const cm_value *to) {
    for (uint32_t i = 0; i < m->n; i++)
        if (m->e[i].from == from) { m->e[i].to = to; return; }
    // cap is sized by the caller for the upper bound; never overflow.
    m->e[m->n].from = from; m->e[m->n].to = to; m->n++;
}
static const cm_value *vmap_get(const vmap *m, const cm_value *from) {
    for (uint32_t i = 0; i < m->n; i++) if (m->e[i].from == from) return m->e[i].to;
    return from;   // constants/globals/unmapped pass through unchanged
}

// Count instructions in a function body.
static uint32_t func_inst_count(const cm_func *f) {
    uint32_t n = 0;
    for (uint32_t bi = 0; bi < f->nblocks; bi++)
        for (const cm_inst *i = f->blocks[bi]->first; i; i = i->next) n++;
    return n;
}

// Resolve a CALL's callee operand to a concrete internal definition we can
// inline, or null. operand[0] of a CALL is the callee value (a GLOBAL ref).
static cm_func *call_target(const cm_module *m, const cm_inst *call) {
    if (call->num_operands == 0) return nullptr;
    const cm_value *callee = call->operands[0];
    if (cm_value_kind(callee) != CM_VAL_GLOBAL) return nullptr;
    // GLOBAL value -> match by symbol name against module functions.
    const char *name = callee->name;
    if (!name) return nullptr;
    for (cm_func *f = m->funcs; f; f = f->next)
        if (f->is_definition && f->name && strcmp(f->name, name) == 0) return f;
    return nullptr;
}

// Is `callee` a single straight-line block ending in ret (our inlinable shape)?
// Sets *retval to the returned value (null for void). Declines phis / multiple
// blocks / variadic / control flow.
static bool inlinable_shape(const cm_func *callee, const cm_value **retval) {
    if (callee->nblocks != 1) return false;
    if (callee->type->kind == CM_TY_FUNC && callee->type->u.fn.variadic) return false;
    cm_block *b = callee->blocks[0];
    for (cm_inst *i = b->first; i; i = i->next) {
        if (i->op == CM_OP_PHI) return false;
        if (cm_opcode_is_terminator(i->op)) {
            if (i->op != CM_OP_RET) return false;     // no br/condbr/switch/unreachable
            *retval = (i->num_operands == 1) ? i->operands[0] : nullptr;
            if (i->next) return false;                // ret must end the block
            return true;
        }
        // Disallow nested calls (bottom-up: inline them first on a later pass
        // iteration) and allocas (their x.alloca_.count operand + stack-lifetime
        // semantics need dedicated handling deferred past v1).
        if (i->op == CM_OP_CALL || i->op == CM_OP_ALLOCA) return false;
    }
    return false;   // no terminator (malformed; verifier would have caught)
}

// Count call sites of `target` across the whole module (for single-use rule).
static uint32_t count_call_sites(const cm_module *m, const cm_func *target) {
    uint32_t n = 0;
    for (cm_func *f = m->funcs; f; f = f->next) {
        if (!f->is_definition) continue;
        for (uint32_t bi = 0; bi < f->nblocks; bi++)
            for (cm_inst *i = f->blocks[bi]->first; i; i = i->next)
                if (i->op == CM_OP_CALL && call_target(m, i) == target) n++;
    }
    return n;
}

// Clone one callee instruction into the caller, appended before `before` in the
// caller block, remapping operands via `vm`. Returns the cloned inst (its result
// is registered in the map by the caller).
static cm_inst *clone_inst(cm_func *caller, const cm_inst *src, vmap *vm,
                           cm_inst *before) {
    cm_arena *a = caller->module->arena;
    cm_inst *ni = CM_ARENA_NEW(a, cm_inst);
    *ni = *src;                       // copy opcode/flags/payload (x union)
    ni->parent = nullptr; ni->prev = ni->next = nullptr; ni->result = nullptr;

    if (src->num_operands) {
        ni->operands = CM_ARENA_NEW_N(a, const cm_value *, src->num_operands);
        for (uint32_t o = 0; o < src->num_operands; o++)
            ni->operands[o] = vmap_get(vm, src->operands[o]);
        ni->num_operands = src->num_operands;
    } else {
        ni->operands = nullptr; ni->num_operands = 0;
    }

    if (src->result) {
        cm_value *r = CM_ARENA_NEW(a, cm_value);
        *r = (cm_value){ .kind = CM_VAL_INST, .type = src->result->type,
                         .id = caller->next_value_id++, .name = nullptr,
                         .loc = src->result->loc };
        r->u.inst = ni;
        ni->result = r;
    }
    cm_optcfg_move_before(ni, before);   // splice into caller (sets parent/links)
    // (clone_inst's ni starts detached; move_before tolerates a null parent.)
    return ni;
}

// Rewrite every use of `from` to `to` across caller `f` (operands + phi edges).
static void replace_all_uses(cm_func *f, const cm_value *from, const cm_value *to) {
    if (from == to) return;
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_block *b = f->blocks[bi];
        for (cm_inst *i = b->first; i; i = i->next) {
            for (uint32_t o = 0; o < i->num_operands; o++)
                if (i->operands[o] == from) i->operands[o] = to;
            if (i->op == CM_OP_PHI)
                for (uint32_t e = 0; e < i->x.phi.nedges; e++)
                    if (i->x.phi.edges[e].value == from)
                        ((cm_phi_edge *)i->x.phi.edges)[e].value = to;
        }
    }
}

// Inline `callee` (proven single-block, single-ret) at call site `call` in
// caller `f`. The call is removed; the body is cloned in front of it. Because
// the callee has no control flow, no caller block splitting is needed.
static void do_inline(cm_func *f, cm_inst *call, cm_func *callee,
                      const cm_value *callee_ret) {
    cm_block *cb = callee->blocks[0];

    // Value map sized for args + every callee instruction result.
    uint32_t cap = callee->nparams + func_inst_count(callee) + 1u;
    vmap vm = { .e = CM_ARENA_NEW_N(f->module->arena, vmap_ent, cap),
                .n = 0, .cap = cap };
    // map callee params -> actual call arguments (operand[1..]).
    for (uint32_t p = 0; p < callee->nparams; p++) {
        const cm_value *actual = (1u + p < call->num_operands)
                                     ? call->operands[1u + p] : nullptr;
        if (actual) vmap_put(&vm, callee->params[p], actual);
    }

    // Clone every non-terminator callee instruction in order, just before the
    // call, remapping operands; register each result in the map.
    const cm_value *mapped_ret = callee_ret;
    for (cm_inst *i = cb->first; i; i = i->next) {
        if (i->op == CM_OP_RET) break;
        cm_inst *ni = clone_inst(f, i, &vm, call);
        if (i->result && ni->result) vmap_put(&vm, i->result, ni->result);
    }
    if (callee_ret) mapped_ret = vmap_get(&vm, callee_ret);

    // Replace the call's result with the (mapped) returned value, then unlink.
    if (call->result && mapped_ret)
        replace_all_uses(f, call->result, mapped_ret);
    // unlink the call from its block
    cm_block *b = call->parent;
    if (call->prev) call->prev->next = call->next; else b->first = call->next;
    if (call->next) call->next->prev = call->prev; else b->last = call->prev;
}

cm_pass_result cm_pass_inline_run(cm_pass_ctx *ctx, cm_module *m) {
    (void)cm_pm_get_module_analysis(ctx, CM_AN_CALLGRAPH, m);  // declared dep (§7)
    bool changed = false;

    for (cm_func *f = m->funcs; f; f = f->next) {
        if (!f->is_definition) continue;
        // PGO USE (X7): a HOT caller (its profile entry count is a large fraction
        // of the busiest function — recorded as f->hot by cm_pgo_apply BEFORE the
        // pipeline, so it is stable across the block renumbering earlier passes
        // do) earns a higher effective inline threshold: we inline larger callees
        // into hot code, exactly the gcc/clang PGO win. f->hot is false in the
        // default (no CM_PGO_USE) path, so behavior is unchanged.
        bool caller_hot = f->hot;
        // Walk caller blocks/insts in IR order; collect-then-apply to avoid
        // mutating the list we are iterating.
        for (uint32_t bi = 0; bi < f->nblocks; bi++) {
            cm_block *b = f->blocks[bi];
            bool block_hot = caller_hot;
            cm_inst *i = b->first;
            while (i) {
                cm_inst *next = i->next;
                if (i->op == CM_OP_CALL) {
                    cm_func *callee = call_target(m, i);
                    const cm_value *cret = nullptr;
                    if (callee && callee != f &&            // no self-recursion
                        !callee->noinline &&                 // slice 3b: respect noinline
                        callee->linkage == CM_LINK_INTERNAL &&
                        // §06-Q3 / I7: only inline when the effective assumption
                        // sets match, so the single function-level set stays
                        // sound for the spliced code (see file header).
                        cm_ub_set_eq(cm_func_assumptions(f),
                                     cm_func_assumptions(callee)) &&
                        inlinable_shape(callee, &cret)) {
                        uint32_t bodyn = func_inst_count(callee);
                        uint32_t sites = count_call_sites(m, callee);
                        // slice 3b: always_inline bypasses the cost gate (still
                        // limited to the v1 inlinable shape — non-inlinable shapes
                        // are left to later passes rather than erroring, so valid
                        // kernel code never fails to compile).
                        // Hot call sites get a higher effective ceiling (PGO
                        // bias): default 16, hot 4x. Cold-only blocks keep the
                        // baseline. The bump only ever ENABLES more inlining of a
                        // sound shape, never changes correctness.
                        uint32_t eff_thresh = inline_threshold();
                        if (block_hot) eff_thresh *= 4u;
                        bool profitable = callee->always_inline ||
                                          (bodyn <= eff_thresh) ||
                                          (sites == 1u);
                        if (profitable) {
                            do_inline(f, i, callee, cret);
                            changed = true;
                        }
                    }
                }
                i = next;
            }
        }
    }

    if (!changed) return cm_unchanged();
    // Inlining rewrites caller bodies (new instructions, removed calls) but does
    // not, in this single-block shape, add or remove caller blocks — the CFG is
    // unchanged. Still, per §10-I5 be honest and invalidate everything the
    // spliced code may affect.
    return (cm_pass_result){ .changed = true, .preserved = CM_AN_NONE };
}
