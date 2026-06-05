// cm_dse.c — dead store elimination (docs/06 §6.3, exploiting CM_AN_ALIAS).
//
// A store is DEAD if a later store on the same straight-line path overwrites
// exactly the same location (MUST-alias, identical access type) BEFORE any
// memory operation that could observe the first store's value. Removing it is
// then unobservable. This is the dual of gvn's store-to-load forwarding: where
// gvn forwards a value FROM a dominating store, dse deletes a store whose value
// is fully clobbered before it can be read.
//
// CORRECTNESS OVER COVERAGE (the brief). dse is the most dangerous of the three
// memory transforms — deleting a write that is actually observed miscompiles
// silently. So this pass is deliberately conservative and gated strictly on the
// alias oracle:
//
//   * BLOCK-LOCAL ONLY. We reason about a single straight-line region (one basic
//     block). A later store in a *successor* block does not necessarily execute
//     on every path, so cross-block DSE needs a full post-dominance + memory-SSA
//     clobber proof; doing it unsoundly is a prime miscompile source, so it is
//     intentionally deferred (v1).
//
//   * A pending (candidate-dead) store to L is KILLED — i.e. proven observed,
//     removed from the candidate set — by ANY of:
//       - a load that MAY-alias L (the value is read);
//       - a call / inline-asm (may read L through an escaped pointer, or have
//         arbitrary memory effects);
//       - a volatile / atomic-ish access (opaque ordering);
//       - the block terminator (RET in particular: an escaped local or any
//         non-local object may be read by the caller after return).
//     A pending store survives ONLY across instructions the oracle proves do
//     NOT alias it (CM_ALIAS_NO), plus pure value-producing instructions.
//
//   * A store is DELETED only when a *later* store to the SAME location is found
//     while the earlier one is still pending, with MUST-alias (same pointer SSA
//     value resolves MUST in the oracle) AND identical access type AND identical
//     alignment — so the later write fully covers every byte the earlier wrote.
//
//   * NEVER delete a volatile store (observable by definition). The earlier
//     store's deletion is also suppressed if EITHER store is volatile.
//
// Because the kill rules above already drop a pending store on the FIRST
// may-alias read or call, escape does not need separate handling: a store whose
// location escapes is killed at the next call / at the terminator before we
// could ever delete it. We rely on the oracle's MAY answer being conservative.
//
// STATUS — IMPLEMENTED + REGISTERED, BUT NOT YET SEQUENCED INTO -O2/-O3.
// This transform is sound (it deletes only stores fully overwritten by a later
// MUST-alias store before any may-alias read; verified on its own IR and on a
// dual-oracle differential of the transformed output). However, enabling it
// surfaced a SEPARATE, PRE-EXISTING backend miscompile: when a function has a
// DEAD INTEGER ARGUMENT, the backend's argument register assignment reads the
// wrong argument. DSE creates such dead args by removing the store that was the
// argument's only use, so sequencing DSE would turn that latent backend bug
// into visible miscompiles. The backend bug reproduces on the PRISTINE compiler
// at -O0 with hand-written dead-arg source:
//     int f(int*p,int*q,int v1,int v2,int w){ (void)v1; *q=w; *p=v2; return *p; }
//   -> cm returns v1 (wrong); gcc/clang return v2.
// So it is NOT a DSE defect. The pass body here is correct and ready; re-add
// "dse" right after "gvn" in cm_pipeline.c's O2/O3 SEQ once the backend
// argument-lowering bug is fixed.
//
// Requires CM_AN_ALIAS. Preserves everything except that it removes store
// instructions (no CFG / value changes — stores produce no SSA result), so it
// preserves CFG/DOM/POSTDOM/LOOP.
#include "cm_passes.h"

#include <string.h>

#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_opt_internal.h"
#include "cm_pass.h"

// One pending (not-yet-observed) store, candidate for deletion if a later
// MUST-alias store of identical (ty,align) overwrites it first.
typedef struct {
    cm_inst        *store;   // the store instruction (so we can unlink it)
    const cm_value *ptr;     // its destination pointer
    const cm_type  *ty;      // its access type
    uint32_t        align;   // its access alignment
} pend_store;

typedef struct {
    pend_store *e;
    uint32_t    n;
    uint32_t    cap;
    cm_arena   *arena;
} pend_table;

static void pend_clear(pend_table *pt) { pt->n = 0; }

// Drop every pending store the oracle does NOT prove disjoint from a read/clobber
// of (rptr,rty). A null rptr means an opaque clobber/read (call, asm, terminator,
// volatile) that kills everything.
static void pend_kill_read(pend_table *pt, const cm_aliasinfo *ai,
                           const cm_value *rptr, const cm_type *rty) {
    if (!rptr) { pt->n = 0; return; }
    uint32_t w = 0;
    for (uint32_t i = 0; i < pt->n; i++) {
        cm_alias_kind k = cm_alias_query(ai, pt->e[i].ptr, pt->e[i].ty,
                                         rptr, rty);
        if (k == CM_ALIAS_NO)            // provably disjoint: store still unobserved
            pt->e[w++] = pt->e[i];
        // MAY / MUST: the read observes (or may observe) the stored value -> the
        // store is live; remove it from the candidate set.
    }
    pt->n = w;
}

