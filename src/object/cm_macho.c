// cm_macho.c — Mach-O 64-bit reader + writer (docs/08 §6). macOS-host compatible.
#include "cm_macho.h"

#include <string.h>

#include "cm_arena.h"
#include "cm_bytesink.h"
#include "cm_reloc.h"

// ---- LE load helpers --------------------------------------------------------
static uint32_t ld32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t ld64(const uint8_t *p) {
    return (uint64_t)ld32(p) | ((uint64_t)ld32(p + 4) << 32);
}

bool cm_macho_cpu_for_arch(cm_arch arch, uint32_t *cputype, uint32_t *cpusubtype) {
    switch (arch) {
        case CM_ARCH_X86_64:
            *cputype = CPU_TYPE_X86_64; *cpusubtype = CPU_SUBTYPE_X86_64_ALL; return true;
        case CM_ARCH_AARCH64:
            *cputype = CPU_TYPE_ARM64; *cpusubtype = CPU_SUBTYPE_ARM64_ALL; return true;
        default: return false;
    }
}

static bool arch_for_cpu(uint32_t cputype, cm_arch *out) {
    switch (cputype) {
        case CPU_TYPE_X86_64: *out = CM_ARCH_X86_64;  return true;
        case CPU_TYPE_ARM64:  *out = CM_ARCH_AARCH64; return true;
        default: return false;
    }
}

// ---------------------------------------------------------------------------
// Neutral <-> Mach-O relocation mapping.
//
// Mach-O encodes the addend in the section field (no separate addend word, save
// the arm64 ARM64_RELOC_ADDEND form). For pcrel relocs the linker measures from
// the END of the relocated field, so a 4-byte pcrel field stores (addend + 4)
// relative to ELF's "addend from field start" convention. We compute the field
// value here so the writer can patch the section bytes deterministically.
// ---------------------------------------------------------------------------
typedef struct {
    uint8_t  type;     // X86_64_RELOC_* / ARM64_RELOC_*
    uint8_t  length;   // 0=1,1=2,2=4,3=8
    uint8_t  pcrel;    // 0/1
    uint8_t  field_w;  // bytes of the section field this reloc patches (0 = none)
} macho_rel;

// Returns false if the neutral kind has no Mach-O representation for `arch`.
static bool macho_rel_for(cm_arch arch, cm_reloc_kind k, macho_rel *out) {
    macho_rel r = {0};
    if (arch == CM_ARCH_X86_64) {
        switch (k) {
            case CM_REL_ABS64: r = (macho_rel){X86_64_RELOC_UNSIGNED, 3, 0, 8}; break;
            case CM_REL_PC32:  r = (macho_rel){X86_64_RELOC_SIGNED,   2, 1, 4}; break;
            case CM_REL_PLT32: r = (macho_rel){X86_64_RELOC_BRANCH,   2, 1, 4}; break;
            case CM_REL_GOTPCREL:
            case CM_REL_X86_64_GOTPCRELX:
            case CM_REL_X86_64_REX_GOTPCRELX:
                r = (macho_rel){X86_64_RELOC_GOT_LOAD, 2, 1, 4}; break;
            case CM_REL_ABS32: r = (macho_rel){X86_64_RELOC_UNSIGNED, 2, 0, 4}; break;
            default: return false;
        }
    } else if (arch == CM_ARCH_AARCH64) {
        switch (k) {
            case CM_REL_ABS64: r = (macho_rel){ARM64_RELOC_UNSIGNED, 3, 0, 8}; break;
            case CM_REL_ABS32: r = (macho_rel){ARM64_RELOC_UNSIGNED, 2, 0, 4}; break;
            case CM_REL_AARCH64_CALL26:
            case CM_REL_AARCH64_JUMP26:
                r = (macho_rel){ARM64_RELOC_BRANCH26, 2, 1, 4}; break;
            case CM_REL_AARCH64_ADR_PREL_PG_HI21:
                r = (macho_rel){ARM64_RELOC_PAGE21, 2, 1, 4}; break;
            case CM_REL_AARCH64_ADD_ABS_LO12_NC:
            case CM_REL_AARCH64_LDST8_ABS_LO12_NC:
            case CM_REL_AARCH64_LDST16_ABS_LO12_NC:
            case CM_REL_AARCH64_LDST32_ABS_LO12_NC:
            case CM_REL_AARCH64_LDST64_ABS_LO12_NC:
            case CM_REL_AARCH64_LDST128_ABS_LO12_NC:
                r = (macho_rel){ARM64_RELOC_PAGEOFF12, 2, 0, 4}; break;
            case CM_REL_AARCH64_ADR_GOT_PAGE:
                r = (macho_rel){ARM64_RELOC_GOT_LOAD_PAGE21, 2, 1, 4}; break;
            case CM_REL_AARCH64_LD64_GOT_LO12_NC:
                r = (macho_rel){ARM64_RELOC_GOT_LOAD_PAGEOFF12, 2, 0, 4}; break;
            default: return false;
        }
    } else {
        return false;
    }
    *out = r;
    return true;
}

