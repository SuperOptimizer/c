// cm_irverify.h — the CMIR verifier (docs/05 §11).
//
// First-class per the lead axis: malformed IR is a HARD error, never a silent
// miscompile. Checks type/structural rules (§11.1), block/terminator rules
// (§11.2), SSA/dominance (§11.3), memory rules (§11.4), the f80-only-on-x86 rule
// (§11.1 normative), and the UB-flag/assumption cross-check (§11.6). FAST is
// structural; FULL adds dominance recomputation + type-table consistency.
#ifndef CM_IR_CM_IRVERIFY_H
#define CM_IR_CM_IRVERIFY_H

#include "cm_diag_engine.h"
#include "cm_ir.h"

typedef enum cm_verify_level : uint8_t {
    CM_VERIFY_FAST = 0,   // structural, cheap (default per-pass)
    CM_VERIFY_FULL,       // + dominance recompute, type-table consistency
} cm_verify_level;

typedef struct cm_verify_result {
    bool     ok;
    unsigned error_count;   // number of malformedness records emitted
} cm_verify_result;

// Verify `m` at `lvl`, emitting diagnostics through `diag` (may be null). Returns
// ok=false with error_count>0 if the module is malformed.
[[nodiscard]] cm_verify_result cm_ir_verify(cm_module *m, cm_verify_level lvl,
                                            cm_diag_engine *diag);

#endif // CM_IR_CM_IRVERIFY_H
