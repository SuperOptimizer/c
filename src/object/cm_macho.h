// cm_macho.h — Mach-O 64-bit backend (read + write), externally compatible (docs/08 §6).
//
// MH_MAGIC_64 / little-endian, cputypes CPU_TYPE_X86_64 and CPU_TYPE_ARM64.
// Writer emits MH_OBJECT relocatable objects that the host ld/clang accept and
// link into native executables; reader parses what clang/as emit (MH_OBJECT,
// LC_SEGMENT_64 + sections, LC_SYMTAB/LC_DYSYMTAB, nlist_64, relocation_info /
// scattered relocs). The neutral cm_obj model is translated <-> Mach-O here.
//
// This is the macOS-host external-compat surface — otool/nm/ld are the oracles.
#ifndef CM_OBJECT_CM_MACHO_H
#define CM_OBJECT_CM_MACHO_H

#include <stddef.h>
#include <stdint.h>

#include "cm_object.h"

// ---- Mach-O on-disk constants (only those we emit/parse). --------------------
enum {
    MH_MAGIC_64 = 0xFEEDFACFu,     // 64-bit, host byte order (we are LE)
    MH_CIGAM_64 = 0xCFFAEDFEu,     // byte-swapped (foreign endianness; rejected)

    CPU_ARCH_ABI64    = 0x01000000,
    CPU_TYPE_X86_64   = 0x01000007, // CPU_TYPE_X86 (7) | ABI64
    CPU_TYPE_ARM64    = 0x0100000C, // CPU_TYPE_ARM (12) | ABI64
    CPU_SUBTYPE_X86_64_ALL = 3,
    CPU_SUBTYPE_ARM64_ALL  = 0,

    MH_OBJECT  = 0x1,
    MH_EXECUTE = 0x2,
    MH_DYLIB   = 0x6,
    MH_SUBSECTIONS_VIA_SYMBOLS = 0x2000,

    LC_SEGMENT_64    = 0x19,
    LC_SYMTAB        = 0x02,
    LC_DYSYMTAB      = 0x0B,
    LC_BUILD_VERSION = 0x32,

    PLATFORM_MACOS = 1,

    // section.flags: low byte is the section TYPE, high 3 bytes are attributes.
    SECTION_TYPE              = 0x000000ff,
    S_REGULAR                 = 0x0,
    S_ZEROFILL                = 0x1,
    S_CSTRING_LITERALS        = 0x2,
    S_ATTR_PURE_INSTRUCTIONS  = 0x80000000u,
    S_ATTR_SOME_INSTRUCTIONS  = 0x00000400u,
    S_ATTR_DEBUG              = 0x02000000u,

    // nlist_64 n_type bits.
    N_STAB = 0xe0, N_PEXT = 0x10, N_TYPE = 0x0e, N_EXT = 0x01,
    N_UNDF = 0x0, N_ABS = 0x2, N_SECT = 0xe, N_PBUD = 0xc, N_INDR = 0xa,
    NO_SECT = 0,
    N_WEAK_REF = 0x0040, N_WEAK_DEF = 0x0080,  // n_desc bits

    // x86_64 relocation types (mach-o/x86_64/reloc.h).
    X86_64_RELOC_UNSIGNED   = 0,
    X86_64_RELOC_SIGNED     = 1,
    X86_64_RELOC_BRANCH     = 2,
    X86_64_RELOC_GOT_LOAD   = 3,
    X86_64_RELOC_GOT        = 4,
    X86_64_RELOC_SUBTRACTOR = 5,
    X86_64_RELOC_SIGNED_1   = 6,
    X86_64_RELOC_SIGNED_2   = 7,
    X86_64_RELOC_SIGNED_4   = 8,

    // arm64 relocation types (mach-o/arm64/reloc.h).
    ARM64_RELOC_UNSIGNED            = 0,
    ARM64_RELOC_SUBTRACTOR         = 1,
    ARM64_RELOC_BRANCH26           = 2,
    ARM64_RELOC_PAGE21             = 3,
    ARM64_RELOC_PAGEOFF12          = 4,
    ARM64_RELOC_GOT_LOAD_PAGE21    = 5,
    ARM64_RELOC_GOT_LOAD_PAGEOFF12 = 6,
    ARM64_RELOC_POINTER_TO_GOT     = 7,
    ARM64_RELOC_ADDEND             = 10,
};

// relocation_info bit-packing (r_word1, little-endian, 24-bit symbolnum):
//   bits 0..23  r_symbolnum
//   bit  24     r_pcrel
//   bits 25..26 r_length (0=1,1=2,2=4,3=8)
//   bit  27     r_extern
//   bits 28..31 r_type
#define MACHO_R_SYMNUM(w)  ((w) & 0x00ffffffu)
#define MACHO_R_PCREL(w)   (((w) >> 24) & 1u)
#define MACHO_R_LENGTH(w)  (((w) >> 25) & 3u)
#define MACHO_R_EXTERN(w)  (((w) >> 27) & 1u)
#define MACHO_R_TYPE(w)    (((w) >> 28) & 0xfu)
#define MACHO_R_PACK(symnum, pcrel, length, ext, type) \
    (((uint32_t)(symnum) & 0x00ffffffu) | ((uint32_t)((pcrel) & 1u) << 24) | \
     ((uint32_t)((length) & 3u) << 25) | ((uint32_t)((ext) & 1u) << 27) | \
     ((uint32_t)((type) & 0xfu) << 28))

// ---- Backend entry points (called via cm_obj_read/write dispatch). -----------
[[nodiscard]] cm_obj_status cm_macho_read(const uint8_t *buf, size_t len,
                                          cm_arena *into, cm_obj **out,
                                          const char **err);
[[nodiscard]] cm_obj_status cm_macho_write(const cm_obj *o, cm_arena *scratch,
                                           const uint8_t **out_data, size_t *out_len,
                                           const char **err);

// Map a model arch -> (cputype, cpusubtype); false if unsupported.
[[nodiscard]] bool cm_macho_cpu_for_arch(cm_arch arch, uint32_t *cputype,
                                         uint32_t *cpusubtype);

#endif // CM_OBJECT_CM_MACHO_H
