// cm_regalloc.h — generic linear-scan register allocator (docs/07 §4).
//
// TARGET-NEUTRAL: the allocator core is driven entirely by cm_target_desc
// register classes and the MIR operand model (cm_mir.h). Both co-equal backends
// reuse it; only the register file and class membership differ (supplied by the
// descriptor). The allocator:
//   * computes live intervals over a linearized instruction numbering,
//   * assigns physical registers per class via the classic linear-scan sweep
//     (active set ordered by interval end), with caller-saved registers avoided
//     across call sites for values live across them,
//   * spills to abstract frame slots when a class runs out, rewriting MIR with
//     reload/store around each use/def (a simple, correct -O0 spiller),
//   * records used callee-saved registers and per-vreg assignment on the func.
//
// After it returns, every CM_MOP_VREG either has func->vreg_assign[v] >= 0 (a
// physical register) or has been fully rewritten to physreg+frame traffic, so a
// PEI pass and the emitter never see a virtual register.
#ifndef CM_CODEGEN_CM_REGALLOC_H
#define CM_CODEGEN_CM_REGALLOC_H

#include "cm_mir.h"
#include "cm_status.h"

typedef struct cm_diag_engine cm_diag_engine;

// Allocate registers for `f` in place. `spill_class_size` gives the byte size to
// reserve per spilled vreg (8 both targets). On success every operand references
// physical registers / frame slots only.
[[nodiscard]] cm_status cm_regalloc_run(cm_mir_func *f, cm_diag_engine *diag);

#endif // CM_CODEGEN_CM_REGALLOC_H
