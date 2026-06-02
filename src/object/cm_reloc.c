// cm_reloc.c — arch-neutral reloc <-> ELF mapping tables (docs/08 §4.2, §5.5).
//
// The single source of truth for x86-64 and arm64 relocation semantics. Static,
// const, no global mutable state. Validated against the psABIs by the
// differential suite (docs/08 §11.3).
#include "cm_reloc.h"

// ELF reloc-type numbers we use (subset of the psABI enumerations). Kept local
// so the canonical numbers live next to the mapping rows.
enum {
    // x86-64 (System V AMD64 psABI)
    R_X86_64_NONE = 0, R_X86_64_64 = 1, R_X86_64_PC32 = 2, R_X86_64_GOT32 = 3,
    R_X86_64_PLT32 = 4, R_X86_64_GOTPCREL = 9, R_X86_64_32 = 10,
    R_X86_64_32S = 11, R_X86_64_16 = 12, R_X86_64_PC16 = 13, R_X86_64_8 = 14,
    R_X86_64_PC8 = 15, R_X86_64_DTPOFF64 = 17, R_X86_64_TPOFF64 = 18,
    R_X86_64_TLSGD = 19, R_X86_64_TLSLD = 20, R_X86_64_DTPOFF32 = 21,
    R_X86_64_GOTTPOFF = 22, R_X86_64_TPOFF32 = 23, R_X86_64_PC64 = 24,
    R_X86_64_GOTOFF64 = 25, R_X86_64_GOTPC32 = 26,
    R_X86_64_GOTPCRELX = 41, R_X86_64_REX_GOTPCRELX = 42,

    // aarch64 (AArch64 ELF psABI)
    R_AARCH64_NONE = 0, R_AARCH64_ABS64 = 257, R_AARCH64_ABS32 = 258,
    R_AARCH64_ABS16 = 259, R_AARCH64_PREL64 = 260, R_AARCH64_PREL32 = 261,
    R_AARCH64_PREL16 = 262,
    R_AARCH64_MOVW_UABS_G0_NC = 264, R_AARCH64_MOVW_UABS_G1_NC = 266,
    R_AARCH64_MOVW_UABS_G2_NC = 268, R_AARCH64_MOVW_UABS_G3 = 269,
    R_AARCH64_ADR_PREL_PG_HI21 = 275, R_AARCH64_ADD_ABS_LO12_NC = 277,
    R_AARCH64_LDST8_ABS_LO12_NC = 278, R_AARCH64_LDST16_ABS_LO12_NC = 284,
    R_AARCH64_LDST32_ABS_LO12_NC = 285, R_AARCH64_LDST64_ABS_LO12_NC = 286,
    R_AARCH64_LDST128_ABS_LO12_NC = 299,
    R_AARCH64_CALL26 = 283, R_AARCH64_JUMP26 = 282,
    R_AARCH64_ADR_GOT_PAGE = 311, R_AARCH64_LD64_GOT_LO12_NC = 312,
    R_AARCH64_TLSLE_ADD_TPREL_HI12 = 549,
    R_AARCH64_TLSLE_ADD_TPREL_LO12_NC = 550,
};

#define ROW(k, et, w, pc, f, ov, nm) \
    { .kind = (k), .elf_type = (et), .width = (w), .pcrel = (pc), \
      .formula = (f), .overflow = (ov), .elf_name = (nm) }

