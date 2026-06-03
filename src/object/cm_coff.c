// cm_coff.c — COFF/PE 64-bit reader + writer (docs/08 §6).
// Structural oracle: llvm-readobj. No Windows host; gated by structural
// agreement + write->read->write byte roundtrip.
#include "cm_coff.h"

#include <string.h>

#include "cm_arena.h"
#include "cm_bytesink.h"
#include "cm_reloc.h"

// ---- LE load helpers --------------------------------------------------------
static uint16_t ld16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t ld32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t ld64(const uint8_t *p) {
    return (uint64_t)ld32(p) | ((uint64_t)ld32(p + 4) << 32);
}

bool cm_coff_machine_for_arch(cm_arch arch, uint16_t *machine) {
    switch (arch) {
        case CM_ARCH_X86_64:  *machine = IMAGE_FILE_MACHINE_AMD64; return true;
        case CM_ARCH_AARCH64: *machine = IMAGE_FILE_MACHINE_ARM64; return true;
        default: return false;
    }
}

static bool arch_for_machine(uint16_t machine, cm_arch *out) {
    switch (machine) {
        case IMAGE_FILE_MACHINE_AMD64: *out = CM_ARCH_X86_64;  return true;
        case IMAGE_FILE_MACHINE_ARM64: *out = CM_ARCH_AARCH64; return true;
        default: return false;
    }
}

// ---------------------------------------------------------------------------
// Neutral <-> COFF relocation mapping.
//
// COFF, like Mach-O, carries the addend in the relocated section field (no
// separate addend word). REL32 (pcrel 4-byte) measures from the END of the
// field, so the stored field is (ELF-style addend + 4). ADDR64/ADDR32 store the
// addend directly. arm64 instruction-encoded forms (BRANCH26/PAGEBASE/PAGEOFF)
// carry no in-field addend.
// ---------------------------------------------------------------------------
typedef struct {
    uint16_t type;     // IMAGE_REL_AMD64_* / IMAGE_REL_ARM64_*
    uint8_t  field_w;  // bytes of the section field this reloc patches (0 = none)
    uint8_t  pcrel;    // 0/1 (only affects the +field_w field convention)
} coff_rel;

// Returns false if the neutral kind has no COFF representation for `arch`.
static bool coff_rel_for(cm_arch arch, cm_reloc_kind k, coff_rel *out) {
    coff_rel r = {0};
    if (arch == CM_ARCH_X86_64) {
        switch (k) {
            case CM_REL_ABS64: r = (coff_rel){IMAGE_REL_AMD64_ADDR64, 8, 0}; break;
            case CM_REL_ABS32: r = (coff_rel){IMAGE_REL_AMD64_ADDR32, 4, 0}; break;
            case CM_REL_PC32:
            case CM_REL_PLT32:
            case CM_REL_GOTPCREL:
            case CM_REL_X86_64_GOTPCRELX:
            case CM_REL_X86_64_REX_GOTPCRELX:
                r = (coff_rel){IMAGE_REL_AMD64_REL32, 4, 1}; break;
            default: return false;
        }
    } else if (arch == CM_ARCH_AARCH64) {
        switch (k) {
            case CM_REL_ABS64: r = (coff_rel){IMAGE_REL_ARM64_ADDR64, 8, 0}; break;
            case CM_REL_ABS32: r = (coff_rel){IMAGE_REL_ARM64_ADDR32, 4, 0}; break;
            case CM_REL_AARCH64_CALL26:
            case CM_REL_AARCH64_JUMP26:
                r = (coff_rel){IMAGE_REL_ARM64_BRANCH26, 4, 0}; break;
            case CM_REL_AARCH64_ADR_PREL_PG_HI21:
            case CM_REL_AARCH64_ADR_GOT_PAGE:
                r = (coff_rel){IMAGE_REL_ARM64_PAGEBASE_REL21, 4, 0}; break;
            case CM_REL_AARCH64_ADD_ABS_LO12_NC:
                r = (coff_rel){IMAGE_REL_ARM64_PAGEOFFSET_12A, 4, 0}; break;
            case CM_REL_AARCH64_LDST8_ABS_LO12_NC:
            case CM_REL_AARCH64_LDST16_ABS_LO12_NC:
            case CM_REL_AARCH64_LDST32_ABS_LO12_NC:
            case CM_REL_AARCH64_LDST64_ABS_LO12_NC:
            case CM_REL_AARCH64_LDST128_ABS_LO12_NC:
            case CM_REL_AARCH64_LD64_GOT_LO12_NC:
                r = (coff_rel){IMAGE_REL_ARM64_PAGEOFFSET_12L, 4, 0}; break;
            default: return false;
        }
    } else {
        return false;
    }
    *out = r;
    return true;
}

