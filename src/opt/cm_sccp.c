// cm_sccp.c — sparse conditional constant propagation (docs/06 §6.6).
//
// Wegman-Zadeck SCCP: a per-value lattice (TOP / constant / BOTTOM) plus a
// per-block executable flag. Two worklists (a CFG-edge worklist and an SSA
// worklist) are processed to a fixpoint; phi nodes meet only over executable
// predecessors; branches whose condition resolves to a constant mark exactly
// one (or a subset of) successor edges executable, which is how SCCP proves
// more dead code than constprop + DCE separately.
//
// After the fixpoint:
//   * every value proven constant has all uses replaced by the IR constant,
//   * a CONDBR with a constant condition is rewritten to an unconditional BR
//     to the taken target,
//   * a SWITCH with a constant condition is rewritten to a BR to the matching
//     case (or default).
// Block deletion of now-unreachable blocks is left to simplifycfg/dce (this
// pass only rewrites terminators + folds values, never unlinks blocks).
//
// UB policy: the integer fold is exact two's-complement (always sound, no flag
// needed — a wrapped constant result is the defined value at the IR's iN
// width). FP values are treated as BOTTOM (never folded) so no fast-math
// assumption is required here. Thus cm_sccp needs no assumption gate in v1.
//
// Determinism (docs/06 §6.6): both worklists are FIFO seeded in RPO/block-id
// order; lattice arrays are id-indexed; no hash/pointer iteration.
#include "cm_passes.h"

#include <string.h>

#include "cm_analysis.h"
#include "cm_apint.h"
#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_irbuilder.h"
#include "cm_opt_internal.h"

// ---------------------------------------------------------------------------
// Lattice cells, indexed by SSA value id.
//   TOP      = not yet known (optimistically may become constant)
//   CONST    = proven the single constant `cval`
//   BOTTOM   = overdefined (multiple/unknown values)
// ---------------------------------------------------------------------------
typedef enum { LAT_TOP = 0, LAT_CONST, LAT_BOTTOM } lat_kind;
typedef struct { lat_kind kind; const cm_value *cval; } lat_cell;

typedef struct {
    cm_func   *f;
    cm_arena  *a;
    uint32_t   nids;
    lat_cell  *cell;       // [nids]
    uint32_t   maxid;
    bool      *exec_block; // [maxid] block executable
    // CFG edge worklist: (from,to) block ids. SSA worklist: value ids.
    cm_opt_worklist cfg_from, cfg_to, ssa;
    bool     **edge_exec;  // edge_exec[from][succ_index] executable
    cm_block **by_id;
} sccp;

static lat_cell meet(lat_cell x, lat_cell y) {
    if (x.kind == LAT_TOP) return y;
    if (y.kind == LAT_TOP) return x;
    if (x.kind == LAT_BOTTOM || y.kind == LAT_BOTTOM)
        return (lat_cell){ .kind = LAT_BOTTOM };
    // both const: equal => const, else bottom (compare by value identity; IR
    // constants for the same (type, bits) are not guaranteed interned, so
    // compare structurally for ints).
    if (x.cval == y.cval) return x;
    if (x.cval->kind == CM_VAL_CONST_INT && y.cval->kind == CM_VAL_CONST_INT &&
        x.cval->type == y.cval->type &&
        cm_apint_eq(x.cval->u.cint, y.cval->u.cint))
        return x;
    return (lat_cell){ .kind = LAT_BOTTOM };
}

// Lattice value of a USED operand value (constants are CONST; instruction
// results read their cell; args/globals/etc. are BOTTOM).
static lat_cell value_lat(sccp *s, const cm_value *v) {
    if (!v) return (lat_cell){ .kind = LAT_BOTTOM };
    if (v->kind == CM_VAL_CONST_INT)
        return (lat_cell){ .kind = LAT_CONST, .cval = v };
    if (v->kind == CM_VAL_INST && v->u.inst && v->u.inst->result) {
        uint32_t id = v->u.inst->result->id;
        if (id < s->nids) return s->cell[id];
    }
    return (lat_cell){ .kind = LAT_BOTTOM };
}

