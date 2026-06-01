// cm_opt_cfg.h — CFG/IR-edit helpers shared by the Set-C loop+module transforms
// (licm / unroll / inline / globaldce). Deterministic, arena-allocating, and
// careful to keep the transformed IR in the canonical shape the verifier
// (cm_irverify.c) and the analyses (cm_analysis.c) expect:
//
//   * f->blocks[] kept in a valid reverse-postorder (check_ssa assumes RPO so
//     its idom fixpoint converges; we re-establish RPO after structural edits).
//   * exactly one terminator per block, at the end of the intrusive inst list.
//   * phi edges (cm_inst.x.phi) kept in sync (their pred pointers are updated
//     when a predecessor block is spliced/redirected).
//
// No UB exploitation here; UB-gated rewrites are decided in the passes via
// cm_assume_active (docs/06 §10-I1). Naming is cm_optcfg_* to stay clear of the
// cm_opt_* value-numbering helpers in cm_opt_internal.h.
#ifndef CM_OPT_CM_OPT_CFG_H
#define CM_OPT_CM_OPT_CFG_H

#include "cm_ir.h"

// CFG successor enumeration off the terminator. Writes up to `cap` successor
// block pointers into `out`, returns the count (0 for ret/unreachable). For a
// switch this includes the default plus every case dest, in case-list order.
[[nodiscard]] uint32_t cm_optcfg_succs(const cm_block *b, cm_block **out,
                                       uint32_t cap);

// Largest fan-out a single block can have (switch: default + ncases). Used to
// size a successor scratch buffer before calling cm_optcfg_succs.
[[nodiscard]] uint32_t cm_optcfg_max_succs(const cm_func *f);

// Re-establish a valid reverse-postorder for f->blocks[] (DFS from entry,
// successors visited in terminator order — identical to cm_analysis.c so the
// analysis RPO and the layout RPO agree). Unreachable blocks are appended after
// the reachable prefix in their prior relative order (never dropped). Block ids
// are NOT renumbered (ids stay stable for analysis id-indexing); only the
// f->blocks[] array order changes.
void cm_optcfg_reorder_rpo(cm_func *f);

// Remove block `b` from f->blocks[] (compacting the array). Does not unlink it
// from any CFG edges — the caller must have already redirected/removed every
// edge into `b`. Used by globaldce-style cleanup and unreachable removal.
void cm_optcfg_remove_block(cm_func *f, const cm_block *b);

// Redirect every CFG edge target equal to `from` to `to` in block `b`'s
// terminator (br/condbr/switch), mutating the terminator in place. Returns the
// number of edges redirected.
uint32_t cm_optcfg_redirect_edge(cm_block *b, cm_block *from, cm_block *to);

// In every leading phi of `b`, rename predecessor `from` to `to` (the incoming
// value is unchanged). Used when a block is spliced between an existing
// predecessor and `b` (e.g. preheader insertion).
void cm_optcfg_phi_rename_pred(cm_block *b, cm_block *from, cm_block *to);

// Move instruction `i` out of its current block and splice it immediately before
// `before` in before's block, updating i->parent. `i` must not be a terminator.
void cm_optcfg_move_before(cm_inst *i, cm_inst *before);

// Append a fresh, already-built instruction `i` to the end of block `b`'s inst
// list (before is none). Sets i->parent. Caller fills opcode/operands/payload.
void cm_optcfg_append(cm_block *b, cm_inst *i);

// True if `i` has an observable side effect (store/call/volatile/terminator) so
// it may never be removed or hoisted without proving safety.
[[nodiscard]] bool cm_optcfg_has_side_effects(const cm_inst *i);

// True if `i` may fault/trap if executed on a path that would not otherwise
// reach it (load, integer div/rem). Speculating these is assumption-gated.
[[nodiscard]] bool cm_optcfg_may_fault(const cm_inst *i);

#endif // CM_OPT_CM_OPT_CFG_H