// Reverse: COFF type -> neutral kind. Used by the reader.
static bool coff_rel_to_kind(cm_arch arch, uint16_t type, cm_reloc_kind *out) {
    if (arch == CM_ARCH_X86_64) {
        switch (type) {
            case IMAGE_REL_AMD64_ADDR64:   *out = CM_REL_ABS64; return true;
            case IMAGE_REL_AMD64_ADDR32:   *out = CM_REL_ABS32; return true;
            case IMAGE_REL_AMD64_ADDR32NB: *out = CM_REL_ABS32; return true;
            case IMAGE_REL_AMD64_REL32:    *out = CM_REL_PC32;  return true;
            case IMAGE_REL_AMD64_REL32_1:
            case IMAGE_REL_AMD64_REL32_2:
            case IMAGE_REL_AMD64_REL32_3:
            case IMAGE_REL_AMD64_REL32_4:
            case IMAGE_REL_AMD64_REL32_5:  *out = CM_REL_PC32;  return true;
            default: return false;
        }
    } else if (arch == CM_ARCH_AARCH64) {
        switch (type) {
            case IMAGE_REL_ARM64_ADDR64:         *out = CM_REL_ABS64; return true;
            case IMAGE_REL_ARM64_ADDR32:         *out = CM_REL_ABS32; return true;
            case IMAGE_REL_ARM64_ADDR32NB:       *out = CM_REL_ABS32; return true;
            case IMAGE_REL_ARM64_BRANCH26:       *out = CM_REL_AARCH64_CALL26; return true;
            case IMAGE_REL_ARM64_PAGEBASE_REL21: *out = CM_REL_AARCH64_ADR_PREL_PG_HI21; return true;
            case IMAGE_REL_ARM64_PAGEOFFSET_12A: *out = CM_REL_AARCH64_ADD_ABS_LO12_NC; return true;
            case IMAGE_REL_ARM64_PAGEOFFSET_12L: *out = CM_REL_AARCH64_LDST64_ABS_LO12_NC; return true;
            default: return false;
        }
    }
    return false;
}

// Whether a COFF reloc type stores its addend in the relocated field. arm64
// instruction-encoded forms (BRANCH26/PAGEBASE/PAGEOFFSET) do not.
static bool coff_field_carries_addend(cm_arch arch, uint16_t type) {
    if (arch == CM_ARCH_X86_64) return true;   // ADDR64/ADDR32/REL32 all do
    switch (type) {
        case IMAGE_REL_ARM64_ADDR64:
        case IMAGE_REL_ARM64_ADDR32:
        case IMAGE_REL_ARM64_ADDR32NB:
            return true;
        default:
            return false;
    }
}

// ---------------------------------------------------------------------------
// Section name mapping. COFF uses ELF-ish names directly (.text/.data/.bss/
// .rdata). Map neutral .rodata* -> .rdata; otherwise pass the name verbatim.
// ---------------------------------------------------------------------------
static const char *coff_name_for(const cm_section *s) {
    const char *n = s->name ? s->name : "";
    if (strcmp(n, ".rodata") == 0)     return ".rdata";
    if (strcmp(n, ".rodata.str") == 0) return ".rdata";
    if (strcmp(n, ".rodata.cst") == 0) return ".rdata";
    return n;
}

static const char *coff_name_to_neutral(cm_arena *a, const char *raw) {
    if (strcmp(raw, ".rdata") == 0) return ".rodata";
    return cm_arena_strdup(a, raw);
}

// COFF section Characteristics from neutral flags/kind.
static uint32_t coff_sec_chars(const cm_section *s, uint32_t align_bits) {
    uint32_t c = align_bits;
    if (s->kind == CM_SEC_NOBITS) {
        c |= IMAGE_SCN_CNT_UNINITIALIZED_DATA;
    } else if (s->flags & CM_SEC_F_EXEC) {
        c |= IMAGE_SCN_CNT_CODE;
    } else {
        c |= IMAGE_SCN_CNT_INITIALIZED_DATA;
    }
    if (s->flags & CM_SEC_F_EXEC)  c |= IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ;
    else                           c |= IMAGE_SCN_MEM_READ;
    if (s->flags & CM_SEC_F_WRITE) c |= IMAGE_SCN_MEM_WRITE;
    return c;
}