static void pend_add(pend_table *pt, cm_inst *store, const cm_value *ptr,
                     const cm_type *ty, uint32_t align) {
    if (pt->n == pt->cap) {
        uint32_t nc = pt->cap ? pt->cap * 2 : 8;
        pend_store *ne = CM_ARENA_NEW_N(pt->arena, pend_store, nc);
        if (pt->n) memcpy(ne, pt->e, pt->n * sizeof(pend_store));
        pt->e = ne; pt->cap = nc;
    }
    pt->e[pt->n++] = (pend_store){ .store = store, .ptr = ptr,
                                   .ty = ty, .align = align };
}

cm_pass_result cm_pass_dse_run(cm_pass_ctx *ctx, cm_func *f) {
    if (f->nblocks == 0 || !f->is_definition) return cm_unchanged();
    const cm_aliasinfo *ai = cm_pm_alias(ctx, f);
    cm_arena *a = ctx->arena;

    pend_table pt = { .arena = a };
    bool changed = false;

    // Collect dead stores per block, then unlink after the block walk so we never
    // mutate the list we are iterating.
    enum { DEAD_CAP_HINT = 16 };
    cm_inst **dead = CM_ARENA_NEW_N(a, cm_inst *, DEAD_CAP_HINT);
    uint32_t dead_cap = DEAD_CAP_HINT, ndead = 0;

    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_block *b = f->blocks[bi];
        pend_clear(&pt);

        for (cm_inst *i = b->first; i; i = i->next) {
            switch (i->op) {
                case CM_OP_STORE: {
                    const cm_value *ptr = i->operands[1];
                    const cm_type  *ty  = i->x.mem.ty;
                    uint32_t        al  = i->x.mem.align;
                    bool vol = (i->flags & CM_FLAG_VOLATILE) != 0;

                    // A non-volatile store to a location MUST-aliased by a still-
                    // pending non-volatile store of the SAME (ty,align) makes that
                    // pending store dead: it is fully overwritten before any read.
                    if (!vol) {
                        for (uint32_t p = 0; p < pt.n; p++) {
                            if (pt.e[p].ty != ty || pt.e[p].align != al) continue;
                            cm_alias_kind k = cm_alias_query(
                                ai, pt.e[p].ptr, pt.e[p].ty, ptr, ty);
                            if (k != CM_ALIAS_MUST) continue;
                            // pt.e[p].store is dead — its bytes are clobbered.
                            if (ndead == dead_cap) {
                                uint32_t nc = dead_cap * 2;
                                cm_inst **nd = CM_ARENA_NEW_N(a, cm_inst *, nc);
                                memcpy(nd, dead, ndead * sizeof(cm_inst *));
                                dead = nd; dead_cap = nc;
                            }
                            dead[ndead++] = pt.e[p].store;
                            // Remove it from pending (replace with last).
                            pt.e[p] = pt.e[--pt.n];
                            p--;
                        }
                    }

                    // This store first CLOBBERS any pending store it may overwrite
                    // partially (a MAY-alias store could overwrite some bytes; we
                    // simply stop treating the older one as a clean candidate when
                    // it is not a full MUST overwrite). Conservatively, a store is
                    // a write, not a read: it does NOT make an older store live
                    // (the older value is gone, not observed). So we do NOT kill
                    // pending entries on a may-alias store here. But a MAY-alias
                    // overwrite means we can no longer prove the OLDER store is
                    // fully covered by a single later MUST store, which we already
                    // handled above (only MUST deletes). Pending entries that this
                    // store may-but-not-must overwrite stay pending against a
                    // *future* MUST store of their own location — still sound.
                    //
                    // Finally, register this (non-volatile) store as a new pending
                    // candidate. A volatile store is observable: never a candidate,
                    // and it also acts as an opaque ordering barrier that could be
                    // observed, so kill all pending (treat like a read).
                    if (vol) {
                        pend_kill_read(&pt, ai, nullptr, nullptr);
                    } else {
                        pend_add(&pt, i, ptr, ty, al);
                    }
                    break;
                }
                case CM_OP_LOAD: {
                    const cm_value *ptr = i->operands[0];
                    const cm_type  *ty  = i->x.mem.ty;
                    if (i->flags & CM_FLAG_VOLATILE) {
                        // volatile load: opaque ordering + may observe -> kill all.
                        pend_kill_read(&pt, ai, nullptr, nullptr);
                    } else {
                        pend_kill_read(&pt, ai, ptr, ty);
                    }
                    break;
                }
                case CM_OP_CALL:
                case CM_OP_INLINE_ASM:
                    // Arbitrary memory effects / may read escaped objects.
                    pend_kill_read(&pt, ai, nullptr, nullptr);
                    break;
                case CM_OP_RET:
                case CM_OP_BR:
                case CM_OP_CONDBR:
                case CM_OP_SWITCH:
                case CM_OP_UNREACHABLE:
                    // End of the straight-line region. RET may expose escaped
                    // locals / any non-local store to the caller. Conservatively
                    // treat the terminator as a read of everything: nothing
                    // pending is dead at block exit (block-local soundness).
                    pend_kill_read(&pt, ai, nullptr, nullptr);
                    break;
                default:
                    // Pure value-producing instruction: no memory effect, leaves
                    // pending stores untouched. (ALLOCA/GEP/casts/arith/etc.)
                    break;
            }
        }
    }

    if (ndead == 0) return cm_unchanged();
    for (uint32_t i = 0; i < ndead; i++) {
        cm_opt_inst_unlink(dead[i]);
        changed = true;
    }
    if (!changed) return cm_unchanged();

    // Only store instructions removed (no SSA results, no CFG edits): everything
    // is preserved.
    return (cm_pass_result){ .changed = true, .preserved = CM_AN_ALL };
}