static void set_cell(sccp *s, uint32_t id, lat_cell nv) {
    if (id >= s->nids) return;
    lat_cell old = s->cell[id];
    if (old.kind == nv.kind &&
        (nv.kind != LAT_CONST || old.cval == nv.cval)) return;
    // monotone: TOP -> CONST -> BOTTOM only.
    s->cell[id] = nv;
    cm_opt_wl_push(&s->ssa, id);
}

// Fold an integer binary/compare/cast instruction whose relevant operands are
// CONST. Returns a folded constant value, or null if not foldable.
static const cm_value *fold_inst(sccp *s, const cm_inst *i) {
    cm_module *m = s->f->module;
    // Gather constant operands (only for the small set we fold).
    switch (i->op) {
        case CM_OP_ADD: case CM_OP_SUB: case CM_OP_MUL:
        case CM_OP_AND: case CM_OP_OR: case CM_OP_XOR:
        case CM_OP_SHL: case CM_OP_LSHR: case CM_OP_ASHR:
        case CM_OP_ICMP: {
            lat_cell x = value_lat(s, i->operands[0]);
            lat_cell y = value_lat(s, i->operands[1]);
            if (x.kind != LAT_CONST || y.kind != LAT_CONST) return nullptr;
            if (x.cval->kind != CM_VAL_CONST_INT ||
                y.cval->kind != CM_VAL_CONST_INT) return nullptr;
            cm_apint av = x.cval->u.cint, bv = y.cval->u.cint;
            bool ovf = false;
            switch (i->op) {
                case CM_OP_ADD: return cm_const_int(m, i->result->type, cm_apint_add(av, bv, &ovf));
                case CM_OP_SUB: return cm_const_int(m, i->result->type, cm_apint_sub(av, bv, &ovf));
                case CM_OP_MUL: return cm_const_int(m, i->result->type, cm_apint_mul(av, bv, &ovf));
                case CM_OP_AND: return cm_const_int(m, i->result->type, cm_apint_and(av, bv));
                case CM_OP_OR:  return cm_const_int(m, i->result->type, cm_apint_or(av, bv));
                case CM_OP_XOR: return cm_const_int(m, i->result->type, cm_apint_xor(av, bv));
                case CM_OP_SHL: {
                    uint64_t sh = cm_apint_to_u64(bv);
                    if (sh >= av.width) return nullptr;   // shift >= width is UB; keep
                    return cm_const_int(m, i->result->type, cm_apint_shl(av, sh, &ovf));
                }
                case CM_OP_LSHR: {
                    uint64_t sh = cm_apint_to_u64(bv);
                    if (sh >= av.width) return nullptr;
                    cm_apint u = cm_apint_cast(av, av.width, false, &ovf);
                    return cm_const_int(m, i->result->type, cm_apint_shr(u, sh));
                }
                case CM_OP_ASHR: {
                    uint64_t sh = cm_apint_to_u64(bv);
                    if (sh >= av.width) return nullptr;
                    cm_apint sgn = cm_apint_cast(av, av.width, true, &ovf);
                    return cm_const_int(m, i->result->type, cm_apint_shr(sgn, sh));
                }
                case CM_OP_ICMP: {
                    cm_icmp_pred p = i->x.icmp.pred;
                    bool is_signed = (p == CM_ICMP_SGT || p == CM_ICMP_SGE ||
                                      p == CM_ICMP_SLT || p == CM_ICMP_SLE);
                    cm_apint aa = cm_apint_cast(av, av.width, is_signed, &ovf);
                    cm_apint bb = cm_apint_cast(bv, bv.width, is_signed, &ovf);
                    int c = cm_apint_cmp(aa, bb);
                    bool r;
                    switch (p) {
                        case CM_ICMP_EQ:  r = (c == 0); break;
                        case CM_ICMP_NE:  r = (c != 0); break;
                        case CM_ICMP_UGT: case CM_ICMP_SGT: r = (c > 0); break;
                        case CM_ICMP_UGE: case CM_ICMP_SGE: r = (c >= 0); break;
                        case CM_ICMP_ULT: case CM_ICMP_SLT: r = (c < 0); break;
                        case CM_ICMP_ULE: case CM_ICMP_SLE: r = (c <= 0); break;
                        default: return nullptr;
                    }
                    return cm_opt_const_bool(m, r);
                }
                default: return nullptr;
            }
        }
        default:
            return nullptr;
    }
}

