// cm_objemit.h — the INTEGRATED object emitter seam (docs/07 §5; docs/12 M6).
//
// The default fast path for `cmcc -c`: CMIR module + target -> isel + regalloc +
// PEI -> the shared MC encoder (cm_mc_encode.h) -> bytes + relocs + symbols ->
// a cm_obj, serialized by the ELF (default) / CMO writer. No assembly-text round
// trip; byte-identical to `cmcc -S` + `cmas` (asm-path equivalence, docs/01 §4).
//
// THE SEAM. Three header families cannot share one TU:
//   - cm_ir.h     (CMIR module/func: defines `cm_visibility`/`cm_linkage`)
//   - cm_object.h (the object model: defines `cm_vis` with the SAME enumerator
//                  NAMES CM_VIS_DEFAULT/HIDDEN/PROTECTED, and `cm_mop`)
//   - cm_mc.h     (`cm_mop` again, different body)
// So the emitter is split in two:
//   (A) the CMIR side (cm_objemit.c) runs isel/regalloc and the encoder; it knows
//       cm_ir.h + cm_mir.h but NOT cm_object.h. It fills a NEUTRAL description
//       (cm_emit_unit below: byte spans + symbols/relocs using only scalars and
//       the arch-neutral cm_reloc_kind) — no cm_object types appear in it.
//   (B) the object side (cm_objemit_build.c) turns that neutral unit into a
//       cm_obj; it knows cm_object.h but never cm_ir.h.
// This header is safe to include from EITHER side: it names neither cm_ir nor
// cm_object enums, only scalars + cm_reloc_kind.
#ifndef CM_CODEGEN_CM_OBJEMIT_H
#define CM_CODEGEN_CM_OBJEMIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_reloc.h"      // cm_reloc_kind (arch-neutral; no enum-name clash)
#include "cm_status.h"

typedef struct cm_arena       cm_arena;
typedef struct cm_module      cm_module;
typedef struct cm_obj         cm_obj;
typedef struct cm_target_desc cm_target_desc;
typedef struct cm_diag_engine cm_diag_engine;
typedef struct cm_srcmgr      cm_srcmgr;

// -g debug-info request (M8e). When `enabled`, the integrated emitter collects
// per-instruction line rows + function ranges while encoding and runs the DWARF
// producer (cm_dwarf.c), appending .debug_* sections + relocs to the unit. The
// srcmgr resolves cm_loc -> file:line:col; main_file/comp_dir/producer fill the
// compile-unit DIE. All pointers are arena/caller-owned for the call's lifetime.
typedef struct cm_debug_opts {
    bool             enabled;
    const cm_srcmgr *srcmgr;
    const char      *main_file;
    const char      *comp_dir;
    const char      *producer;
} cm_debug_opts;

// Neutral symbol-binding / visibility encodings (decoupled from BOTH cm_ir's
// cm_linkage/cm_visibility AND cm_object's cm_bind/cm_vis). Mapped to cm_object
// values on the build side.
typedef enum cm_emit_bind : uint8_t {
    CM_EMIT_BIND_LOCAL = 0, CM_EMIT_BIND_GLOBAL, CM_EMIT_BIND_WEAK,
} cm_emit_bind;
typedef enum cm_emit_vis : uint8_t {
    CM_EMIT_VIS_DEFAULT = 0, CM_EMIT_VIS_HIDDEN, CM_EMIT_VIS_PROTECTED,
} cm_emit_vis;

// One section's worth of emitted machine bytes.
typedef struct cm_emit_section {
    const char    *name;          // arena string (e.g. ".text")
    const uint8_t *data;          // bytes; NULL iff nobits
    uint64_t       size;
    uint32_t       align;
    bool           is_code;       // ALLOC|EXEC vs ALLOC(|WRITE)
    bool           is_nobits;     // .bss-style
    bool           is_writable;
    bool           is_debug;      // non-ALLOC PROGBITS (.debug_*): flags = 0
    bool           is_cmir;       // serialized-CMIR carrier (LTO): CM_SEC_CMIR
} cm_emit_section;

typedef struct cm_emit_symbol {
    const char  *name;            // arena string
    uint32_t     section;         // index into cm_emit_unit.secs, or UINT32_MAX (undef)
    uint64_t     value;           // offset within its section
    uint64_t     size;
    cm_emit_bind bind;
    cm_emit_vis  vis;
    bool         is_func;
    bool         is_section;   // STT_SECTION (debug reloc targets)
    bool         is_defined;
    bool         keep;         // __attribute__((used)): retain even if unreferenced
} cm_emit_symbol;

// Sentinel base for custom named-section indices used during emission; remapped
// to real section indices at assembly time (slice 3b).
#define CM_NSEC_MARK_BASE UINT32_C(0x40000000)

typedef struct cm_emit_reloc {
    uint32_t      section;        // index into secs (the section being patched)
    uint64_t      offset;         // within that section
    uint32_t      sym;            // index into syms
    cm_reloc_kind kind;
    int64_t       addend;
} cm_emit_reloc;

#define CM_EMIT_UNDEF_SECTION UINT32_C(0xFFFFFFFF)

// The neutral, format-free product of the CMIR-side emitter.
typedef struct cm_emit_unit {
    uint8_t          arch;        // cm_arch value (0 = x86-64, 1 = aarch64)
    cm_emit_section *secs; size_t nsec;
    cm_emit_symbol  *syms; size_t nsym;
    cm_emit_reloc   *relocs; size_t nreloc;
    cm_arena        *arena;
} cm_emit_unit;

// (A) CMIR side — implemented in cm_objemit.c. Includes cm_ir.h/cm_mir.h.
// Lowers `m` for target `t` into a neutral cm_emit_unit (arena-owned). Returns a
// hard status on any unencodable construct (verify-at-boundary).
[[nodiscard]] cm_status cm_emit_lower_module(cm_arena *arena, const cm_target_desc *t,
                                             const cm_module *m, cm_emit_unit *out,
                                             cm_diag_engine *diag,
                                             const cm_debug_opts *dbg);

// (B) object side — implemented in cm_objemit_build.c. Includes cm_object.h.
// Builds a relocatable cm_obj from a neutral unit, ready for cm_obj_canonicalize
// + cm_obj_write. Never includes cm_ir.h.
[[nodiscard]] cm_status cm_emit_build_obj(cm_arena *arena, const cm_emit_unit *u,
                                          cm_obj **out);

// Output container for the integrated emitter / cmas (docs/13: default ELF; CMO
// only for -flto). Kept neutral so the driver need not include cm_object.h.
typedef enum cm_emit_format : uint8_t {
    CM_EMIT_FMT_ELF = 0,
    CM_EMIT_FMT_CMO = 1,
    CM_EMIT_FMT_MACHO = 2,
    CM_EMIT_FMT_COFF = 3,
} cm_emit_format;

// (B) object side, one-shot: build + canonicalize + write the neutral unit to
// `fmt`, returning the serialized bytes (arena-owned) in *out_data/*out_len.
// This is the entry the driver and cmas call; both stay free of cm_object.h.
[[nodiscard]] cm_status cm_emit_write_object(cm_arena *arena, const cm_emit_unit *u,
                                             cm_emit_format fmt,
                                             const uint8_t **out_data, size_t *out_len);

#endif // CM_CODEGEN_CM_OBJEMIT_H
