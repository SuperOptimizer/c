// cm_objcopy.h — the shared objcopy/strip transform core (docs/08 §8.3, §8.5).
//
// Operates on the libcm_object model: read -> apply transforms -> re-verify ->
// write. cmobjcopy is the full driver; cmstrip is a configuration subset. All
// transforms preserve determinism (the writer re-sorts symtab and zeroes pads).
#ifndef CM_BINUTILS_CM_OBJCOPY_H
#define CM_BINUTILS_CM_OBJCOPY_H

#include <stdbool.h>

#include "cm_arena.h"
#include "cm_status.h"
#include "cm_object.h"
#include "cm_vector.h"

typedef enum cm_objcopy_sym_op : uint8_t {
    CM_OBJCOPY_LOCALIZE,
    CM_OBJCOPY_GLOBALIZE,
    CM_OBJCOPY_WEAKEN,
} cm_objcopy_sym_op;

typedef struct cm_objcopy_cfg {
    cm_arena *arena;
    cm_format out_fmt;        // CM_FMT_UNKNOWN => keep input format
    bool      strip_all;      // remove all symbols + non-alloc, non-reloc sections
    bool      strip_debug;    // remove .debug*/.line etc.
    bool      strip_unneeded; // remove local symbols not referenced by relocs
    bool      keep_cmir;      // preserve CM_SEC_CMIR across conversion

    cm_vec    remove_secs;    // const char*  (names)
    cm_vec    only_secs;      // const char*  (names; if non-empty => allowlist)
    cm_vec    rename_secs;    // {const char* from; const char* to}
    cm_vec    keep_syms;      // const char*  (names)
    cm_vec    sym_actions;    // {const char* name; cm_objcopy_sym_op op}
} cm_objcopy_cfg;

void cm_objcopy_cfg_init(cm_objcopy_cfg *c, cm_arena *arena);

void cm_objcopy_add_remove_section(cm_objcopy_cfg *c, const char *name);
void cm_objcopy_add_only_section  (cm_objcopy_cfg *c, const char *name);
void cm_objcopy_add_rename_section(cm_objcopy_cfg *c, const char *spec); // OLD=NEW
void cm_objcopy_add_keep_symbol   (cm_objcopy_cfg *c, const char *name);
void cm_objcopy_add_sym_action    (cm_objcopy_cfg *c, const char *name,
                                   cm_objcopy_sym_op op);

// Read `infile`, apply the configured transforms, verify, write `outfile`.
// `tool` names the front-end for diagnostics. Prints errors to stderr.
[[nodiscard]] cm_status cm_objcopy_run(const char *tool, const char *infile,
                                       const char *outfile,
                                       const cm_objcopy_cfg *c, cm_arena *arena);

#endif // CM_BINUTILS_CM_OBJCOPY_H