// Convert a power-of-two alignment to the IMAGE_SCN_ALIGN_* nibble.
static uint32_t coff_align_bits(uint32_t align) {
    uint32_t log2a = 0; while ((1u << log2a) < (align ? align : 1)) log2a++;
    if (log2a > 13) log2a = 13;        // max IMAGE_SCN_ALIGN_8192BYTES
    return (log2a + 1) << 20;          // ALIGN_1BYTES==0x00100000 (log2a==0)
}

static uint32_t coff_align_from_chars(uint32_t chars) {
    uint32_t nib = (chars & IMAGE_SCN_ALIGN_MASK) >> 20;
    if (nib == 0) return 1;            // unspecified -> 1
    return 1u << (nib - 1);
}

// ============================ WRITER =========================================

cm_obj_status cm_coff_write(const cm_obj *o, cm_arena *scratch,
                            const uint8_t **out_data, size_t *out_len,
                            const char **err) {
    *err = nullptr;
    uint16_t machine;
    if (!cm_coff_machine_for_arch(o->arch, &machine)) {
        *err = "coff: unsupported arch"; return CM_E_UNSUPPORTED;
    }
    if (o->kind != CM_OBJ_REL) {
        *err = "coff: only relocatable objects supported on write";
        return CM_E_UNSUPPORTED;
    }

    size_t nsec = o->nsec;
    uint32_t nsym = (uint32_t)o->nsym;

    typedef struct {
        const char *name;        // mapped section name
        uint32_t    chars;       // Characteristics
        uint32_t    rawptr;      // PointerToRawData (0 for bss)
        uint32_t    relptr;      // PointerToRelocations
        uint32_t    nreloc;
        uint8_t    *data;        // patched copy (NULL for bss/empty)
    } secinfo;
    secinfo *si = CM_ARENA_NEW_N(scratch, secinfo, nsec ? nsec : 1);
    memset(si, 0, (nsec ? nsec : 1) * sizeof *si);

    // Build patched payloads (addends folded into the field, like Mach-O).
    for (size_t i = 0; i < nsec; i++) {
        const cm_section *s = &o->secs[i];
        si[i].name = coff_name_for(s);
        si[i].chars = coff_sec_chars(s, coff_align_bits(s->align));
        si[i].nreloc = (uint32_t)s->nreloc;
        if (s->kind != CM_SEC_NOBITS && s->size) {
            uint8_t *d = cm_arena_alloc(scratch, s->size, 1);
            if (s->data) memcpy(d, s->data, s->size); else memset(d, 0, s->size);
            si[i].data = d;
        }
    }

    for (size_t i = 0; i < nsec; i++) {
        const cm_section *s = &o->secs[i];
        for (size_t r = 0; r < s->nreloc; r++) {
            const cm_reloc *rl = &s->relocs[r];
            coff_rel cr;
            if (!coff_rel_for(o->arch, rl->kind, &cr)) {
                *err = "coff: unsupported relocation kind on write";
                return CM_E_UNSUPPORTED;
            }
            if (cr.field_w == 0 || !si[i].data) continue;
            if (rl->offset + cr.field_w > s->size) {
                *err = "coff: reloc field out of range"; return CM_E_MALFORMED;
            }
            if (!coff_field_carries_addend(o->arch, cr.type)) continue;
            int64_t field = rl->addend;
            if (cr.pcrel && cr.field_w == 4) field += cr.field_w;  // ELF->COFF
            uint8_t *t = si[i].data + rl->offset;
            for (uint32_t k = 0; k < cr.field_w; k++)
                t[k] = (uint8_t)(field >> (8 * k));
        }
    }

    // ---- String table: long section names (>8) and long symbol names (>8) live
    // in the string table at the end. It begins with a 4-byte length field.
    cm_bytes strtab; cm_bytes_init(&strtab, scratch);
    cm_put_u32le(&strtab, 0);   // placeholder length (patched at the end)

    // section name on-disk: 8 bytes; if >8 chars store "/<decimal-offset>".
    char (*secname8)[8] = cm_arena_alloc(scratch, (nsec ? nsec : 1) * 8, 1);
    for (size_t i = 0; i < nsec; i++) {
        const char *n = si[i].name;
        size_t ln = strlen(n);
        memset(secname8[i], 0, 8);
        if (ln <= 8) {
            memcpy(secname8[i], n, ln);
        } else {
            uint32_t soff = (uint32_t)strtab.len;
            cm_bytes_write(&strtab, n, ln + 1);
            // "/<decimal>" formatted into 8 bytes
            char tmp[16]; tmp[0] = '/';
            int p = 1; char rev[12]; int rn = 0; uint32_t v = soff;
            if (v == 0) rev[rn++] = '0';
            while (v) { rev[rn++] = (char)('0' + v % 10); v /= 10; }
            while (rn) tmp[p++] = rev[--rn];
            size_t cl = (size_t)p; if (cl > 8) cl = 8;
            memcpy(secname8[i], tmp, cl);
        }
    }

    // symbol names: <=8 inline, else string-table reference (0,offset).
    uint32_t *symnameoff = CM_ARENA_NEW_N(scratch, uint32_t, nsym ? nsym : 1);
    for (uint32_t i = 0; i < nsym; i++) {
        const char *nm = o->syms[i].name ? o->syms[i].name : "";
        if (strlen(nm) > 8) {
            symnameoff[i] = (uint32_t)strtab.len;
            cm_bytes_write(&strtab, nm, strlen(nm) + 1);
        } else {
            symnameoff[i] = 0;   // inline
        }
    }
    // patch string-table length (total bytes incl. the 4-byte field).
    {
        uint32_t sl = (uint32_t)strtab.len;
        strtab.data[0] = (uint8_t)(sl);
        strtab.data[1] = (uint8_t)(sl >> 8);
        strtab.data[2] = (uint8_t)(sl >> 16);
        strtab.data[3] = (uint8_t)(sl >> 24);
    }

    // ---- Layout: header | section table | raw data | relocations | symtab |
    //              string table.
    const uint32_t FILEHDR = 20;
    const uint32_t SECHDR  = 40;
    const uint32_t SYMREC  = 18;
    const uint32_t RELREC  = 10;

    uint32_t off = FILEHDR + (uint32_t)nsec * SECHDR;
    // raw data (each section 4-aligned in the file for tidiness).
    for (size_t i = 0; i < nsec; i++) {
        const cm_section *s = &o->secs[i];
        if (s->kind == CM_SEC_NOBITS || !s->size) { si[i].rawptr = 0; continue; }
        off = (off + 3u) & ~3u;
        si[i].rawptr = off;
        off += (uint32_t)s->size;
    }
    // relocations.
    for (size_t i = 0; i < nsec; i++) {
        if (!si[i].nreloc) { si[i].relptr = 0; continue; }
        off = (off + 3u) & ~3u;
        si[i].relptr = off;
        off += si[i].nreloc * RELREC;
    }
    // symbol table.
    uint32_t symptr = off;
    off += nsym * SYMREC;
    // string table immediately follows the symbol table (required by COFF).

    // ---- Emit ---------------------------------------------------------------
    cm_bytes b; cm_bytes_init(&b, scratch);

    // IMAGE_FILE_HEADER
    cm_put_u16le(&b, machine);
    cm_put_u16le(&b, (uint16_t)nsec);
    cm_put_u32le(&b, 0);                 // TimeDateStamp (deterministic = 0)
    cm_put_u32le(&b, nsym ? symptr : 0); // PointerToSymbolTable
    cm_put_u32le(&b, nsym);              // NumberOfSymbols
    cm_put_u16le(&b, 0);                 // SizeOfOptionalHeader (0 for .obj)
    cm_put_u16le(&b, 0);                 // Characteristics

    // section table
    for (size_t i = 0; i < nsec; i++) {
        const cm_section *s = &o->secs[i];
        cm_bytes_write(&b, secname8[i], 8);
        cm_put_u32le(&b, 0);             // VirtualSize (0 for .obj)
        cm_put_u32le(&b, 0);             // VirtualAddress (0 for .obj)
        cm_put_u32le(&b, (s->kind == CM_SEC_NOBITS) ? (uint32_t)s->size
                                                    : (uint32_t)s->size); // SizeOfRawData
        cm_put_u32le(&b, si[i].rawptr);  // PointerToRawData
        cm_put_u32le(&b, si[i].relptr);  // PointerToRelocations
        cm_put_u32le(&b, 0);             // PointerToLinenumbers
        cm_put_u16le(&b, (uint16_t)si[i].nreloc);
        cm_put_u16le(&b, 0);             // NumberOfLinenumbers
        cm_put_u32le(&b, si[i].chars);
    }

    // raw data
    for (size_t i = 0; i < nsec; i++) {
        const cm_section *s = &o->secs[i];
        if (s->kind == CM_SEC_NOBITS || !s->size) continue;
        cm_bytes_align(&b, 4, 0);
        cm_bytes_write(&b, si[i].data, s->size);
    }

    // relocations
    for (size_t i = 0; i < nsec; i++) {
        const cm_section *s = &o->secs[i];
        if (!si[i].nreloc) continue;
        cm_bytes_align(&b, 4, 0);
        for (size_t r = 0; r < s->nreloc; r++) {
            const cm_reloc *rl = &s->relocs[r];
            coff_rel cr; (void)coff_rel_for(o->arch, rl->kind, &cr);
            uint32_t symidx = (rl->sym < nsym) ? rl->sym : 0;
            cm_put_u32le(&b, (uint32_t)rl->offset);   // VirtualAddress
            cm_put_u32le(&b, symidx);                 // SymbolTableIndex
            cm_put_u16le(&b, cr.type);                // Type
        }
    }

    // symbol table (no aux records: our symbols are simple defs/refs).
    for (uint32_t i = 0; i < nsym; i++) {
        const cm_symbol *s = &o->syms[i];
        const char *nm = s->name ? s->name : "";
        if (symnameoff[i]) {
            cm_put_u32le(&b, 0);                 // Name.Zeroes
            cm_put_u32le(&b, symnameoff[i]);     // Name.Offset
        } else {
            char tmp[8]; memset(tmp, 0, 8);
            size_t ln = strlen(nm); if (ln > 8) ln = 8;
            memcpy(tmp, nm, ln);
            cm_bytes_write(&b, tmp, 8);
        }
        uint32_t value = (uint32_t)s->value;
        int16_t  secnum;
        uint8_t  sclass;
        if (s->section == CM_SHN_UNDEF) {
            secnum = IMAGE_SYM_UNDEFINED; value = (uint32_t)s->value;
            sclass = IMAGE_SYM_CLASS_EXTERNAL;
        } else if (s->section == CM_SHN_ABS) {
            secnum = IMAGE_SYM_ABSOLUTE;
            sclass = (s->bind == CM_BIND_LOCAL) ? IMAGE_SYM_CLASS_STATIC
                                                : IMAGE_SYM_CLASS_EXTERNAL;
        } else if (s->section == CM_SHN_COMMON) {
            secnum = IMAGE_SYM_UNDEFINED; value = (uint32_t)s->size;  // common size
            sclass = IMAGE_SYM_CLASS_EXTERNAL;
        } else {
            secnum = (int16_t)(s->section + 1);   // 1-based
            sclass = (s->bind == CM_BIND_LOCAL) ? IMAGE_SYM_CLASS_STATIC
                                                : IMAGE_SYM_CLASS_EXTERNAL;
        }
        uint16_t stype = (s->type == CM_SYM_FUNC)
                           ? (uint16_t)(IMAGE_SYM_DTYPE_FUNCTION << 4) : 0;
        cm_put_u32le(&b, value);
        cm_put_u16le(&b, (uint16_t)secnum);
        cm_put_u16le(&b, stype);
        cm_put_u8(&b, sclass);
        cm_put_u8(&b, 0);                     // NumberOfAuxSymbols
    }

    // string table (immediately after symbol table).
    cm_bytes_write(&b, strtab.data, strtab.len);

    *out_data = b.data;
    *out_len = b.len;
    return CM_OBJ_OK;
}

