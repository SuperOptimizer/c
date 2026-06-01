// cm_mem2reg.c — SSA construction / promotion (docs/06 §6.1).
//
// Promotes alloca-backed scalar locals — those whose every user is a direct
// load or store with the alloca as the *pointer* operand (no escape, no GEP) —
// into SSA values, inserting phi nodes at iterated dominance frontiers (classic
// Cytron et al.) and renaming via a stack-based dominator-tree preorder walk.
//
// THIS is the first pass that creates phis in the toolchain; correctness is
// load-bearing for everything downstream. Always sound: no UB assumption.
//
// Determinism (docs/06 §4.8, §10-I4): allocas are processed in definition
// order; phi insertion worklists are block-id ordered; the rename walk visits
// dominator-tree children in ascending block-id order. No hash/pointer order.
#include "cm_passes.h"

#include <string.h>

#include "cm_analysis.h"
#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_opt_internal.h"

// ===========================================================================
// Promotability scan.
//
// An alloca is promotable iff:
//   * it is a plain scalar alloca (no dynamic element count),
//   * its element type is a first-class scalar (int / float / pointer) — we
//     only promote loadable/storable scalars in v1,
//   * every use of the alloca result value is either a LOAD with the alloca as
//     operand[0] (the pointer), or a STORE with the alloca as operand[1] (the
//     pointer) and NOT as operand[0] (storing the address would escape it),
//   * all those loads/stores are non-volatile and access the alloca's type.
// ===========================================================================

static bool ty_is_scalar(const cm_type *t) {
    return t && (t->kind == CM_TY_INT || t->kind == CM_TY_FLOAT ||
                 t->kind == CM_TY_PTR);
}

// Does any instruction in `f` use `v` in a way other than as the pointer of a
// direct load/store? If so the alloca escapes and is not promotable.
static bool alloca_is_promotable(const cm_func *f, const cm_value *slot,
                                 const cm_type *obj_ty) {
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        const cm_block *b = f->blocks[bi];
        for (const cm_inst *i = b->first; i; i = i->next) {
            for (uint32_t o = 0; o < i->num_operands; o++) {
                if (i->operands[o] != slot) continue;
                if (i->op == CM_OP_LOAD && o == 0) {
                    if (i->flags & CM_FLAG_VOLATILE) return false;
                    if (i->x.mem.ty != obj_ty) return false;   // type-punned access
                    continue;
                }
                if (i->op == CM_OP_STORE && o == 1) {
                    if (i->flags & CM_FLAG_VOLATILE) return false;
                    if (i->x.mem.ty != obj_ty) return false;
                    continue;
                }
                // Any other use (stored value operand, gep base, call arg,
                // compare, phi, ...) escapes the address: not promotable.
                return false;
            }
        }
    }
    return true;
}

// ===========================================================================
// Dominance frontier from idom (Cooper/Harvey/Kennedy DF formulation). For
// every block b with >= 2 predecessors, walk each pred p up the idom chain
// toward idom(b), adding b to DF(runner) until runner == idom(b).
// ===========================================================================
typedef struct {
    uint32_t **df;     // df[bid] = array of frontier block ids
    uint32_t  *df_n;
    uint32_t  *df_cap;
    uint32_t   nblocks;
} df_info;

static void df_add(df_info *dfi, cm_arena *a, uint32_t bid, uint32_t f) {
    for (uint32_t i = 0; i < dfi->df_n[bid]; i++)
        if (dfi->df[bid][i] == f) return;   // dedup
    if (dfi->df_n[bid] == dfi->df_cap[bid]) {
        uint32_t nc = dfi->df_cap[bid] ? dfi->df_cap[bid] * 2 : 4;
        uint32_t *na = CM_ARENA_NEW_N(a, uint32_t, nc);
        if (dfi->df_n[bid]) memcpy(na, dfi->df[bid], dfi->df_n[bid] * sizeof(uint32_t));
        dfi->df[bid] = na;
        dfi->df_cap[bid] = nc;
    }
    dfi->df[bid][dfi->df_n[bid]++] = f;
}

