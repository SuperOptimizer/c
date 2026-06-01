// cm_regalloc.c — generic linear-scan register allocator (docs/07 §4).
//
// Target-neutral: driven by cm_target_desc register classes + the MIR operand
// model. See cm_regalloc.h for the contract.
#include "cm_regalloc.h"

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

    // Build naive live intervals over linear order. At -O0 isel keeps values in
    // simple ranges; a conservative [min,max] interval is correct (over-approx).
    ra_interval *iv = CM_ARENA_NEW_N(a, ra_interval, f->next_vreg);
    memset(iv, 0, f->next_vreg * sizeof *iv);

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
    for (uint32_t p = 0; p < ninst; p++) {
        uint64_t cl = flat[p].inst->implicit_defs;
        if (!cl) continue;
        for (uint32_t v = 0; v < f->next_vreg; v++)
            if (iv[v].live && iv[v].first < (int32_t)p && iv[v].last > (int32_t)p)
                iv[v].forbidden |= cl;
    }

    // Per-class physical pools.
    const cm_reginfo *ri = t->regs;
    ra_pool *pools = CM_ARENA_NEW_N(a, ra_pool, ri->n_classes);
    for (size_t c = 0; c < ri->n_classes; c++) {
        pools[c].members = ri->classes[c].members;
        pools[c].n = ri->classes[c].n_members;
    }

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
    for (size_t c = 0; c < ri->n_classes; c++) {
        active[c] = CM_ARENA_NEW_N(a, uint32_t, nlive ? nlive : 1);
        nactive[c] = 0; busy[c] = 0;
    }

    uint64_t caller_saved = t->cc.caller_saved;

    // Helper: try to grab a free preg of class c, avoiding caller-saved if asked.
    // Returns preg id or 0xFFFFFFFF.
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

    // ---- Rewrite spilled vregs: insert reload before use, store after def. ----
    // Spilled vregs use a fixed scratch preg per class (last pool member) for the
    // load/store traffic; correct at -O0 since each access is materialized.
    if (f->nslots > 0) {
        for (uint32_t bi = 0; bi < f->nblocks; bi++) {
            cm_mir_block *b = f->blocks[bi];
            for (cm_mir_inst *in = b->first; in; ) {
                cm_mir_inst *nxt = in->next;
                for (uint16_t o = 0; o < in->noperands; o++) {
                    cm_mop *m = &in->operands[o];
                    cm_vreg target = CM_VREG_NONE;
                    if (m->kind == CM_MOP_VREG) target = m->u.vreg;
                    if (target == CM_VREG_NONE || f->vreg_spill[target] < 0) continue;
                    // Already handled by assign? spilled => assign<0.
                    uint8_t c = f->vreg_class[target];
                    uint32_t scratch = pools[c].members[pools[c].n - 1];
                    f->used_callee_saved &= ~(1ull << scratch); // scratch is volatile usage
                    uint32_t slot = (uint32_t)f->vreg_spill[target];
                    if (m->is_use) {
                        // load slot -> scratch ; replace operand with scratch
                        cm_mir_inst *ld = cm_mir_inst_alloc(f, CM_MIR_OP_RELOAD, 2);
                        ld->operands[0] = cm_mop_preg(scratch, true, false, m->size ? m->size : 8);
                        ld->operands[1] = cm_mop_frame(slot);
                        ld->comment = "reload";
                        cm_mir_insert_before(b, in, ld);
                    }
                    m->kind = CM_MOP_PREG;
                    m->u.preg = scratch;
                    if (m->is_def) {
                        cm_mir_inst *st = cm_mir_inst_alloc(f, CM_MIR_OP_SPILL, 2);
                        st->operands[0] = cm_mop_frame(slot);
                        st->operands[1] = cm_mop_preg(scratch, false, true, m->size ? m->size : 8);
                        st->comment = "spill";
                        cm_mir_insert_after(b, in, st);
                    }
                }
                in = nxt;
            }
        }
    }

    return CM_OK;
}