static const cm_reloc_info CM_X86_64_RELOCS[] = {
    ROW(CM_REL_NONE,  R_X86_64_NONE, 0, false, CM_RF_S_A,   CM_OVF_NONE,    "R_X86_64_NONE"),
    ROW(CM_REL_ABS64, R_X86_64_64,   8, false, CM_RF_S_A,   CM_OVF_NONE,    "R_X86_64_64"),
    ROW(CM_REL_ABS32, R_X86_64_32,   4, false, CM_RF_S_A,   CM_OVF_UNSIGNED,"R_X86_64_32"),
    ROW(CM_REL_ABS32S,R_X86_64_32S,  4, false, CM_RF_S_A,   CM_OVF_SIGNED,  "R_X86_64_32S"),
    ROW(CM_REL_ABS16, R_X86_64_16,   2, false, CM_RF_S_A,   CM_OVF_UNSIGNED,"R_X86_64_16"),
    ROW(CM_REL_ABS8,  R_X86_64_8,    1, false, CM_RF_S_A,   CM_OVF_UNSIGNED,"R_X86_64_8"),
    ROW(CM_REL_PC64,  R_X86_64_PC64, 8, true,  CM_RF_S_A_P, CM_OVF_NONE,    "R_X86_64_PC64"),
    ROW(CM_REL_PC32,  R_X86_64_PC32, 4, true,  CM_RF_S_A_P, CM_OVF_SIGNED,  "R_X86_64_PC32"),
    ROW(CM_REL_PC16,  R_X86_64_PC16, 2, true,  CM_RF_S_A_P, CM_OVF_SIGNED,  "R_X86_64_PC16"),
    ROW(CM_REL_PC8,   R_X86_64_PC8,  1, true,  CM_RF_S_A_P, CM_OVF_SIGNED,  "R_X86_64_PC8"),
    ROW(CM_REL_GOT32, R_X86_64_GOT32,4, false, CM_RF_G_A,   CM_OVF_UNSIGNED,"R_X86_64_GOT32"),
    ROW(CM_REL_GOTPC32, R_X86_64_GOTPC32, 4, true, CM_RF_GOT_A_P, CM_OVF_SIGNED, "R_X86_64_GOTPC32"),
    ROW(CM_REL_GOTPCREL, R_X86_64_GOTPCREL, 4, true, CM_RF_GOT_A_P, CM_OVF_SIGNED, "R_X86_64_GOTPCREL"),
    ROW(CM_REL_PLT32, R_X86_64_PLT32,4, true,  CM_RF_L_A_P, CM_OVF_SIGNED,  "R_X86_64_PLT32"),
    ROW(CM_REL_GOTOFF, R_X86_64_GOTOFF64, 8, false, CM_RF_S_A_GOT, CM_OVF_NONE, "R_X86_64_GOTOFF64"),
    ROW(CM_REL_X86_64_GOTPCRELX,     R_X86_64_GOTPCRELX,     4, true, CM_RF_GOT_A_P, CM_OVF_SIGNED, "R_X86_64_GOTPCRELX"),
    ROW(CM_REL_X86_64_REX_GOTPCRELX, R_X86_64_REX_GOTPCRELX, 4, true, CM_RF_GOT_A_P, CM_OVF_SIGNED, "R_X86_64_REX_GOTPCRELX"),
    ROW(CM_REL_TLSGD,    R_X86_64_TLSGD,    4, true,  CM_RF_TLS_OTHER, CM_OVF_SIGNED, "R_X86_64_TLSGD"),
    ROW(CM_REL_TLSLD,    R_X86_64_TLSLD,    4, true,  CM_RF_TLS_OTHER, CM_OVF_SIGNED, "R_X86_64_TLSLD"),
    ROW(CM_REL_DTPOFF,   R_X86_64_DTPOFF32, 4, false, CM_RF_TLS_OTHER, CM_OVF_NONE,   "R_X86_64_DTPOFF32"),
    ROW(CM_REL_GOTTPOFF, R_X86_64_GOTTPOFF, 4, true,  CM_RF_TLS_OTHER, CM_OVF_SIGNED, "R_X86_64_GOTTPOFF"),
    ROW(CM_REL_TPOFF,    R_X86_64_TPOFF32,  4, false, CM_RF_TPOFF,     CM_OVF_SIGNED, "R_X86_64_TPOFF32"),
};

