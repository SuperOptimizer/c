// cmreadelf_main.c — ELF structural dump (rivals readelf), docs/08 §8.4.
//
// -h ELF header, -S section headers, -s symbols, -r relocations, -l program
// headers, -e (-hlS). Output mirrors readelf/llvm-readelf semantics for the
// differential harness. Bimodal: --format=cmo dumps the CMO model with our field
// names. All output via cm_textout (deterministic).

#if defined(__APPLE__)
#  define _DARWIN_C_SOURCE 1
#else
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cm_arena.h"
#include "cm_bytesink.h"
#include "cm_textout.h"

#include "cm_bintool.h"
#include "cm_elf.h"
#include "cm_reloc.h"

typedef struct {
    bool hdr, secs, syms, relocs, phdrs, dynamic;
} re_opts;

// ---- small textout helpers (readelf-style fixed columns) -------------------

static void put_hex(cm_bytes *b, uint64_t v, size_t w) {
    cm_text_hex_u64(b, v, w);
}
static void put_dec(cm_bytes *b, uint64_t v) { cm_text_u64(b, v); }
static void put_dec_pad(cm_bytes *b, uint64_t v, size_t w) {
    cm_text_u64_pad(b, v, w);
}
static void pad_to(cm_bytes *b, size_t col, size_t cur_col) {
    while (cur_col < col) { cm_text_putc(b, ' '); cur_col++; }
}

// ---- ELF name mappings (subset we emit/parse) ------------------------------

static const char *sht_name(uint32_t t) {
    switch (t) {
        case SHT_NULL: return "NULL";
        case SHT_PROGBITS: return "PROGBITS";
        case SHT_SYMTAB: return "SYMTAB";
        case SHT_STRTAB: return "STRTAB";
        case SHT_RELA: return "RELA";
        case SHT_NOTE: return "NOTE";
        case SHT_NOBITS: return "NOBITS";
        case SHT_REL: return "REL";
        case SHT_GROUP: return "GROUP";
        default: return "UNKNOWN";
    }
}

static const char *etype_name(cm_obj_kind k) {
    switch (k) {
        case CM_OBJ_REL: return "REL (Relocatable file)";
        case CM_OBJ_EXEC: return "EXEC (Executable file)";
        case CM_OBJ_DYN: return "DYN (Shared object file)";
        case CM_OBJ_CORE: return "CORE (Core file)";
        default: return "NONE (No file type)";
    }
}

static const char *machine_name(cm_arch a) {
    switch (a) {
        case CM_ARCH_X86_64: return "Advanced Micro Devices X86-64";
        case CM_ARCH_AARCH64: return "AArch64";
        default: return "<unknown>";
    }
}

static const char *bind_name(cm_bind b) {
    switch (b) { case CM_BIND_LOCAL: return "LOCAL";
                 case CM_BIND_GLOBAL: return "GLOBAL";
                 case CM_BIND_WEAK: return "WEAK"; }
    return "?";
}
static const char *stype_name(cm_sym_type t) {
    switch (t) { case CM_SYM_NOTYPE: return "NOTYPE";
                 case CM_SYM_FUNC: return "FUNC";
                 case CM_SYM_OBJECT: return "OBJECT";
                 case CM_SYM_SECTION: return "SECTION";
                 case CM_SYM_FILE: return "FILE";
                 case CM_SYM_TLS: return "TLS";
                 case CM_SYM_IFUNC: return "IFUNC";
                 case CM_SYM_COMMON: return "COMMON"; }
    return "?";
}
static const char *vis_name(cm_vis v) {
    switch (v) { case CM_VIS_DEFAULT: return "DEFAULT";
                 case CM_VIS_HIDDEN: return "HIDDEN";
                 case CM_VIS_PROTECTED: return "PROTECTED";
                 case CM_VIS_INTERNAL: return "INTERNAL"; }
    return "?";
}

