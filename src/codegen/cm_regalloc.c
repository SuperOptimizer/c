// cm_regalloc.c — generic linear-scan register allocator (docs/07 §4).
//
// Target-neutral: driven by cm_target_desc register classes + the MIR operand
// model. See cm_regalloc.h for the contract.
#include "cm_regalloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cm_target.h"

// ---------------------------------------------------------------------------
// Linearization: assign each instruction a global index in block order.
// ---------------------------------------------------------------------------
typedef struct {
    cm_mir_inst  *inst;
    cm_mir_block *block;
} ra_slot;

typedef struct {
    int32_t  first;   // first definition point (or first use if used-before-def)
    int32_t  last;    // last use point
    bool     live;
    bool     crosses_call;
    uint8_t  cls;     // register class index
    uint64_t forbidden;  // pregs this vreg may NOT use (implicit_defs it spans)
} ra_interval;

// Per-class physical register pool snapshot taken from the descriptor.
typedef struct {
    const uint8_t *members;
    size_t         n;
} ra_pool;

// Build a flat instruction list. Returns count.
static uint32_t ra_linearize(cm_mir_func *f, ra_slot *out, uint32_t cap) {
    uint32_t n = 0;
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_mir_block *b = f->blocks[bi];
        for (cm_mir_inst *in = b->first; in; in = in->next) {
            if (n < cap) { out[n].inst = in; out[n].block = b; }
            n++;
        }
    }
    return n;
}

static uint32_t ra_count_insts(const cm_mir_func *f) {
    uint32_t n = 0;
    for (uint32_t bi = 0; bi < f->nblocks; bi++)
        for (cm_mir_inst *in = f->blocks[bi]->first; in; in = in->next) n++;
    return n;
}

// Extend interval [first,last] of a vreg to include point p.
static void ra_touch(ra_interval *iv, cm_vreg v, int32_t p, bool def, uint8_t cls) {
    ra_interval *e = &iv[v];
    if (!e->live) { e->live = true; e->first = p; e->last = p; e->cls = cls; }
    if (p < e->first) e->first = p;
    if (p > e->last) e->last = p;
    if (def && p < e->first) e->first = p;
    (void)def;
}

// ===========================================================================
// -Omax X1 — OPTIMAL register assignment via branch-and-bound (offline tier).
// ===========================================================================
// Gated entirely by CM_RA_OPTIMAL=1 (read once in cm_regalloc_run). With NO env
// this code is never entered and codegen is byte-identical to the greedy
// linear-scan (self-host holds). When ON, it REPLACES only the *assignment
// decision* — it reuses, unchanged, the same CFG-correct liveness, the same
// `iv[]` intervals, and the SAME COMPLETE fixed-PREG `forbidden` masks the greedy
// allocator built. That completeness is what makes this sound: a vreg may use a
// preg P iff (a) P is in its class pool, (b) P is not in iv[v].forbidden (every
// fixed-PREG def / implicit_def / call-clobber spanning the vreg — the exact
// soundness invariant the prior graph-coloring attempt missed), and (c) no
// interfering same-class vreg already holds P. Interference is interval overlap,
// identical to the greedy expiry test. The search minimises, lexicographically:
//   (1) total spill weight  (sum of ref-counts of spilled vregs), then
//   (2) move cost           (move-related vregs not given the same preg),
// then falls back to the greedy result if it cannot prove optimality within a
// node budget (so a pathological function never hangs the offline build).
//
// The output is written into f->vreg_assign[] / f->vreg_spill[] in EXACTLY the
// representation the greedy path produces, so the downstream spill rewrite,
// scratch reservation, and callee-saved bookkeeping are reused verbatim.

typedef struct {
    uint32_t  v;          // original vreg id
    int32_t   first, last;
    uint64_t  forbidden;  // pregs this vreg may NOT use (COMPLETE fixed-PREG set)
    uint32_t  weight;     // spill cost proxy: number of refs (uses+defs)
} ra_opt_node;

typedef struct {
    const uint8_t *members; size_t nmembers;   // allocatable pool for this class
    ra_opt_node *nodes; uint32_t nnodes;        // vregs of this class
    uint64_t  *adj;       // nnodes x adjwords interference bitmatrix
    uint32_t   adjwords;
    uint32_t (*moves)[2]; uint32_t nmoves;      // move affinities (node-index pairs)
    uint64_t  callee_saved;  // callee-saved pregs in this class (cost to use one =
                             // a prologue push/pop pair, so the search avoids them)
} ra_opt_class;

#define RA_OPT_TST(arr,row,col,w) (((arr)[(size_t)(row)*(w) + (col)/64u] >> ((col)%64u)) & 1ull)

typedef struct {
    int32_t  *best_color;   // per node: chosen preg, or -1 spilled (best so far)
    int32_t  *cur_color;
    uint64_t  best_cost;    // packed (spillweight<<20 | movecost), lower better
    uint64_t  node_budget;  // remaining B&B node expansions
    bool      proved;       // search completed within budget (result is optimal)
} ra_opt_state;

static inline uint64_t ra_opt_cost(uint64_t spillw, uint64_t callee_used, uint64_t movec) {
    // Lexicographic: minimise spills, then callee-saved registers used (each costs
    // a prologue push/pop — matching greedy's caller-saved preference, the lack of
    // which made the first optimal cut emit *larger* code), then residual moves.
    uint64_t ncallee = (uint64_t)__builtin_popcountll(callee_used);
    return (spillw << 40) | ((ncallee & 0xFFFFF) << 20) | (movec & 0xFFFFF);
}