static const cm_reloc_info CM_AARCH64_RELOCS[] = {
    ROW(CM_REL_NONE,  R_AARCH64_NONE,  0, false, CM_RF_S_A,   CM_OVF_NONE,    "R_AARCH64_NONE"),
    ROW(CM_REL_ABS64, R_AARCH64_ABS64, 8, false, CM_RF_S_A,   CM_OVF_NONE,    "R_AARCH64_ABS64"),
    ROW(CM_REL_ABS32, R_AARCH64_ABS32, 4, false, CM_RF_S_A,   CM_OVF_UNSIGNED,"R_AARCH64_ABS32"),
    ROW(CM_REL_ABS16, R_AARCH64_ABS16, 2, false, CM_RF_S_A,   CM_OVF_UNSIGNED,"R_AARCH64_ABS16"),
    ROW(CM_REL_AARCH64_PREL64, R_AARCH64_PREL64, 8, true, CM_RF_S_A_P, CM_OVF_NONE,   "R_AARCH64_PREL64"),
    ROW(CM_REL_AARCH64_PREL32, R_AARCH64_PREL32, 4, true, CM_RF_S_A_P, CM_OVF_SIGNED, "R_AARCH64_PREL32"),
    ROW(CM_REL_AARCH64_ADR_PREL_PG_HI21, R_AARCH64_ADR_PREL_PG_HI21, 0, true, CM_RF_PAGE_S_A_P, CM_OVF_BITFIELD, "R_AARCH64_ADR_PREL_PG_HI21"),
    ROW(CM_REL_AARCH64_ADD_ABS_LO12_NC,  R_AARCH64_ADD_ABS_LO12_NC,  0, false, CM_RF_LO12_S_A, CM_OVF_NONE,     "R_AARCH64_ADD_ABS_LO12_NC"),
    ROW(CM_REL_AARCH64_CALL26, R_AARCH64_CALL26, 0, true, CM_RF_S_A_P, CM_OVF_BITFIELD, "R_AARCH64_CALL26"),
    ROW(CM_REL_AARCH64_JUMP26, R_AARCH64_JUMP26, 0, true, CM_RF_S_A_P, CM_OVF_BITFIELD, "R_AARCH64_JUMP26"),
    ROW(CM_REL_AARCH64_LDST8_ABS_LO12_NC,   R_AARCH64_LDST8_ABS_LO12_NC,   0, false, CM_RF_LO12_S_A, CM_OVF_NONE, "R_AARCH64_LDST8_ABS_LO12_NC"),
    ROW(CM_REL_AARCH64_LDST16_ABS_LO12_NC,  R_AARCH64_LDST16_ABS_LO12_NC,  0, false, CM_RF_LO12_S_A, CM_OVF_NONE, "R_AARCH64_LDST16_ABS_LO12_NC"),
    ROW(CM_REL_AARCH64_LDST32_ABS_LO12_NC,  R_AARCH64_LDST32_ABS_LO12_NC,  0, false, CM_RF_LO12_S_A, CM_OVF_NONE, "R_AARCH64_LDST32_ABS_LO12_NC"),
    ROW(CM_REL_AARCH64_LDST64_ABS_LO12_NC,  R_AARCH64_LDST64_ABS_LO12_NC,  0, false, CM_RF_LO12_S_A, CM_OVF_NONE, "R_AARCH64_LDST64_ABS_LO12_NC"),
    ROW(CM_REL_AARCH64_LDST128_ABS_LO12_NC, R_AARCH64_LDST128_ABS_LO12_NC, 0, false, CM_RF_LO12_S_A, CM_OVF_NONE, "R_AARCH64_LDST128_ABS_LO12_NC"),
    ROW(CM_REL_AARCH64_MOVW_UABS_G0_NC, R_AARCH64_MOVW_UABS_G0_NC, 0, false, CM_RF_S_A, CM_OVF_NONE, "R_AARCH64_MOVW_UABS_G0_NC"),
    ROW(CM_REL_AARCH64_MOVW_UABS_G1_NC, R_AARCH64_MOVW_UABS_G1_NC, 0, false, CM_RF_S_A, CM_OVF_NONE, "R_AARCH64_MOVW_UABS_G1_NC"),
    ROW(CM_REL_AARCH64_MOVW_UABS_G2_NC, R_AARCH64_MOVW_UABS_G2_NC, 0, false, CM_RF_S_A, CM_OVF_NONE, "R_AARCH64_MOVW_UABS_G2_NC"),
    ROW(CM_REL_AARCH64_MOVW_UABS_G3,    R_AARCH64_MOVW_UABS_G3,    0, false, CM_RF_S_A, CM_OVF_BITFIELD, "R_AARCH64_MOVW_UABS_G3"),
    ROW(CM_REL_AARCH64_ADR_GOT_PAGE,     R_AARCH64_ADR_GOT_PAGE,     0, true,  CM_RF_GOT_A_P, CM_OVF_BITFIELD, "R_AARCH64_ADR_GOT_PAGE"),
    ROW(CM_REL_AARCH64_LD64_GOT_LO12_NC, R_AARCH64_LD64_GOT_LO12_NC, 0, false, CM_RF_G_A,     CM_OVF_NONE,     "R_AARCH64_LD64_GOT_LO12_NC"),
    ROW(CM_REL_AARCH64_TLSLE_ADD_TPREL_HI12,    R_AARCH64_TLSLE_ADD_TPREL_HI12,    0, false, CM_RF_TPOFF, CM_OVF_BITFIELD, "R_AARCH64_TLSLE_ADD_TPREL_HI12"),
    ROW(CM_REL_AARCH64_TLSLE_ADD_TPREL_LO12_NC, R_AARCH64_TLSLE_ADD_TPREL_LO12_NC, 0, false, CM_RF_TPOFF, CM_OVF_NONE,     "R_AARCH64_TLSLE_ADD_TPREL_LO12_NC"),
};

