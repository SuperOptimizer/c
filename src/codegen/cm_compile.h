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
#include <stdint.h>

#include "cm_status.h"
#include "cm_bytesink.h"   // cm_bytes (anonymous-struct typedef; cannot forward-declare)

typedef struct cm_arena         cm_arena;
typedef struct cm_interner      cm_interner;
typedef struct cm_diag_engine   cm_diag_engine;
typedef struct cm_ast_node      cm_ast_node;
typedef struct cm_ast_ctx       cm_ast_ctx;
typedef struct cm_srcmgr        cm_srcmgr;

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
    CM_STAGE_OBJECT,          // lower -> verify -> integrated emitter -> .o bytes
} cm_compile_stage;

// Object container for CM_STAGE_OBJECT (docs/13: default ELF; CMO only for -flto).
typedef enum cm_compile_objfmt : unsigned char {
    CM_OBJFMT_ELF = 0,
    CM_OBJFMT_CMO = 1,
    CM_OBJFMT_MACHO = 2,
    CM_OBJFMT_COFF = 3,
} cm_compile_objfmt;

// Optimization level (mirrors cm_opt_level in src/opt/cm_pipeline.h, redeclared
// opaquely so this seam header need not pull in the optimizer/CMIR headers).
typedef enum cm_compile_optlevel : unsigned char {
    CM_COMPILE_O0 = 0,
    CM_COMPILE_O1,
    CM_COMPILE_O2,
    CM_COMPILE_O3,
    CM_COMPILE_OS,
    CM_COMPILE_OZ,
    CM_COMPILE_OFAST,
} cm_compile_optlevel;

typedef struct cm_compile_opts {
    cm_compile_target   target;
    cm_compile_stage    stage;
    bool                verify_full;   // CM_VERIFY_FULL vs FAST (default FULL)
    cm_compile_optlevel optlevel;      // -O level (default CM_COMPILE_O0)
    // Resolved UB-assumption bits (cm_ub_set.bits), already -O-defaulted and
    // -f/-fno- overridden by the driver. Passed as raw bits to avoid pulling
    // cm_ir.h into this seam header. Ignored at -O0.
    uint32_t            ub_bits;
    bool                verify_each;   // CM_VERIFY_EACH (verify between passes)
    cm_compile_objfmt   objfmt;        // CM_STAGE_OBJECT container (default ELF)
    // -g (M8e): emit DWARF debug info into the object (CM_STAGE_OBJECT only).
    // `debug` enables it; the srcmgr resolves source locations to file:line:col,
    // and the path/dir fill the compile-unit DIE. All borrowed for the call.
    bool                debug;
    // -flto (M8f FULL LTO): emit the serialized CMIR module into the object as a
    // CM_SEC_CMIR sub-section (CMO container) so cmld can merge + whole-program
    // optimize at link time. Implies CMO output (objfmt is forced to CMO when
    // set). Opt-in; the default (non-LTO) path is unaffected.
    bool                lto;
    // -fsanitize=undefined check bits (CM_SAN_* in cm_lower.h). Opt-in; 0 means
    // no instrumentation (the default path is byte-identical to pre-sanitizer).
    uint32_t            sanitize;
    const cm_srcmgr    *srcmgr;
    const char         *debug_main_file;  // primary source path (DW_AT_name)
    const char         *debug_comp_dir;   // DW_AT_comp_dir
    const char         *debug_producer;   // DW_AT_producer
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

// ---------------------------------------------------------------------------
// UB-assumption resolution helper, exposed across the seam so the frontend
// driver (which cannot include cm_ir.h / cm_pipeline.h due to the cm_type /
// cm_linkage clash) can resolve the effective assumption bits for a -O level
// plus a list of -f/-fno- overrides, WITHOUT replicating the §9.1 table.
//
// An override names an assumption by its CLI key (e.g. "strict-aliasing",
// "strict-overflow") and whether the corresponding -f (on=true) or -fno-
// (on=false) form was seen; they are applied in CLI order after the §9.1
// default set for `lvl` (docs/06 §5.4). Returns the resolved cm_ub_set.bits.
// Unknown keys are ignored (the driver reports/accepts them; this is the GCC-
// compatible permissive behavior for -f flags it does not model).
// Trap-mode bit within cm_compile_opts.sanitize (mirrors CM_SAN_TRAP in
// cm_lower.h). Set when -fsanitize-trap / -fno-sanitize-recover is in effect:
// the runtime aborts on the first report instead of recovering.
#define CM_SAN_TRAP_FLAG (1u << 30)

typedef struct cm_compile_ub_override {
    const char *key;   // CLI key WITHOUT the -f / -fno- prefix
    bool        on;    // -fKEY => true ; -fno-KEY => false
} cm_compile_ub_override;

[[nodiscard]] uint32_t cm_compile_resolve_ub(cm_compile_optlevel lvl,
                                             const cm_compile_ub_override *ov,
                                             size_t n);

// ---------------------------------------------------------------------------
// -fsanitize= parsing (exposed across the seam so the driver — which cannot pull
// in cm_lower.h — can map a comma-separated check list to the CM_SAN_* bit mask
// that cm_compile_opts.sanitize expects). Recognizes "undefined" (the full set),
// the per-check spellings ("signed-integer-overflow", "shift", "null",
// "alignment", "bounds", "unreachable", "bool", "vla-bound", "integer-divide-by-
// zero" / "divide"), and "all". `on` selects -fsanitize= (add) vs -fno-sanitize=
// (remove). Returns the resolved mask after applying the list to `cur`; unknown
// names leave `cur` unchanged (GCC-permissive). Comma- and the leading list may
// be passed whole (e.g. "undefined,bounds").
[[nodiscard]] uint32_t cm_compile_sanitize_apply(uint32_t cur,
                                                 const char *list, bool on);

#endif // CM_CODEGEN_CM_COMPILE_H
