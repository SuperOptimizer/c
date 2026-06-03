// cmld_lto.h — the FULL (monolithic) LTO codegen seam for cmld (M8f).
//
// THE SEAM. cmld_link.c includes cm_object.h (the object model: cm_vis / cm_mop
// / cm_arch). The LTO path needs cm_ir.h (CMIR module/func/global: cm_visibility
// / cm_linkage) plus the optimizer and the integrated emitter's CMIR side. Those
// two header families cannot share one TU (identical enumerator names, different
// bodies — same conflict cm_objemit.h documents). So the LTO machinery lives in
// its own TU (cmld_lto.c, which includes cm_ir.h but NOT cm_object.h) behind this
// neutral header that names only scalars + cm_status.
//
// FLOW (docs/06 LTO entry; docs/09 §5.7): the linker collects the serialized
// CMIR blobs out of every CMIR-bearing CMO input (the .cmir CM_SEC_CMIR section,
// minus its 16-byte frame), hands them here as an ordered array; this TU
// deserializes + MERGES them into one combined CMIR module (cross-module symbol
// resolution: ODR for strong defs, drop redundant declarations, deterministic
// internal renaming), runs the whole-program M5 opt pipeline (so cross-module
// inlining + IPO fall out), and codegens the merged module to a single native
// relocatable object (ELF) whose bytes are returned. The linker then ingests
// that object exactly like any native .o and links it with the machine-code
// inputs. Single-threaded + stable ordering ⇒ byte-deterministic.
#ifndef CM_LD_CMLD_LTO_H
#define CM_LD_CMLD_LTO_H

#include <stddef.h>
#include <stdint.h>

#include "cm_status.h"

typedef struct cm_arena cm_arena;

// One serialized-CMIR input: the raw IR blob (frame already stripped) and the
// originating path (for deterministic ordering + diagnostics).
typedef struct {
    const uint8_t *ir;        // serialized CMIR (cm_ir_serialize output)
    size_t         ir_len;
    const char    *path;      // input object path (stable tie-break key)
} cm_lto_input;

// Merge + optimize + codegen the CMIR inputs into one native relocatable object.
//   arena    — owns the deserialized module + the returned bytes
//   arch     — 0 = x86_64, 1 = aarch64 (cm_arch); all inputs must agree
//   optlevel — 0..3 (CM_OPT_O0..O3); the merged whole-program pipeline level
//   inputs   — the CMIR blobs, in deterministic order (caller sorts)
//   keep     — names that MUST stay externally visible (referenced by a native
//              non-LTO input, the link entry, or an explicit export). Every
//              OTHER defined external symbol in the merged module is internalized
//              (CM_LINK_INTERNAL), which unlocks cross-module inlining + lets
//              globaldce delete it once inlined away. `keep`/n_keep may be empty,
//              in which case nothing is internalized (safe: behaves like -O on
//              the merged module with all defs externally visible).
// On success *out_obj / *out_len receive the serialized ELF .o (arena-owned).
[[nodiscard]] cm_status cm_lto_codegen(cm_arena *arena, uint8_t arch,
                                       uint8_t optlevel,
                                       const cm_lto_input *inputs, size_t n,
                                       const char *const *keep, size_t n_keep,
                                       const uint8_t **out_obj, size_t *out_len);

#endif // CM_LD_CMLD_LTO_H
