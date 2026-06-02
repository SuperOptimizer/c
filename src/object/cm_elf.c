// cm_elf.c — ELF64 reader + writer (docs/08 §5). Externally byte-compatible.
#include "cm_elf.h"

#include <string.h>

#include "cm_arena.h"
#include "cm_bytesink.h"
#include "cm_reloc.h"

// ---- LE load helpers --------------------------------------------------------
static uint16_t ld16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t ld32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t ld64(const uint8_t *p) {
    return (uint64_t)ld32(p) | ((uint64_t)ld32(p + 4) << 32);
}

bool cm_elf_machine_for_arch(cm_arch arch, uint16_t *out_em) {
    switch (arch) {
        case CM_ARCH_X86_64:  *out_em = EM_X86_64;  return true;
        case CM_ARCH_AARCH64: *out_em = EM_AARCH64; return true;
        default: return false;
    }
}

static bool arch_for_machine(uint16_t em, cm_arch *out) {
    switch (em) {
        case EM_X86_64:  *out = CM_ARCH_X86_64;  return true;
        case EM_AARCH64: *out = CM_ARCH_AARCH64; return true;
        default: return false;
    }
}

// ============================ READER =========================================

static cm_sec_kind classify(uint32_t sh_type, uint64_t sh_flags) {
    switch (sh_type) {
        case SHT_NOBITS:   return CM_SEC_NOBITS;
        case SHT_SYMTAB:   return CM_SEC_SYMTAB;
        case SHT_STRTAB:   return CM_SEC_STRTAB;
        case SHT_RELA:
        case SHT_REL:      return CM_SEC_RELOC;
        case SHT_NOTE:     return CM_SEC_NOTE;
        case SHT_GROUP:    return CM_SEC_GROUP;
        case SHT_PROGBITS: return (sh_flags & SHF_ALLOC) ? CM_SEC_PROGBITS : CM_SEC_OTHER;
        default:           return CM_SEC_OTHER;
    }
}

static uint32_t flags_from_elf(uint64_t f) {
    uint32_t r = 0;
    if (f & SHF_ALLOC)      r |= CM_SEC_F_ALLOC;
    if (f & SHF_WRITE)      r |= CM_SEC_F_WRITE;
    if (f & SHF_EXECINSTR)  r |= CM_SEC_F_EXEC;
    if (f & SHF_MERGE)      r |= CM_SEC_F_MERGE;
    if (f & SHF_STRINGS)    r |= CM_SEC_F_STRINGS;
    if (f & SHF_GROUP)      r |= CM_SEC_F_GROUP;
    if (f & SHF_TLS)        r |= CM_SEC_F_TLS;
    if (f & SHF_LINK_ORDER) r |= CM_SEC_F_LINKORD;
    return r;
}