// Exact branch-and-bound over one register class. `callee_used` is the set of
// callee-saved pregs committed by the partial assignment so far. The bound is the
// EXACT accumulated cost (admissible: future steps only add cost), so pruning
// never discards an optimal solution.
static void ra_opt_search(ra_opt_class *cl, ra_opt_state *st, uint32_t idx,
                          uint64_t spillw, uint64_t callee_used, uint64_t movec) {
    if (st->node_budget == 0) { st->proved = false; return; }
    st->node_budget--;
    uint64_t cost = ra_opt_cost(spillw, callee_used, movec);
    if (cost >= st->best_cost) return;          // prune: can't beat best
    if (idx == cl->nnodes) {                      // complete assignment
        st->best_cost = cost;
        for (uint32_t i = 0; i < cl->nnodes; i++) st->best_color[i] = st->cur_color[i];
        return;
    }
    ra_opt_node *nd = &cl->nodes[idx];
    // Blocked pregs = forbidden ∪ {colors of interfering already-placed nodes}.
    uint64_t blocked = nd->forbidden;
    for (uint32_t j = 0; j < idx; j++) {
        if (st->cur_color[j] < 0) continue;
        if (RA_OPT_TST(cl->adj, idx, j, cl->adjwords))
            blocked |= (1ull << (uint32_t)st->cur_color[j]);
    }
    // Try each allocatable register in deterministic pool order.
    for (size_t mi = 0; mi < cl->nmembers; mi++) {
        uint32_t pr = cl->members[mi];
        if (blocked & (1ull << pr)) continue;
        // Move cost delta: a move (idx, partner) with partner already placed at a
        // DIFFERENT preg costs 1; partners placed later are counted when placed.
        uint64_t dmove = 0;
        for (uint32_t m = 0; m < cl->nmoves; m++) {
            uint32_t a = cl->moves[m][0], b = cl->moves[m][1];
            uint32_t other;
            if (a == idx) other = b; else if (b == idx) other = a; else continue;
            if (other < idx && st->cur_color[other] >= 0 &&
                (uint32_t)st->cur_color[other] != pr) dmove++;
        }
        uint64_t ncu = callee_used | (cl->callee_saved & (1ull << pr));
        st->cur_color[idx] = (int32_t)pr;
        ra_opt_search(cl, st, idx + 1, spillw, ncu, movec + dmove);
        st->cur_color[idx] = -1;
        if (st->node_budget == 0) { st->proved = false; return; }
    }
    // Spill option: this node gets no register.
    st->cur_color[idx] = -1;
    ra_opt_search(cl, st, idx + 1, spillw + nd->weight, callee_used, movec);
}

