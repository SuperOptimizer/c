// cm_irprint.h — CMIR textual printer + round-trip parser (docs/05 §10).
//
// The canonical textual form. Contract: print(parse(print(M))) == print(M)
// byte-for-byte. The printer writes through a cm_bytes sink (cm_textout); no
// host printf, no locale. The parser produces the same module the builder would,
// with full diagnostics, and is total (every input parses or diagnoses).
#ifndef CM_IR_CM_IRPRINT_H
#define CM_IR_CM_IRPRINT_H

#include "cm_bytesink.h"
#include "cm_diag_engine.h"
#include "cm_ir.h"

// Printer options (§10.3). Phi spelling is the canonical print form; comment
// verbosity defaults to canonical/minimal. Fixed and deterministic.
typedef struct cm_ir_print_opts {
    bool blockparam_form;   // false (default) => print phis; true => block params
    bool verbose_comments;  // false (default) => canonical/minimal
} cm_ir_print_opts;

[[nodiscard]] static inline cm_ir_print_opts cm_ir_print_opts_default(void) {
    return (cm_ir_print_opts){ .blockparam_form = false, .verbose_comments = false };
}

// Print module `m` to byte sink `out`.
void cm_ir_print(const cm_module *m, cm_bytes *out, cm_ir_print_opts opts);

// Parse result (docs/05 §10.3).
typedef struct cm_ir_parse_result {
    cm_module *module;   // null on failure
} cm_ir_parse_result;

// Parse a NUL-free byte span `src`/`len` into a module in arena `a`. Diagnostics
// are emitted through `diag` (may be null to discard). Total: always returns,
// with module==null on syntax failure.
[[nodiscard]] cm_ir_parse_result cm_ir_parse(cm_arena *a, const char *src, size_t len,
                                             cm_diag_engine *diag);

#endif // CM_IR_CM_IRPRINT_H