cm_obj_status cm_elf_read(const uint8_t *buf, size_t len, cm_arena *into,
                          cm_obj **out, const char **err) {
    *err = nullptr;
    if (len < sizeof(Elf64_Ehdr)) { *err = "elf: truncated header"; return CM_E_TRUNCATED; }
    if (!(buf[0] == 0x7f && buf[1] == 'E' && buf[2] == 'L' && buf[3] == 'F')) {
        *err = "elf: bad magic"; return CM_E_BADMAGIC;
    }
    if (buf[4] != ELFCLASS64) { *err = "ELFCLASS32 unsupported; cm targets ELF64 only"; return CM_E_UNSUPPORTED; }
    if (buf[5] != ELFDATA2LSB) { *err = "elf: big-endian unsupported"; return CM_E_UNSUPPORTED; }

    uint16_t e_type = ld16(buf + 16);
    uint16_t e_machine = ld16(buf + 18);
    uint32_t e_flags = ld32(buf + 48);
    uint64_t e_shoff = ld64(buf + 40);
    uint16_t e_shentsize = ld16(buf + 58);
    uint16_t e_shnum = ld16(buf + 60);
    uint16_t e_shstrndx = ld16(buf + 62);

    cm_arch arch;
    if (!arch_for_machine(e_machine, &arch)) { *err = "elf: unsupported machine"; return CM_E_UNSUPPORTED; }
    if (e_shentsize != sizeof(Elf64_Shdr) && e_shnum != 0) { *err = "elf: bad shentsize"; return CM_E_MALFORMED; }
    if (e_shoff + (uint64_t)e_shnum * sizeof(Elf64_Shdr) > len) { *err = "elf: shdrs OOB"; return CM_E_TRUNCATED; }

    cm_obj_kind kind = CM_OBJ_REL;
    switch (e_type) {
        case ET_REL: kind = CM_OBJ_REL; break;
        case ET_EXEC: kind = CM_OBJ_EXEC; break;
        case ET_DYN: kind = CM_OBJ_DYN; break;
        case ET_CORE: kind = CM_OBJ_CORE; break;
        default: *err = "elf: unsupported e_type"; return CM_E_UNSUPPORTED;
    }

    cm_obj *o = cm_obj_new(into, arch, kind);
    o->format = CM_FMT_ELF;
    o->fmt_flags = e_flags;
    o->abi_os = buf[7];

    // shstrtab
    const uint8_t *shdrs = buf + e_shoff;
    const char *shstr = "";
    uint64_t shstr_size = 0;
    if (e_shstrndx < e_shnum) {
        const uint8_t *sh = shdrs + (uint64_t)e_shstrndx * sizeof(Elf64_Shdr);
        uint64_t off = ld64(sh + 24), sz = ld64(sh + 32);
        if (off + sz <= len) { shstr = (const char *)(buf + off); shstr_size = sz; }
    }
    #define SHNAME(n) ((n) < shstr_size ? shstr + (n) : "")

    // Pass 1: map ELF section index -> model section index (skip NULL/STRTAB/
    // SYMTAB/RELA which dissolve into the model). Keep an index array.
    uint32_t *elf2model = CM_ARENA_NEW_N(into, uint32_t, e_shnum ? e_shnum : 1);
    for (uint32_t i = 0; i < e_shnum; i++) elf2model[i] = CM_NO_INDEX;

    // First, locate the (first) .symtab and its strtab.
    uint32_t symtab_idx = CM_NO_INDEX;
    for (uint32_t i = 0; i < e_shnum; i++) {
        if (ld32(shdrs + (uint64_t)i * sizeof(Elf64_Shdr) + 4) == SHT_SYMTAB) {
            symtab_idx = i; break;
        }
    }

    // Create model sections for everything that is not a table we dissolve.
    for (uint32_t i = 0; i < e_shnum; i++) {
        const uint8_t *sh = shdrs + (uint64_t)i * sizeof(Elf64_Shdr);
        uint32_t sh_name = ld32(sh);
        uint32_t sh_type = ld32(sh + 4);
        uint64_t sh_flags = ld64(sh + 8);
        uint64_t sh_addr = ld64(sh + 16);
        uint64_t sh_offset = ld64(sh + 24);
        uint64_t sh_size = ld64(sh + 32);
        uint32_t sh_link = ld32(sh + 40);
        uint32_t sh_info = ld32(sh + 44);
        uint64_t sh_align = ld64(sh + 48);
        uint64_t sh_entsize = ld64(sh + 56);

        if (sh_type == SHT_NULL || sh_type == SHT_SYMTAB ||
            sh_type == SHT_RELA || sh_type == SHT_REL) {
            continue;   // dissolved into the model
        }
        // .strtab that belongs to the symtab is also dissolved; other strtabs
        // (e.g. .shstrtab, .dynstr) we still drop since names are interned.
        if (sh_type == SHT_STRTAB) continue;

        cm_section s; memset(&s, 0, sizeof s);
        s.name = cm_arena_strdup(into, SHNAME(sh_name));
        s.kind = classify(sh_type, sh_flags);
        s.flags = flags_from_elf(sh_flags);
        s.vaddr = sh_addr;
        s.size = sh_size;
        s.align = sh_align ? (uint32_t)sh_align : 1;
        s.entsize = (uint32_t)sh_entsize;
        s.fmt_type = sh_type;
        s.fmt_flags = sh_flags;
        s.link = sh_link;
        s.info = sh_info;
        if (sh_type != SHT_NOBITS && sh_size) {
            if (sh_offset + sh_size > len) { *err = "elf: section payload OOB"; return CM_E_TRUNCATED; }
            s.data = cm_arena_memdup(into, buf + sh_offset, sh_size, 1);
        }
        elf2model[i] = cm_obj_add_section(o, &s);
    }

    // Symbols: decode .symtab. We must record the mapping ELF symbol index ->
    // model symbol index so relocs can be retargeted.
    uint32_t *elfsym2model = nullptr;
    uint32_t nelfsym = 0;
    if (symtab_idx != CM_NO_INDEX) {
        const uint8_t *sh = shdrs + (uint64_t)symtab_idx * sizeof(Elf64_Shdr);
        uint64_t off = ld64(sh + 24), sz = ld64(sh + 32);
        uint32_t strndx = ld32(sh + 40);
        const char *symstr = ""; uint64_t symstr_sz = 0;
        if (strndx < e_shnum) {
            const uint8_t *ssh = shdrs + (uint64_t)strndx * sizeof(Elf64_Shdr);
            uint64_t so = ld64(ssh + 24), ss = ld64(ssh + 32);
            if (so + ss <= len) { symstr = (const char *)(buf + so); symstr_sz = ss; }
        }
        if (off + sz > len) { *err = "elf: symtab OOB"; return CM_E_TRUNCATED; }
        nelfsym = (uint32_t)(sz / sizeof(Elf64_Sym));
        elfsym2model = CM_ARENA_NEW_N(into, uint32_t, nelfsym ? nelfsym : 1);
        for (uint32_t i = 0; i < nelfsym; i++) {
            const uint8_t *sp = buf + off + (uint64_t)i * sizeof(Elf64_Sym);
            uint32_t st_name = ld32(sp);
            uint8_t st_info = sp[4];
            uint8_t st_other = sp[5];
            uint16_t st_shndx = ld16(sp + 6);
            uint64_t st_value = ld64(sp + 8);
            uint64_t st_size = ld64(sp + 16);
            if (i == 0) { elfsym2model[0] = CM_NO_INDEX; continue; }  // STN_UNDEF

            cm_symbol s; memset(&s, 0, sizeof s);
            const char *nm = (st_name < symstr_sz) ? symstr + st_name : "";
            s.name = cm_arena_strdup(into, nm);
            switch (ELF64_ST_BIND(st_info)) {
                case STB_GLOBAL: s.bind = CM_BIND_GLOBAL; break;
                case STB_WEAK:   s.bind = CM_BIND_WEAK; break;
                default:         s.bind = CM_BIND_LOCAL; break;
            }
            switch (ELF64_ST_TYPE(st_info)) {
                case STT_FUNC:    s.type = CM_SYM_FUNC; break;
                case STT_OBJECT:  s.type = CM_SYM_OBJECT; break;
                case STT_SECTION: s.type = CM_SYM_SECTION; break;
                case STT_FILE:    s.type = CM_SYM_FILE; break;
                case STT_TLS:     s.type = CM_SYM_TLS; break;
                case STT_GNU_IFUNC: s.type = CM_SYM_IFUNC; break;
                case STT_COMMON:  s.type = CM_SYM_COMMON; break;
                default:          s.type = CM_SYM_NOTYPE; break;
            }
            switch (st_other & 0x3) {
                case STV_HIDDEN:    s.vis = CM_VIS_HIDDEN; break;
                case STV_PROTECTED: s.vis = CM_VIS_PROTECTED; break;
                case STV_INTERNAL:  s.vis = CM_VIS_INTERNAL; break;
                default:            s.vis = CM_VIS_DEFAULT; break;
            }
            if (st_shndx == SHN_UNDEF)        s.section = CM_SHN_UNDEF;
            else if (st_shndx == SHN_ABS)     s.section = CM_SHN_ABS;
            else if (st_shndx == SHN_COMMON)  s.section = CM_SHN_COMMON;
            else if (st_shndx < e_shnum)      s.section = elf2model[st_shndx];
            else                              s.section = CM_SHN_UNDEF;
            s.value = st_value;
            s.size = st_size;
            s.is_defined = (s.section != CM_SHN_UNDEF);
            elfsym2model[i] = cm_obj_add_symbol(o, &s);
        }
    }

    // Relocations: each SHT_RELA/SHT_REL section targets sh_info section.
    for (uint32_t i = 0; i < e_shnum; i++) {
        const uint8_t *sh = shdrs + (uint64_t)i * sizeof(Elf64_Shdr);
        uint32_t sh_type = ld32(sh + 4);
        if (sh_type != SHT_RELA && sh_type != SHT_REL) continue;
        uint64_t off = ld64(sh + 24), sz = ld64(sh + 32);
        uint32_t target_elf = ld32(sh + 44);   // sh_info
        if (target_elf >= e_shnum || elf2model[target_elf] == CM_NO_INDEX) continue;
        cm_section *tsec = &o->secs[elf2model[target_elf]];
        bool rela = (sh_type == SHT_RELA);
        uint64_t entsz = rela ? sizeof(Elf64_Rela) : sizeof(Elf64_Rel);
        if (off + sz > len) { *err = "elf: reloc OOB"; return CM_E_TRUNCATED; }
        uint32_t n = (uint32_t)(sz / entsz);
        cm_reloc *rs = CM_ARENA_NEW_N(into, cm_reloc, n ? n : 1);
        uint32_t kept = 0;
        for (uint32_t r = 0; r < n; r++) {
            const uint8_t *rp = buf + off + (uint64_t)r * entsz;
            uint64_t r_offset = ld64(rp);
            uint64_t r_info = ld64(rp + 8);
            uint32_t esym = ELF64_R_SYM(r_info);
            uint32_t etype = ELF64_R_TYPE(r_info);
            cm_reloc_kind kind;
            if (!cm_reloc_from_elf(arch, etype, &kind)) {
                *err = "elf: unsupported relocation type"; return CM_E_UNSUPPORTED;
            }
            int64_t addend;
            if (rela) {
                addend = (int64_t)ld64(rp + 16);
            } else {
                // synthesize addend from the section bytes (width per kind)
                const cm_reloc_info *ri = cm_reloc_info_for(arch, kind);
                addend = 0;
                if (ri && tsec->data && r_offset + ri->width <= tsec->size) {
                    const uint8_t *t = tsec->data + r_offset;
                    switch (ri->width) {
                        case 1: addend = (int8_t)t[0]; break;
                        case 2: addend = (int16_t)ld16(t); break;
                        case 4: addend = (int32_t)ld32(t); break;
                        case 8: addend = (int64_t)ld64(t); break;
                        default: break;
                    }
                }
            }
            rs[kept].offset = r_offset;
            rs[kept].kind = kind;
            rs[kept].addend = addend;
            rs[kept].sym = (esym < nelfsym && elfsym2model) ? elfsym2model[esym]
                                                            : CM_NO_INDEX;
            kept++;
        }
        tsec->relocs = rs;
        tsec->nreloc = kept;
    }
    #undef SHNAME

    *out = o;
    return CM_OBJ_OK;
}

