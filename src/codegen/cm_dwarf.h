// cm_dwarf.h — the DWARF debug-info producer (docs/07 debug-info; M8e).
//
// Pure, deterministic generator for the standard DWARF sections that `cmcc -g`
// emits into a relocatable object: .debug_line, .debug_info, .debug_abbrev,
// .debug_str, .debug_line_str. It is the SINGLE source of truth for "what bytes
// does -g produce"; the integrated emitter (cm_objemit.c) collects per-function
// line rows + frame info while encoding and then calls into here to materialize
// the sections as NEUTRAL cm_emit_section / cm_emit_reloc records (cm_objemit.h).
//
// This header lives on the CMIR/object-NEUTRAL side of the seam: it names neither
// cm_ir nor cm_object types. It resolves cm_loc -> file:line:col through the diag
// source manager (cm_source.h), which depends only on cm_status/cm_loc and so is
// safe to include anywhere.
//
// PHASE 1 scope: the line-number program (address rows) + a minimal compile-unit
// DIE (name/comp_dir/producer/low_pc/high_pc/stmt_list/language) + a subprogram
// DIE per function (name/low_pc/high_pc). Richer DIEs (params/locals/types) are a
// later phase; the section/abbrev framework here is built to extend.
#ifndef CM_CODEGEN_CM_DWARF_H
#define CM_CODEGEN_CM_DWARF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_status.h"
#include "cm_loc.h"
#include "cm_objemit.h"   // cm_emit_section / cm_emit_reloc / cm_emit_unit

typedef struct cm_arena   cm_arena;
typedef struct cm_srcmgr  cm_srcmgr;
typedef struct cm_type    cm_type;   // IR type (opaque here; read via cm_ir.h on the producer side)

// One address->line mapping row produced while encoding a function. `text_off` is
// the byte offset within the .text section of the first byte of the instruction;
// `loc` is its originating source location (resolved here via the srcmgr).
typedef struct cm_dwarf_row {
    uint64_t text_off;   // section-relative .text byte offset
    cm_loc   loc;        // source location
    bool     is_stmt;    // recommended breakpoint location (statement boundary)
} cm_dwarf_row;

// One source variable (param/local) of a function, resolved to a frame-base
// relative byte offset (DW_OP_fbreg operand) and its IR object type.
typedef struct cm_dwarf_local {
    const char    *name;
    const cm_type *type;       // IR object type (for the DWARF type DIE)
    int64_t        fb_offset;  // offset from DW_AT_frame_base (DW_OP_fbreg arg)
    bool           is_param;   // DW_TAG_formal_parameter vs DW_TAG_variable
} cm_dwarf_local;

// One function's extent within .text (for subprogram low_pc/high_pc).
typedef struct cm_dwarf_func {
    const char *name;        // arena string
    uint64_t    text_off;    // start offset within .text
    uint64_t    text_len;    // byte length of the function body
    bool        is_external; // DW_AT_external
    cm_loc      decl_loc;    // function's declaration location (decl_file/decl_line)
    const cm_type        *ret_type;  // return type (nullptr => void)
    const cm_dwarf_local *locals;  size_t nlocal;   // params first, then locals
} cm_dwarf_func;

// Inputs the producer needs from the driver/emitter.
typedef struct cm_dwarf_info {
    const cm_srcmgr *srcmgr;       // resolves cm_loc -> file:line:col
    const char      *main_file;    // primary source path (DW_AT_name), as compiled
    const char      *comp_dir;     // DW_AT_comp_dir (compilation directory)
    const char      *producer;     // DW_AT_producer string
    uint8_t          arch;         // cm_arch (0 = x86-64, 1 = aarch64)
    uint8_t          frame_base_reg; // DWARF reg # for DW_AT_frame_base (DW_OP_regN)
    uint64_t         text_size;    // total .text byte size (CU high_pc)

    const cm_dwarf_func *funcs;  size_t nfunc;
    const cm_dwarf_row  *rows;   size_t nrow;   // sorted by text_off on input
} cm_dwarf_info;

// Produce the DWARF sections + relocations for `info`, appending them to a
// growable section/reloc array model. Implemented as a single call that returns
// arena-owned arrays the caller splices into its cm_emit_unit. Relocations target
// the symbol whose index is `text_sym` (the .text section / function symbols are
// resolved by the caller); the producer uses the caller-provided helpers below to
// look up/allocate symbol indices.
//
// To keep the producer free of the emit_ctx internals, the caller passes a small
// callback set:
//   - sym_for_text: returns the symbol index a .text address reloc should target.
//   - add_section:  registers one finished section, returns its section index.
//   - add_reloc:    records a relocation against a previously added section.
typedef struct cm_dwarf_sink {
    void    *ctx;
    uint32_t (*sym_for_text)(void *ctx);                 // .text base symbol index
    uint32_t (*add_section)(void *ctx, const cm_emit_section *s);
    // Return (creating if needed) a SECTION symbol whose value is the start of
    // section `section_index`; used for the stmt_list -> .debug_line reference.
    uint32_t (*sym_for_section)(void *ctx, uint32_t section_index);
    void     (*add_reloc)(void *ctx, uint32_t section, uint64_t offset,
                          uint32_t sym, cm_reloc_kind kind, int64_t addend);
} cm_dwarf_sink;

[[nodiscard]] cm_status cm_dwarf_emit(cm_arena *arena, const cm_dwarf_info *info,
                                      const cm_dwarf_sink *sink);

#endif // CM_CODEGEN_CM_DWARF_H