#undef ROW

static const cm_reloc_info *table_for(cm_arch arch, size_t *n) {
    switch (arch) {
        case CM_ARCH_X86_64:
            *n = sizeof CM_X86_64_RELOCS / sizeof CM_X86_64_RELOCS[0];
            return CM_X86_64_RELOCS;
        case CM_ARCH_AARCH64:
            *n = sizeof CM_AARCH64_RELOCS / sizeof CM_AARCH64_RELOCS[0];
            return CM_AARCH64_RELOCS;
        default:
            *n = 0;
            return nullptr;
    }
}

const cm_reloc_info *cm_reloc_info_for(cm_arch arch, cm_reloc_kind kind) {
    size_t n = 0;
    const cm_reloc_info *t = table_for(arch, &n);
    for (size_t i = 0; i < n; i++) {
        if (t[i].kind == kind) return &t[i];
    }
    return nullptr;
}

bool cm_reloc_to_elf(cm_arch arch, cm_reloc_kind kind, uint32_t *out_elf_type) {
    const cm_reloc_info *r = cm_reloc_info_for(arch, kind);
    if (!r) return false;
    *out_elf_type = r->elf_type;
    return true;
}

bool cm_reloc_from_elf(cm_arch arch, uint32_t elf_type, cm_reloc_kind *out_kind) {
    size_t n = 0;
    const cm_reloc_info *t = table_for(arch, &n);
    for (size_t i = 0; i < n; i++) {
        // R_*_NONE == 0 collides only with itself; first match wins (CM_REL_NONE).
        if (t[i].elf_type == elf_type) { *out_kind = t[i].kind; return true; }
    }
    return false;
}

bool cm_reloc_kind_is_arch(cm_reloc_kind kind, cm_arch arch) {
    bool is_arm = (kind >= CM_REL_AARCH64_ADR_PREL_PG_HI21);
    bool is_x86 = (kind == CM_REL_X86_64_GOTPCRELX ||
                   kind == CM_REL_X86_64_REX_GOTPCRELX ||
                   kind == CM_REL_GOTPCREL);
    if (is_arm) return arch == CM_ARCH_AARCH64;
    if (is_x86) return arch == CM_ARCH_X86_64;
    return false;  // portable core: valid on any arch
}