// ============================ WRITER =========================================
// Canonical section order: NULL, then PROGBITS/NOBITS in model order, then the
// .rela.* for each relocated section, then .symtab, .strtab, .shstrtab last.

typedef struct {
    const char **names; uint64_t *offs; size_t n; cm_bytes blob;
} elf_strtab;

static void estr_init(elf_strtab *t, cm_arena *a, size_t cap) {
    t->names = CM_ARENA_NEW_N(a, const char *, cap ? cap : 1);
    t->offs  = CM_ARENA_NEW_N(a, uint64_t, cap ? cap : 1);
    t->n = 0;
    cm_bytes_init(&t->blob, a);
    cm_put_u8(&t->blob, 0);   // leading NUL
}

static uint32_t estr_add(elf_strtab *t, const char *s) {
    if (!s || !s[0]) return 0;
    for (size_t i = 0; i < t->n; i++)
        if (strcmp(t->names[i], s) == 0) return (uint32_t)t->offs[i];
    uint32_t off = (uint32_t)t->blob.len;
    cm_bytes_write(&t->blob, s, strlen(s) + 1);
    t->names[t->n] = s; t->offs[t->n] = off; t->n++;
    return off;
}

static uint8_t elf_st_info(cm_bind b, cm_sym_type t) {
    uint8_t bind = (b == CM_BIND_GLOBAL) ? STB_GLOBAL
                 : (b == CM_BIND_WEAK)   ? STB_WEAK : STB_LOCAL;
    uint8_t type;
    switch (t) {
        case CM_SYM_FUNC: type = STT_FUNC; break;
        case CM_SYM_OBJECT: type = STT_OBJECT; break;
        case CM_SYM_SECTION: type = STT_SECTION; break;
        case CM_SYM_FILE: type = STT_FILE; break;
        case CM_SYM_TLS: type = STT_TLS; break;
        case CM_SYM_IFUNC: type = STT_GNU_IFUNC; break;
        case CM_SYM_COMMON: type = STT_COMMON; break;
        default: type = STT_NOTYPE; break;
    }
    return ELF64_ST_INFO(bind, type);
}

