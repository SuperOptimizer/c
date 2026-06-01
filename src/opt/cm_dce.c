// cm_dce.c — dead code elimination (docs/06 §6.3).
//
// Mark-and-sweep over SSA values. Seed the live set with every instruction that
// has an observable side effect (stores, calls, volatile, terminators, allocas
// — anything cm_opt_inst_has_side_effects flags) plus all terminators. Then
// propagate liveness backward over operands (and phi incoming values) to a
// fixpoint, using a deterministic reverse-RPO worklist seed. Finally sweep:
// any instruction whose result is dead AND that has no side effect is removed.
//
// UB policy (docs/06 §6.3): pure DCE of side-effect-free dead values is
// UNCONDITIONAL. Deleting a side-effect-free *infinite loop* requires
// CM_UB_INFINITE_LOOPS_UB; this pass never removes blocks or control flow, so
// it cannot delete a loop — that gated transform lives in adce/simplifycfg.
// Thus cm_dce needs no assumption flag.
//
// Determinism: liveness is a per-instruction boolean; the seed walk and sweep
// both iterate blocks in layout order and instructions in list order.
#include "cm_passes.h"

#include <string.h>

#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_opt_internal.h"

// Mark `v`'s defining instruction live and, if newly live, push it for operand
// propagation. `nids` bounds the live[] index space.
static void mark_value(const cm_value *v, bool *live, cm_inst **stack,
                       uint32_t *sp, uint32_t nids) {
    if (!v || v->kind != CM_VAL_INST || !v->u.inst) return;
    cm_inst *d = v->u.inst;
    if (!d->parent || !d->result) return;
    uint32_t id = d->result->id;
    if (id >= nids || live[id]) return;
    live[id] = true;
    stack[(*sp)++] = d;
}

cm_pass_result cm_pass_dce_run(cm_pass_ctx *ctx, cm_func *f) {
    if (f->nblocks == 0 || !f->is_definition) return cm_unchanged();
    cm_arena *a = ctx->arena;
    (void)ctx;

    // live[] indexed by SSA value id (dense within a function). Size to the id
    // high-water mark.
    uint32_t nids = f->next_value_id;
    bool *live = CM_ARENA_NEW_N(a, bool, nids ? nids : 1);
    memset(live, 0, (size_t)(nids ? nids : 1) * sizeof(bool));

    // Worklist of live instructions to propagate from. Upper bound: every inst.
    uint32_t ninsts = 0;
    for (uint32_t bi = 0; bi < f->nblocks; bi++)
        for (cm_inst *i = f->blocks[bi]->first; i; i = i->next) ninsts++;
    cm_inst **stack = CM_ARENA_NEW_N(a, cm_inst *, ninsts ? ninsts : 1);
    uint32_t sp = 0;

    // Seed: side-effecting instructions (incl. all terminators) are roots. A
    // root with a result also marks its result live.
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        for (cm_inst *i = f->blocks[bi]->first; i; i = i->next) {
            if (cm_opt_inst_has_side_effects(i)) {
                if (i->result) {
                    uint32_t id = i->result->id;
                    if (id < nids && !live[id]) { live[id] = true; }
                }
                stack[sp++] = i;
            }
        }
    }

    // Propagate liveness backward over operands + phi edges.
    while (sp > 0) {
        cm_inst *i = stack[--sp];
        for (uint32_t o = 0; o < i->num_operands; o++)
            mark_value(i->operands[o], live, stack, &sp, nids);
        if (i->op == CM_OP_PHI)
            for (uint32_t e = 0; e < i->x.phi.nedges; e++)
                mark_value(i->x.phi.edges[e].value, live, stack, &sp, nids);
    }

    // Sweep: remove instructions whose result is dead and which have no side
    // effect. Iterate in layout/list order; a removed value never feeds a live
    // one (liveness already converged), so a single pass suffices.
    bool changed = false;
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_block *b = f->blocks[bi];
        for (cm_inst *i = b->first; i; ) {
            cm_inst *next = i->next;
            if (i->result && !cm_opt_inst_has_side_effects(i)) {
                uint32_t id = i->result->id;
                bool is_live = (id < nids) && live[id];
                if (!is_live) {
                    cm_opt_inst_unlink(i);
                    changed = true;
                }
            }
            i = next;
        }
    }

    if (!changed) return cm_unchanged();
    // No blocks removed -> CFG/DOM/LOOP all still valid (docs/06 §7: "preserves
    // DOM/LOOP if no block removed"). We never remove blocks, so preserve all.
    return (cm_pass_result){ .changed = true, .preserved = CM_AN_ALL };
}