// readelf section flag string, e.g. "AX", "WA".
static void sec_flag_str(cm_bytes *b, uint32_t f) {
    if (f & CM_SEC_F_WRITE)   cm_text_putc(b, 'W');
    if (f & CM_SEC_F_ALLOC)   cm_text_putc(b, 'A');
    if (f & CM_SEC_F_EXEC)    cm_text_putc(b, 'X');
    if (f & CM_SEC_F_MERGE)   cm_text_putc(b, 'M');
    if (f & CM_SEC_F_STRINGS) cm_text_putc(b, 'S');
    if (f & CM_SEC_F_LINKORD) cm_text_putc(b, 'L');
    if (f & CM_SEC_F_GROUP)   cm_text_putc(b, 'G');
    if (f & CM_SEC_F_TLS)     cm_text_putc(b, 'T');
}

// ---- dumps -----------------------------------------------------------------

static const char *fmt_name(cm_format f) {
    switch (f) {
        case CM_FMT_ELF:   return "ELF";
        case CM_FMT_MACHO: return "Mach-O";
        case CM_FMT_COFF:  return "COFF";
        case CM_FMT_CMO:   return "CMO";
        default:           return "?";
    }
}

static void dump_header(cm_bytes *b, const cm_obj *o) {
    uint16_t em = 0;
    (void)cm_elf_machine_for_arch(o->arch, &em);
    cm_text_puts(b, "Container format:                  ");
    cm_text_puts(b, fmt_name(o->format)); cm_text_putc(b, '\n');
    cm_text_puts(b, "ELF Header:\n");
    cm_text_puts(b, "  Class:                             ELF64\n");
    cm_text_puts(b, "  Data:                              2's complement, little endian\n");
    cm_text_puts(b, "  Version:                           1 (current)\n");
    cm_text_puts(b, "  OS/ABI:                            UNIX - System V\n");
    cm_text_puts(b, "  Type:                              ");
    cm_text_puts(b, etype_name(o->kind)); cm_text_putc(b, '\n');
    cm_text_puts(b, "  Machine:                           ");
    cm_text_puts(b, machine_name(o->arch)); cm_text_putc(b, '\n');
    cm_text_puts(b, "  Number of section headers:         ");
    put_dec(b, o->nsec); cm_text_putc(b, '\n');
}

static void dump_sections(cm_bytes *b, const cm_obj *o) {
    cm_text_puts(b, "Section Headers:\n");
    cm_text_puts(b, "  [Nr] Name              Type            Address          Off    Size   ES Flg Lk Inf Al\n");
    for (size_t i = 0; i < o->nsec; i++) {
        const cm_section *s = &o->secs[i];
        size_t col = 0;
        cm_text_puts(b, "  ["); col += 3;
        // 2-wide right-justified index
        if (i < 10) { cm_text_putc(b, ' '); col++; }
        put_dec(b, i); col += (i < 10 ? 1 : 2);
        cm_text_puts(b, "] "); col += 2;
        cm_text_puts(b, s->name);
        col += strlen(s->name);
        pad_to(b, 24, col); col = 24;
        cm_text_puts(b, sht_name(s->fmt_type ? s->fmt_type : (uint32_t)s->kind));
        col += strlen(sht_name(s->fmt_type ? s->fmt_type : (uint32_t)s->kind));
        pad_to(b, 40, col); col = 40;
        put_hex(b, s->vaddr, 16); col += 16;
        cm_text_putc(b, ' '); col++;
        put_hex(b, 0, 6); col += 6;       // file offset unknown at model level
        cm_text_putc(b, ' '); col++;
        put_hex(b, s->size, 6); col += 6;
        cm_text_putc(b, ' '); col++;
        put_hex(b, s->entsize, 2); col += 2;
        cm_text_putc(b, ' '); col++;
        size_t fcol_start = b->len;
        sec_flag_str(b, s->flags);
        size_t flen = b->len - fcol_start;
        while (flen < 3) { cm_text_putc(b, ' '); flen++; }
        cm_text_putc(b, ' ');
        put_dec_pad(b, (s->link == CM_NO_INDEX) ? 0 : s->link, 2);
        cm_text_putc(b, ' ');
        put_dec_pad(b, s->info, 3);
        cm_text_putc(b, ' ');
        put_dec_pad(b, s->align, 2);
        cm_text_putc(b, '\n');
    }
}

