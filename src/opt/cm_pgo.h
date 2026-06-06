// cm_pgo.h — instrumentation-based profile-guided optimization (O7 / -Omax X7).
//
// Two halves, both opt-in and INERT by default (so default codegen is
// byte-identical and self-host holds):
//
//   GENERATE (CM_PGO_GEN=1 or -fprofile-generate):
//     cm_pgo_instrument() rewrites a freshly-lowered, verified module to insert
//     per-basic-block execution counters. Counters live in one module-global
//     i64 array `__cm_pgo_counters.<module>`; each block gets a load+add+store of
//     its slot at the block's head (a pure side-effect-only addition — the
//     program computes the same results, just slower). A registration call to the
//     cmlibc runtime `__cm_pgo_register()` is spliced at the top of `main`, and
//     the runtime dumps all registered modules' counts at exit (atexit) to the
//     profile file named by CM_PGO_PROFILE (default "cmpgo.profile").
//
//   USE (CM_PGO_USE=<file> or -fprofile-use=<file>):
//     cm_pgo_apply() reads the profile back and attaches block weights, marks
//     hot/cold blocks + functions, so the consumers (block layout, inline bias)
//     act on MEASURED counts instead of static heuristics.
//
// The profile format is a small deterministic TEXT format (see cm_pgo.c). It is
// keyed by module name + function name + dense block id, so a re-compile of the
// same source maps counts back 1:1.
#ifndef CM_OPT_CM_PGO_H
#define CM_OPT_CM_PGO_H

#include <stdbool.h>
#include <stdint.h>

#include "cm_ir.h"

// Per-block profile weight side table, attached by cm_pgo_apply() to a function.
// Indexed by block->id (dense). count[i] is the measured execution count of the
// block with id i; `valid` says the table was populated from a real profile.
typedef struct cm_pgo_weights {
    uint64_t *count;     // arena array, length n (== max block id + 1)
    uint32_t  n;
    uint64_t  func_entry;   // entry-block count (function "call count")
    uint64_t  max_count;    // hottest block count in this function (for hot/cold)
    bool      valid;
} cm_pgo_weights;

// True when CM_PGO_GEN / -fprofile-generate is in effect (env-driven, cached).
[[nodiscard]] bool cm_pgo_gen_enabled(void);

// The CM_PGO_USE / -fprofile-use profile path, or null when not in use mode.
[[nodiscard]] const char *cm_pgo_use_path(void);

// GENERATE: instrument `m` in place with per-block counters + a main-entry
// registration call. Idempotent-safe to call once after lowering+verify, before
// the optimization pipeline. No-op (returns false, module untouched) when
// generate mode is off. Returns true if it instrumented anything.
bool cm_pgo_instrument(cm_module *m);

// USE: read the profile for function `f` (in module `m`) into `*w`. Returns true
// and fills `*w` (valid=true) when the function was found in the profile; returns
// false (w->valid=false) when use mode is off or the function is absent.
bool cm_pgo_func_weights(cm_module *m, cm_func *f, cm_pgo_weights *w);

// USE: apply the profile module-wide (CONSUMER 1): set cm_func.hot/.cold from
// measured entry counts so the backend places hot/cold functions and the inliner
// biases toward hot callers. No-op when use mode is off. Returns true if changed.
bool cm_pgo_apply(cm_module *m);

// USE: hot/cold classification of a block given the function's weights. A block
// is HOT when its count is a large fraction of the function's hottest block;
// COLD when (near) never executed. Used by block layout + inline bias.
[[nodiscard]] bool cm_pgo_block_is_hot (const cm_pgo_weights *w, const cm_block *b);
[[nodiscard]] bool cm_pgo_block_is_cold(const cm_pgo_weights *w, const cm_block *b);

#endif // CM_OPT_CM_PGO_H