// Build predecessor lists (id-indexed) from terminators, deterministically.
static void build_preds(const cm_func *f, cm_arena *a, uint32_t maxid,
                        uint32_t ***preds_out, uint32_t **npred_out) {
    uint32_t *npred = CM_ARENA_NEW_N(a, uint32_t, maxid);
    memset(npred, 0, (size_t)maxid * sizeof(uint32_t));
    // Count.
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        const cm_inst *t = cm_block_terminator(f->blocks[bi]);
        if (!t) continue;
        switch (t->op) {
            case CM_OP_BR: npred[t->x.br.dest->id]++; break;
            case CM_OP_CONDBR: npred[t->x.condbr.t->id]++; npred[t->x.condbr.f->id]++; break;
            case CM_OP_SWITCH:
                npred[t->x.sw.default_dest->id]++;
                for (uint32_t c = 0; c < t->x.sw.ncases; c++) npred[t->x.sw.cases[c].dest->id]++;
                break;
            default: break;
        }
    }
    uint32_t **preds = CM_ARENA_NEW_N(a, uint32_t *, maxid);
    uint32_t *fill = CM_ARENA_NEW_N(a, uint32_t, maxid);
    memset(fill, 0, (size_t)maxid * sizeof(uint32_t));
    for (uint32_t i = 0; i < maxid; i++)
        preds[i] = npred[i] ? CM_ARENA_NEW_N(a, uint32_t, npred[i]) : nullptr;
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_block *b = f->blocks[bi];
        const cm_inst *t = cm_block_terminator(b);
        if (!t) continue;
        switch (t->op) {
            case CM_OP_BR: preds[t->x.br.dest->id][fill[t->x.br.dest->id]++] = b->id; break;
            case CM_OP_CONDBR:
                preds[t->x.condbr.t->id][fill[t->x.condbr.t->id]++] = b->id;
                preds[t->x.condbr.f->id][fill[t->x.condbr.f->id]++] = b->id;
                break;
            case CM_OP_SWITCH:
                preds[t->x.sw.default_dest->id][fill[t->x.sw.default_dest->id]++] = b->id;
                for (uint32_t c = 0; c < t->x.sw.ncases; c++)
                    preds[t->x.sw.cases[c].dest->id][fill[t->x.sw.cases[c].dest->id]++] = b->id;
                break;
            default: break;
        }
    }
    *preds_out = preds;
    *npred_out = npred;
}

static void compute_df(const cm_domtree *dt, cm_arena *a, df_info *dfi,
                       uint32_t **preds, const uint32_t *npred) {
    uint32_t n = dt->nblocks;
    dfi->nblocks = n;
    dfi->df     = CM_ARENA_NEW_N(a, uint32_t *, n ? n : 1);
    dfi->df_n   = CM_ARENA_NEW_N(a, uint32_t, n ? n : 1);
    dfi->df_cap = CM_ARENA_NEW_N(a, uint32_t, n ? n : 1);
    for (uint32_t i = 0; i < n; i++) { dfi->df[i] = nullptr; dfi->df_n[i] = 0; dfi->df_cap[i] = 0; }

    for (uint32_t b = 0; b < n; b++) {
        if (dt->rpo[b] == CM_DOM_NONE) continue;   // unreachable
        if (npred[b] < 2) continue;
        uint32_t ib = dt->idom[b];
        for (uint32_t pi = 0; pi < npred[b]; pi++) {
            uint32_t runner = preds[b][pi];
            if (dt->rpo[runner] == CM_DOM_NONE) continue;
            while (runner != ib && runner != CM_DOM_NONE) {
                df_add(dfi, a, runner, b);
                runner = dt->idom[runner];
            }
        }
    }
}

// ===========================================================================
// Per-alloca promotion bookkeeping.
// ===========================================================================
typedef struct {
    const cm_value *slot;     // alloca result value
    const cm_type  *obj_ty;   // element type
    uint32_t        align;
    cm_inst        *def;      // the alloca instruction (to delete at the end)
} prom_alloca;

// A placed phi: its instruction, the block, and which alloca it merges.
typedef struct {
    cm_inst  *phi;
    uint32_t  alloca_idx;
} placed_phi;

