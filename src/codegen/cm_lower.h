// cm_lower.h — AST -> CMIR lowering (docs/05 lowering seam; docs/12 M4 gate).
//
// Walks the M3 *verified typed AST* (a CM_AST_TU root, every expression carrying
// a canonical cm_type, with CM_AST_IMPLICIT_CONV nodes already inserted by sema)
// and builds an SSA CMIR cm_module via the IRBuilder (cm_irbuilder.h).
//
// -O0 strategy (docs/13: NO UB weaponization at -O0): the lowering is naive but
// CORRECT. Every parameter and local object gets an `alloca` slot in the entry
// block; reads load from the slot and writes store to it. This is the simplest
// correct SSA form — the verifier passes because alloca/load/store is fully
// defined — and mem2reg promotion is deferred to M5. The produced module is
// ready for cm_ir_verify (expected: pass).
//
// The M4 slice covers: function definitions + external declarations; compound /
// if / while / for / return / expression / declaration statements; integer and
// basic floating arithmetic, comparisons, bitwise/shift ops (signedness-correct
// div/rem/shr + icmp predicates), assignment, address-of/deref, calls (ABI-typed
// args), casts and sema's implicit-conversion nodes, and integer/float constants.
//
// Anything outside the slice is reported as a clean `not yet lowered: X`
// diagnostic (CM_ERR_UNSUPPORTED) through the M0 diag engine — never a crash and
// never silently wrong code (lead axis: no silent miscompile). All storage is
// arena-owned; no global mutable state (docs/02 §7).
#ifndef CM_CODEGEN_CM_LOWER_H
#define CM_CODEGEN_CM_LOWER_H

#include "cm_arena.h"
#include "cm_interner.h"
#include "cm_diag_engine.h"
#include "cm_status.h"

// The frontend AST/type model (src/parse, src/sema) and the CMIR model (src/ir)
// BOTH declare `typedef struct cm_type cm_type` with INCOMPATIBLE bodies. A
// lowering TU is the one place that must see both. We textually rename the
// frontend tag+typedef to `cm_fe_type` for the duration of the frontend headers
// (an object-like macro replaces only the whole `cm_type` token, so sibling
// identifiers like `cm_type_ctx` / `cm_type_kind` are untouched), then `#undef`
// it before the CMIR header so `cm_type` means the IR type from here on. This
// only renames the in-TU type *name*; emitted symbols are unaffected, so it is
// link-compatible with the separately-compiled frontend objects.
#define cm_type cm_fe_type
#include "cm_ast.h"
#include "cm_type.h"
#include "cm_target_layout.h"
#include "cm_type_rules.h"
#undef cm_type

#include "cm_ir.h"

// -fsanitize=undefined check bits. Each names a class of UB whose check the
// lowerer inserts (a cheap hot-path compare + a cold-path __ubsan_handle_* call).
// OPT-IN: a zero mask reproduces the exact pre-sanitizer lowering, so the
// default (non-sanitized) path — and self-host byte-identity — is unchanged.
enum {
    CM_SAN_SIGNED_OVERFLOW = 1u << 0,  // add/sub/mul/negate signed overflow
    CM_SAN_DIVIDE          = 1u << 1,  // div/rem by zero + INT_MIN / -1
    CM_SAN_SHIFT           = 1u << 2,  // shift count >= width or negative
    CM_SAN_NULL            = 1u << 3,  // null pointer load/store
    CM_SAN_ALIGNMENT       = 1u << 4,  // misaligned load/store
    CM_SAN_BOUNDS          = 1u << 5,  // constant-bound array subscript OOB
    CM_SAN_UNREACHABLE     = 1u << 6,  // __builtin_unreachable reached
    CM_SAN_BOOL            = 1u << 7,  // _Bool load not in {0,1}
    CM_SAN_VLA_BOUND       = 1u << 8,  // VLA bound <= 0
    CM_SAN_ADDRESS         = 1u << 9,  // -fsanitize=address (shadow-memory ASan)
    CM_SAN_TRAP            = 1u << 30, // abort on the first report (trap mode)
    CM_SAN_UNDEFINED       = CM_SAN_SIGNED_OVERFLOW | CM_SAN_DIVIDE |
                             CM_SAN_SHIFT | CM_SAN_NULL | CM_SAN_ALIGNMENT |
                             CM_SAN_BOUNDS | CM_SAN_UNREACHABLE |
                             CM_SAN_VLA_BOUND,
};

// Options for a lowering run. `triple`/`datalayout` are copied into the module
// (nullable: sensible LP64 Linux defaults are derived from `target`).
typedef struct cm_lower_opts {
    const char         *triple;       // nullable
    const char         *datalayout;   // nullable
    cm_ub_set           assumptions;  // module baseline (M4: {0} == -O0, no UB use)
    uint32_t            sanitize;     // -fsanitize=undefined check bits (CM_SAN_*)
} cm_lower_opts;

[[nodiscard]] cm_lower_opts cm_lower_opts_default(void);

// Lower a verified typed-AST translation unit `tu` (a CM_AST_TU) into a freshly
// created CMIR module allocated in `arena`. `types` is the frontend type context
// (for canonicalization / signedness) and `target` supplies type sizes/aligns.
// Diagnostics route through `diag` (nullable to discard). On success *out_module
// is the built module (ready for the verifier) and the return is CM_OK. On a hard
// lowering error (unsupported construct in the M4 slice, or malformed input) a
// diagnostic is emitted and CM_ERR_UNSUPPORTED / CM_ERR_VERIFY is returned with
// *out_module left as the best-effort partial module (still verifier-safe to run,
// for diagnostics). Never crashes on error/recovery nodes.
[[nodiscard]] cm_status cm_lower_tu(cm_arena *arena, cm_type_ctx *types,
                                    cm_interner *in,
                                    const cm_target_layout *target,
                                    cm_diag_engine *diag,
                                    cm_ast_node *tu,
                                    const cm_lower_opts *opts /*nullable*/,
                                    cm_module **out_module);

#endif // CM_CODEGEN_CM_LOWER_H