// Find the index of successor `to` within `from`'s successor edge list, for the
// edge_exec table. Returns UINT32_MAX if not a successor.
static uint32_t succ_index(const cm_inst *t, uint32_t to) {
    switch (t->op) {
        case CM_OP_BR: return t->x.br.dest->id == to ? 0 : UINT32_MAX;
        case CM_OP_CONDBR:
            if (t->x.condbr.t->id == to) return 0;
            if (t->x.condbr.f->id == to) return 1;
            return UINT32_MAX;
        case CM_OP_SWITCH: {
            if (t->x.sw.default_dest->id == to) return 0;
            for (uint32_t c = 0; c < t->x.sw.ncases; c++)
                if (t->x.sw.cases[c].dest->id == to) return c + 1;
            return UINT32_MAX;
        }
        default: return UINT32_MAX;
    }
}

// Mark a CFG edge (from -> to) executable; if newly so, enqueue it and (if the
// target becomes newly executable) the target block.
static void mark_edge(sccp *s, uint32_t from, uint32_t to) {
    cm_block *fb = s->by_id[from];
    const cm_inst *t = cm_block_terminator(fb);
    if (!t) return;
    uint32_t si = succ_index(t, to);
    if (si == UINT32_MAX) return;
    if (s->edge_exec[from] && s->edge_exec[from][si]) return;
    if (s->edge_exec[from]) s->edge_exec[from][si] = true;
    cm_opt_wl_push(&s->cfg_from, from);
    cm_opt_wl_push(&s->cfg_to, to);
}

// Evaluate a single instruction's lattice effect (called when its block is
// executable or one of its SSA operands changed).
static void visit_inst(sccp *s, cm_inst *i) {
    if (!i->result) {
        // terminators: resolve branch edges based on condition lattice.
        if (i->op == CM_OP_CONDBR) {
            lat_cell c = value_lat(s, i->operands[0]);
            if (c.kind == LAT_CONST && c.cval->kind == CM_VAL_CONST_INT) {
                bool taken = !cm_apint_is_zero(c.cval->u.cint);
                mark_edge(s, i->parent->id, taken ? i->x.condbr.t->id : i->x.condbr.f->id);
            } else if (c.kind == LAT_BOTTOM) {
                mark_edge(s, i->parent->id, i->x.condbr.t->id);
                mark_edge(s, i->parent->id, i->x.condbr.f->id);
            }
        } else if (i->op == CM_OP_SWITCH) {
            lat_cell c = value_lat(s, i->operands[0]);
            if (c.kind == LAT_CONST && c.cval->kind == CM_VAL_CONST_INT) {
                cm_block *dest = i->x.sw.default_dest;
                for (uint32_t k = 0; k < i->x.sw.ncases; k++)
                    if (i->x.sw.cases[k].cval->kind == CM_VAL_CONST_INT &&
                        cm_apint_eq(i->x.sw.cases[k].cval->u.cint, c.cval->u.cint)) {
                        dest = i->x.sw.cases[k].dest; break;
                    }
                mark_edge(s, i->parent->id, dest->id);
            } else if (c.kind == LAT_BOTTOM) {
                mark_edge(s, i->parent->id, i->x.sw.default_dest->id);
                for (uint32_t k = 0; k < i->x.sw.ncases; k++)
                    mark_edge(s, i->parent->id, i->x.sw.cases[k].dest->id);
            }
        } else if (i->op == CM_OP_BR) {
            mark_edge(s, i->parent->id, i->x.br.dest->id);
        }
        return;
    }

    uint32_t id = i->result->id;
    if (i->op == CM_OP_PHI) {
        // meet over executable predecessor edges only.
        lat_cell acc = { .kind = LAT_TOP };
        for (uint32_t e = 0; e < i->x.phi.nedges; e++) {
            cm_block *pred = i->x.phi.edges[e].pred;
            if (!pred) { acc = (lat_cell){ .kind = LAT_BOTTOM }; break; }
            uint32_t pi = succ_index(cm_block_terminator(pred), i->parent->id);
            bool edge_live = s->edge_exec[pred->id] && pi != UINT32_MAX &&
                             s->edge_exec[pred->id][pi];
            if (!edge_live) continue;
            acc = meet(acc, value_lat(s, i->x.phi.edges[e].value));
            if (acc.kind == LAT_BOTTOM) break;
        }
        set_cell(s, id, acc);
        return;
    }

    const cm_value *folded = fold_inst(s, i);
    if (folded) set_cell(s, id, (lat_cell){ .kind = LAT_CONST, .cval = folded });
    else        set_cell(s, id, (lat_cell){ .kind = LAT_BOTTOM });
}

