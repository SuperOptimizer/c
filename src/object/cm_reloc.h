// cm_reloc.h — the arch-neutral relocation model (docs/08 §4).
//
// THE load-bearing abstraction shared by cmas (09), the integrated emitter (07),
// cmld (09), and every binutils tool. The model stores INTENT (cm_reloc_kind);
// the ELF backend maps intent <-> exact per-arch R_X86_64_*/R_AARCH64_* numbers
// via a static table. Tools and the linker reason about intent; only the ELF
// backend and the resolver touch real numbers. This header is the single source
// of truth for x86-64 and arm64 relocation semantics (07 and 09 defer here).
#ifndef CM_OBJECT_CM_RELOC_H
#define CM_OBJECT_CM_RELOC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// cm_arch is owned by cm_object.h §2.2; included here via the shared guard so
// this header is self-contained when included first.
#ifndef CM_ARCH_DEFINED
#define CM_ARCH_DEFINED
typedef enum cm_arch : uint8_t {
    CM_ARCH_X86_64 = 0,
    CM_ARCH_AARCH64,
} cm_arch;
#endif

// ---------------------------------------------------------------------------
// Arch-neutral relocation kinds (docs/08 §4.1). Portable core + arch-tagged
// extensions. The on-disk CMO field is the bare uint32_t of this enum — same
// numbering, no remap (docs/08 §3.5).
//
// IMPORTANT: values are stable on-disk; append new kinds, never renumber.
// ---------------------------------------------------------------------------
typedef enum cm_reloc_kind : uint32_t {
    CM_REL_NONE = 0,

    // absolute (S + A)
    CM_REL_ABS64  = 1,    // 64-bit absolute
    CM_REL_ABS32  = 2,    // 32-bit absolute (zero-extended)
    CM_REL_ABS32S = 3,    // 32-bit, must sign-extend (x86-64 R_X86_64_32S)
    CM_REL_ABS16  = 4,
    CM_REL_ABS8   = 5,

    // pc-relative (call/jump/data-rel): S + A - P
    CM_REL_PC64 = 6,
    CM_REL_PC32 = 7,
    CM_REL_PC16 = 8,
    CM_REL_PC8  = 9,

    // GOT / PLT
    CM_REL_GOT32    = 10,  // G + A
    CM_REL_GOTPC32  = 11,  // GOT + A - P
    CM_REL_GOTPCREL = 12,  // x86-64 R_X86_64_GOTPCREL
    CM_REL_PLT32    = 13,  // L + A - P
    CM_REL_GOTOFF   = 14,  // S + A - GOT

    // x86-64 relaxation variants
    CM_REL_X86_64_GOTPCRELX     = 15,
    CM_REL_X86_64_REX_GOTPCRELX = 16,

    // TLS (general/local dynamic, initial/local exec)
    CM_REL_TLSGD    = 17,
    CM_REL_TLSLD    = 18,
    CM_REL_DTPOFF   = 19,
    CM_REL_GOTTPOFF = 20,
    CM_REL_TPOFF    = 21,

    // arm64-specific addressing (lowered ONLY by the arm64 ELF backend)
    CM_REL_AARCH64_ADR_PREL_PG_HI21 = 100,  // ADRP page
    CM_REL_AARCH64_ADD_ABS_LO12_NC  = 101,  // ADD :lo12:
    CM_REL_AARCH64_CALL26           = 102,  // BL
    CM_REL_AARCH64_JUMP26           = 103,  // B
    CM_REL_AARCH64_LDST8_ABS_LO12_NC  = 104,
    CM_REL_AARCH64_LDST16_ABS_LO12_NC = 105,
    CM_REL_AARCH64_LDST32_ABS_LO12_NC = 106,
    CM_REL_AARCH64_LDST64_ABS_LO12_NC = 107,
    CM_REL_AARCH64_LDST128_ABS_LO12_NC = 108,
    CM_REL_AARCH64_PREL32           = 109,  // S + A - P (32-bit data)
    CM_REL_AARCH64_PREL64           = 110,
    CM_REL_AARCH64_MOVW_UABS_G0_NC  = 111,
    CM_REL_AARCH64_MOVW_UABS_G1_NC  = 112,
    CM_REL_AARCH64_MOVW_UABS_G2_NC  = 113,
    CM_REL_AARCH64_MOVW_UABS_G3     = 114,
    CM_REL_AARCH64_ADR_GOT_PAGE     = 115,  // :got: ADRP
    CM_REL_AARCH64_LD64_GOT_LO12_NC = 116,  // :got_lo12:
    CM_REL_AARCH64_TLSLE_ADD_TPREL_HI12    = 117,
    CM_REL_AARCH64_TLSLE_ADD_TPREL_LO12_NC = 118,

    CM_REL_KIND_MAX = 0xFFFFFFFFu,   // force uint32 width; not a real kind
} cm_reloc_kind;

