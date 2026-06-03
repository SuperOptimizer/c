// cmld.h — the cm static linker core (docs/09 §5).
//
// Consumes relocatable objects (CMO and ELF, MIXED in one link — docs/13
// §01-OQ1) and archives (.a, thin or fat) and produces a static ET_EXEC ELF.
// Phase order (docs/09 §4.1): input resolution + archive selection → symbol
// resolution → layout → relocation → write image. Determinism (docs/09 §6.7):
// sorted tables, no timestamps, deterministic archive pull order.
//
// This is the Part-B static slice: no dynamic section, no PLT/GOT, no linker
// scripts (default layout only). Relocations are applied to final values via the
// cm_reloc_info width/formula/overflow table (docs/08 §4.2).
#ifndef CM_LD_CMLD_H
#define CM_LD_CMLD_H

#include <stdbool.h>
#include <stddef.h>

#include "cm_arena.h"
#include "cm_object.h"
#include "cm_status.h"

typedef struct cm_ld_options {
    const char **inputs;       // objs / .a, left-to-right order
    size_t       n_inputs;
    const char  *output_path;  // required
    cm_arch      arch;         // target arch (inferred from first object if unset)
    bool         arch_set;
    const char  *entry;        // -e; default "_start"
    bool         allow_multiple_def;   // --allow-multiple-definition / -z muldefs
    bool         whole_archive;        // initial --whole-archive state
    bool         gc_sections;          // --gc-sections (recognized; no-op stub)
    uint64_t     image_base;   // default load base (0 ⇒ target default)

    // ---- M8a dynamic output ----
    bool         shared;       // -shared ⇒ ET_DYN shared object
    bool         pie;          // -pie ⇒ ET_DYN executable with PT_INTERP
    bool         no_pie;       // -no-pie ⇒ force static/ET_EXEC
    bool         bind_now;     // -z now ⇒ DF_BIND_NOW
    const char  *soname;       // -soname / -h (for -shared)
    const char  *dynamic_linker; // --dynamic-linker; default /lib/cmld.so.1
    const char **needed;       // explicit DT_NEEDED names (from shared inputs)
    size_t       n_needed;

    // ---- M8f FULL LTO ----
    // CMIR-bearing CMO inputs are merged into one module, whole-program optimized
    // at this -O level, and codegenned to one native object before linking. The
    // path is auto-detected per input (the .cmir section); this just selects the
    // merged pipeline's optimization level (-flto[=N]; default 2).
    uint8_t      lto_opt_level;        // 0..3; default 2
} cm_ld_options;

// Link per `opts`. Emits a static ELF executable to opts->output_path via
// cm_obj_write (atomic). Returns CM_OK or a CM_ERR_* (diagnostic already written
// to stderr; this slice uses minimal stderr framing, not the diag engine).
[[nodiscard]] cm_status cm_ld_link(const cm_ld_options *opts);

#endif // CM_LD_CMLD_H