cm_pass_result cm_pass_sccp_run(cm_pass_ctx *ctx, cm_func *f) {
    if (f->nblocks == 0 || !f->is_definition) return cm_unchanged();
    cm_arena *a = ctx->arena;

    const cm_domtree *dt = cm_pm_domtree(ctx, f);   // for stable maxid/rpo
    uint32_t maxid = dt->nblocks;

    sccp s = { .f = f, .a = a, .nids = f->next_value_id, .maxid = maxid };
    s.cell = CM_ARENA_NEW_N(a, lat_cell, s.nids ? s.nids : 1);
    for (uint32_t i = 0; i < s.nids; i++) s.cell[i] = (lat_cell){ .kind = LAT_TOP };
    s.exec_block = CM_ARENA_NEW_N(a, bool, maxid ? maxid : 1);
    memset(s.exec_block, 0, (size_t)(maxid ? maxid : 1) * sizeof(bool));
    s.by_id = CM_ARENA_NEW_N(a, cm_block *, maxid ? maxid : 1);
    memset(s.by_id, 0, (size_t)(maxid ? maxid : 1) * sizeof(cm_block *));
    for (uint32_t i = 0; i < f->nblocks; i++) s.by_id[f->blocks[i]->id] = f->blocks[i];

    // edge_exec[from][succ_index].
    s.edge_exec = CM_ARENA_NEW_N(a, bool *, maxid ? maxid : 1);
    for (uint32_t b = 0; b < maxid; b++) {
        cm_block *blk = s.by_id[b];
        uint32_t nsucc = 0;
        if (blk) {
            const cm_inst *t = cm_block_terminator(blk);
            if (t) switch (t->op) {
                case CM_OP_BR: nsucc = 1; break;
                case CM_OP_CONDBR: nsucc = 2; break;
                case CM_OP_SWITCH: nsucc = 1 + t->x.sw.ncases; break;
                default: nsucc = 0; break;
            }
        }
        s.edge_exec[b] = nsucc ? CM_ARENA_NEW_N(a, bool, nsucc) : nullptr;
        for (uint32_t k = 0; k < nsucc; k++) s.edge_exec[b][k] = false;
    }

    cm_opt_wl_init(&s.cfg_from, a, 16);
    cm_opt_wl_init(&s.cfg_to, a, 16);
    cm_opt_wl_init(&s.ssa, a, 32);

    // Seed: entry block executable.
    uint32_t entry = f->blocks[0]->id;
    s.exec_block[entry] = true;
    // Visit entry's instructions immediately by enqueuing a self-edge sentinel:
    // we process the entry by walking it once below via the cfg worklist trick —
    // push (entry, entry) only to trigger block visitation; mark_edge needs a
    // real edge, so visit entry block directly here.
    for (cm_inst *i = s.by_id[entry] ? s.by_id[entry]->first : nullptr; i; i = i->next)
        visit_inst(&s, i);

    // Main fixpoint.
    bool progress = true;
    while (progress) {
        progress = false;
        while (!cm_opt_wl_empty(&s.cfg_to)) {
            progress = true;
            uint32_t to = cm_opt_wl_pop(&s.cfg_to);
            (void)cm_opt_wl_pop(&s.cfg_from);
            if (!s.exec_block[to]) {
                s.exec_block[to] = true;
                for (cm_inst *i = s.by_id[to]->first; i; i = i->next) visit_inst(&s, i);
            } else {
                // re-evaluate phis (a new incoming edge became live).
                for (cm_inst *i = s.by_id[to]->first; i && i->op == CM_OP_PHI; i = i->next)
                    visit_inst(&s, i);
            }
        }
        while (!cm_opt_wl_empty(&s.ssa)) {
            progress = true;
            uint32_t vid = cm_opt_wl_pop(&s.ssa);
            // re-evaluate every USER of this value. No use-list -> scan execs.
            for (uint32_t bi = 0; bi < f->nblocks; bi++) {
                cm_block *b = f->blocks[bi];
                if (!s.exec_block[b->id]) continue;
                for (cm_inst *i = b->first; i; i = i->next) {
                    bool uses = false;
                    for (uint32_t o = 0; o < i->num_operands && !uses; o++)
                        if (i->operands[o]->kind == CM_VAL_INST && i->operands[o]->u.inst &&
                            i->operands[o]->u.inst->result &&
                            i->operands[o]->u.inst->result->id == vid) uses = true;
                    if (i->op == CM_OP_PHI)
                        for (uint32_t e = 0; e < i->x.phi.nedges && !uses; e++) {
                            const cm_value *pv = i->x.phi.edges[e].value;
                            if (pv->kind == CM_VAL_INST && pv->u.inst && pv->u.inst->result &&
                                pv->u.inst->result->id == vid) uses = true;
                        }
                    if (uses) visit_inst(&s, i);
                }
            }
        }
    }

    // ---- rewrite phase ----
    bool changed = false;
    bool folded_branch = false;
    cm_builder *bld = cm_builder_new(f);

    // 1. replace constant-proven instruction results with IR constants.
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_block *b = f->blocks[bi];
        for (cm_inst *i = b->first; i; i = i->next) {
            if (!i->result) continue;
            uint32_t id = i->result->id;
            if (id >= s.nids) continue;
            if (s.cell[id].kind == LAT_CONST) {
                // Replace all uses with the proven IR constant. The now-unused
                // defining instruction (incl. a fully-constant phi) is left for
                // dce to sweep.
                cm_opt_replace_all_uses(f, i->result, s.cell[id].cval);
                changed = true;
            }
        }
    }

    // 2. rewrite resolved terminators to unconditional branches.
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_block *b = f->blocks[bi];
        cm_inst *t = cm_block_terminator(b);
        if (!t) continue;
        if (t->op == CM_OP_CONDBR) {
            lat_cell c = value_lat(&s, t->operands[0]);
            if (c.kind == LAT_CONST && c.cval->kind == CM_VAL_CONST_INT) {
                bool taken = !cm_apint_is_zero(c.cval->u.cint);
                cm_block *dest = taken ? t->x.condbr.t : t->x.condbr.f;
                cm_opt_inst_unlink(t);
                cm_builder_set_insert(bld, b);
                cm_build_br(bld, dest);
                changed = true; folded_branch = true;
            }
        } else if (t->op == CM_OP_SWITCH) {
            lat_cell c = value_lat(&s, t->operands[0]);
            if (c.kind == LAT_CONST && c.cval->kind == CM_VAL_CONST_INT) {
                cm_block *dest = t->x.sw.default_dest;
                for (uint32_t k = 0; k < t->x.sw.ncases; k++)
                    if (t->x.sw.cases[k].cval->kind == CM_VAL_CONST_INT &&
                        cm_apint_eq(t->x.sw.cases[k].cval->u.cint, c.cval->u.cint)) {
                        dest = t->x.sw.cases[k].dest; break;
                    }
                cm_opt_inst_unlink(t);
                cm_builder_set_insert(bld, b);
                cm_build_br(bld, dest);
                changed = true; folded_branch = true;
            }
        }
    }

    if (!changed) return cm_unchanged();
    // If we folded a branch the CFG shape changed -> preserve nothing; otherwise
    // (only value folding) the CFG/DOM are intact.
    cm_analysis_set preserved = folded_branch ? CM_AN_NONE : CM_AN_ALL;
    return (cm_pass_result){ .changed = true, .preserved = preserved };
}