// ---------------------------------------------------------------------------
// Reloc semantics row (docs/08 §4.2). The single source of truth for width /
// formula / pcrel / overflow. cmld consumes these to apply relocations; it does
// NOT re-derive ELF numbers.
// ---------------------------------------------------------------------------
typedef enum cm_rel_formula : uint8_t {
    CM_RF_S_A = 0,     // S + A        (absolute)
    CM_RF_S_A_P,       // S + A - P    (pc-relative)
    CM_RF_G_A,         // G + A        (GOT slot index)
    CM_RF_GOT_A_P,     // GOT + A - P
    CM_RF_L_A_P,       // L + A - P    (PLT entry, pc-relative)
    CM_RF_S_A_GOT,     // S + A - GOT
    CM_RF_PAGE_S_A_P,  // page(S+A) - page(P)  (arm64 ADRP)
    CM_RF_LO12_S_A,    // (S + A) & 0xFFF      (arm64 :lo12:)
    CM_RF_TPOFF,       // S + A - tp (TLS local-exec)
    CM_RF_TLS_OTHER,   // other TLS forms (resolved by the TLS path)
} cm_rel_formula;

typedef enum cm_rel_overflow : uint8_t {
    CM_OVF_NONE = 0, CM_OVF_SIGNED, CM_OVF_UNSIGNED, CM_OVF_BITFIELD,
} cm_rel_overflow;

typedef struct cm_reloc_info {
    cm_reloc_kind   kind;        // the neutral kind this row describes
    uint32_t        elf_type;    // exact R_<ARCH>_* number for `arch`
    uint8_t         width;       // bytes patched: 1/2/4/8 (0 => bitfield/arm64 form)
    bool            pcrel;       // P participates
    cm_rel_formula  formula;
    cm_rel_overflow overflow;
    const char     *elf_name;    // e.g. "R_X86_64_PC32" (for cmreadelf/cmobjdump)
} cm_reloc_info;

// True iff `kind` is an arch-tagged extension valid only for `arch`.
[[nodiscard]] bool cm_reloc_kind_is_arch(cm_reloc_kind kind, cm_arch arch);

// Stable arch-neutral name, e.g. "CM_REL_PC32" (for cmobjdump CMO mode).
[[nodiscard]] const char *cm_reloc_kind_name(cm_reloc_kind kind);

// Look up the semantics row for (arch, kind). Returns NULL if the kind is not
// supported for that arch (caller raises CM_E_UNSUPPORTED).
[[nodiscard]] const cm_reloc_info *cm_reloc_info_for(cm_arch arch,
                                                     cm_reloc_kind kind);

// Map neutral kind -> exact ELF reloc number for `arch`. Returns false (and
// leaves *out untouched) if unsupported.
[[nodiscard]] bool cm_reloc_to_elf(cm_arch arch, cm_reloc_kind kind,
                                   uint32_t *out_elf_type);

// Reverse: ELF reloc number -> neutral kind for `arch`. Returns false if the
// number is not in our mapping table (reader raises CM_E_UNSUPPORTED, naming it).
[[nodiscard]] bool cm_reloc_from_elf(cm_arch arch, uint32_t elf_type,
                                     cm_reloc_kind *out_kind);

#endif // CM_OBJECT_CM_RELOC_H
