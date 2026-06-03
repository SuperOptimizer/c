// cm_coff.h — COFF/PE 64-bit object backend (read + write), externally compatible
// (docs/08 §6). x86-64 (IMAGE_FILE_MACHINE_AMD64) and arm64
// (IMAGE_FILE_MACHINE_ARM64) relocatable COFF objects.
//
// Writer emits IMAGE_FILE_HEADER + section table + raw data + relocations +
// COFF symbol table + string table. Reader parses the same. The neutral cm_obj
// model is translated <-> COFF here. No Windows host is available, so the oracle
// is llvm-readobj (structural agreement) plus a write->read->write byte roundtrip.
#ifndef CM_OBJECT_CM_COFF_H
#define CM_OBJECT_CM_COFF_H

#include <stddef.h>
#include <stdint.h>

#include "cm_object.h"

// ---- COFF on-disk constants (only those we emit/parse). ---------------------
enum {
    IMAGE_FILE_MACHINE_UNKNOWN = 0x0000,
    IMAGE_FILE_MACHINE_AMD64   = 0x8664,
    IMAGE_FILE_MACHINE_ARM64   = 0xAA64,

    // IMAGE_FILE_HEADER.Characteristics
    IMAGE_FILE_RELOCS_STRIPPED  = 0x0001,
    IMAGE_FILE_LINE_NUMS_STRIPPED = 0x0004,
    IMAGE_FILE_LOCAL_SYMS_STRIPPED = 0x0008,

    // section Characteristics
    IMAGE_SCN_CNT_CODE               = 0x00000020,
    IMAGE_SCN_CNT_INITIALIZED_DATA   = 0x00000040,
    IMAGE_SCN_CNT_UNINITIALIZED_DATA = 0x00000080,
    IMAGE_SCN_LNK_INFO               = 0x00000200,
    IMAGE_SCN_LNK_REMOVE             = 0x00000800,
    IMAGE_SCN_ALIGN_1BYTES           = 0x00100000,
    IMAGE_SCN_ALIGN_2BYTES           = 0x00200000,
    IMAGE_SCN_ALIGN_4BYTES           = 0x00300000,
    IMAGE_SCN_ALIGN_8BYTES           = 0x00400000,
    IMAGE_SCN_ALIGN_16BYTES          = 0x00500000,
    IMAGE_SCN_ALIGN_32BYTES          = 0x00600000,
    IMAGE_SCN_ALIGN_64BYTES          = 0x00700000,
    IMAGE_SCN_ALIGN_128BYTES         = 0x00800000,
    IMAGE_SCN_ALIGN_256BYTES         = 0x00900000,
    IMAGE_SCN_ALIGN_512BYTES         = 0x00A00000,
    IMAGE_SCN_ALIGN_1024BYTES        = 0x00B00000,
    IMAGE_SCN_ALIGN_2048BYTES        = 0x00C00000,
    IMAGE_SCN_ALIGN_4096BYTES        = 0x00D00000,
    IMAGE_SCN_ALIGN_8192BYTES        = 0x00E00000,
    IMAGE_SCN_ALIGN_MASK             = 0x00F00000,
    IMAGE_SCN_MEM_DISCARDABLE        = 0x02000000,
    IMAGE_SCN_MEM_SHARED             = 0x10000000,
    IMAGE_SCN_MEM_EXECUTE            = 0x20000000,
    IMAGE_SCN_MEM_READ               = 0x40000000,
    IMAGE_SCN_MEM_WRITE              = 0x80000000u,

    // COFF symbol storage classes
    IMAGE_SYM_CLASS_EXTERNAL = 2,
    IMAGE_SYM_CLASS_STATIC   = 3,
    IMAGE_SYM_CLASS_LABEL    = 6,
    IMAGE_SYM_CLASS_FILE     = 103,
    IMAGE_SYM_CLASS_SECTION  = 104,
    IMAGE_SYM_CLASS_WEAK_EXTERNAL = 105,

    // symbol SectionNumber sentinels
    IMAGE_SYM_UNDEFINED = 0,
    IMAGE_SYM_ABSOLUTE  = -1,
    IMAGE_SYM_DEBUG     = -2,

    // symbol Type: the function complex type lives in the high byte.
    IMAGE_SYM_DTYPE_FUNCTION = 2,   // (2 << 4) == 0x20 in the Type field

    // x86-64 relocation types
    IMAGE_REL_AMD64_ABSOLUTE = 0x0000,
    IMAGE_REL_AMD64_ADDR64   = 0x0001,
    IMAGE_REL_AMD64_ADDR32   = 0x0002,
    IMAGE_REL_AMD64_ADDR32NB = 0x0003,
    IMAGE_REL_AMD64_REL32    = 0x0004,
    IMAGE_REL_AMD64_REL32_1  = 0x0005,
    IMAGE_REL_AMD64_REL32_2  = 0x0006,
    IMAGE_REL_AMD64_REL32_3  = 0x0007,
    IMAGE_REL_AMD64_REL32_4  = 0x0008,
    IMAGE_REL_AMD64_REL32_5  = 0x0009,
    IMAGE_REL_AMD64_SECTION  = 0x000A,
    IMAGE_REL_AMD64_SECREL   = 0x000B,

    // arm64 relocation types
    IMAGE_REL_ARM64_ABSOLUTE       = 0x0000,
    IMAGE_REL_ARM64_ADDR32         = 0x0001,
    IMAGE_REL_ARM64_ADDR32NB       = 0x0002,
    IMAGE_REL_ARM64_BRANCH26       = 0x0003,
    IMAGE_REL_ARM64_PAGEBASE_REL21 = 0x0004,
    IMAGE_REL_ARM64_REL21          = 0x0005,
    IMAGE_REL_ARM64_PAGEOFFSET_12A = 0x0006,
    IMAGE_REL_ARM64_PAGEOFFSET_12L = 0x0007,
    IMAGE_REL_ARM64_SECREL         = 0x0008,
    IMAGE_REL_ARM64_ADDR64         = 0x000E,
};

// ---- Backend entry points (called via cm_obj_read/write dispatch). ----------
[[nodiscard]] cm_obj_status cm_coff_read(const uint8_t *buf, size_t len,
                                         cm_arena *into, cm_obj **out,
                                         const char **err);
[[nodiscard]] cm_obj_status cm_coff_write(const cm_obj *o, cm_arena *scratch,
                                          const uint8_t **out_data, size_t *out_len,
                                          const char **err);

// Map a model arch -> IMAGE_FILE_MACHINE_*; false if unsupported.
[[nodiscard]] bool cm_coff_machine_for_arch(cm_arch arch, uint16_t *machine);

#endif // CM_OBJECT_CM_COFF_H
