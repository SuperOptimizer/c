// cm_simplifycfg.c — control-flow graph simplification (docs/06 §6.10).
//
// v1 does the correctness-critical, low-risk simplifications:
//   1. Fold a CONDBR whose condition is a constant i1 into an unconditional BR
//      to the taken target (also folds a SWITCH on a constant to the matching
//      case). This is the cleanup partner of sccp's value folding.
//   2. Prune stale phi edges: after (1) and after dead-block removal a phi may
//      carry an incoming edge from a block that no longer branches to it; such
//      edges are removed so phi arity matches the real predecessor set.
//   3. Remove blocks unreachable from entry, compacting f->blocks and dropping
//      any phi edges that referenced them.
// (Block straightening / merge of single-pred/single-succ chains is deferred to
// a later phase; v1 keeps the CFG mutation minimal and provably sound.)
//
// No UB assumptions (docs/06 §7: simplifycfg is assumption-free). When the CFG
// shape changes it invalidates CFG/DOM/LOOP (preserves nothing); a run that only
// prunes a phi edge without changing reachability still reports the conservative
// "nothing preserved" because edges feed dominance/loop structure.
//
// Determinism: blocks are visited in layout order; reachability is a worklist
// seeded from entry in successor (terminator-operand) order; f->blocks is
// compacted preserving relative order.
#include "cm_passes.h"

#include <string.h>

#include "cm_apint.h"
#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_irbuilder.h"
#include "cm_opt_internal.h"

// True if block `from` has `to` as a CFG successor (per its terminator).
static bool branches_to(const cm_block *from, const cm_block *to) {
    const cm_inst *t = cm_block_terminator(from);
    if (!t) return false;
    switch (t->op) {
        case CM_OP_BR: return t->x.br.dest == to;
        case CM_OP_CONDBR: return t->x.condbr.t == to || t->x.condbr.f == to;
        case CM_OP_SWITCH:
            if (t->x.sw.default_dest == to) return true;
            for (uint32_t c = 0; c < t->x.sw.ncases; c++)
                if (t->x.sw.cases[c].dest == to) return true;
            return false;
        default: return false;
    }
}

// 1. Fold constant conditional terminators. Returns true if anything changed.
static bool fold_const_branches(cm_func *f, cm_builder *bld) {
    bool changed = false;
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_block *b = f->blocks[bi];
        cm_inst *t = cm_block_terminator(b);
        if (!t) continue;
        if (t->op == CM_OP_CONDBR) {
            const cm_value *cond = t->operands[0];
            if (cond->kind != CM_VAL_CONST_INT) continue;
            cm_block *dest = cm_apint_is_zero(cond->u.cint) ? t->x.condbr.f
                                                            : t->x.condbr.t;
            cm_opt_inst_unlink(t);
            cm_builder_set_insert(bld, b);
            cm_build_br(bld, dest);
            changed = true;
        } else if (t->op == CM_OP_SWITCH) {
            const cm_value *v = t->operands[0];
            if (v->kind != CM_VAL_CONST_INT) continue;
            cm_block *dest = t->x.sw.default_dest;
            for (uint32_t c = 0; c < t->x.sw.ncases; c++)
                if (t->x.sw.cases[c].cval->kind == CM_VAL_CONST_INT &&
                    cm_apint_eq(t->x.sw.cases[c].cval->u.cint, v->u.cint)) {
                    dest = t->x.sw.cases[c].dest; break;
                }
            cm_opt_inst_unlink(t);
            cm_builder_set_insert(bld, b);
            cm_build_br(bld, dest);
            changed = true;
        }
    }
    return changed;
}

// 2. Prune phi edges whose pred no longer (or never) branches to the phi's
// block. Returns true if any edge was removed.
static bool prune_phi_edges(cm_func *f) {
    bool changed = false;
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_block *b = f->blocks[bi];
        for (cm_inst *i = b->first; i && i->op == CM_OP_PHI; i = i->next) {
            cm_phi_edge *edges = (cm_phi_edge *)i->x.phi.edges;
            uint32_t w = 0;
            for (uint32_t e = 0; e < i->x.phi.nedges; e++) {
                cm_block *pred = edges[e].pred;
                if (pred && pred->parent == f && branches_to(pred, b)) {
                    if (w != e) { edges[w] = edges[e]; i->operands[w] = i->operands[e]; }
                    w++;
                } else {
                    changed = true;   // dropped a stale edge
                }
            }
            i->x.phi.nedges = w;
            i->num_operands = w;
        }
    }
    return changed;
}