// Reverse: Mach-O (type,pcrel,length) -> neutral kind. Used by the reader.
static bool macho_rel_to_kind(cm_arch arch, uint8_t type, uint8_t pcrel,
                              cm_reloc_kind *out) {
    if (arch == CM_ARCH_X86_64) {
        switch (type) {
            case X86_64_RELOC_UNSIGNED:  *out = CM_REL_ABS64; return true;
            case X86_64_RELOC_SIGNED:
            case X86_64_RELOC_SIGNED_1:
            case X86_64_RELOC_SIGNED_2:
            case X86_64_RELOC_SIGNED_4:  *out = CM_REL_PC32;  return true;
            case X86_64_RELOC_BRANCH:    *out = CM_REL_PLT32; return true;
            case X86_64_RELOC_GOT_LOAD:
            case X86_64_RELOC_GOT:       *out = CM_REL_X86_64_GOTPCRELX; return true;
            default: (void)pcrel; return false;
        }
    } else if (arch == CM_ARCH_AARCH64) {
        switch (type) {
            case ARM64_RELOC_UNSIGNED:            *out = CM_REL_ABS64; return true;
            case ARM64_RELOC_BRANCH26:            *out = CM_REL_AARCH64_CALL26; return true;
            case ARM64_RELOC_PAGE21:              *out = CM_REL_AARCH64_ADR_PREL_PG_HI21; return true;
            case ARM64_RELOC_PAGEOFF12:           *out = CM_REL_AARCH64_ADD_ABS_LO12_NC; return true;
            case ARM64_RELOC_GOT_LOAD_PAGE21:     *out = CM_REL_AARCH64_ADR_GOT_PAGE; return true;
            case ARM64_RELOC_GOT_LOAD_PAGEOFF12:  *out = CM_REL_AARCH64_LD64_GOT_LO12_NC; return true;
            default: return false;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Section name mapping: neutral ELF-style names <-> Mach-O (segment, section).
// ---------------------------------------------------------------------------
typedef struct { const char *seg; const char *sect; } macho_secname;

static macho_secname macho_name_for(const cm_section *s) {
    const char *n = s->name ? s->name : "";
    if (strcmp(n, ".text") == 0)        return (macho_secname){"__TEXT", "__text"};
    if (strcmp(n, ".data") == 0)        return (macho_secname){"__DATA", "__data"};
    if (strcmp(n, ".bss") == 0)         return (macho_secname){"__DATA", "__bss"};
    if (strcmp(n, ".rodata") == 0)      return (macho_secname){"__TEXT", "__const"};
    if (strcmp(n, ".rodata.str") == 0 ||
        strcmp(n, ".rodata.cst") == 0)  return (macho_secname){"__TEXT", "__cstring"};
    // Already-Mach-O "__SEG,__sect" passthrough (round-trip from reader).
    static char segbuf[17], sectbuf[17];
    const char *comma = strchr(n, ',');
    if (n[0] == '_' && comma) {
        size_t sl = (size_t)(comma - n);
        if (sl > 16) sl = 16;
        memset(segbuf, 0, sizeof segbuf); memcpy(segbuf, n, sl);
        size_t tl = strlen(comma + 1); if (tl > 16) tl = 16;
        memset(sectbuf, 0, sizeof sectbuf); memcpy(sectbuf, comma + 1, tl);
        return (macho_secname){segbuf, sectbuf};
    }
    // Fallback: put writable/exec heuristically.
    if (s->flags & CM_SEC_F_EXEC)  return (macho_secname){"__TEXT", "__text"};
    if (s->flags & CM_SEC_F_WRITE) return (macho_secname){"__DATA", "__data"};
    return (macho_secname){"__DATA", "__const"};
}

// Reverse for the reader: "__SEG,__sect" -> a neutral name + flags.
static const char *macho_name_to_neutral(cm_arena *a, const char *seg,
                                         const char *sect) {
    if (strcmp(seg, "__TEXT") == 0 && strcmp(sect, "__text") == 0) return ".text";
    if (strcmp(seg, "__DATA") == 0 && strcmp(sect, "__data") == 0) return ".data";
    if (strcmp(seg, "__DATA") == 0 && strcmp(sect, "__bss") == 0)  return ".bss";
    if (strcmp(seg, "__TEXT") == 0 && strcmp(sect, "__const") == 0) return ".rodata";
    if (strcmp(seg, "__TEXT") == 0 && strcmp(sect, "__cstring") == 0) return ".rodata.str";
    // Preserve foreign sections verbatim as "__SEG,__sect".
    size_t sl = strlen(seg), tl = strlen(sect);
    char *buf = cm_arena_alloc(a, sl + 1 + tl + 1, 1);
    memcpy(buf, seg, sl);
    buf[sl] = ',';
    memcpy(buf + sl + 1, sect, tl + 1);
    return buf;
}

// ============================ WRITER =========================================

static void put_fixedname(cm_bytes *b, const char *s) {
    char tmp[16];
    memset(tmp, 0, sizeof tmp);
    size_t n = strlen(s); if (n > 16) n = 16;
    memcpy(tmp, s, n);
    cm_bytes_write(b, tmp, 16);
}

cm_obj_status cm_macho_write(const cm_obj *o, cm_arena *scratch,
                             const uint8_t **out_data, size_t *out_len,
                             const char **err) {
    *err = nullptr;
    uint32_t cputype, cpusubtype;
    if (!cm_macho_cpu_for_arch(o->arch, &cputype, &cpusubtype)) {
        *err = "macho: unsupported arch"; return CM_E_UNSUPPORTED;
    }
    if (o->kind != CM_OBJ_REL) {
        *err = "macho: only MH_OBJECT (relocatable) supported on write";
        return CM_E_UNSUPPORTED;
    }

    size_t nsec = o->nsec;

    // Per-section bookkeeping. We patch addends into a private copy of each
    // section's bytes (so the model is not mutated).
    typedef struct {
        macho_secname nm;
        uint32_t flags;          // S_* type | attrs
        uint64_t addr;           // assigned vmaddr
        uint64_t fileoff;        // file offset of payload (0 for zerofill)
        uint8_t *data;           // patched copy (NULL for zerofill)
        uint32_t reloff;         // file offset of this section's relocs
        uint32_t nreloc;
    } secinfo;
    secinfo *si = CM_ARENA_NEW_N(scratch, secinfo, nsec ? nsec : 1);
    memset(si, 0, (nsec ? nsec : 1) * sizeof *si);

    // Model symbol index -> Mach-O symbol index. Mach-O orders symbols
    // local* , extdef* (defined externals), undef* — and LC_DYSYMTAB records the
    // three ranges. The model is canonicalized LOCAL<GLOBAL<WEAK, but we must
    // additionally split non-local into (defined) and (undef). Build the order.
    uint32_t nsym = (uint32_t)o->nsym;
    uint32_t *order = CM_ARENA_NEW_N(scratch, uint32_t, nsym ? nsym : 1);
    uint32_t nloc = 0, next = 0, nund = 0;
    for (uint32_t pass = 0; pass < 3; pass++) {
        for (uint32_t i = 0; i < nsym; i++) {
            const cm_symbol *s = &o->syms[i];
            bool local = (s->bind == CM_BIND_LOCAL);
            bool undef = (s->section == CM_SHN_UNDEF);
            uint32_t cat = local ? 0 : (undef ? 2 : 1);
            if (cat != pass) continue;
            order[nloc + next + nund] = i;
            if (pass == 0) nloc++; else if (pass == 1) next++; else nund++;
        }
    }
    // model index -> mach-o symtab index
    uint32_t *m2mach = CM_ARENA_NEW_N(scratch, uint32_t, nsym ? nsym : 1);
    for (uint32_t i = 0; i < nsym; i++) m2mach[order[i]] = i;

    // Assign section addresses + build patched payloads. Mach-O .o sections in a
    // single segment are laid out contiguously by address (with alignment).
    bool any_text = false;
    for (size_t i = 0; i < nsec; i++) {
        const cm_section *s = &o->secs[i];
        si[i].nm = macho_name_for(s);
        // section type/attrs
        uint32_t flags = S_REGULAR;
        if (s->kind == CM_SEC_NOBITS) flags = S_ZEROFILL;
        else if (strcmp(si[i].nm.sect, "__cstring") == 0) flags = S_CSTRING_LITERALS;
        if (s->flags & CM_SEC_F_EXEC) {
            flags |= S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS;
            any_text = true;
        }
        si[i].flags = flags;
        // payload (patched copy)
        if (s->kind != CM_SEC_NOBITS && s->size) {
            uint8_t *d = cm_arena_alloc(scratch, s->size, 1);
            if (s->data) memcpy(d, s->data, s->size); else memset(d, 0, s->size);
            si[i].data = d;
        }
    }

    // Patch reloc addends into the section field (Mach-O carries no addend word
    // for the forms we emit). pcrel 4-byte fields store (addend + field_w).
    for (size_t i = 0; i < nsec; i++) {
        const cm_section *s = &o->secs[i];
        for (size_t r = 0; r < s->nreloc; r++) {
            const cm_reloc *rl = &s->relocs[r];
            macho_rel mr;
            if (!macho_rel_for(o->arch, rl->kind, &mr)) {
                *err = "macho: unsupported relocation kind on write";
                return CM_E_UNSUPPORTED;
            }
            if (mr.field_w == 0 || !si[i].data) continue;
            if (rl->offset + mr.field_w > s->size) {
                *err = "macho: reloc field out of range"; return CM_E_MALFORMED;
            }
            int64_t field = rl->addend;
            if (mr.pcrel && mr.field_w == 4) field += mr.field_w;  // ELF->Mach-O
            uint8_t *t = si[i].data + rl->offset;
            // Only patch the absolute/arm64 forms and pcrel x86 forms; arm64
            // page/pageoff/branch encode in the instruction, leave the existing
            // (already-zero-addend) instruction bits intact except UNSIGNED.
            if (o->arch == CM_ARCH_X86_64) {
                if (mr.field_w == 8) { for (int k = 0; k < 8; k++) t[k] = (uint8_t)(field >> (8*k)); }
                else if (mr.field_w == 4) { for (int k = 0; k < 4; k++) t[k] = (uint8_t)(field >> (8*k)); }
            } else {
                // arm64: only UNSIGNED (data) carries the addend in the field.
                if (!mr.pcrel && (mr.type == ARM64_RELOC_UNSIGNED)) {
                    for (int k = 0; k < mr.field_w; k++) t[k] = (uint8_t)(field >> (8*k));
                }
            }
        }
        si[i].nreloc = (uint32_t)s->nreloc;
    }

    // ---- Layout -------------------------------------------------------------
    // header | LC_SEGMENT_64 (+ section_64[]) | LC_SYMTAB | LC_DYSYMTAB |
    // [section payloads] | [relocations] | [symtab nlist_64[]] | [string table]
    const uint32_t HDR = 32;                 // mach_header_64
    const uint32_t SEGCMD = 72;              // segment_command_64
    const uint32_t SECT = 80;                // section_64
    const uint32_t SYMTABCMD = 24;
    const uint32_t DYSYMCMD = 80;
    const uint32_t BUILDVERCMD = 24;   // build_version_command (ntools = 0)
    uint32_t sizeofcmds = SEGCMD + (uint32_t)nsec * SECT + BUILDVERCMD +
                          SYMTABCMD + DYSYMCMD;
    uint32_t ncmds = 4;

    uint64_t off = HDR + sizeofcmds;
    // section payloads (each section honors its alignment). Section vmaddr is the
    // in-segment offset so the address layout exactly mirrors the file layout;
    // this keeps vmsize >= filesize as Mach-O requires. Zerofill (NOBITS)
    // sections occupy address space but no file space; per the Mach-O layout
    // convention they are placed after all non-zerofill sections.
    uint64_t seg_fileoff = off;
    // First pass: non-zerofill sections get file storage + addresses.
    for (size_t i = 0; i < nsec; i++) {
        const cm_section *s = &o->secs[i];
        if (s->kind == CM_SEC_NOBITS) continue;
        uint32_t al = s->align ? s->align : 1;
        off = (off + al - 1) & ~((uint64_t)al - 1);
        si[i].fileoff = off;
        si[i].addr = off - seg_fileoff;
        off += s->size;
    }
    uint64_t seg_filesize = off - seg_fileoff;
    // Second pass: zerofill sections extend the vm span past filesize.
    uint64_t vsize = seg_filesize;
    for (size_t i = 0; i < nsec; i++) {
        const cm_section *s = &o->secs[i];
        if (s->kind != CM_SEC_NOBITS) continue;
        uint32_t al = s->align ? s->align : 1;
        vsize = (vsize + al - 1) & ~((uint64_t)al - 1);
        si[i].fileoff = 0;
        si[i].addr = vsize;
        vsize += s->size;
    }

    // relocations (8-aligned)
    off = (off + 7) & ~UINT64_C(7);
    for (size_t i = 0; i < nsec; i++) {
        if (!si[i].nreloc) continue;
        si[i].reloff = (uint32_t)off;
        off += (uint64_t)si[i].nreloc * 8;   // relocation_info is 8 bytes
    }

    // symtab (nlist_64 = 16 bytes), 8-aligned
    off = (off + 7) & ~UINT64_C(7);
    uint32_t symoff = (uint32_t)off;
    off += (uint64_t)nsym * 16;

    // string table
    uint32_t stroff = (uint32_t)off;
    cm_bytes strtab; cm_bytes_init(&strtab, scratch);
    cm_put_u8(&strtab, 0);                    // index 0 = empty string
    uint32_t *str_off = CM_ARENA_NEW_N(scratch, uint32_t, nsym ? nsym : 1);
    for (uint32_t i = 0; i < nsym; i++) {
        const cm_symbol *s = &o->syms[order[i]];
        const char *nm = s->name ? s->name : "";
        if (!nm[0]) { str_off[i] = 0; continue; }
        str_off[i] = (uint32_t)strtab.len;
        // Mach-O symbol names are prefixed with '_' by the C ABI; the model
        // stores the C name as-is (matching ELF), so add the leading underscore.
        cm_put_u8(&strtab, '_');
        cm_bytes_write(&strtab, nm, strlen(nm) + 1);
    }
    uint32_t strsize = (uint32_t)strtab.len;
    // pad string table to multiple of 8 for a clean file end
    uint32_t strsize_padded = (strsize + 7) & ~7u;

    uint64_t total = (uint64_t)stroff + strsize_padded;

    // ---- Emit ---------------------------------------------------------------
    cm_bytes b; cm_bytes_init(&b, scratch);
    cm_bytes_reserve(&b, total);

    // mach_header_64
    cm_put_u32le(&b, MH_MAGIC_64);
    cm_put_u32le(&b, cputype);
    cm_put_u32le(&b, cpusubtype);
    cm_put_u32le(&b, MH_OBJECT);
    cm_put_u32le(&b, ncmds);
    cm_put_u32le(&b, sizeofcmds);
    cm_put_u32le(&b, any_text ? MH_SUBSECTIONS_VIA_SYMBOLS : 0u);
    cm_put_u32le(&b, 0);                       // reserved

    // LC_SEGMENT_64 (one segment, "", holding all sections)
    cm_put_u32le(&b, LC_SEGMENT_64);
    cm_put_u32le(&b, SEGCMD + (uint32_t)nsec * SECT);
    put_fixedname(&b, "");                     // segname (empty for MH_OBJECT)
    cm_put_u64le(&b, 0);                       // vmaddr
    cm_put_u64le(&b, vsize);                   // vmsize (total of all sections)
    cm_put_u64le(&b, seg_fileoff);             // fileoff
    cm_put_u64le(&b, seg_filesize);            // filesize
    cm_put_u32le(&b, 7);                       // maxprot rwx
    cm_put_u32le(&b, 7);                       // initprot rwx
    cm_put_u32le(&b, (uint32_t)nsec);          // nsects
    cm_put_u32le(&b, 0);                       // flags

    // section_64 entries
    for (size_t i = 0; i < nsec; i++) {
        const cm_section *s = &o->secs[i];
        put_fixedname(&b, si[i].nm.sect);
        put_fixedname(&b, si[i].nm.seg);
        cm_put_u64le(&b, si[i].addr);
        cm_put_u64le(&b, s->size);
        cm_put_u32le(&b, (s->kind == CM_SEC_NOBITS) ? 0u : (uint32_t)si[i].fileoff);
        uint32_t al = s->align ? s->align : 1;
        uint32_t log2a = 0; while ((1u << log2a) < al) log2a++;
        cm_put_u32le(&b, log2a);
        cm_put_u32le(&b, si[i].nreloc ? si[i].reloff : 0u);
        cm_put_u32le(&b, si[i].nreloc);
        cm_put_u32le(&b, si[i].flags);
        cm_put_u32le(&b, 0);                   // reserved1
        cm_put_u32le(&b, 0);                   // reserved2
        cm_put_u32le(&b, 0);                   // reserved3
    }

    // LC_BUILD_VERSION (platform macOS; minos/sdk left 0; no tools) — silences
    // the host ld "no platform load command" warning.
    cm_put_u32le(&b, LC_BUILD_VERSION);
    cm_put_u32le(&b, BUILDVERCMD);
    cm_put_u32le(&b, PLATFORM_MACOS);
    cm_put_u32le(&b, 0);              // minos
    cm_put_u32le(&b, 0);              // sdk
    cm_put_u32le(&b, 0);              // ntools

    // LC_SYMTAB
    cm_put_u32le(&b, LC_SYMTAB);
    cm_put_u32le(&b, SYMTABCMD);
    cm_put_u32le(&b, symoff);
    cm_put_u32le(&b, nsym);
    cm_put_u32le(&b, stroff);
    cm_put_u32le(&b, strsize_padded);

    // LC_DYSYMTAB (only the local/extdef/undef ranges; no indirect tables).
    cm_put_u32le(&b, LC_DYSYMTAB);
    cm_put_u32le(&b, DYSYMCMD);
    cm_put_u32le(&b, 0);          cm_put_u32le(&b, nloc);   // ilocalsym, nlocalsym
    cm_put_u32le(&b, nloc);       cm_put_u32le(&b, next);   // iextdefsym, nextdefsym
    cm_put_u32le(&b, nloc+next);  cm_put_u32le(&b, nund);   // iundefsym, nundefsym
    cm_put_u32le(&b, 0); cm_put_u32le(&b, 0);  // tocoff, ntoc
    cm_put_u32le(&b, 0); cm_put_u32le(&b, 0);  // modtaboff, nmodtab
    cm_put_u32le(&b, 0); cm_put_u32le(&b, 0);  // extrefsymoff, nextrefsyms
    cm_put_u32le(&b, 0); cm_put_u32le(&b, 0);  // indirectsymoff, nindirectsyms
    cm_put_u32le(&b, 0); cm_put_u32le(&b, 0);  // extreloff, nextrel
    cm_put_u32le(&b, 0); cm_put_u32le(&b, 0);  // locreloff, nlocrel

    // section payloads
    for (size_t i = 0; i < nsec; i++) {
        const cm_section *s = &o->secs[i];
        if (s->kind == CM_SEC_NOBITS || !s->size) continue;
        cm_bytes_align(&b, s->align ? s->align : 1, 0);
        cm_bytes_write(&b, si[i].data, s->size);
    }

    // relocations
    cm_bytes_align(&b, 8, 0);
    for (size_t i = 0; i < nsec; i++) {
        const cm_section *s = &o->secs[i];
        if (!si[i].nreloc) continue;
        for (size_t r = 0; r < s->nreloc; r++) {
            const cm_reloc *rl = &s->relocs[r];
            macho_rel mr; (void)macho_rel_for(o->arch, rl->kind, &mr);
            uint32_t symnum = (rl->sym < nsym) ? m2mach[rl->sym] : 0;
            cm_put_u32le(&b, (uint32_t)rl->offset);   // r_address (section-relative)
            cm_put_u32le(&b, MACHO_R_PACK(symnum, mr.pcrel, mr.length, 1, mr.type));
        }
    }

    // symtab nlist_64[]
    cm_bytes_align(&b, 8, 0);
    for (uint32_t i = 0; i < nsym; i++) {
        const cm_symbol *s = &o->syms[order[i]];
        uint8_t n_type = 0;
        uint8_t n_sect = NO_SECT;
        uint16_t n_desc = 0;
        uint64_t n_value = 0;
        if (s->section == CM_SHN_UNDEF) {
            n_type = N_UNDF | N_EXT;
            if (s->bind == CM_BIND_WEAK) n_desc |= N_WEAK_REF;
        } else if (s->section == CM_SHN_ABS) {
            n_type = N_ABS | (s->bind != CM_BIND_LOCAL ? N_EXT : 0);
            n_value = s->value;
        } else {
            n_type = N_SECT | (s->bind != CM_BIND_LOCAL ? N_EXT : 0);
            n_sect = (uint8_t)(s->section + 1);   // 1-based section ordinal
            n_value = si[s->section].addr + s->value;
            if (s->bind == CM_BIND_WEAK) n_desc |= N_WEAK_DEF;
        }
        cm_put_u32le(&b, str_off[i]);   // n_strx
        cm_put_u8(&b, n_type);
        cm_put_u8(&b, n_sect);
        cm_put_u16le(&b, n_desc);
        cm_put_u64le(&b, n_value);
    }

    // string table
    cm_bytes_write(&b, strtab.data, strtab.len);
    cm_bytes_align(&b, 8, 0);

    *out_data = b.data;
    *out_len = b.len;
    return CM_OBJ_OK;
}

// ============================ READER =========================================

cm_obj_status cm_macho_read(const uint8_t *buf, size_t len, cm_arena *into,
                            cm_obj **out, const char **err) {
    *err = nullptr;
    if (len < 32) { *err = "macho: truncated header"; return CM_E_TRUNCATED; }
    uint32_t magic = ld32(buf);
    if (magic == MH_CIGAM_64) { *err = "macho: byte-swapped (BE) unsupported"; return CM_E_UNSUPPORTED; }
    if (magic != MH_MAGIC_64) { *err = "macho: bad magic / not 64-bit"; return CM_E_BADMAGIC; }

    uint32_t cputype = ld32(buf + 4);
    uint32_t filetype = ld32(buf + 12);
    uint32_t ncmds = ld32(buf + 16);
    uint32_t sizeofcmds = ld32(buf + 20);

    cm_arch arch;
    if (!arch_for_cpu(cputype, &arch)) { *err = "macho: unsupported cputype"; return CM_E_UNSUPPORTED; }

    cm_obj_kind kind = (filetype == MH_EXECUTE) ? CM_OBJ_EXEC
                     : (filetype == MH_DYLIB)   ? CM_OBJ_DYN : CM_OBJ_REL;
    cm_obj *o = cm_obj_new(into, arch, kind);
    o->format = CM_FMT_MACHO;

    if ((uint64_t)32 + sizeofcmds > len) { *err = "macho: load commands OOB"; return CM_E_TRUNCATED; }

    // Locate LC_SYMTAB / LC_SEGMENT_64 sections. We build the model sections from
    // every section_64 across all segments, in file order. Track section ordinal
    // (1-based) -> model index for symbols, and r_address base per section.
    uint32_t symoff = 0, nsym = 0, stroff = 0, strsize = 0;
    bool have_symtab = false;

    // First pass over load commands: collect sections.
    typedef struct {
        uint32_t reloff, nreloc;
        uint64_t addr, fileoff, size;
        uint32_t model_idx;
        uint32_t flags;
    } secmeta;
    secmeta *sm = nullptr; uint32_t nsect = 0, sect_cap = 0;

    const uint8_t *lc = buf + 32;
    for (uint32_t c = 0; c < ncmds; c++) {
        if ((uint64_t)(lc - buf) + 8 > len) { *err = "macho: lc truncated"; return CM_E_TRUNCATED; }
        uint32_t cmd = ld32(lc);
        uint32_t cmdsize = ld32(lc + 4);
        if (cmdsize < 8 || (uint64_t)(lc - buf) + cmdsize > len) { *err = "macho: bad cmdsize"; return CM_E_MALFORMED; }
        if (cmd == LC_SEGMENT_64) {
            uint32_t nsects = ld32(lc + 64);
            const uint8_t *sp = lc + 72;
            for (uint32_t s = 0; s < nsects; s++) {
                if ((uint64_t)(sp - buf) + 80 > len) { *err = "macho: section OOB"; return CM_E_TRUNCATED; }
                char sect[17] = {0}, seg[17] = {0};
                memcpy(sect, sp, 16); memcpy(seg, sp + 16, 16);
                uint64_t addr = ld64(sp + 32);
                uint64_t size = ld64(sp + 40);
                uint32_t fileoff = ld32(sp + 48);
                uint32_t align = ld32(sp + 52);
                uint32_t reloff = ld32(sp + 56);
                uint32_t nreloc = ld32(sp + 60);
                uint32_t flags = ld32(sp + 64);

                cm_section ms; memset(&ms, 0, sizeof ms);
                ms.name = macho_name_to_neutral(into, seg, sect);
                uint32_t stype = flags & SECTION_TYPE;
                ms.kind = (stype == S_ZEROFILL) ? CM_SEC_NOBITS : CM_SEC_PROGBITS;
                ms.flags = CM_SEC_F_ALLOC;
                if (flags & S_ATTR_PURE_INSTRUCTIONS) ms.flags |= CM_SEC_F_EXEC;
                if (strcmp(seg, "__DATA") == 0 && stype != S_ZEROFILL) ms.flags |= CM_SEC_F_WRITE;
                if (strcmp(seg, "__DATA") == 0 && stype == S_ZEROFILL) ms.flags |= CM_SEC_F_WRITE;
                ms.vaddr = addr;
                ms.size = size;
                ms.align = align <= 31 ? (1u << align) : 1u;
                ms.fmt_flags = flags;
                if (ms.kind != CM_SEC_NOBITS && size) {
                    if ((uint64_t)fileoff + size > len) { *err = "macho: section payload OOB"; return CM_E_TRUNCATED; }
                    ms.data = cm_arena_memdup(into, buf + fileoff, size, 1);
                }
                uint32_t midx = cm_obj_add_section(o, &ms);

                if (nsect == sect_cap) {
                    uint32_t nc = sect_cap ? sect_cap * 2 : 8;
                    secmeta *ns = CM_ARENA_NEW_N(into, secmeta, nc);
                    if (nsect) memcpy(ns, sm, nsect * sizeof *sm);
                    sm = ns; sect_cap = nc;
                }
                sm[nsect].reloff = reloff; sm[nsect].nreloc = nreloc;
                sm[nsect].addr = addr; sm[nsect].fileoff = fileoff; sm[nsect].size = size;
                sm[nsect].model_idx = midx; sm[nsect].flags = flags;
                nsect++;
                sp += 80;
            }
        } else if (cmd == LC_SYMTAB) {
            symoff = ld32(lc + 8); nsym = ld32(lc + 12);
            stroff = ld32(lc + 16); strsize = ld32(lc + 20);
            have_symtab = true;
        }
        lc += cmdsize;
    }

    // Symbols.
    uint32_t *machsym2model = nullptr;
    if (have_symtab && nsym) {
        if ((uint64_t)symoff + (uint64_t)nsym * 16 > len) { *err = "macho: symtab OOB"; return CM_E_TRUNCATED; }
        if ((uint64_t)stroff + strsize > len) { *err = "macho: strtab OOB"; return CM_E_TRUNCATED; }
        const char *str = (const char *)(buf + stroff);
        machsym2model = CM_ARENA_NEW_N(into, uint32_t, nsym);
        for (uint32_t i = 0; i < nsym; i++) {
            const uint8_t *np = buf + symoff + (uint64_t)i * 16;
            uint32_t n_strx = ld32(np);
            uint8_t n_type = np[4];
            uint8_t n_sect = np[5];
            uint16_t n_desc = (uint16_t)(np[6] | (np[7] << 8));
            uint64_t n_value = ld64(np + 8);

            // Skip debug (STAB) symbols.
            if (n_type & N_STAB) { machsym2model[i] = CM_NO_INDEX; continue; }

            cm_symbol s; memset(&s, 0, sizeof s);
            const char *raw = (n_strx < strsize) ? str + n_strx : "";
            // strip leading '_' (C ABI) so the neutral name matches ELF.
            if (raw[0] == '_') raw = raw + 1;
            s.name = cm_arena_strdup(into, raw);
            s.bind = (n_type & N_EXT)
                       ? ((n_desc & (N_WEAK_DEF | N_WEAK_REF)) ? CM_BIND_WEAK : CM_BIND_GLOBAL)
                       : CM_BIND_LOCAL;
            uint8_t ntype = n_type & N_TYPE;
            if (ntype == N_UNDF) { s.section = CM_SHN_UNDEF; s.value = n_value; }
            else if (ntype == N_ABS) { s.section = CM_SHN_ABS; s.value = n_value; }
            else if (ntype == N_SECT) {
                uint32_t ord = n_sect;   // 1-based across all sections
                if (ord >= 1 && ord <= nsect) {
                    s.section = sm[ord - 1].model_idx;
                    s.value = n_value - sm[ord - 1].addr;   // -> section-relative
                } else { s.section = CM_SHN_ABS; s.value = n_value; }
            } else { s.section = CM_SHN_UNDEF; s.value = n_value; }
            s.type = CM_SYM_NOTYPE;
            s.is_defined = (s.section != CM_SHN_UNDEF);
            machsym2model[i] = cm_obj_add_symbol(o, &s);
        }
    }

    // Relocations per section.
    for (uint32_t k = 0; k < nsect; k++) {
        if (!sm[k].nreloc) continue;
        if ((uint64_t)sm[k].reloff + (uint64_t)sm[k].nreloc * 8 > len) { *err = "macho: relocs OOB"; return CM_E_TRUNCATED; }
        cm_section *tsec = &o->secs[sm[k].model_idx];
        cm_reloc *rs = CM_ARENA_NEW_N(into, cm_reloc, sm[k].nreloc);
        uint32_t kept = 0;
        int64_t pending_addend = 0; bool have_pending = false;
        for (uint32_t r = 0; r < sm[k].nreloc; r++) {
            const uint8_t *rp = buf + sm[k].reloff + (uint64_t)r * 8;
            uint32_t r_address = ld32(rp);
            uint32_t w1 = ld32(rp + 4);
            // scattered reloc: high bit of r_address set.
            if (r_address & 0x80000000u) { *err = "macho: scattered relocs unsupported"; return CM_E_UNSUPPORTED; }
            uint32_t symnum = MACHO_R_SYMNUM(w1);
            uint8_t pcrel = (uint8_t)MACHO_R_PCREL(w1);
            uint8_t length = (uint8_t)MACHO_R_LENGTH(w1);
            uint8_t ext = (uint8_t)MACHO_R_EXTERN(w1);
            uint8_t type = (uint8_t)MACHO_R_TYPE(w1);

            if (arch == CM_ARCH_AARCH64 && type == ARM64_RELOC_ADDEND) {
                pending_addend = (int64_t)symnum; have_pending = true; continue;
            }
            cm_reloc_kind kind;
            if (!macho_rel_to_kind(arch, type, pcrel, &kind)) {
                *err = "macho: unsupported relocation type"; return CM_E_UNSUPPORTED;
            }
            // Recover the addend. A preceding ARM64_RELOC_ADDEND wins. Otherwise
            // the addend lives in the relocated field ONLY for the plain forms
            // (x86_64 pcrel/abs, and *_UNSIGNED data). arm64 instruction-encoded
            // forms (PAGE21/PAGEOFF12/BRANCH26) never store an addend in-field.
            int64_t addend = 0;
            bool field_carries =
                (arch == CM_ARCH_X86_64) ||
                (arch == CM_ARCH_AARCH64 && type == ARM64_RELOC_UNSIGNED);
            uint32_t fw = (length == 3) ? 8 : (length == 2) ? 4 : (length == 1) ? 2 : 1;
            if (have_pending) {
                addend = pending_addend;
            } else if (field_carries && tsec->data &&
                       (uint64_t)r_address + fw <= tsec->size) {
                const uint8_t *t = tsec->data + r_address;
                if (fw == 8) addend = (int64_t)ld64(t);
                else if (fw == 4) addend = (int32_t)ld32(t);
                if (pcrel && fw == 4) addend -= fw;   // Mach-O -> ELF convention
            }
            have_pending = false;
            rs[kept].offset = r_address;
            rs[kept].kind = kind;
            rs[kept].addend = addend;
            rs[kept].sym = (ext && machsym2model && symnum < nsym)
                             ? machsym2model[symnum] : CM_NO_INDEX;
            kept++;
        }
        tsec->relocs = rs;
        tsec->nreloc = kept;
    }

    *out = o;
    return CM_OBJ_OK;
}