// Construct a phi instruction for `obj_ty` with `npreds` incoming slots, all
// initially undef-from-pred (we fill the real values during rename). The phi is
// inserted at the front of `b` (after any existing phis). Operand[] and
// x.phi.edges[] are kept in sync (the verifier reads operands for SSA, the
// printer reads edges).
static cm_inst *make_phi(cm_func *f, cm_block *b, const cm_type *obj_ty,
                         uint32_t *preds, uint32_t npreds, cm_block **by_id) {
    cm_arena *a = f->module->arena;
    cm_module *m = f->module;
    const cm_value *u = cm_undef(m, obj_ty);

    cm_inst *i = CM_ARENA_NEW(a, cm_inst);
    *i = (cm_inst){ .op = CM_OP_PHI, .loc = CM_LOC_NONE };
    i->operands = CM_ARENA_NEW_N(a, const cm_value *, npreds ? npreds : 1);
    cm_phi_edge *edges = CM_ARENA_NEW_N(a, cm_phi_edge, npreds ? npreds : 1);
    for (uint32_t e = 0; e < npreds; e++) {
        i->operands[e] = u;
        edges[e] = (cm_phi_edge){ .value = u, .pred = by_id[preds[e]] };
    }
    i->num_operands = npreds;
    i->x.phi.edges = edges;
    i->x.phi.nedges = npreds;

    cm_value *r = CM_ARENA_NEW(a, cm_value);
    *r = (cm_value){ .kind = CM_VAL_INST, .type = obj_ty, .loc = CM_LOC_NONE };
    r->u.inst = i;
    r->id = f->next_value_id++;
    i->result = r;

    cm_opt_insert_after_phis(b, i);
    return i;
}

// ===========================================================================
// Rename: dominator-tree preorder walk maintaining a current value per alloca.
//
// We use an explicit stack of frames. Each block: when first entered, walk its
// instructions: a STORE to a promoted slot updates the current value and is
// removed; a LOAD reads the current value (RAUW) and is removed; a placed phi
// for slot k becomes the current value of k for this block. At block exit, fix
// up the appropriate phi edge in each CFG successor. We restore the per-alloca
// current values to their pre-block state when popping (save/restore stack).
// ===========================================================================

typedef struct {
    uint32_t bid;
    uint32_t child_i;       // next dom-tree child to visit
    const cm_value **saved; // saved current-values to restore on pop (per alloca)
} rename_frame;

// Fix up the phi edges in `succ` whose pred == from_id, setting the incoming
// value to the renamer's current value for that alloca.
static void fixup_succ_phis(cm_block *succ, uint32_t from_id, cm_inst ***blk_phi,
                            const cm_value **cur, uint32_t nprom) {
    for (uint32_t k = 0; k < nprom; k++) {
        cm_inst *phi = blk_phi[succ->id][k];
        if (!phi) continue;
        cm_phi_edge *edges = (cm_phi_edge *)phi->x.phi.edges;
        for (uint32_t e = 0; e < phi->x.phi.nedges; e++) {
            if (edges[e].pred && edges[e].pred->id == from_id) {
                edges[e].value = cur[k];
                phi->operands[e] = cur[k];
            }
        }
    }
}