// 3. Remove blocks unreachable from entry. Returns true if any block removed.
static bool remove_unreachable(cm_func *f, cm_arena *a) {
    uint32_t n = f->nblocks;
    if (n == 0) return false;
    bool *reach = CM_ARENA_NEW_N(a, bool, n);
    memset(reach, 0, (size_t)n * sizeof(bool));

    // index map block-ptr -> layout index via linear scan helper.
    // Worklist of layout indices, seeded from entry (index 0).
    uint32_t *stack = CM_ARENA_NEW_N(a, uint32_t, n);
    uint32_t sp = 0;
    reach[0] = true; stack[sp++] = 0;
    while (sp > 0) {
        uint32_t bi = stack[--sp];
        cm_block *b = f->blocks[bi];
        const cm_inst *t = cm_block_terminator(b);
        if (!t) continue;
        cm_block *succs[2];
        uint32_t ns = 0; bool sw = false;
        switch (t->op) {
            case CM_OP_BR: succs[ns++] = t->x.br.dest; break;
            case CM_OP_CONDBR: succs[ns++] = t->x.condbr.t; succs[ns++] = t->x.condbr.f; break;
            case CM_OP_SWITCH: sw = true; break;
            default: break;
        }
        for (uint32_t si = 0; si < ns; si++) {
            for (uint32_t k = 0; k < n; k++)
                if (f->blocks[k] == succs[si]) { if (!reach[k]) { reach[k] = true; stack[sp++] = k; } break; }
        }
        if (sw) {
            cm_block *d = t->x.sw.default_dest;
            for (uint32_t k = 0; k < n; k++)
                if (f->blocks[k] == d) { if (!reach[k]) { reach[k] = true; stack[sp++] = k; } break; }
            for (uint32_t c = 0; c < t->x.sw.ncases; c++) {
                cm_block *cd = t->x.sw.cases[c].dest;
                for (uint32_t k = 0; k < n; k++)
                    if (f->blocks[k] == cd) { if (!reach[k]) { reach[k] = true; stack[sp++] = k; } break; }
            }
        }
    }

    bool removed = false;
    for (uint32_t k = 0; k < n; k++) if (!reach[k]) { removed = true; break; }
    if (!removed) return false;

    // Drop phi edges in surviving blocks that reference removed blocks.
    for (uint32_t k = 0; k < n; k++) {
        if (!reach[k]) continue;
        cm_block *b = f->blocks[k];
        for (cm_inst *i = b->first; i && i->op == CM_OP_PHI; i = i->next) {
            cm_phi_edge *edges = (cm_phi_edge *)i->x.phi.edges;
            uint32_t w = 0;
            for (uint32_t e = 0; e < i->x.phi.nedges; e++) {
                cm_block *pred = edges[e].pred;
                bool pred_live = false;
                for (uint32_t j = 0; j < n; j++)
                    if (f->blocks[j] == pred) { pred_live = reach[j]; break; }
                if (pred_live) {
                    if (w != e) { edges[w] = edges[e]; i->operands[w] = i->operands[e]; }
                    w++;
                }
            }
            i->x.phi.nedges = w;
            i->num_operands = w;
        }
    }

    // Compact f->blocks, preserving relative order; detach removed blocks.
    uint32_t w = 0;
    for (uint32_t k = 0; k < n; k++) {
        if (reach[k]) { f->blocks[w++] = f->blocks[k]; }
        else { f->blocks[k]->parent = nullptr; }   // detach (arena memory kept)
    }
    f->nblocks = w;
    return true;
}

cm_pass_result cm_pass_simplifycfg_run(cm_pass_ctx *ctx, cm_func *f) {
    if (f->nblocks == 0 || !f->is_definition) return cm_unchanged();
    cm_arena *a = ctx->arena;
    cm_builder *bld = cm_builder_new(f);

    bool folded = fold_const_branches(f, bld);
    bool pruned = prune_phi_edges(f);
    bool removed = remove_unreachable(f, a);
    // A removal can strand more phi edges; prune once more for a clean result.
    if (removed) (void)prune_phi_edges(f);

    bool changed = folded || pruned || removed;
    if (!changed) return cm_unchanged();
    // Any of these alter the CFG / pred structure -> invalidate CFG/DOM/LOOP.
    return (cm_pass_result){ .changed = true, .preserved = CM_AN_NONE };
}
