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

    return CM_OK;
}