static uint8_t elf_st_other(cm_vis v) {
    switch (v) {
        case CM_VIS_HIDDEN: return STV_HIDDEN;
        case CM_VIS_PROTECTED: return STV_PROTECTED;
        case CM_VIS_INTERNAL: return STV_INTERNAL;
        default: return STV_DEFAULT;
    }
}

static uint64_t elf_sh_flags(uint32_t f, cm_sec_kind kind) {
    uint64_t r = 0;
    if (f & CM_SEC_F_ALLOC)   r |= SHF_ALLOC;
    if (f & CM_SEC_F_WRITE)   r |= SHF_WRITE;
    if (f & CM_SEC_F_EXEC)    r |= SHF_EXECINSTR;
    if (f & CM_SEC_F_MERGE)   r |= SHF_MERGE;
    if (f & CM_SEC_F_STRINGS) r |= SHF_STRINGS;
    if (f & CM_SEC_F_GROUP)   r |= SHF_GROUP;
    if (f & CM_SEC_F_TLS)     r |= SHF_TLS;
    if (f & CM_SEC_F_LINKORD) r |= SHF_LINK_ORDER;
    (void)kind;
    return r;
}

static uint32_t elf_sh_type(const cm_section *s) {
    switch (s->kind) {
        case CM_SEC_NOBITS:   return SHT_NOBITS;
        case CM_SEC_NOTE:     return SHT_NOTE;
        case CM_SEC_GROUP:    return SHT_GROUP;
        case CM_SEC_PROGBITS: return SHT_PROGBITS;
        case CM_SEC_OTHER:    return s->fmt_type ? s->fmt_type : SHT_PROGBITS;
        default:              return SHT_PROGBITS;
    }
}

