// cm_cppdrv.h — the reusable cm preprocessor driver (docs/04 §4.11).
//
// Factors the M1 preprocessing pipeline (source manager + lexer + directive
// dispatcher + macro engine + ppout buffer) out of the cmcpp CLI so that BOTH
// cmcpp (-E text output) and the M2 parse driver (cmparse) drive the exact same
// preprocessor and share its determinism/diagnostic posture. No global mutable
// state; all storage is arena-owned (docs/02).
//
// Usage:
//   cm_cppdrv d; cm_cppdrv_init(&d, arena, in, lo);
//   ... configure d.dg / search paths / predefined macros via the helpers ...
//   cm_cppdrv_run(&d, input_path);     // runs the reader, fills d.out (ppout)
//   then either render -E text from d.out, or feed d.out token-by-token to the
//   phase-7a converter + parser.
#ifndef CM_CPP_CM_CPPDRV_H
#define CM_CPP_CM_CPPDRV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_status.h"
#include "cm_arena.h"
#include "cm_vector.h"
#include "cm_interner.h"

#include "cm_loc.h"
#include "cm_source.h"
#include "cm_diag_engine.h"

#include "cm_pptok.h"
#include "cm_lex.h"
#include "cm_macro.h"
#include "cm_include.h"
#include "cm_directive.h"
#include "cm_ppout.h"

// One loaded file: a contiguous run of cm_loc.raw values (docs/03 §3.1).
typedef struct {
    cm_strid    name;
    cm_strid    dir;
    const char *data;
    size_t      size;
    uint32_t    loc_base;
    uint32_t    inc_level;
    size_t      found_slot;   // search-path slot this file was resolved from
                              // (SIZE_MAX for the primary input / cur-dir hit),
                              // used to resume #include_next after it.
    bool        is_system;
} cm_cppdrv_file;

// The shared driver context. Callers may read d.out / d.sm after a run.
typedef struct {
    cm_arena       *arena;
    cm_interner    *in;
    cm_langopts     lo;
    cm_diag_engine *dg;
    cm_macro_engine*me;
    cm_search_paths*sp;
    cm_directive_proc *dp;
    cm_ppout       *out;

    cm_vec          files;        // cm_cppdrv_file (stable order; index == file id)
    uint32_t        next_loc_base;

    cm_src_file    *sm_files;
    size_t         *sm_bases;
    size_t          sm_count;
    cm_srcmgr       sm;
    bool            sm_valid;

    cm_strid        id_pragma;
    cm_strid        id_once;
    cm_strid        id_Pragma;

    char            date_str[12];
    char            time_str[9];

    cm_vec          once_files;   // cm_strid

    bool            had_error;
} cm_cppdrv;

// Initialize over an arena + interner with the given language options. The diag
// engine and search paths are bound by the caller AFTER init (they reference
// d.sm which lives inside the driver). Does not allocate the macro engine or
// directive proc yet — call cm_cppdrv_setup once dg/sp are bound.
void cm_cppdrv_init(cm_cppdrv *d, cm_arena *arena, cm_interner *in,
                    cm_langopts lo);

// After d->dg and d->sp are bound: create the macro engine + hooks, the
// directive processor, and the ppout buffer. Installs the predefined macro set.
[[nodiscard]] cm_status cm_cppdrv_setup(cm_cppdrv *d);

// Define an object-like macro "NAME" or "NAME=value" (command-line -D form).
void cm_cppdrv_define(cm_cppdrv *d, const char *spec);
// Undefine a macro by name.
void cm_cppdrv_undef(cm_cppdrv *d, const char *name);

// Run the reader over `input_path` (the primary file). Fills d->out with the
// preprocessed pp-token stream. Returns CM_OK or an error status; per-diagnostic
// errors are reported through d->dg and reflected in d->had_error.
[[nodiscard]] cm_status cm_cppdrv_run(cm_cppdrv *d, const char *input_path);

// Rebuild the srcmgr view over all currently-loaded files (deterministic order).
void cm_cppdrv_rebuild_srcmgr(cm_cppdrv *d);

// Dump the macro table (sorted) as "#define ..." lines into `out` (for -dM/-dD).
void cm_cppdrv_dump_macros(cm_cppdrv *d, cm_bytes *out);

#endif // CM_CPP_CM_CPPDRV_H
