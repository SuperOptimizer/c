// cm_codegen.h — public backend entry points (docs/07 §2).
//
// The abstract backend pipeline: a CMIR module + a cm_target_desc go in, and
// GNU-as/clang-compatible assembly text comes out (the -S path; the integrated
// object emitter is later). Both co-equal targets present the SAME entry point;
// the descriptor selects which backend runs. No target is the default.
#ifndef CM_CODEGEN_CM_CODEGEN_H
#define CM_CODEGEN_CM_CODEGEN_H

#include "cm_bytesink.h"
#include "cm_status.h"

typedef struct cm_module cm_module;
typedef struct cm_func cm_func;
typedef struct cm_target_desc cm_target_desc;
typedef struct cm_arena cm_arena;
typedef struct cm_diag_engine cm_diag_engine;
typedef struct cm_mir_func cm_mir_func;

// Lower one CMIR function to MIR for the given target (instruction selection).
// Returns nullptr on internal failure (emits a diagnostic).
[[nodiscard]] cm_mir_func *cm_x86_isel_func(cm_arena *a, const cm_target_desc *t,
                                            const cm_func *fn,
                                            cm_diag_engine *diag);

// Emit AT&T-syntax assembly for one finalized (post-regalloc, post-PEI) x86-64
// MIR function into `out`.
void cm_x86_emit_func(const cm_mir_func *f, cm_bytes *out);

// Full module -> assembly text for x86-64 SysV (-S). Runs isel + regalloc + PEI
// + emit for every defined function and writes the assembly into `out`.
[[nodiscard]] cm_status cm_x86_emit_module(cm_arena *a, const cm_target_desc *t,
                                           const cm_module *m, cm_bytes *out,
                                           cm_diag_engine *diag);

#endif // CM_CODEGEN_CM_CODEGEN_H
