// cm_ehframe.h — the .eh_frame / .eh_frame_hdr (DWARF CFI) producer.
//
// Emits DWARF Call Frame Information for stack unwinding / backtraces, derived
// from the backend's REAL prologue (x86-64 push rbp/mov/sub + csr pushes; arm64
// stp x29,x30/mov x29,sp). One CIE + one FDE per function, plus a version-1
// .eh_frame_hdr binary-search index (sorted by PC) so an unwinder finds an FDE
// fast. Emitted for ELF executables/objects by default (matching gcc), needed for
// backtraces even without -g.
//
// Like cm_dwarf.h this header lives on the object-NEUTRAL side of the seam: it
// names neither cm_ir nor cm_object types, and reuses the cm_dwarf_sink callback
// set (cm_objemit.h) to register sections + relocations.
#ifndef CM_CODEGEN_CM_EHFRAME_H
#define CM_CODEGEN_CM_EHFRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_status.h"
#include "cm_dwarf.h"   // cm_dwarf_sink (section/reloc callback set)

typedef struct cm_arena cm_arena;

// One function's frame description, derived from the post-PEI MIR frame state.
// The CFI program is reconstructed deterministically from these fields + arch:
//   x86-64: push rbp; mov rsp,rbp; (push csr)*; sub frame_size,rsp
//   arm64 : stp x29,x30,[sp,#-fs]!; mov x29,sp     (small frame)
//           sub sp,#fs; stp x29,x30,[sp]; mov x29,sp  (large frame, fs>504)
typedef struct cm_eh_func {
    const char *name;          // function symbol name (arena string)
    uint64_t    text_off;      // start offset within .text
    uint64_t    text_len;      // byte length of the function body
    uint32_t    frame_size;    // local frame bytes (x86: sub amount; arm64: fs base before adj)
    // x86-64 only: ordered list of callee-saved pushes (internal X64_* reg #s)
    // in the exact order enc_prologue emits them (after push rbp/mov).
    const uint32_t *csr; size_t ncsr;
} cm_eh_func;

typedef struct cm_eh_info {
    uint8_t            arch;     // cm_arch (0 = x86-64, 1 = aarch64)
    const cm_eh_func  *funcs; size_t nfunc;  // sorted by text_off
} cm_eh_info;

// Produce .eh_frame + .eh_frame_hdr (ALLOC read-only) for `info`, registering
// them and their PC-relative relocations through `sink`.
[[nodiscard]] cm_status cm_ehframe_emit(cm_arena *arena, const cm_eh_info *info,
                                        const cm_dwarf_sink *sink);

#endif // CM_CODEGEN_CM_EHFRAME_H