// ============================ READER =========================================

cm_obj_status cm_coff_read(const uint8_t *buf, size_t len, cm_arena *into,
                           cm_obj **out, const char **err) {
    *err = nullptr;
    if (len < 20) { *err = "coff: truncated header"; return CM_E_TRUNCATED; }

    uint16_t machine = ld16(buf);
    uint16_t nsec = ld16(buf + 2);
    uint32_t symptr = ld32(buf + 8);
    uint32_t nsym = ld32(buf + 12);
    uint16_t optsize = ld16(buf + 16);

    cm_arch arch;
    if (!arch_for_machine(machine, &arch)) {
        *err = "coff: unsupported machine"; return CM_E_UNSUPPORTED;
    }

    cm_obj *o = cm_obj_new(into, arch, CM_OBJ_REL);
    o->format = CM_FMT_COFF;

    // String table base = symptr + nsym*18 (COFF mandates it directly follows
    // the symbol table). Length-prefixed.
    uint32_t strbase = symptr + nsym * 18u;
    const char *strtab = nullptr; uint32_t strsize = 0;
    if (nsym && (uint64_t)strbase + 4 <= len) {
        strsize = ld32(buf + strbase);
        if ((uint64_t)strbase + strsize <= len && strsize >= 4) {
            strtab = (const char *)(buf + strbase);
        }
    }

    // Section headers begin after the file header + optional header.
    const uint8_t *sh = buf + 20 + optsize;
    if ((uint64_t)(sh - buf) + (uint64_t)nsec * 40 > len) {
        *err = "coff: section table OOB"; return CM_E_TRUNCATED;
    }

    typedef struct {
        uint32_t relptr, nreloc, rawptr, rawsize;
        uint32_t model_idx;
    } secmeta;
    secmeta *sm = CM_ARENA_NEW_N(into, secmeta, nsec ? nsec : 1);

    for (uint16_t i = 0; i < nsec; i++) {
        const uint8_t *p = sh + (uint64_t)i * 40;
        char name[9]; memcpy(name, p, 8); name[8] = 0;
        // resolve "/<offset>" long names against the string table.
        const char *rawname = name;
        if (name[0] == '/' && strtab) {
            uint32_t soff = 0; for (int k = 1; k < 8 && name[k]; k++)
                soff = soff * 10u + (uint32_t)(name[k] - '0');
            if (soff < strsize) rawname = strtab + soff;
        }
        uint32_t rawsize = ld32(p + 16);
        uint32_t rawptr  = ld32(p + 20);
        uint32_t relptr  = ld32(p + 24);
        uint16_t nreloc  = ld16(p + 32);
        uint32_t chars   = ld32(p + 36);

        cm_section ms; memset(&ms, 0, sizeof ms);
        ms.name = coff_name_to_neutral(into, rawname);
        bool nobits = (chars & IMAGE_SCN_CNT_UNINITIALIZED_DATA) != 0;
        ms.kind = nobits ? CM_SEC_NOBITS : CM_SEC_PROGBITS;
        ms.flags = CM_SEC_F_ALLOC;
        if (chars & IMAGE_SCN_MEM_EXECUTE) ms.flags |= CM_SEC_F_EXEC;
        if (chars & IMAGE_SCN_MEM_WRITE)   ms.flags |= CM_SEC_F_WRITE;
        ms.size = rawsize;
        ms.align = coff_align_from_chars(chars);
        ms.fmt_flags = chars;
        if (!nobits && rawsize && rawptr) {
            if ((uint64_t)rawptr + rawsize > len) {
                *err = "coff: section data OOB"; return CM_E_TRUNCATED;
            }
            ms.data = cm_arena_memdup(into, buf + rawptr, rawsize, 1);
        }
        uint32_t midx = cm_obj_add_section(o, &ms);
        sm[i].relptr = relptr; sm[i].nreloc = nreloc;
        sm[i].rawptr = rawptr; sm[i].rawsize = rawsize;
        sm[i].model_idx = midx;
    }

    // Symbols. Walk records (each 18 bytes), skipping aux records.
    uint32_t *coffsym2model = nullptr;
    if (nsym) {
        if ((uint64_t)symptr + (uint64_t)nsym * 18 > len) {
            *err = "coff: symtab OOB"; return CM_E_TRUNCATED;
        }
        coffsym2model = CM_ARENA_NEW_N(into, uint32_t, nsym);
        for (uint32_t i = 0; i < nsym; i++) coffsym2model[i] = CM_NO_INDEX;
        for (uint32_t i = 0; i < nsym; ) {
            const uint8_t *p = buf + symptr + (uint64_t)i * 18;
            uint32_t naux = p[17];

            char inl[9]; const char *nm;
            uint32_t zeroes = ld32(p);
            if (zeroes == 0) {
                uint32_t noff = ld32(p + 4);
                nm = (strtab && noff < strsize) ? strtab + noff : "";
            } else {
                memcpy(inl, p, 8); inl[8] = 0; nm = inl;
            }
            uint32_t value = ld32(p + 8);
            int16_t  secnum = (int16_t)ld16(p + 12);
            uint16_t stype  = ld16(p + 14);
            uint8_t  sclass = p[16];

            // Skip file/aux-only/debug helper symbols we don't model, but keep
            // their index slot mapping unset (CM_NO_INDEX) so relocs that point
            // at them are flagged. We still model STATIC section symbols.
            bool model_it = (sclass == IMAGE_SYM_CLASS_EXTERNAL ||
                             sclass == IMAGE_SYM_CLASS_STATIC ||
                             sclass == IMAGE_SYM_CLASS_LABEL ||
                             sclass == IMAGE_SYM_CLASS_WEAK_EXTERNAL ||
                             sclass == IMAGE_SYM_CLASS_SECTION);
            if (model_it) {
                cm_symbol s; memset(&s, 0, sizeof s);
                s.name = cm_arena_strdup(into, nm);
                s.value = value;
                if (sclass == IMAGE_SYM_CLASS_WEAK_EXTERNAL) s.bind = CM_BIND_WEAK;
                else if (sclass == IMAGE_SYM_CLASS_EXTERNAL)  s.bind = CM_BIND_GLOBAL;
                else                                          s.bind = CM_BIND_LOCAL;
                if (secnum == IMAGE_SYM_UNDEFINED) {
                    if (value != 0) { s.section = CM_SHN_COMMON; s.size = value; s.value = 0; }
                    else            { s.section = CM_SHN_UNDEF; }
                } else if (secnum == IMAGE_SYM_ABSOLUTE) {
                    s.section = CM_SHN_ABS;
                } else if (secnum == IMAGE_SYM_DEBUG) {
                    s.section = CM_SHN_ABS;
                } else if (secnum >= 1 && (uint16_t)secnum <= nsec) {
                    s.section = sm[secnum - 1].model_idx;
                } else {
                    s.section = CM_SHN_UNDEF;
                }
                if ((stype >> 4) == IMAGE_SYM_DTYPE_FUNCTION) s.type = CM_SYM_FUNC;
                s.is_defined = (s.section != CM_SHN_UNDEF);
                coffsym2model[i] = cm_obj_add_symbol(o, &s);
            }
            i += 1 + naux;
        }
    }

    // Relocations per section.
    for (uint16_t k = 0; k < nsec; k++) {
        if (!sm[k].nreloc) continue;
        if ((uint64_t)sm[k].relptr + (uint64_t)sm[k].nreloc * 10 > len) {
            *err = "coff: relocs OOB"; return CM_E_TRUNCATED;
        }
        cm_section *tsec = &o->secs[sm[k].model_idx];
        cm_reloc *rs = CM_ARENA_NEW_N(into, cm_reloc, sm[k].nreloc);
        uint32_t kept = 0;
        for (uint32_t r = 0; r < sm[k].nreloc; r++) {
            const uint8_t *rp = buf + sm[k].relptr + (uint64_t)r * 10;
            uint32_t vaddr  = ld32(rp);
            uint32_t symidx = ld32(rp + 4);
            uint16_t type   = ld16(rp + 8);

            cm_reloc_kind kind;
            if (!coff_rel_to_kind(arch, type, &kind)) {
                *err = "coff: unsupported relocation type"; return CM_E_UNSUPPORTED;
            }
            // Recover the addend from the relocated field for the in-field forms.
            int64_t addend = 0;
            if (coff_field_carries_addend(arch, type) && tsec->data) {
                uint32_t fw = (type == IMAGE_REL_AMD64_ADDR64 ||
                               type == IMAGE_REL_ARM64_ADDR64) ? 8 : 4;
                bool pcrel = (arch == CM_ARCH_X86_64 &&
                              (type >= IMAGE_REL_AMD64_REL32 &&
                               type <= IMAGE_REL_AMD64_REL32_5));
                if ((uint64_t)vaddr + fw <= tsec->size) {
                    const uint8_t *t = tsec->data + vaddr;
                    if (fw == 8) addend = (int64_t)ld64(t);
                    else         addend = (int32_t)ld32(t);
                    if (pcrel && fw == 4) addend -= fw;   // COFF -> ELF convention
                }
            }
            rs[kept].offset = vaddr;
            rs[kept].kind = kind;
            rs[kept].addend = addend;
            rs[kept].sym = (coffsym2model && symidx < nsym)
                             ? coffsym2model[symidx] : CM_NO_INDEX;
            kept++;
        }
        tsec->relocs = rs;
        tsec->nreloc = kept;
    }

    *out = o;
    return CM_OBJ_OK;
}