static void dump_symbols(cm_bytes *b, const cm_obj *o) {
    cm_text_puts(b, "Symbol table '.symtab' contains ");
    put_dec(b, o->nsym); cm_text_puts(b, " entries:\n");
    cm_text_puts(b, "   Num:    Value          Size Type    Bind   Vis      Ndx Name\n");
    for (size_t i = 0; i < o->nsym; i++) {
        const cm_symbol *s = &o->syms[i];
        cm_text_puts(b, "   ");
        put_dec_pad(b, i, 3);
        cm_text_puts(b, ": ");
        put_hex(b, s->value, 16);
        cm_text_putc(b, ' ');
        put_dec_pad(b, s->size, 5);
        cm_text_putc(b, ' ');
        size_t col0 = b->len;
        cm_text_puts(b, stype_name(s->type));
        while (b->len - col0 < 8) cm_text_putc(b, ' ');
        col0 = b->len;
        cm_text_puts(b, bind_name(s->bind));
        while (b->len - col0 < 7) cm_text_putc(b, ' ');
        col0 = b->len;
        cm_text_puts(b, vis_name(s->vis));
        while (b->len - col0 < 9) cm_text_putc(b, ' ');
        // Ndx
        if (s->section == CM_SHN_UNDEF) cm_text_puts(b, "UND");
        else if (s->section == CM_SHN_ABS) cm_text_puts(b, "ABS");
        else if (s->section == CM_SHN_COMMON) cm_text_puts(b, "COM");
        else { put_dec_pad(b, s->section, 3); }
        cm_text_putc(b, ' ');
        cm_text_puts(b, s->name);
        cm_text_putc(b, '\n');
    }
}

static void dump_relocs(cm_bytes *b, const cm_obj *o) {
    bool any = false;
    for (size_t si = 0; si < o->nsec; si++) {
        const cm_section *s = &o->secs[si];
        if (s->nreloc == 0) continue;
        any = true;
        cm_text_puts(b, "Relocation section '.rela");
        cm_text_puts(b, s->name);
        cm_text_puts(b, "' at offset 0x0 contains ");
        put_dec(b, s->nreloc); cm_text_puts(b, " entries:\n");
        cm_text_puts(b, "  Offset          Info           Type           Sym. Value    Sym. Name + Addend\n");
        for (size_t ri = 0; ri < s->nreloc; ri++) {
            const cm_reloc *r = &s->relocs[ri];
            put_hex(b, r->offset, 16);
            cm_text_puts(b, "  ");
            uint32_t et = 0;
            (void)cm_reloc_to_elf(o->arch, r->kind, &et);
            put_hex(b, ((uint64_t)r->sym << 32) | et, 12);
            cm_text_puts(b, " ");
            const cm_reloc_info *info = cm_reloc_info_for(o->arch, r->kind);
            const char *rn = info ? info->elf_name : cm_reloc_kind_name(r->kind);
            size_t col0 = b->len;
            cm_text_puts(b, rn);
            while (b->len - col0 < 17) cm_text_putc(b, ' ');
            uint64_t symval = (r->sym < o->nsym) ? o->syms[r->sym].value : 0;
            put_hex(b, symval, 16);
            cm_text_putc(b, ' ');
            if (r->sym < o->nsym && o->syms[r->sym].name[0]) {
                cm_text_puts(b, o->syms[r->sym].name);
                cm_text_puts(b, " + ");
            }
            put_hex(b, (uint64_t)r->addend, 0);
            cm_text_putc(b, '\n');
        }
        cm_text_putc(b, '\n');
    }
    if (!any) cm_text_puts(b, "There are no relocations in this file.\n");
}

static void dump_phdrs(cm_bytes *b, const cm_obj *o) {
    if (o->kind == CM_OBJ_REL) {
        cm_text_puts(b,
            "There are no program headers in this file.\n");
        return;
    }
    cm_text_puts(b, "Program Headers:\n");
    cm_text_puts(b, "  Type           Offset   VirtAddr           FileSiz  MemSiz   Flg Align\n");
    // Model carries no phdr table; emitted from allocatable sections best-effort.
    for (size_t i = 0; i < o->nsec; i++) {
        const cm_section *s = &o->secs[i];
        if (!(s->flags & CM_SEC_F_ALLOC)) continue;
        cm_text_puts(b, "  LOAD           ");
        put_hex(b, 0, 6); cm_text_putc(b, ' ');
        put_hex(b, s->vaddr, 16); cm_text_putc(b, ' ');
        put_hex(b, s->size, 6); cm_text_putc(b, ' ');
        put_hex(b, s->size, 6); cm_text_putc(b, ' ');
        cm_text_putc(b, (s->flags & CM_SEC_F_EXEC) ? 'E' : 'R');
        cm_text_putc(b, ' ');
        put_hex(b, s->align, 0);
        cm_text_putc(b, '\n');
    }
}

