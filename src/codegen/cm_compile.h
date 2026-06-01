// cm_compile.h — the back-end half of the cmcc pipeline (docs/12 M4 gate).
//
// This is the integration seam between the FRONTEND (cpp -> parse -> sema, run
// in the driver TU which includes cm_sema.h) and the BACKEND (lower -> verify ->
// -S text / object / dump-cmir, run in cm_compile.c which includes cm_lower.h).
//
// The two halves CANNOT share a TU: the frontend cm_type (src/parse/cm_type.h)
// and the CMIR cm_type (src/ir/cm_ir.h) declare the same `struct cm_type` with
// incompatible bodies, and cm_sema.h / cm_ir.h both define a conflicting
// `cm_linkage` enum. cm_lower.h resolves the type clash with a local macro
// rename, but only inside its own TU. So the driver runs sema, then hands the
// verified typed AST across THIS boundary as opaque pointers.
//
// EVERY type in this header's signatures is either a scalar or an OPAQUE pointer
// whose struct body is never needed here — in particular `cm_type` does NOT
// appear, so the header is safe to include from either side of the seam.
#ifndef CM_CODEGEN_CM_COMPILE_H
#define CM_CODEGEN_CM_COMPILE_H

#include <stdbool.h>
#include <stddef.h>

#include "cm_status.h"
#include "cm_bytesink.h"   // cm_bytes (anonymous-struct typedef; cannot forward-declare)

typedef struct cm_arena         cm_arena;
typedef struct cm_interner      cm_interner;
typedef struct cm_diag_engine   cm_diag_engine;
typedef struct cm_ast_node      cm_ast_node;
typedef struct cm_ast_ctx       cm_ast_ctx;

// Which co-equal target to compile for. Mirrors cm_target_layout's cm_target_id
// but redeclared opaquely so this header need not pull in the frontend layout.
typedef enum cm_compile_target : unsigned char {
    CM_COMPILE_X86_64_LINUX = 0,
    CM_COMPILE_AARCH64_LINUX,
} cm_compile_target;

// Output stage selection.
typedef enum cm_compile_stage : unsigned char {
    CM_STAGE_DUMP_CMIR = 0,   // lower -> verify -> print CMIR text (round-trips)
    CM_STAGE_ASM,             // lower -> verify -> backend -S text
} cm_compile_stage;

typedef struct cm_compile_opts {
    cm_compile_target target;
    cm_compile_stage  stage;
    bool              verify_full;   // CM_VERIFY_FULL vs FAST (default FULL)
} cm_compile_opts;

// Lower the verified typed-AST translation unit `tu` (created with `ast_ctx`,
// interned via `in`) to CMIR, verify it (HARD error on malformed IR), and write
// the requested stage's text into `out`. Diagnostics route through `diag`.
//
// Returns CM_OK on success. On a lowering/verify failure a diagnostic is emitted
// and a non-OK status is returned (no partial/garbage output is written for the
// failing stage). Pure: no global mutable state; all storage arena-owned.
[[nodiscard]] cm_status cm_compile_tu(cm_arena *arena, cm_ast_ctx *ast_ctx,
                                      cm_interner *in, cm_ast_node *tu,
                                      const cm_compile_opts *opts,
                                      cm_bytes *out, cm_diag_engine *diag);

#endif // CM_CODEGEN_CM_COMPILE_H