[[nodiscard]] cm_status cm_regalloc_run(cm_mir_func *f, cm_diag_engine *diag) {
    (void)diag;
    cm_arena *a = f->arena;
    const cm_target_desc *t = f->target;
    uint32_t ninst = ra_count_insts(f);

    // Allocate assignment tables.
    f->vreg_assign = CM_ARENA_NEW_N(a, int32_t, f->next_vreg ? f->next_vreg : 1);
    f->vreg_spill  = CM_ARENA_NEW_N(a, int32_t, f->next_vreg ? f->next_vreg : 1);
    for (uint32_t i = 0; i < f->next_vreg; i++) { f->vreg_assign[i] = -1; f->vreg_spill[i] = -1; }
    f->used_callee_saved = 0;
    if (ninst == 0 || f->next_vreg == 0) return CM_OK;

    ra_slot *flat = CM_ARENA_NEW_N(a, ra_slot, ninst);
    (void)ra_linearize(f, flat, ninst);

    ra_interval *iv = CM_ARENA_NEW_N(a, ra_interval, f->next_vreg);
    memset(iv, 0, f->next_vreg * sizeof *iv);

    // First record each vreg's class plus precise def/use linear points (these
    // anchor the interval; liveness below extends it across the CFG).
    for (uint32_t p = 0; p < ninst; p++) {
        cm_mir_inst *in = flat[p].inst;
        for (uint16_t o = 0; o < in->noperands; o++) {
            cm_mop *m = &in->operands[o];
            if (m->kind == CM_MOP_VREG)
                ra_touch(iv, m->u.vreg, (int32_t)p, m->is_def, f->vreg_class[m->u.vreg]);
            else if (m->kind == CM_MOP_MEM) {
                if (!m->u.mem.base_is_preg && m->u.mem.base != CM_VREG_NONE)
                    ra_touch(iv, m->u.mem.base, (int32_t)p, false, f->vreg_class[m->u.mem.base]);
                if (!m->u.mem.index_is_preg && m->u.mem.index != CM_VREG_NONE)
                    ra_touch(iv, m->u.mem.index, (int32_t)p, false, f->vreg_class[m->u.mem.index]);
            }
        }
    }

    // ----- CFG-correct liveness ---------------------------------------------
    // A naive [min,max] interval over LINEAR (layout) order is UNSOUND for
    // nested loops: an outer-loop value live across an inner loop has its last
    // textual use (the outer latch) appear BEFORE the inner-loop blocks in
    // layout, so [min,max] excludes the inner blocks and the allocator wrongly
    // reuses its register inside the inner loop (a real miscompile — observed on
    // csmith nested loops). We instead compute true live-in/live-out per block by
    // backward dataflow over the MIR CFG (succs[]), then extend each live vreg's
    // interval to span every linear position of every block where it is live.
    uint32_t nb = f->nblocks;
    // Per-block linear [start,end] index, and block index lookup by mir index.
    int32_t *blk_start = CM_ARENA_NEW_N(a, int32_t, nb ? nb : 1);
    int32_t *blk_end   = CM_ARENA_NEW_N(a, int32_t, nb ? nb : 1);
    for (uint32_t i = 0; i < nb; i++) { blk_start[i] = -1; blk_end[i] = -1; }
    {
        uint32_t p = 0;
        for (uint32_t bi = 0; bi < nb; bi++) {
            blk_start[bi] = (int32_t)p;
            for (cm_mir_inst *in = f->blocks[bi]->first; in; in = in->next) p++;
            blk_end[bi] = (int32_t)p - 1;   // -1 if empty
        }
    }
    // Per-block use[] / def[] / live sets are bitsets over vregs. Sized densely
    // as nb*ceil(V/64) they are O(blocks * vregs) = O(N^2) for a function with N
    // blocks each minting its own vreg (e.g. a dense switch with thousands of
    // `case k: return k;` arms): that allocation ballooned to >1GB and tripped the
    // arena cap. The cure: a vreg confined to ONE block can never be live-in or
    // live-out of any block, so it contributes NOTHING to the dataflow fixpoint
    // nor to the cross-block interval extension. We therefore run the bitset
    // dataflow over only the "global" vregs, compactly renumbered 0..nglobal.
    // Block-local vregs keep their precise within-block interval from ra_touch
    // above. A vreg is GLOBAL (must participate in cross-block liveness) iff:
    //   (a) it is referenced from >= 2 distinct blocks, OR
    //   (b) it is referenced from a block that is its OWN successor (a self-loop
    //       / single-block loop): such a vreg is live across the back-edge even
    //       though it appears in only one block, so it MUST be extended across the
    //       loop body — excluding it would let the allocator reuse its register
    //       inside the loop (a miscompile). This is meaning-preserving: any vreg
    //       that can be live across an edge is retained; the excluded ones have
    //       provably-zero live-in/live-out bits, so every assignment is identical
    //       (self-host stays byte-identical).
    bool *blk_selfloop = CM_ARENA_NEW_N(a, bool, nb ? nb : 1);
    for (uint32_t bi = 0; bi < nb; bi++) {
        blk_selfloop[bi] = false;
        cm_mir_block *bb = f->blocks[bi];
        for (uint32_t s = 0; s < bb->nsuccs; s++)
            if (bb->succs[s] == bi) { blk_selfloop[bi] = true; break; }
    }
    uint32_t *gidx = CM_ARENA_NEW_N(a, uint32_t, f->next_vreg ? f->next_vreg : 1);
    int32_t  *seen_blk = CM_ARENA_NEW_N(a, int32_t, f->next_vreg ? f->next_vreg : 1);
    for (uint32_t v = 0; v < f->next_vreg; v++) { gidx[v] = UINT32_MAX; seen_blk[v] = -1; }
    // Mark a vreg global the first time it is referenced from a second block, or
    // when referenced from a self-looping block.
    for (uint32_t bi = 0; bi < nb; bi++) {
        for (cm_mir_inst *in = f->blocks[bi]->first; in; in = in->next) {
            for (uint16_t o = 0; o < in->noperands; o++) {
                cm_mop *m = &in->operands[o];
                cm_vreg vs[3]; int nv = 0;
                if (m->kind == CM_MOP_VREG) vs[nv++] = m->u.vreg;
                else if (m->kind == CM_MOP_MEM) {
                    if (!m->u.mem.base_is_preg && m->u.mem.base != CM_VREG_NONE) vs[nv++] = m->u.mem.base;
                    if (!m->u.mem.index_is_preg && m->u.mem.index != CM_VREG_NONE) vs[nv++] = m->u.mem.index;
                }
                for (int j = 0; j < nv; j++) {
                    cm_vreg v = vs[j];
                    if (blk_selfloop[bi] && gidx[v] == UINT32_MAX) gidx[v] = 0;
                    if (seen_blk[v] == -1) seen_blk[v] = (int32_t)bi;
                    else if (seen_blk[v] != (int32_t)bi && gidx[v] == UINT32_MAX)
                        gidx[v] = 0;  // provisional "is global" marker; renumbered next
                }
            }
        }
    }
    uint32_t nglobal = 0;
    for (uint32_t v = 0; v < f->next_vreg; v++)
        if (gidx[v] == 0) gidx[v] = nglobal++;  // assign compact dense index
    // (vregs still UINT32_MAX are block-local and excluded from the dataflow.)

    // Per-block use[] (upward-exposed: used before any def in the block) and
    // def[] sets, as bitsets over the COMPACT global-vreg index space.
    uint32_t nw = (nglobal + 63u) / 64u; if (nw == 0) nw = 1;
    uint64_t *useb = CM_ARENA_NEW_N(a, uint64_t, (size_t)nb * nw);
    uint64_t *defb = CM_ARENA_NEW_N(a, uint64_t, (size_t)nb * nw);
    uint64_t *livein  = CM_ARENA_NEW_N(a, uint64_t, (size_t)nb * nw);
    uint64_t *liveout = CM_ARENA_NEW_N(a, uint64_t, (size_t)nb * nw);
    memset(useb, 0, (size_t)nb * nw * sizeof(uint64_t));
    memset(defb, 0, (size_t)nb * nw * sizeof(uint64_t));
    memset(livein, 0, (size_t)nb * nw * sizeof(uint64_t));
    memset(liveout, 0, (size_t)nb * nw * sizeof(uint64_t));
    // Macros index by the COMPACT global index g (caller must have filtered out
    // block-local vregs, gidx[v]==UINT32_MAX).
    #define RA_BIT_SET(arr, blk, g) ((arr)[(size_t)(blk)*nw + (g)/64u] |= (1ull << ((g)%64u)))
    #define RA_BIT_TST(arr, blk, g) (((arr)[(size_t)(blk)*nw + (g)/64u] >> ((g)%64u)) & 1ull)
    for (uint32_t bi = 0; bi < nb; bi++) {
        for (cm_mir_inst *in = f->blocks[bi]->first; in; in = in->next) {
            // uses first (upward-exposed iff not already defined in this block)
            for (uint16_t o = 0; o < in->noperands; o++) {
                cm_mop *m = &in->operands[o];
                cm_vreg uses_v[2]; int nu = 0;
                if (m->kind == CM_MOP_VREG && !m->is_def) uses_v[nu++] = m->u.vreg;
                else if (m->kind == CM_MOP_VREG && m->is_def) { /* def handled below */ }
                if (m->kind == CM_MOP_MEM) {
                    if (!m->u.mem.base_is_preg && m->u.mem.base != CM_VREG_NONE) uses_v[nu++] = m->u.mem.base;
                    if (!m->u.mem.index_is_preg && m->u.mem.index != CM_VREG_NONE) uses_v[nu++] = m->u.mem.index;
                }
                for (int u = 0; u < nu; u++) {
                    uint32_t g = gidx[uses_v[u]];
                    if (g == UINT32_MAX) continue;  // block-local: never live across edges
                    if (!RA_BIT_TST(defb, bi, g)) RA_BIT_SET(useb, bi, g);
                }
            }
            // a VREG that is read AND written by the same inst (e.g. add dst,src
            // where dst is in/out) is an upward-exposed use too; handled above by
            // treating !is_def operands as uses. Now record defs.
            for (uint16_t o = 0; o < in->noperands; o++) {
                cm_mop *m = &in->operands[o];
                if (m->kind == CM_MOP_VREG && m->is_def) {
                    uint32_t g = gidx[m->u.vreg];
                    if (g != UINT32_MAX) RA_BIT_SET(defb, bi, g);
                }
            }
        }
    }
    // Backward dataflow to fixpoint: live-in = use ∪ (live-out − def);
    // live-out = ∪ live-in(succ).
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t ri = 0; ri < nb; ri++) {
            uint32_t bi = nb - 1 - ri;   // reverse layout speeds convergence
            cm_mir_block *b = f->blocks[bi];
            // live-out = union of successors' live-in.
            for (uint32_t s = 0; s < b->nsuccs; s++) {
                uint32_t su = b->succs[s];
                if (su >= nb) continue;
                for (uint32_t w = 0; w < nw; w++) {
                    uint64_t add = livein[(size_t)su*nw + w] & ~liveout[(size_t)bi*nw + w];
                    if (add) { liveout[(size_t)bi*nw + w] |= add; changed = true; }
                }
            }
            // live-in = use ∪ (live-out − def).
            for (uint32_t w = 0; w < nw; w++) {
                uint64_t ni = useb[(size_t)bi*nw + w] |
                              (liveout[(size_t)bi*nw + w] & ~defb[(size_t)bi*nw + w]);
                uint64_t add = ni & ~livein[(size_t)bi*nw + w];
                if (add) { livein[(size_t)bi*nw + w] |= add; changed = true; }
            }
        }
    }
    // Extend each GLOBAL vreg interval to span every block where it is live-in OR
    // live-out (it is live through the whole block in either case for our
    // purposes), using the block's linear [start,end]. This closes the nested-
    // loop hole while staying a sound over-approximation. Only global vregs can
    // be live across a block boundary, so we iterate the compact global set
    // (gvregs[g] = original vreg id) rather than all next_vreg vregs per block —
    // keeping this loop O(blocks * globals) instead of O(blocks * vregs).
    uint32_t *gvregs = CM_ARENA_NEW_N(a, uint32_t, nglobal ? nglobal : 1);
    for (uint32_t v = 0; v < f->next_vreg; v++)
        if (gidx[v] != UINT32_MAX) gvregs[gidx[v]] = v;
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (blk_start[bi] < 0) continue;
        for (uint32_t g = 0; g < nglobal; g++) {
            uint32_t v = gvregs[g];
            if (!iv[v].live) continue;
            bool in_live  = RA_BIT_TST(livein, bi, g) != 0;
            bool out_live = RA_BIT_TST(liveout, bi, g) != 0;
            if (!in_live && !out_live) continue;
            if (blk_start[bi] < iv[v].first) iv[v].first = blk_start[bi];
            if (blk_end[bi]   > iv[v].last)  iv[v].last  = blk_end[bi];
        }
    }
    #undef RA_BIT_SET
    #undef RA_BIT_TST

    // Mark intervals that cross a call (must avoid caller-saved registers).
    for (uint32_t p = 0; p < ninst; p++) {
        if (!flat[p].inst->is_call) continue;
        for (uint32_t v = 0; v < f->next_vreg; v++)
            if (iv[v].live && iv[v].first < (int32_t)p && iv[v].last > (int32_t)p)
                iv[v].crosses_call = true;
    }

    // Per-instruction implicit defs (e.g. cltd/cqto + idiv clobbering RDX:RAX,
    // or a fixed-register pin): any vreg whose live range SPANS such an
    // instruction must avoid the clobbered pregs, or its value is silently
    // destroyed. We model this as a per-vreg "forbidden" preg mask. A vreg that
    // is merely defined or last-used AT point p is not spanning it, so we use a
    // strict interior test (first < p < last), matching the call-crossing rule.
    //
    // SOUNDNESS — explicit fixed-PREG operands (the gap that killed the prior
    // graph-coloring attempt). isel emits fixed physical registers DIRECTLY as
    // CM_MOP_PREG operands (e.g. `mov RAX <- cap0` for a return value, the RCX
    // shift-count pin, the RAX/RDX division dance, return-value and call-arg
    // moves). Historically the allocator relied ENTIRELY on isel ALSO setting a
    // matching `implicit_defs` bit on the same instruction — a fragile redundancy
    // the isel does NOT always honor (the small-aggregate and scalar RETURN-value
    // moves write RAX/RDX/XMM0 with NO implicit_defs, staying correct only because
    // nothing *happened* to be live across them). A live vreg that SPANS an
    // instruction which writes a fixed preg P must avoid P regardless of whether
    // implicit_defs advertised it, or that write silently destroys the vreg. We
    // therefore derive the clobber set from BOTH implicit_defs AND every fixed-
    // PREG operand that is a def (or read-modify-write def) on the instruction —
    // making the interference model COMPLETE and independent of the isel's
    // bookkeeping. (A PREG that is a pure use, e.g. `%cl` source of a shift, is
    // NOT a clobber and is not added.) The strict-interior test (first < p < last)
    // means a vreg merely defined-at or last-used-at p does not "span" p, so the
    // consumer/producer of the very preg is unaffected — matching the call rule.
    for (uint32_t p = 0; p < ninst; p++) {
        cm_mir_inst *in = flat[p].inst;
        uint64_t cl = in->implicit_defs;
        for (uint16_t o = 0; o < in->noperands; o++) {
            cm_mop *m = &in->operands[o];
            if (m->kind == CM_MOP_PREG && m->is_def && m->u.preg < 64)
                cl |= (1ull << m->u.preg);
        }
        if (!cl) continue;
        for (uint32_t v = 0; v < f->next_vreg; v++)
            if (iv[v].live && iv[v].first < (int32_t)p && iv[v].last > (int32_t)p)
                iv[v].forbidden |= cl;
    }

    // Per-class physical pools.
    //
    // SCRATCH RESERVATION (soundness): the spill rewrite below needs dedicated
    // scratch pregs to carry reload/store traffic. Those scratch pregs MUST NOT
    // also be handed out by the linear scan, or a reload clobbers a live value
    // the allocator placed there (a real x86 miscompile under register pressure:
    // r15 was both the shared spill scratch AND an allocatable register, so a
    // `sub`-into-r15 result was destroyed by a later reload-into-r15). We carve
    // the top RA_NSCRATCH members of each class off the allocatable pool and keep
    // them as scratch[c][0..RA_NSCRATCH). A single instruction may reference up to
    // two distinct spilled vregs (two-address `op dst,src`) plus a memory
    // base/index; RA_NSCRATCH covers the worst case and the rewrite hard-checks it.
    #define RA_NSCRATCH 3u
    const cm_reginfo *ri = t->regs;
    ra_pool *pools = CM_ARENA_NEW_N(a, ra_pool, ri->n_classes);
    uint32_t (*scratch)[RA_NSCRATCH] =
        (uint32_t (*)[RA_NSCRATCH])CM_ARENA_NEW_N(a, uint32_t, (size_t)ri->n_classes * RA_NSCRATCH);
    // SCRATCH RESERVATION is only NEEDED when the function actually spills (the
    // reserved pregs carry reload/store traffic). Carving 3 pregs off the top of
    // every class unconditionally shrinks the allocatable GR pool 16->13 (and XMM
    // 16->13), which can *itself induce spills* in a function that would otherwise
    // fit. So we allocate in up to two passes: pass 0 uses the FULL pool (reserve
    // 0) — if it spills nothing, no scratch is ever needed and we keep that denser
    // result; only if pass 0 spilled do we redo with reserve=RA_NSCRATCH so the
    // spill rewrite has its dedicated scratch pregs. This strictly reduces spills
    // vs the old always-reserve scheme, never causes a spilled function to lose
    // its scratch (a spilling function always runs the reserved pass), and stays
    // deterministic (so stage2==stage3 self-host holds). `scratch[]` is rebuilt
    // each pass to match the reserve in force. NOTE: pass 0's scratch[] is the
    // FULL-pool layout but is never consulted because pass 0 produced no spills.
    uint32_t saved_nslots = f->nslots;   // restore point if we must retry

    // Order vregs by interval start for the linear scan.
    uint32_t *order = CM_ARENA_NEW_N(a, uint32_t, f->next_vreg);
    uint32_t nlive = 0;
    for (uint32_t v = 0; v < f->next_vreg; v++) if (iv[v].live) order[nlive++] = v;
    // Insertion sort by (first asc, last asc) — deterministic, small N.
    for (uint32_t i = 1; i < nlive; i++) {
        uint32_t key = order[i];
        int32_t kf = iv[key].first, kl = iv[key].last;
        uint32_t j = i;
        while (j > 0 && (iv[order[j-1]].first > kf ||
                         (iv[order[j-1]].first == kf && iv[order[j-1]].last > kl))) {
            order[j] = order[j-1]; j--;
        }
        order[j] = key;
    }

    // Active sets per class (vreg ids, kept sorted by interval end ascending).
    uint32_t **active = CM_ARENA_NEW_N(a, uint32_t *, ri->n_classes);
    uint32_t  *nactive = CM_ARENA_NEW_N(a, uint32_t, ri->n_classes);
    // free reg bitsets per class (over physreg id space, max 64 regs)
    uint64_t  *busy = CM_ARENA_NEW_N(a, uint64_t, ri->n_classes);
    for (size_t c = 0; c < ri->n_classes; c++)
        active[c] = CM_ARENA_NEW_N(a, uint32_t, nlive ? nlive : 1);

    uint64_t caller_saved = t->cc.caller_saved;

    // ----- the linear scan, run in up to two passes (see SCRATCH RESERVATION) ---
    // Pass 0: reserve=0 (full pool). If it spills, Pass 1: reserve=RA_NSCRATCH.
    bool any_spill = false;
    for (int rpass = 0; rpass < 2; rpass++) {
        size_t reserve = (rpass == 0) ? 0 : RA_NSCRATCH;
        // (Re)build the class pools + scratch layout for this reserve level.
        for (size_t c = 0; c < ri->n_classes; c++) {
            pools[c].members = ri->classes[c].members;
            size_t total = ri->classes[c].n_members;
            size_t res = (total > reserve) ? reserve : 0;  // never starve tiny classes
            pools[c].n = total - res;
            for (uint32_t s = 0; s < RA_NSCRATCH; s++)
                scratch[c][s] = ri->classes[c].members[total - 1 - (s % (res ? res : 1))];
        }
        // Reset all mutable allocation state for a clean pass.
        for (uint32_t i = 0; i < f->next_vreg; i++) { f->vreg_assign[i] = -1; f->vreg_spill[i] = -1; }
        f->used_callee_saved = 0;
        f->nslots = saved_nslots;
        for (size_t c = 0; c < ri->n_classes; c++) { nactive[c] = 0; busy[c] = 0; }
        any_spill = false;

        for (uint32_t oi = 0; oi < nlive; oi++) {
            uint32_t v = order[oi];
            uint8_t c = iv[v].cls;
            int32_t start = iv[v].first;

            // Expire old intervals in this class whose end < start.
            uint32_t w = 0;
            for (uint32_t k = 0; k < nactive[c]; k++) {
                uint32_t av = active[c][k];
                if (iv[av].last < start && f->vreg_assign[av] >= 0) {
                    busy[c] &= ~(1ull << (uint32_t)f->vreg_assign[av]);
                } else {
                    active[c][w++] = av;
                }
            }
            nactive[c] = w;

            // Pick a register.
            uint32_t chosen = 0xFFFFFFFFu;
            // Prefer callee-saved if the value crosses a call; else prefer caller-saved.
            for (int pass = 0; pass < 2 && chosen == 0xFFFFFFFFu; pass++) {
                for (size_t mi = 0; mi < pools[c].n; mi++) {
                    uint32_t pr = pools[c].members[mi];
                    if (busy[c] & (1ull << pr)) continue;
                    if (iv[v].forbidden & (1ull << pr)) continue;  // clobbered across this range
                    bool is_caller = (caller_saved & (1ull << pr)) != 0;
                    bool want_caller = !iv[v].crosses_call;
                    if (pass == 0 && is_caller != want_caller) continue;
                    chosen = pr; break;
                }
            }

            if (chosen != 0xFFFFFFFFu) {
                f->vreg_assign[v] = (int32_t)chosen;
                busy[c] |= (1ull << chosen);
                if (!(caller_saved & (1ull << chosen)) && chosen != ri->sp_reg && chosen != ri->fp_reg)
                    f->used_callee_saved |= (1ull << chosen);
                // insert into active sorted by end
                uint32_t pos = nactive[c];
                active[c][pos] = v;
                while (pos > 0 && iv[active[c][pos-1]].last > iv[v].last) {
                    uint32_t tmp = active[c][pos-1]; active[c][pos-1] = active[c][pos]; active[c][pos] = tmp; pos--;
                }
                nactive[c]++;
            } else {
                any_spill = true;
                // Spill: pick active interval with furthest end (incl. current).
                uint32_t spill = v;
                for (uint32_t k = 0; k < nactive[c]; k++)
                    if (iv[active[c][k]].last > iv[spill].last) spill = active[c][k];
                if (spill == v) {
                    f->vreg_spill[v] = (int32_t)cm_mir_new_slot(f, 8, 8);
                } else {
                    // give current the spilled one's register, spill the other.
                    uint32_t pr = (uint32_t)f->vreg_assign[spill];
                    f->vreg_assign[v] = (int32_t)pr;
                    f->vreg_spill[spill] = (int32_t)cm_mir_new_slot(f, 8, 8);
                    f->vreg_assign[spill] = -1;
                    // replace spill with v in active
                    for (uint32_t k = 0; k < nactive[c]; k++)
                        if (active[c][k] == spill) { active[c][k] = v; break; }
                }
            }
        }
        // Pass 0 with the full pool succeeded with no spills => keep it (no scratch
        // needed). Otherwise loop once more with scratch reserved.
        if (!any_spill) break;
    }

    // ----- -Omax X1 OPTIMAL assignment (CM_RA_OPTIMAL=1) ---------------------
    // Replaces the greedy assignment above with an exact branch-and-bound that
    // minimises spills (then moves), reusing the SAME intervals + COMPLETE
    // fixed-PREG forbidden masks. Falls back to the greedy result (already in
    // vreg_assign/vreg_spill) on a too-large function or a budget timeout. With
    // NO env this whole block is skipped and codegen is byte-identical.
    {
        static int ra_opt_env = -1;
        if (ra_opt_env < 0) { const char *e = getenv("CM_RA_OPTIMAL"); ra_opt_env = (e && *e == '1') ? 1 : 0; }
        // Size gate: B&B is exponential in the worst case. Cap the per-class node
        // count; above it, keep the greedy result (the time-box / fallback).
        const uint32_t RA_OPT_MAX_NODES = 96;   // per class (B&B node budget is the
                                                // real time-box; cap bounds memory)
        const uint64_t RA_OPT_BUDGET    = 6000000ull;  // B&B expansions per class
        if (ra_opt_env && nlive > 0) {
            // Per-vreg reference count (spill-weight proxy), from the flat scan.
            uint32_t *refcnt = CM_ARENA_NEW_N(a, uint32_t, f->next_vreg ? f->next_vreg : 1);
            for (uint32_t v = 0; v < f->next_vreg; v++) refcnt[v] = 0;
            for (uint32_t p = 0; p < ninst; p++) {
                cm_mir_inst *in = flat[p].inst;
                for (uint16_t o = 0; o < in->noperands; o++) {
                    cm_mop *m = &in->operands[o];
                    if (m->kind == CM_MOP_VREG) refcnt[m->u.vreg]++;
                    else if (m->kind == CM_MOP_MEM) {
                        if (!m->u.mem.base_is_preg && m->u.mem.base != CM_VREG_NONE) refcnt[m->u.mem.base]++;
                        if (!m->u.mem.index_is_preg && m->u.mem.index != CM_VREG_NONE) refcnt[m->u.mem.index]++;
                    }
                }
            }
            // Decide reserve the same way greedy did: try reserve 0; if optimal
            // spills, redo at RA_NSCRATCH so the spill rewrite has its scratch.
            // We attempt classes independently but apply a result only if EVERY
            // class proved optimal at a coherent reserve (else keep greedy).
            // First check the per-class size gate over the WHOLE function.
            bool too_big = false;
            uint32_t *cls_count = CM_ARENA_NEW_N(a, uint32_t, ri->n_classes);
            for (size_t c = 0; c < ri->n_classes; c++) cls_count[c] = 0;
            for (uint32_t oi = 0; oi < nlive; oi++) cls_count[iv[order[oi]].cls]++;
            for (size_t c = 0; c < ri->n_classes; c++)
                if (cls_count[c] > RA_OPT_MAX_NODES) { too_big = true; break; }

            if (!too_big) {
                // Two reserve passes mirroring greedy. Build a fresh assignment in
                // scratch buffers; commit only if all classes prove optimal.
                int32_t *opt_assign = CM_ARENA_NEW_N(a, int32_t, f->next_vreg ? f->next_vreg : 1);
                int32_t *opt_spill  = CM_ARENA_NEW_N(a, int32_t, f->next_vreg ? f->next_vreg : 1);
                bool committed = false;
                for (int rpass = 0; rpass < 2 && !committed; rpass++) {
                    size_t reserve = (rpass == 0) ? 0 : RA_NSCRATCH;
                    for (size_t c = 0; c < ri->n_classes; c++) {
                        pools[c].members = ri->classes[c].members;
                        size_t total = ri->classes[c].n_members;
                        size_t res = (total > reserve) ? reserve : 0;
                        pools[c].n = total - res;
                        for (uint32_t s = 0; s < RA_NSCRATCH; s++)
                            scratch[c][s] = ri->classes[c].members[total - 1 - (s % (res ? res : 1))];
                    }
                    for (uint32_t v = 0; v < f->next_vreg; v++) { opt_assign[v] = -1; opt_spill[v] = -1; }
                    bool all_proved = true, opt_any_spill = false;

                    for (size_t c = 0; c < ri->n_classes && all_proved; c++) {
                        uint32_t nn = cls_count[c];
                        if (nn == 0) continue;
                        ra_opt_class cl = {0};
                        cl.members = pools[c].members; cl.nmembers = pools[c].n;
                        // callee-saved pregs that are in THIS class's pool (using one
                        // costs a prologue push/pop — the search prefers caller-saved).
                        cl.callee_saved = 0;
                        for (size_t mi2 = 0; mi2 < pools[c].n; mi2++) {
                            uint32_t pr2 = pools[c].members[mi2];
                            if (!(caller_saved & (1ull << pr2)) &&
                                pr2 != ri->sp_reg && pr2 != ri->fp_reg)
                                cl.callee_saved |= (1ull << pr2);
                        }
                        cl.nnodes = nn;
                        cl.nodes = CM_ARENA_NEW_N(a, ra_opt_node, nn);
                        cl.adjwords = (nn + 63u) / 64u; if (cl.adjwords == 0) cl.adjwords = 1;
                        cl.adj = CM_ARENA_NEW_N(a, uint64_t, (size_t)nn * cl.adjwords);
                        memset(cl.adj, 0, (size_t)nn * cl.adjwords * sizeof(uint64_t));
                        // Map original vreg -> node index for this class.
                        // Collect class members in deterministic `order` order.
                        uint32_t k = 0;
                        for (uint32_t oi = 0; oi < nlive; oi++) {
                            uint32_t v = order[oi];
                            if (iv[v].cls != c) continue;
                            cl.nodes[k].v = v; cl.nodes[k].first = iv[v].first;
                            cl.nodes[k].last = iv[v].last; cl.nodes[k].forbidden = iv[v].forbidden;
                            cl.nodes[k].weight = refcnt[v] ? refcnt[v] : 1;
                            k++;
                        }
                        // Interference = interval overlap (same test as greedy expiry).
                        for (uint32_t i = 0; i < nn; i++)
                            for (uint32_t j = i + 1; j < nn; j++) {
                                if (cl.nodes[i].first <= cl.nodes[j].last &&
                                    cl.nodes[j].first <= cl.nodes[i].last) {
                                    cl.adj[(size_t)i*cl.adjwords + j/64u] |= (1ull << (j%64u));
                                    cl.adj[(size_t)j*cl.adjwords + i/64u] |= (1ull << (i%64u));
                                }
                            }
                        // Move affinities: instructions flagged is_move with a vreg
                        // def[0] and vreg use[1] of THIS class — map to node indices.
                        uint32_t mcap = ninst, mn = 0;
                        uint32_t (*moves)[2] = (uint32_t(*)[2])CM_ARENA_NEW_N(a, uint32_t, (size_t)(mcap?mcap:1)*2);
                        for (uint32_t p = 0; p < ninst; p++) {
                            cm_mir_inst *in = flat[p].inst;
                            if (!in->is_move || in->noperands < 2) continue;
                            cm_mop *d = &in->operands[0], *s = &in->operands[1];
                            if (d->kind != CM_MOP_VREG || s->kind != CM_MOP_VREG) continue;
                            if (iv[d->u.vreg].cls != c || iv[s->u.vreg].cls != c) continue;
                            // find node indices
                            int ai = -1, bi = -1;
                            for (uint32_t t2 = 0; t2 < nn; t2++) {
                                if (cl.nodes[t2].v == d->u.vreg) ai = (int)t2;
                                if (cl.nodes[t2].v == s->u.vreg) bi = (int)t2;
                            }
                            if (ai < 0 || bi < 0 || ai == bi) continue;
                            // move-related nodes that interfere can't coalesce; skip.
                            if (RA_OPT_TST(cl.adj, ai, bi, cl.adjwords)) continue;
                            if (mn < mcap) { moves[mn][0] = (uint32_t)ai; moves[mn][1] = (uint32_t)bi; mn++; }
                        }
                        cl.moves = moves; cl.nmoves = mn;

                        ra_opt_state st = {0};
                        st.best_color = CM_ARENA_NEW_N(a, int32_t, nn);
                        st.cur_color  = CM_ARENA_NEW_N(a, int32_t, nn);
                        for (uint32_t i = 0; i < nn; i++) { st.best_color[i] = -1; st.cur_color[i] = -1; }
                        st.best_cost = UINT64_MAX;
                        st.node_budget = RA_OPT_BUDGET;
                        st.proved = true;
                        ra_opt_search(&cl, &st, 0, 0, 0, 0);
                        if (!st.proved || st.best_cost == UINT64_MAX) { all_proved = false; break; }
                        // Write this class's optimal colors into opt_*.
                        for (uint32_t i = 0; i < nn; i++) {
                            uint32_t v = cl.nodes[i].v;
                            if (st.best_color[i] >= 0) opt_assign[v] = st.best_color[i];
                            else { opt_spill[v] = 0 /*placeholder; real slot below*/; opt_any_spill = true; }
                        }
                    }

                    if (!all_proved) continue;       // try next reserve / fall back
                    // If this pass spilled but used reserve 0, redo at reserve>0 so
                    // the spill rewrite has dedicated scratch (mirrors greedy).
                    if (opt_any_spill && reserve == 0) continue;
                    // COMMIT: install opt_* into the function, allocating real spill
                    // slots and rebuilding used_callee_saved from the chosen pregs.
                    f->nslots = saved_nslots;
                    f->used_callee_saved = 0;
                    for (uint32_t v = 0; v < f->next_vreg; v++) {
                        f->vreg_assign[v] = -1; f->vreg_spill[v] = -1;
                    }
                    for (uint32_t v = 0; v < f->next_vreg; v++) {
                        if (!iv[v].live) continue;
                        if (opt_assign[v] >= 0) {
                            uint32_t pr = (uint32_t)opt_assign[v];
                            f->vreg_assign[v] = (int32_t)pr;
                            if (!(caller_saved & (1ull << pr)) && pr != ri->sp_reg && pr != ri->fp_reg)
                                f->used_callee_saved |= (1ull << pr);
                        } else if (opt_spill[v] == 0) {
                            f->vreg_spill[v] = (int32_t)cm_mir_new_slot(f, 8, 8);
                        }
                    }
                    committed = true;
                }
                // If never committed, the greedy result (untouched) stands.
            }
        }
    }

    // Optional spill-accounting (CM_RA_STATS=1): report per-function spill count
    // and vreg count to stderr. Test-only; off by default so it never perturbs a
    // normal compile. Used to measure the allocator's effectiveness on tests/bench.
    {
        static int ra_stats = -1;
        if (ra_stats < 0) { const char *e = getenv("CM_RA_STATS"); ra_stats = (e && *e == '1') ? 1 : 0; }
        if (ra_stats) {
            uint32_t nsp = 0;
            for (uint32_t v = 0; v < f->next_vreg; v++) if (f->vreg_spill[v] >= 0) nsp++;
            fprintf(stderr, "RA_STATS %s vregs=%u spills=%u\n",
                    f->name ? f->name : "?", f->next_vreg, nsp);
        }
    }

    // ---- Rewrite spilled vregs: insert reload before use, store after def. ----
    // Each DISTINCT spilled vreg referenced by an instruction gets its OWN
    // reserved scratch preg (scratch[c][0..]), so a two-address `op dst,src` with
    // both operands spilled does not collapse both onto one scratch (which would
    // make the reload of `src` overwrite the reload of `dst`). The scratch pregs
    // are reserved out of the allocatable pool above, so they never collide with a
    // live value. A reload is emitted before the instruction for each use, and a
    // single store after the instruction for each def (a vreg that is both use and
    // def — the two-address case — reloads before and stores after, sharing one
    // scratch). MEM base/index spills are rewritten too.
    if (f->nslots > 0) {
        for (uint32_t bi = 0; bi < f->nblocks; bi++) {
            cm_mir_block *b = f->blocks[bi];
            for (cm_mir_inst *in = b->first; in; ) {
                cm_mir_inst *nxt = in->next;
                // Map each distinct spilled vreg in this inst to a scratch slot.
                cm_vreg seen[RA_NSCRATCH];
                uint8_t  seen_cls[RA_NSCRATCH];
                uint32_t nseen = 0;
                bool def_seen[RA_NSCRATCH] = { false };
                for (uint16_t o = 0; o < in->noperands; o++) {
                    cm_mop *m = &in->operands[o];
                    // Gather the (vreg, is_use, is_def, size) tuples this operand
                    // contributes (a MEM operand contributes its base+index as uses).
                    cm_vreg tv[2]; bool tu[2], td[2]; uint8_t tsz[2]; uint32_t nt = 0;
                    if (m->kind == CM_MOP_VREG && f->vreg_spill[m->u.vreg] >= 0) {
                        tv[nt] = m->u.vreg; tu[nt] = m->is_use; td[nt] = m->is_def;
                        tsz[nt] = m->size ? m->size : 8; nt++;
                    } else if (m->kind == CM_MOP_MEM) {
                        if (!m->u.mem.base_is_preg && m->u.mem.base != CM_VREG_NONE &&
                            f->vreg_spill[m->u.mem.base] >= 0) {
                            tv[nt] = m->u.mem.base; tu[nt] = true; td[nt] = false; tsz[nt] = 8; nt++;
                        }
                        if (!m->u.mem.index_is_preg && m->u.mem.index != CM_VREG_NONE &&
                            f->vreg_spill[m->u.mem.index] >= 0) {
                            tv[nt] = m->u.mem.index; tu[nt] = true; td[nt] = false; tsz[nt] = 8; nt++;
                        }
                    }
                    for (uint32_t k = 0; k < nt; k++) {
                        cm_vreg target = tv[k];
                        uint8_t c = f->vreg_class[target];
                        // Find or allocate a scratch slot for this distinct vreg.
                        uint32_t si = 0; bool found = false;
                        for (; si < nseen; si++) if (seen[si] == target) { found = true; break; }
                        if (!found) {
                            if (nseen >= RA_NSCRATCH) {
                                // More distinct spilled vregs in one instruction than
                                // reserved scratch pregs — an allocator invariant broke.
                                return CM_ERR_INTERNAL;
                            }
                            si = nseen; seen[si] = target; seen_cls[si] = c; nseen++;
                        }
                        uint32_t scr = scratch[c][si];
                        // A scratch preg used for reload/spill traffic is clobbered
                        // by this function. If that preg is callee-saved (the scratch
                        // pool is carved from the TOP of each class, which on x86-64
                        // includes r15/r14/rbx), the prologue MUST still save and
                        // restore it — the caller relies on it being preserved.
                        // Clearing the bit here (the old "scratch is volatile usage")
                        // produced a function that clobbered a callee-saved register
                        // without saving it: a real ABI-violating miscompile.
                        if (!(caller_saved & (1ull << scr)) &&
                            scr != ri->sp_reg && scr != ri->fp_reg)
                            f->used_callee_saved |= (1ull << scr);
                        uint32_t slot = (uint32_t)f->vreg_spill[target];
                        if (tu[k]) {
                            cm_mir_inst *ld = cm_mir_inst_alloc(f, CM_MIR_OP_RELOAD, 2);
                            ld->operands[0] = cm_mop_preg(scr, true, false, tsz[k]);
                            ld->operands[1] = cm_mop_frame(slot);
                            ld->comment = "reload";
                            cm_mir_insert_before(b, in, ld);
                        }
                        // Rewrite the operand reference to the scratch preg.
                        if (m->kind == CM_MOP_VREG) {
                            m->kind = CM_MOP_PREG; m->u.preg = scr;
                        } else { // MEM
                            if (m->u.mem.base == target && !m->u.mem.base_is_preg) {
                                m->u.mem.base = scr; m->u.mem.base_is_preg = true;
                            }
                            if (m->u.mem.index == target && !m->u.mem.index_is_preg) {
                                m->u.mem.index = scr; m->u.mem.index_is_preg = true;
                            }
                        }
                        if (td[k]) def_seen[si] = true;
                    }
                }
                // Emit one store-after for each distinct spilled vreg that is defined.
                for (uint32_t si = 0; si < nseen; si++) {
                    if (!def_seen[si]) continue;
                    uint32_t scr = scratch[seen_cls[si]][si];
                    uint32_t slot = (uint32_t)f->vreg_spill[seen[si]];
                    cm_mir_inst *st = cm_mir_inst_alloc(f, CM_MIR_OP_SPILL, 2);
                    st->operands[0] = cm_mop_frame(slot);
                    st->operands[1] = cm_mop_preg(scr, false, true, 8);
                    st->comment = "spill";
                    cm_mir_insert_after(b, in, st);
                }
                in = nxt;
            }
        }
    }
    #undef RA_NSCRATCH
    #undef RA_OPT_TST

    return CM_OK;
}