static void usage(FILE *f) {
    fputs("cmreadelf — ELF structural dump (docs/08 §8.4)\n"
          "usage: cmreadelf [options] file...\n"
          "  -h header  -S sections  -s symbols  -r relocs  -d dynamic  -l program headers\n"
          "  -e (-hlS)  -a (all)  --format=cmo|elf|auto  --help\n", f);
}

// Raw dynamic-section dumper (-d). Reads PT_DYNAMIC straight from the file so it
// works on ET_DYN/dynamic-exe images whose .dynamic the model reader dissolves.
static const char *dt_name(int64_t tag) {
    switch (tag) {
        case DT_NEEDED: return "NEEDED"; case DT_PLTRELSZ: return "PLTRELSZ";
        case DT_PLTGOT: return "PLTGOT"; case DT_HASH: return "HASH";
        case DT_STRTAB: return "STRTAB"; case DT_SYMTAB: return "SYMTAB";
        case DT_RELA: return "RELA"; case DT_RELASZ: return "RELASZ";
        case DT_RELAENT: return "RELAENT"; case DT_STRSZ: return "STRSZ";
        case DT_SYMENT: return "SYMENT"; case DT_INIT: return "INIT";
        case DT_FINI: return "FINI"; case DT_SONAME: return "SONAME";
        case DT_RPATH: return "RPATH"; case DT_RUNPATH: return "RUNPATH";
        case DT_PLTREL: return "PLTREL"; case DT_DEBUG: return "DEBUG";
        case DT_JMPREL: return "JMPREL"; case DT_INIT_ARRAY: return "INIT_ARRAY";
        case DT_FINI_ARRAY: return "FINI_ARRAY";
        case DT_INIT_ARRAYSZ: return "INIT_ARRAYSZ";
        case DT_FINI_ARRAYSZ: return "FINI_ARRAYSZ"; case DT_FLAGS: return "FLAGS";
        case (int64_t)DT_GNU_HASH: return "GNU_HASH";
        case (int64_t)DT_RELACOUNT: return "RELACOUNT";
        case (int64_t)DT_FLAGS_1: return "FLAGS_1";
        case DT_NULL: return "NULL"; default: return "?";
    }
}

static uint64_t cmrd_r64(const uint8_t *p) {
    uint64_t v = 0; for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i); return v;
}

static int dump_dynamic_raw(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cmreadelf: cannot open '%s'\n", path); return 1; }
    fseek(f, 0, SEEK_END); long ln = ftell(f); fseek(f, 0, SEEK_SET);
    if (ln < (long)sizeof(Elf64_Ehdr)) { fclose(f); return 1; }
    uint8_t *buf = malloc((size_t)ln);
    if (!buf || fread(buf, 1, (size_t)ln, f) != (size_t)ln) { free(buf); fclose(f); return 1; }
    fclose(f);
    #define R16(p) ((uint16_t)((p)[0]|((p)[1]<<8)))
    #define R32(p) ((uint32_t)((p)[0]|((p)[1]<<8)|((p)[2]<<16)|((uint32_t)(p)[3]<<24)))
    #define R64(p) cmrd_r64(p)
    uint64_t phoff = R64(buf + 32);
    uint16_t phnum = R16(buf + 56);
    uint64_t doff = 0, dsz = 0, strtab = 0, strsz = 0;
    for (uint16_t i = 0; i < phnum; i++) {
        const uint8_t *p = buf + phoff + (uint64_t)i * sizeof(Elf64_Phdr);
        if (R32(p) != (uint32_t)PT_DYNAMIC) continue;
        doff = R64(p + 8); dsz = R64(p + 32);
        break;
    }
    if (!doff) { printf("There is no dynamic section in this file.\n"); free(buf); return 0; }
    // first pass: find STRTAB/STRSZ for name resolution
    for (uint64_t k = 0; k + 16 <= dsz; k += 16) {
        int64_t tag = (int64_t)R64(buf + doff + k);
        uint64_t val = R64(buf + doff + k + 8);
        if (tag == DT_STRTAB) strtab = val;
        if (tag == DT_STRSZ)  strsz = val;
        if (tag == DT_NULL) break;
    }
    // STRTAB is a vaddr; for our file_off==vaddr images it equals the file off.
    size_t nent = 0;
    for (uint64_t k = 0; k + 16 <= dsz; k += 16) { nent++; if ((int64_t)R64(buf+doff+k)==DT_NULL) break; }
    printf("Dynamic section at offset 0x%llx contains %zu entries:\n",
           (unsigned long long)doff, nent);
    printf("  Tag                Type        Name/Value\n");
    for (uint64_t k = 0; k + 16 <= dsz; k += 16) {
        int64_t tag = (int64_t)R64(buf + doff + k);
        uint64_t val = R64(buf + doff + k + 8);
        printf("  0x%016llx (%-10s) ", (unsigned long long)tag, dt_name(tag));
        if ((tag == DT_NEEDED || tag == DT_SONAME || tag == DT_RPATH ||
             tag == DT_RUNPATH) && strtab && val < strsz &&
            strtab + val < (uint64_t)ln) {
            printf("%s\n", (const char *)(buf + strtab + val));
        } else {
            printf("0x%llx\n", (unsigned long long)val);
        }
        if (tag == DT_NULL) break;
    }
    free(buf);
    return 0;
}