cm_pass_result cm_pass_mem2reg_run(cm_pass_ctx *ctx, cm_func *f) {
    if (f->nblocks == 0 || !f->is_definition) return cm_unchanged();
    cm_arena *a = ctx->arena;

    // ---- 1. collect promotable allocas in definition order ----
    // Allocas live in the entry block conventionally, but scan all blocks to be
    // safe; definition order == block layout order then intra-block order.
    uint32_t cap = 8, nprom = 0;
    prom_alloca *prom = CM_ARENA_NEW_N(a, prom_alloca, cap);
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_block *b = f->blocks[bi];
        for (cm_inst *i = b->first; i; i = i->next) {
            if (i->op != CM_OP_ALLOCA || !i->result) continue;
            if (i->x.alloca_.count) continue;                 // dynamic size
            const cm_type *obj = i->x.alloca_.elt;
            if (!ty_is_scalar(obj)) continue;
            if (!alloca_is_promotable(f, i->result, obj)) continue;
            if (nprom == cap) {
                uint32_t nc = cap * 2;
                prom_alloca *np = CM_ARENA_NEW_N(a, prom_alloca, nc);
                memcpy(np, prom, nprom * sizeof(prom_alloca));
                prom = np; cap = nc;
            }
            prom[nprom++] = (prom_alloca){ .slot = i->result, .obj_ty = obj,
                                           .align = i->x.alloca_.align, .def = i };
        }
    }
    if (nprom == 0) return cm_unchanged();

    // ---- 2. dominator tree + dominance frontier + preds ----
    const cm_domtree *dt = cm_pm_domtree(ctx, f);
    uint32_t maxid = dt->nblocks;
    cm_block **by_id = CM_ARENA_NEW_N(a, cm_block *, maxid ? maxid : 1);
    memset(by_id, 0, (size_t)(maxid ? maxid : 1) * sizeof(cm_block *));
    for (uint32_t i = 0; i < f->nblocks; i++) by_id[f->blocks[i]->id] = f->blocks[i];

    uint32_t **preds; uint32_t *npred;
    build_preds(f, a, maxid, &preds, &npred);

    df_info dfi;
    compute_df(dt, a, &dfi, preds, npred);

    // ---- 3. phi placement: for each alloca, place phis at IDF of its store
    // blocks (worklist over defining blocks, block-id ordered). ----
    // Per-block, per-alloca phi instruction (sparse via a flat map).
    cm_inst ***blk_phi = CM_ARENA_NEW_N(a, cm_inst **, maxid ? maxid : 1);
    for (uint32_t b = 0; b < maxid; b++) {
        blk_phi[b] = CM_ARENA_NEW_N(a, cm_inst *, nprom);
        for (uint32_t k = 0; k < nprom; k++) blk_phi[b][k] = nullptr;
    }

    bool *has_def = CM_ARENA_NEW_N(a, bool, maxid ? maxid : 1);
    bool *on_wl   = CM_ARENA_NEW_N(a, bool, maxid ? maxid : 1);
    uint32_t *wl  = CM_ARENA_NEW_N(a, uint32_t, maxid ? maxid : 1);

    for (uint32_t k = 0; k < nprom; k++) {
        memset(has_def, 0, (size_t)maxid * sizeof(bool));
        memset(on_wl, 0, (size_t)maxid * sizeof(bool));
        uint32_t wn = 0;
        // defining blocks = blocks containing a store to this slot.
        for (uint32_t bi = 0; bi < f->nblocks; bi++) {
            cm_block *b = f->blocks[bi];
            for (cm_inst *i = b->first; i; i = i->next) {
                if (i->op == CM_OP_STORE && i->operands[1] == prom[k].slot) {
                    if (!has_def[b->id]) { has_def[b->id] = true; }
                    if (!on_wl[b->id]) { on_wl[b->id] = true; wl[wn++] = b->id; }
                }
            }
        }
        // IDF worklist.
        while (wn > 0) {
            uint32_t x = wl[--wn];
            on_wl[x] = false;
            for (uint32_t di = 0; di < dfi.df_n[x]; di++) {
                uint32_t y = dfi.df[x][di];
                if (blk_phi[y][k]) continue;                 // phi already placed
                if (dt->rpo[y] == CM_DOM_NONE) continue;     // unreachable
                cm_inst *phi = make_phi(f, by_id[y], prom[k].obj_ty,
                                        preds[y], npred[y], by_id);
                blk_phi[y][k] = phi;
                if (!on_wl[y]) { on_wl[y] = true; wl[wn++] = y; }
            }
        }
    }

    // ---- 4. rename via dominator-tree preorder walk ----
    // current value per alloca (initialized to undef: reading an uninitialized
    // scalar is UB; undef is the sound representative).
    const cm_value **cur = CM_ARENA_NEW_N(a, const cm_value *, nprom);
    for (uint32_t k = 0; k < nprom; k++) cur[k] = cm_undef(f->module, prom[k].obj_ty);

    // dom-tree children, by parent id, ascending child id (deterministic).
    uint32_t *nchild = CM_ARENA_NEW_N(a, uint32_t, maxid ? maxid : 1);
    memset(nchild, 0, (size_t)maxid * sizeof(uint32_t));
    uint32_t entry = f->blocks[0]->id;
    for (uint32_t b = 0; b < maxid; b++) {
        if (dt->rpo[b] == CM_DOM_NONE) continue;
        if (b == entry) continue;
        uint32_t p = dt->idom[b];
        if (p != CM_DOM_NONE && p != b) nchild[p]++;
    }
    uint32_t **child = CM_ARENA_NEW_N(a, uint32_t *, maxid ? maxid : 1);
    uint32_t *cfill = CM_ARENA_NEW_N(a, uint32_t, maxid ? maxid : 1);
    memset(cfill, 0, (size_t)maxid * sizeof(uint32_t));
    for (uint32_t b = 0; b < maxid; b++)
        child[b] = nchild[b] ? CM_ARENA_NEW_N(a, uint32_t, nchild[b]) : nullptr;
    // fill ascending by scanning b in ascending id (so child arrays are sorted).
    for (uint32_t b = 0; b < maxid; b++) {
        if (dt->rpo[b] == CM_DOM_NONE || b == entry) continue;
        uint32_t p = dt->idom[b];
        if (p != CM_DOM_NONE && p != b) child[p][cfill[p]++] = b;
    }

    // value-index map: slot value -> alloca index (linear scan; nprom small).
    // For each block, after computing the in-block current values, we fix up
    // successor phi edges. We rewrite loads/stores here.
    rename_frame *stack = CM_ARENA_NEW_N(a, rename_frame, maxid ? maxid : 1);
    uint32_t sp = 0;
    stack[sp].bid = entry;
    stack[sp].child_i = 0;
    stack[sp].saved = nullptr;   // entry frame: nothing to restore beneath
    sp++;

    // Helper macro-free: find alloca index for a slot value.
    // (kept inline below via small loop)

    // Process a block's body ONCE on first visit (when child_i == 0 and not yet
    // processed). Track processed to avoid reprocessing on the post-children pop.
    bool *processed = CM_ARENA_NEW_N(a, bool, maxid ? maxid : 1);
    memset(processed, 0, (size_t)maxid * sizeof(bool));

    while (sp > 0) {
        rename_frame *fr = &stack[sp - 1];
        uint32_t bid = fr->bid;
        cm_block *b = by_id[bid];

        if (!processed[bid]) {
            processed[bid] = true;
            // save current values for restore on pop.
            fr->saved = CM_ARENA_NEW_N(a, const cm_value *, nprom ? nprom : 1);
            for (uint32_t k = 0; k < nprom; k++) fr->saved[k] = cur[k];

            // 4a. placed phis define the new current value for their alloca.
            for (uint32_t k = 0; k < nprom; k++)
                if (blk_phi[bid][k]) cur[k] = blk_phi[bid][k]->result;

            // 4b. walk the body: stores update cur, loads RAUW, both removed.
            for (cm_inst *i = b->first; i; ) {
                cm_inst *next = i->next;
                if (i->op == CM_OP_STORE) {
                    const cm_value *p = i->operands[1];
                    for (uint32_t k = 0; k < nprom; k++) {
                        if (prom[k].slot == p) {
                            cur[k] = i->operands[0];
                            cm_opt_inst_unlink(i);
                            break;
                        }
                    }
                } else if (i->op == CM_OP_LOAD) {
                    const cm_value *p = i->operands[0];
                    for (uint32_t k = 0; k < nprom; k++) {
                        if (prom[k].slot == p) {
                            cm_opt_replace_all_uses(f, i->result, cur[k]);
                            cm_opt_inst_unlink(i);
                            break;
                        }
                    }
                }
                i = next;
            }

            // 4c. fix up successor phi edges for this block's outgoing edges.
            const cm_inst *t = cm_block_terminator(b);
            if (t) {
                cm_block *succ[2];
                uint32_t ns = 0;
                bool is_switch = false;
                switch (t->op) {
                    case CM_OP_BR: succ[ns++] = t->x.br.dest; break;
                    case CM_OP_CONDBR: succ[ns++] = t->x.condbr.t; succ[ns++] = t->x.condbr.f; break;
                    case CM_OP_SWITCH: is_switch = true; break;
                    default: break;
                }
                for (uint32_t si = 0; si < ns; si++)
                    fixup_succ_phis(succ[si], bid, blk_phi, cur, nprom);
                if (is_switch) {
                    fixup_succ_phis(t->x.sw.default_dest, bid, blk_phi, cur, nprom);
                    for (uint32_t c = 0; c < t->x.sw.ncases; c++)
                        fixup_succ_phis(t->x.sw.cases[c].dest, bid, blk_phi, cur, nprom);
                }
            }
        }

        // descend into next dom-tree child, else pop & restore.
        if (fr->child_i < nchild[bid]) {
            uint32_t c = child[bid][fr->child_i++];
            stack[sp].bid = c;
            stack[sp].child_i = 0;
            stack[sp].saved = nullptr;
            sp++;
        } else {
            if (fr->saved)
                for (uint32_t k = 0; k < nprom; k++) cur[k] = fr->saved[k];
            sp--;
        }
    }

    // ---- 5. delete the now-dead alloca instructions ----
    for (uint32_t k = 0; k < nprom; k++) cm_opt_inst_unlink(prom[k].def);

    // CFG shape is unchanged; we preserve CFG/DOMTREE/POSTDOM (the descriptor's
    // static `preserves` set). Report it at runtime too.
    cm_analysis_set preserved = CM_AN_BIT(CM_AN_CFG) | CM_AN_BIT(CM_AN_DOMTREE) |
                                CM_AN_BIT(CM_AN_POSTDOM);
    return (cm_pass_result){ .changed = true, .preserved = preserved };
}