cm_obj_status cm_elf_write(const cm_obj *o, cm_arena *scratch,
                           const uint8_t **out_data, size_t *out_len,
                           const char **err) {
    *err = nullptr;
    uint16_t e_machine;
    if (!cm_elf_machine_for_arch(o->arch, &e_machine)) {
        *err = "elf: unsupported arch for write"; return CM_E_UNSUPPORTED;
    }

    // Count relocated sections (each needs a .rela.<name>).
    size_t nrelsec = 0;
    for (size_t i = 0; i < o->nsec; i++) if (o->secs[i].nreloc) nrelsec++;

    // Output section plan. Index 0 is SHT_NULL.
    // [0]=NULL, [1..nsec]=model sections, then rela sections, .symtab, .strtab,
    // .shstrtab.
    size_t out_nsec = 1 + o->nsec + nrelsec + 3;

    // String tables.
    elf_strtab shstr; estr_init(&shstr, scratch, out_nsec + 4);
    elf_strtab strtab; estr_init(&strtab, scratch, o->nsym + 1);

    // Per-output-section descriptors.
    typedef struct {
        uint32_t name_off, type, link, info;
        uint64_t flags, addr, size, align, entsize, offset;
        const uint8_t *data;   // payload bytes (NULL for NOBITS / synthesized)
        cm_bytes synth;        // synthesized payload (symtab/strtab/rela)
        bool has_synth;
    } osec;
    osec *os = CM_ARENA_NEW_N(scratch, osec, out_nsec);
    memset(os, 0, out_nsec * sizeof *os);

    // map model section index -> output index
    uint32_t *model2out = CM_ARENA_NEW_N(scratch, uint32_t, o->nsec ? o->nsec : 1);

    // [0] NULL section already zeroed.
    size_t oi = 1;
    for (size_t i = 0; i < o->nsec; i++) {
        const cm_section *s = &o->secs[i];
        os[oi].name_off = estr_add(&shstr, s->name);
        os[oi].type = elf_sh_type(s);
        os[oi].flags = elf_sh_flags(s->flags, s->kind);
        os[oi].addr = s->vaddr;
        os[oi].size = s->size;
        os[oi].align = s->align ? s->align : 1;
        os[oi].entsize = s->entsize;
        os[oi].data = (s->kind == CM_SEC_NOBITS) ? nullptr : s->data;
        model2out[i] = (uint32_t)oi;
        oi++;
    }

    // symtab/strtab indices computed after rela (rela needs symtab index).
    size_t rela_start = oi;
    oi += nrelsec;
    size_t symtab_oi = oi++;
    size_t strtab_oi = oi++;
    size_t shstrtab_oi = oi++;

    // Build .strtab + .symtab payload. sh_info = index of first GLOBAL symbol.
    // Model is canonicalized (LOCAL<GLOBAL<WEAK), so we honor that. Symbol 0 is
    // the mandatory STN_UNDEF null entry.
    cm_bytes symbuf; cm_bytes_init(&symbuf, scratch);
    cm_bytes_zero(&symbuf, sizeof(Elf64_Sym));    // null symbol
    uint32_t first_global = 1;
    bool seen_global = false;
    for (size_t i = 0; i < o->nsym; i++) {
        const cm_symbol *s = &o->syms[i];
        if (!seen_global && s->bind != CM_BIND_LOCAL) {
            first_global = (uint32_t)(i + 1);   // +1 for null entry
            seen_global = true;
        }
        uint32_t noff = estr_add(&strtab, s->name);
        uint16_t shndx;
        if (s->section == CM_SHN_UNDEF)        shndx = SHN_UNDEF;
        else if (s->section == CM_SHN_ABS)     shndx = SHN_ABS;
        else if (s->section == CM_SHN_COMMON)  shndx = SHN_COMMON;
        else if (s->section < o->nsec)         shndx = (uint16_t)model2out[s->section];
        else                                   shndx = SHN_UNDEF;
        cm_put_u32le(&symbuf, noff);
        cm_put_u8(&symbuf, elf_st_info(s->bind, s->type));
        cm_put_u8(&symbuf, elf_st_other(s->vis));
        cm_put_u16le(&symbuf, shndx);
        cm_put_u64le(&symbuf, s->value);
        cm_put_u64le(&symbuf, s->size);
    }
    if (!seen_global) first_global = (uint32_t)(o->nsym + 1);

    // model symbol index -> ELF symbol index (i+1; null entry is 0).
    // (1:1 since we emit all symbols in order.)

    // Build .rela.<sec> payloads.
    size_t ri = rela_start;
    for (size_t i = 0; i < o->nsec; i++) {
        const cm_section *s = &o->secs[i];
        if (!s->nreloc) continue;
        cm_bytes rb; cm_bytes_init(&rb, scratch);
        for (size_t r = 0; r < s->nreloc; r++) {
            uint32_t etype;
            if (!cm_reloc_to_elf(o->arch, s->relocs[r].kind, &etype)) {
                *err = "elf: unsupported reloc kind on write"; return CM_E_UNSUPPORTED;
            }
            uint32_t esym = (s->relocs[r].sym < o->nsym)
                              ? s->relocs[r].sym + 1 : 0;   // +1 for null entry
            cm_put_u64le(&rb, s->relocs[r].offset);
            cm_put_u64le(&rb, ELF64_R_INFO(esym, etype));
            cm_put_i64le(&rb, s->relocs[r].addend);
        }
        // name ".rela" + section name
        size_t nlen = strlen(s->name);
        char *rname = cm_arena_alloc(scratch, 6 + nlen, 1);
        memcpy(rname, ".rela", 5);
        memcpy(rname + 5, s->name, nlen + 1);
        os[ri].name_off = estr_add(&shstr, rname);
        os[ri].type = SHT_RELA;
        os[ri].flags = SHF_INFO_LINK;
        os[ri].link = (uint32_t)symtab_oi;
        os[ri].info = model2out[i];
        os[ri].align = 8;
        os[ri].entsize = sizeof(Elf64_Rela);
        os[ri].size = rb.len;
        os[ri].synth = rb; os[ri].has_synth = true;
        ri++;
    }

    // .symtab
    os[symtab_oi].name_off = estr_add(&shstr, ".symtab");
    os[symtab_oi].type = SHT_SYMTAB;
    os[symtab_oi].link = (uint32_t)strtab_oi;
    os[symtab_oi].info = first_global;
    os[symtab_oi].align = 8;
    os[symtab_oi].entsize = sizeof(Elf64_Sym);
    os[symtab_oi].size = symbuf.len;
    os[symtab_oi].synth = symbuf; os[symtab_oi].has_synth = true;

    // .strtab
    os[strtab_oi].name_off = estr_add(&shstr, ".strtab");
    os[strtab_oi].type = SHT_STRTAB;
    os[strtab_oi].align = 1;
    os[strtab_oi].size = strtab.blob.len;
    os[strtab_oi].synth = strtab.blob; os[strtab_oi].has_synth = true;

    // .shstrtab (must be added last so its own name is in the table)
    os[shstrtab_oi].name_off = estr_add(&shstr, ".shstrtab");
    os[shstrtab_oi].type = SHT_STRTAB;
    os[shstrtab_oi].align = 1;
    os[shstrtab_oi].synth = shstr.blob; os[shstrtab_oi].has_synth = true;
    os[shstrtab_oi].size = shstr.blob.len;   // re-read after final add below

    // estr_add for .shstrtab may have grown the blob; refresh size + payload.
    os[shstrtab_oi].size = shstr.blob.len;

    // ---- Layout: ehdr | payloads (aligned) | shdr table -----------------------
    uint64_t off = sizeof(Elf64_Ehdr);
    for (size_t i = 1; i < out_nsec; i++) {
        if (os[i].type == SHT_NOBITS) { os[i].offset = off; continue; }
        uint64_t a = os[i].align ? os[i].align : 1;
        off = (off + a - 1) & ~(a - 1);
        os[i].offset = off;
        off += os[i].size;
    }
    off = (off + 7) & ~UINT64_C(7);
    uint64_t e_shoff = off;
    off += out_nsec * sizeof(Elf64_Shdr);
    uint64_t total = off;

    cm_bytes b; cm_bytes_init(&b, scratch);
    cm_bytes_reserve(&b, total);

    // ehdr
    uint8_t e_ident[16] = {0x7f,'E','L','F', ELFCLASS64, ELFDATA2LSB, EV_CURRENT,
                           ELFOSABI_SYSV, 0,0,0,0,0,0,0,0};
    cm_bytes_write(&b, e_ident, 16);
    uint16_t e_type = (o->kind == CM_OBJ_EXEC) ? ET_EXEC
                    : (o->kind == CM_OBJ_DYN)  ? ET_DYN : ET_REL;
    cm_put_u16le(&b, e_type);
    cm_put_u16le(&b, e_machine);
    cm_put_u32le(&b, EV_CURRENT);
    cm_put_u64le(&b, 0);                 // e_entry (set by linker for exec)
    cm_put_u64le(&b, 0);                 // e_phoff (no phdrs for ET_REL)
    cm_put_u64le(&b, e_shoff);
    cm_put_u32le(&b, o->fmt_flags);      // e_flags
    cm_put_u16le(&b, sizeof(Elf64_Ehdr));
    cm_put_u16le(&b, sizeof(Elf64_Phdr));
    cm_put_u16le(&b, 0);                 // e_phnum
    cm_put_u16le(&b, sizeof(Elf64_Shdr));
    cm_put_u16le(&b, (uint16_t)out_nsec);
    cm_put_u16le(&b, (uint16_t)shstrtab_oi);

    // payloads
    for (size_t i = 1; i < out_nsec; i++) {
        if (os[i].type == SHT_NOBITS) continue;
        uint64_t a = os[i].align ? os[i].align : 1;
        cm_bytes_align(&b, a, 0x00);
        if (os[i].has_synth) cm_bytes_write(&b, os[i].synth.data, os[i].synth.len);
        else if (os[i].data && os[i].size) cm_bytes_write(&b, os[i].data, os[i].size);
    }
    // shdr table (8-aligned)
    cm_bytes_align(&b, 8, 0x00);
    for (size_t i = 0; i < out_nsec; i++) {
        cm_put_u32le(&b, os[i].name_off);
        cm_put_u32le(&b, os[i].type);
        cm_put_u64le(&b, os[i].flags);
        cm_put_u64le(&b, os[i].addr);
        cm_put_u64le(&b, os[i].offset);
        cm_put_u64le(&b, os[i].size);
        cm_put_u32le(&b, os[i].link);
        cm_put_u32le(&b, os[i].info);
        cm_put_u64le(&b, os[i].align);
        cm_put_u64le(&b, os[i].entsize);
    }

    *out_data = b.data;
    *out_len = b.len;
    return CM_OBJ_OK;
}