int main(int argc, char **argv) {
    cm_arena *arena = cm_arena_create(0);
    if (!arena) { fprintf(stderr, "cmreadelf: out of memory\n"); return 1; }

    re_opts opt = {0};
    cm_bin_fmt_pref pref = CM_BIN_FMT_AUTO;
    const char *files[256]; int nfiles = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if      (strcmp(a, "-h") == 0) opt.hdr = true;
        else if (strcmp(a, "-S") == 0) opt.secs = true;
        else if (strcmp(a, "-s") == 0) opt.syms = true;
        else if (strcmp(a, "-r") == 0) opt.relocs = true;
        else if (strcmp(a, "-d") == 0) opt.dynamic = true;
        else if (strcmp(a, "-l") == 0) opt.phdrs = true;
        else if (strcmp(a, "-e") == 0) { opt.hdr = opt.phdrs = opt.secs = true; }
        else if (strcmp(a, "-a") == 0) { opt.hdr = opt.secs = opt.syms = opt.relocs = opt.phdrs = true; }
        else if (strcmp(a, "--format=elf") == 0) pref = CM_BIN_FMT_ELF;
        else if (strcmp(a, "--format=cmo") == 0) pref = CM_BIN_FMT_CMO;
        else if (strcmp(a, "--format=auto") == 0) pref = CM_BIN_FMT_AUTO;
        else if (strcmp(a, "--help") == 0) { usage(stdout); return 0; }
        else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "cmreadelf: unknown option '%s'\n", a); return 2;
        } else if (nfiles < 256) files[nfiles++] = a;
    }
    if (nfiles == 0) { fprintf(stderr, "cmreadelf: no input file\n"); usage(stderr); return 2; }
    if (!(opt.hdr || opt.secs || opt.syms || opt.relocs || opt.phdrs || opt.dynamic)) opt.hdr = true;

    int rc = 0;
    for (int fi = 0; fi < nfiles; fi++) {
        cm_obj *o = nullptr;
        if (cm_bin_load("cmreadelf", files[fi], pref, arena, &o) != CM_OK) { rc = 1; continue; }
        if (nfiles > 1) printf("\nFile: %s\n", files[fi]);

        cm_bytes out; cm_bytes_init(&out, arena);
        if (opt.hdr)    dump_header(&out, o);
        if (opt.phdrs)  dump_phdrs(&out, o);
        if (opt.secs)   dump_sections(&out, o);
        if (opt.syms)   dump_symbols(&out, o);
        if (opt.relocs) dump_relocs(&out, o);
        if (cm_bin_emit_stdout(&out) != CM_OK) rc = 1;
        if (opt.dynamic) { if (dump_dynamic_raw(files[fi]) != 0) rc = 1; }
    }
    return rc;
}