const char *cm_reloc_kind_name(cm_reloc_kind kind) {
    switch (kind) {
        case CM_REL_NONE:    return "CM_REL_NONE";
        case CM_REL_ABS64:   return "CM_REL_ABS64";
        case CM_REL_ABS32:   return "CM_REL_ABS32";
        case CM_REL_ABS32S:  return "CM_REL_ABS32S";
        case CM_REL_ABS16:   return "CM_REL_ABS16";
        case CM_REL_ABS8:    return "CM_REL_ABS8";
        case CM_REL_PC64:    return "CM_REL_PC64";
        case CM_REL_PC32:    return "CM_REL_PC32";
        case CM_REL_PC16:    return "CM_REL_PC16";
        case CM_REL_PC8:     return "CM_REL_PC8";
        case CM_REL_GOT32:   return "CM_REL_GOT32";
        case CM_REL_GOTPC32: return "CM_REL_GOTPC32";
        case CM_REL_GOTPCREL:return "CM_REL_GOTPCREL";
        case CM_REL_PLT32:   return "CM_REL_PLT32";
        case CM_REL_GOTOFF:  return "CM_REL_GOTOFF";
        case CM_REL_X86_64_GOTPCRELX:     return "CM_REL_X86_64_GOTPCRELX";
        case CM_REL_X86_64_REX_GOTPCRELX: return "CM_REL_X86_64_REX_GOTPCRELX";
        case CM_REL_TLSGD:   return "CM_REL_TLSGD";
        case CM_REL_TLSLD:   return "CM_REL_TLSLD";
        case CM_REL_DTPOFF:  return "CM_REL_DTPOFF";
        case CM_REL_GOTTPOFF:return "CM_REL_GOTTPOFF";
        case CM_REL_TPOFF:   return "CM_REL_TPOFF";
        case CM_REL_AARCH64_ADR_PREL_PG_HI21: return "CM_REL_AARCH64_ADR_PREL_PG_HI21";
        case CM_REL_AARCH64_ADD_ABS_LO12_NC:  return "CM_REL_AARCH64_ADD_ABS_LO12_NC";
        case CM_REL_AARCH64_CALL26:           return "CM_REL_AARCH64_CALL26";
        case CM_REL_AARCH64_JUMP26:           return "CM_REL_AARCH64_JUMP26";
        case CM_REL_AARCH64_LDST8_ABS_LO12_NC:   return "CM_REL_AARCH64_LDST8_ABS_LO12_NC";
        case CM_REL_AARCH64_LDST16_ABS_LO12_NC:  return "CM_REL_AARCH64_LDST16_ABS_LO12_NC";
        case CM_REL_AARCH64_LDST32_ABS_LO12_NC:  return "CM_REL_AARCH64_LDST32_ABS_LO12_NC";
        case CM_REL_AARCH64_LDST64_ABS_LO12_NC:  return "CM_REL_AARCH64_LDST64_ABS_LO12_NC";
        case CM_REL_AARCH64_LDST128_ABS_LO12_NC: return "CM_REL_AARCH64_LDST128_ABS_LO12_NC";
        case CM_REL_AARCH64_PREL32: return "CM_REL_AARCH64_PREL32";
        case CM_REL_AARCH64_PREL64: return "CM_REL_AARCH64_PREL64";
        case CM_REL_AARCH64_MOVW_UABS_G0_NC: return "CM_REL_AARCH64_MOVW_UABS_G0_NC";
        case CM_REL_AARCH64_MOVW_UABS_G1_NC: return "CM_REL_AARCH64_MOVW_UABS_G1_NC";
        case CM_REL_AARCH64_MOVW_UABS_G2_NC: return "CM_REL_AARCH64_MOVW_UABS_G2_NC";
        case CM_REL_AARCH64_MOVW_UABS_G3:    return "CM_REL_AARCH64_MOVW_UABS_G3";
        case CM_REL_AARCH64_ADR_GOT_PAGE:     return "CM_REL_AARCH64_ADR_GOT_PAGE";
        case CM_REL_AARCH64_LD64_GOT_LO12_NC: return "CM_REL_AARCH64_LD64_GOT_LO12_NC";
        case CM_REL_AARCH64_TLSLE_ADD_TPREL_HI12:    return "CM_REL_AARCH64_TLSLE_ADD_TPREL_HI12";
        case CM_REL_AARCH64_TLSLE_ADD_TPREL_LO12_NC: return "CM_REL_AARCH64_TLSLE_ADD_TPREL_LO12_NC";
        case CM_REL_KIND_MAX: break;
    }
    return "CM_REL_<unknown>";
}
