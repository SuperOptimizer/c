// cm_elf.h — ELF64 backend (read + write), externally byte-compatible (docs/08 §5).
//
// ELFCLASS64 / ELFDATA2LSB / OSABI SysV, machines EM_X86_64 (62) and EM_AARCH64
// (183). Writer emits ET_REL objects and ET_EXEC static executables that
// gcc/clang/lld/GNU ld accept; reader parses what they emit (ET_REL/EXEC/DYN/CORE,
// Shdr/Phdr/Sym, RELA and REL — REL addends synthesized from section bytes). NO
// timestamps; SOURCE_DATE_EPOCH where a field conventionally carries a date. This
// is THE external-compat surface — the differential harness is the authority.
#ifndef CM_OBJECT_CM_ELF_H
#define CM_OBJECT_CM_ELF_H

#include <stddef.h>
#include <stdint.h>

#include "cm_object.h"

// ---- Canonical ELF64 on-disk structs (LE). Serialized field-by-field. --------
typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    uint32_t sh_name;
    uint32_t sh_type;
    uint64_t sh_flags;
    uint64_t sh_addr;
    uint64_t sh_offset;
    uint64_t sh_size;
    uint32_t sh_link;
    uint32_t sh_info;
    uint64_t sh_addralign;
    uint64_t sh_entsize;
} Elf64_Shdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64_Phdr;

typedef struct {
    uint32_t st_name;
    uint8_t  st_info;     // (bind<<4)|type
    uint8_t  st_other;    // visibility in low 2 bits
    uint16_t st_shndx;
    uint64_t st_value;
    uint64_t st_size;
} Elf64_Sym;

typedef struct {
    uint64_t r_offset;
    uint64_t r_info;      // (sym<<32)|type
    int64_t  r_addend;
} Elf64_Rela;

typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
} Elf64_Rel;

typedef struct {
    int64_t  d_tag;
    uint64_t d_val;   // union: d_val / d_ptr
} Elf64_Dyn;

// ---- Selected ELF constants (only those we emit/parse). ----------------------
enum {
    ELFCLASS64 = 2, ELFDATA2LSB = 1, EV_CURRENT = 1, ELFOSABI_SYSV = 0,
    ET_NONE = 0, ET_REL = 1, ET_EXEC = 2, ET_DYN = 3, ET_CORE = 4,
    EM_X86_64 = 62, EM_AARCH64 = 183,

    SHT_NULL = 0, SHT_PROGBITS = 1, SHT_SYMTAB = 2, SHT_STRTAB = 3,
    SHT_RELA = 4, SHT_HASH = 5, SHT_DYNAMIC = 6, SHT_NOTE = 7, SHT_NOBITS = 8,
    SHT_REL = 9, SHT_DYNSYM = 11, SHT_INIT_ARRAY = 14, SHT_FINI_ARRAY = 15,
    SHT_GROUP = 17, SHT_GNU_HASH = 0x6ffffff6,

    SHF_WRITE = 0x1, SHF_ALLOC = 0x2, SHF_EXECINSTR = 0x4, SHF_MERGE = 0x10,
    SHF_STRINGS = 0x20, SHF_INFO_LINK = 0x40, SHF_LINK_ORDER = 0x80,
    SHF_GROUP = 0x200, SHF_TLS = 0x400,

    STB_LOCAL = 0, STB_GLOBAL = 1, STB_WEAK = 2,
    STT_NOTYPE = 0, STT_OBJECT = 1, STT_FUNC = 2, STT_SECTION = 3,
    STT_FILE = 4, STT_COMMON = 5, STT_TLS = 6, STT_GNU_IFUNC = 10,
    STV_DEFAULT = 0, STV_INTERNAL = 1, STV_HIDDEN = 2, STV_PROTECTED = 3,

    SHN_UNDEF = 0, SHN_ABS = 0xFFF1, SHN_COMMON = 0xFFF2,

    PT_NULL = 0, PT_LOAD = 1, PT_DYNAMIC = 2, PT_INTERP = 3, PT_NOTE = 4,
    PT_PHDR = 6, PT_TLS = 7, PT_GNU_RELRO = 0x6474e552,
    PF_X = 0x1, PF_W = 0x2, PF_R = 0x4,

    // Dynamic section tags (.dynamic).
    DT_NULL = 0, DT_NEEDED = 1, DT_PLTRELSZ = 2, DT_PLTGOT = 3, DT_HASH = 4,
    DT_STRTAB = 5, DT_SYMTAB = 6, DT_RELA = 7, DT_RELASZ = 8, DT_RELAENT = 9,
    DT_STRSZ = 10, DT_SYMENT = 11, DT_INIT = 12, DT_FINI = 13, DT_SONAME = 14,
    DT_RPATH = 15, DT_SYMBOLIC = 16, DT_REL = 17, DT_RELSZ = 18, DT_RELENT = 19,
    DT_PLTREL = 20, DT_DEBUG = 21, DT_TEXTREL = 22, DT_JMPREL = 23,
    DT_BIND_NOW = 24, DT_INIT_ARRAY = 25, DT_FINI_ARRAY = 26,
    DT_INIT_ARRAYSZ = 27, DT_FINI_ARRAYSZ = 28, DT_RUNPATH = 29, DT_FLAGS = 30,
    DT_GNU_HASH = 0x6ffffef5, DT_RELACOUNT = 0x6ffffff9,
    DT_FLAGS_1 = 0x6ffffffb,

    DF_BIND_NOW = 0x8, DF_STATIC_TLS = 0x10,
    DF_1_NOW = 0x1, DF_1_PIE = 0x08000000,

    STN_UNDEF = 0,

    // x86-64 dynamic relocation types.
    R_X86_64_NONE = 0, R_X86_64_64 = 1, R_X86_64_COPY = 5,
    R_X86_64_GLOB_DAT = 6, R_X86_64_JUMP_SLOT = 7, R_X86_64_RELATIVE = 8,

    // aarch64 dynamic relocation types.
    R_AARCH64_GLOB_DAT = 1025, R_AARCH64_JUMP_SLOT = 1026,
    R_AARCH64_RELATIVE = 1027,
};

#define ELF64_ST_INFO(b, t)  (uint8_t)(((b) << 4) | ((t) & 0xF))
#define ELF64_ST_BIND(i)     ((i) >> 4)
#define ELF64_ST_TYPE(i)     ((i) & 0xF)
#define ELF64_R_SYM(i)       ((uint32_t)((i) >> 32))
#define ELF64_R_TYPE(i)      ((uint32_t)((i) & 0xFFFFFFFFu))
#define ELF64_R_INFO(s, t)   (((uint64_t)(s) << 32) | (uint32_t)(t))

// ---- Backend entry points (called via cm_obj_read/write dispatch). -----------
[[nodiscard]] cm_obj_status cm_elf_read(const uint8_t *buf, size_t len,
                                        cm_arena *into, cm_obj **out,
                                        const char **err);
[[nodiscard]] cm_obj_status cm_elf_write(const cm_obj *o, cm_arena *scratch,
                                         const uint8_t **out_data, size_t *out_len,
                                         const char **err);

// Map a model arch -> EM_* machine number; false if unsupported.
[[nodiscard]] bool cm_elf_machine_for_arch(cm_arch arch, uint16_t *out_em);

#endif // CM_OBJECT_CM_ELF_H
