// cm_opt_internal.h — shared helpers for the transform passes (M5).
//
// These utilities live alongside the passes (NOT part of the public seam). They
// give the redundancy passes (cse/gvn) a uniform, DETERMINISTIC way to value-
// number instructions, query side effects, and perform value replacement on an
// IR that carries no use-list: replacement rewrites operand pointers by scanning
// instructions in stable order (docs/06 §4.8). Pure C23, arena-allocated.
#ifndef CM_OPT_CM_OPT_INTERNAL_H
#define CM_OPT_CM_OPT_INTERNAL_H

#include <stdbool.h>
#include <stdint.h>

#include "cm_arena.h"
#include "cm_ir.h"

// ---------------------------------------------------------------------------
// Side-effect / movability predicates.
//
// cm_opt_inst_has_side_effects: true if removing or reordering the instruction
// could change observable behavior (stores, calls, volatile, terminators,
// allocas, division which may trap). Such instructions are never candidates for
// pure value-number CSE/GVN of their *result* (loads are handled specially by
// gvn's redundant-load elimination, which proves no intervening clobber).
[[nodiscard]] bool cm_opt_inst_has_side_effects(const cm_inst *i);

// cm_opt_inst_is_pure_vn_candidate: true if the instruction computes a value
// that is a deterministic, side-effect-free function of its operands and may be
// CSE'd by pure SSA value numbering (no memory, no control flow, no trap risk
// unless an applicable assumption permits). LOAD is excluded here (gvn handles
// it via the alias oracle).
[[nodiscard]] bool cm_opt_inst_is_pure_vn_candidate(const cm_inst *i);

// ---------------------------------------------------------------------------
// Value replacement on a use-list-free IR.
//
// A redirect table maps an instruction-result value to the (dominating)
// equivalent value that should replace every use of it. The table is applied in
// one deterministic sweep: every operand slot of every instruction, every phi
// incoming value, and every switch-case constant in the function is rewritten,
// following redirect chains to a fixpoint (a replacement target may itself be
// redirected). Replacement NEVER rewrites a value to itself and NEVER follows a
// cycle (chains are acyclic by construction: a redirect always points at a
// strictly-dominating, earlier-numbered value).
typedef struct cm_opt_redirect cm_opt_redirect;

// Create an empty redirect table on `arena`, sized for up to `nslots` entries.
[[nodiscard]] cm_opt_redirect *cm_opt_redirect_new(cm_arena *arena,
                                                   uint32_t nslots);

// Record "replace all uses of `from` with `to`". Both must be non-null and
// distinct; `from` must be an instruction result.
void cm_opt_redirect_add(cm_opt_redirect *r, const cm_value *from,
                         const cm_value *to);

// Number of redirects recorded.
[[nodiscard]] uint32_t cm_opt_redirect_count(const cm_opt_redirect *r);

// Resolve a value through the redirect chain (returns `v` if not redirected).
[[nodiscard]] const cm_value *cm_opt_redirect_resolve(const cm_opt_redirect *r,
                                                      const cm_value *v);

// Apply all recorded redirects to every operand use in `f`, then unlink the
// redirected (now-dead) defining instructions from their blocks. Returns true if
// anything was rewritten. Deterministic: blocks in layout order, instructions in
// list order.
bool cm_opt_redirect_apply(cm_opt_redirect *r, cm_func *f);

// Unlink a single instruction from its parent block's intrusive list. The inst
// must have no remaining uses (caller's responsibility).
void cm_opt_inst_unlink(cm_inst *i);

// ---------------------------------------------------------------------------
// Additional list-mutation + use-rewrite primitives used by the Set-A scalar
// passes (mem2reg/sccp/instcombine/simplifycfg). All are deterministic and
// arena-free (they only relink existing arena objects).
// ---------------------------------------------------------------------------

// Insert `n` immediately after the phi prefix of block `b` (i.e. before the
// first non-phi instruction, or at the end if the block is all phis). Used to
// place freshly-built phis while preserving the "phis come first" invariant
// (verifier §11.2).
void cm_opt_insert_after_phis(cm_block *b, cm_inst *n);

// Insert `n` immediately before `before` within `before`'s block.
void cm_opt_insert_before(cm_inst *n, cm_inst *before);

// Replace EVERY use of `old_v` with `new_v` across the whole function `f`:
// instruction operands, phi incoming values, and switch-case constants. A
// full deterministic scan (block layout order, then instruction list order),
// since CMIR keeps no use-list. No-op if old_v == new_v.
void cm_opt_replace_all_uses(cm_func *f, const cm_value *old_v,
                             const cm_value *new_v);

// The i1 constant `v` (true/false) for `m` — used pervasively by sccp/
// instcombine when folding comparisons / boolean idioms.
[[nodiscard]] static inline const cm_value *cm_opt_const_bool(cm_module *m, bool v) {
    return cm_const_int_u64(m, cm_ty_int(m, 1), v ? 1u : 0u);
}

// ---------------------------------------------------------------------------
// Small id-keyed worklist (block ids / value ids). Deterministic: callers seed
// it in RPO/id order and it preserves push order for FIFO drains where needed
// (here used LIFO; the seeding order is what determinism depends on, docs/06
// §4.8). Arena-backed; never frees.
// ---------------------------------------------------------------------------
typedef struct cm_opt_worklist {
    uint32_t *items;
    uint32_t  n;
    uint32_t  cap;
    cm_arena *arena;
} cm_opt_worklist;

static inline void cm_opt_wl_init(cm_opt_worklist *w, cm_arena *a, uint32_t hint) {
    w->arena = a;
    w->cap = hint ? hint : 8;
    w->items = CM_ARENA_NEW_N(a, uint32_t, w->cap);
    w->n = 0;
}
static inline void cm_opt_wl_push(cm_opt_worklist *w, uint32_t v) {
    if (w->n == w->cap) {
        uint32_t nc = w->cap * 2;
        uint32_t *ni = CM_ARENA_NEW_N(w->arena, uint32_t, nc);
        for (uint32_t i = 0; i < w->n; i++) ni[i] = w->items[i];
        w->items = ni;
        w->cap = nc;
    }
    w->items[w->n++] = v;
}
[[nodiscard]] static inline bool cm_opt_wl_empty(const cm_opt_worklist *w) {
    return w->n == 0;
}
[[nodiscard]] static inline uint32_t cm_opt_wl_pop(cm_opt_worklist *w) {
    return w->items[--w->n];
}

#endif // CM_OPT_CM_OPT_INTERNAL_H
