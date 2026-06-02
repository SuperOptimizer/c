// cmobjdump_main.c — disassemble & dump (rivals objdump/llvm-objdump), docs/08 §8.2.
//
// Modes: -h section headers, -t symbol table, -r relocations, -s full hex+ASCII
// contents, -d disassemble executable sections, -D all sections. The x86-64/arm64
// disassembler engine is shared with 07's codegen tables (one encoder/decoder
// pair); until the decoder side is wired through the MC layer, -d emits a
// labelled byte view with interleaved relocation arrows driven by the attached
// cm_reloc[] (the model attaches relocs to sections, making this exact). Bimodal.

#if defined(__APPLE__)
#  define _DARWIN_C_SOURCE 1
#else
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include <stdio.h>
#include <string.h>

#include "cm_arena.h"
#include "cm_bytesink.h"
#include "cm_textout.h"

#include "cm_bintool.h"
#include "cm_reloc.h"

typedef struct {
    bool secs, syms, relocs, contents, disasm, disasm_all;
} od_opts;

static const char *arch_str(cm_arch a) {
    switch (a) { case CM_ARCH_X86_64: return "x86-64";
                 case CM_ARCH_AARCH64: return "aarch64"; }
    return "unknown";
}

static void dump_filehdr(cm_bytes *b, const cm_obj *o, const char *fname) {
    cm_text_putc(b, '\n');
    cm_text_puts(b, fname);
    cm_text_puts(b, ":     file format ");
    cm_text_puts(b, (o->format == CM_FMT_CMO) ? "cmo" : "elf64-");
    if (o->format != CM_FMT_CMO) cm_text_puts(b, arch_str(o->arch));
    cm_text_putc(b, '\n');
}

static void dump_sections(cm_bytes *b, const cm_obj *o) {
    cm_text_puts(b, "\nSections:\n");
    cm_text_puts(b, "Idx Name          Size      VMA               Type\n");
    for (size_t i = 0; i < o->nsec; i++) {
        const cm_section *s = &o->secs[i];
        cm_text_u64_pad(b, i, 3);
        cm_text_putc(b, ' ');
        size_t c0 = b->len;
        cm_text_puts(b, s->name);
        while (b->len - c0 < 14) cm_text_putc(b, ' ');
        cm_text_hex_u64(b, s->size, 8);
        cm_text_putc(b, ' ');
        cm_text_hex_u64(b, s->vaddr, 16);
        cm_text_putc(b, ' ');
        if (s->kind == CM_SEC_NOBITS) cm_text_puts(b, "BSS");
        else if (cm_bin_sec_is_text(s)) cm_text_puts(b, "TEXT");
        else cm_text_puts(b, "DATA");
        cm_text_putc(b, '\n');
    }
}

static void dump_symtab(cm_bytes *b, const cm_obj *o) {
    cm_text_puts(b, "\nSYMBOL TABLE:\n");
    for (size_t i = 0; i < o->nsym; i++) {
        const cm_symbol *s = &o->syms[i];
        cm_text_hex_u64(b, s->value, 16);
        cm_text_putc(b, ' ');
        // flags column: g/l, w, F/O
        cm_text_putc(b, s->bind == CM_BIND_LOCAL ? 'l' : 'g');
        cm_text_putc(b, s->bind == CM_BIND_WEAK ? 'w' : ' ');
        cm_text_putc(b, ' ');
        cm_text_putc(b, s->type == CM_SYM_FUNC ? 'F' :
                        s->type == CM_SYM_OBJECT ? 'O' : ' ');
        cm_text_putc(b, ' ');
        const char *sn = "*UND*";
        if (s->section == CM_SHN_ABS) sn = "*ABS*";
        else if (s->section == CM_SHN_COMMON) sn = "*COM*";
        else if (s->section < o->nsec) sn = o->secs[s->section].name;
        size_t c0 = b->len;
        cm_text_puts(b, sn);
        while (b->len - c0 < 14) cm_text_putc(b, ' ');
        cm_text_putc(b, ' ');
        cm_text_hex_u64(b, s->size, 16);
        cm_text_putc(b, ' ');
        cm_text_puts(b, s->name);
        cm_text_putc(b, '\n');
    }
}

static void dump_relocs(cm_bytes *b, const cm_obj *o) {
    for (size_t si = 0; si < o->nsec; si++) {
        const cm_section *s = &o->secs[si];
        if (s->nreloc == 0) continue;
        cm_text_puts(b, "\nRELOCATION RECORDS FOR [");
        cm_text_puts(b, s->name);
        cm_text_puts(b, "]:\n");
        cm_text_puts(b, "OFFSET           TYPE              VALUE\n");
        for (size_t ri = 0; ri < s->nreloc; ri++) {
            const cm_reloc *r = &s->relocs[ri];
            cm_text_hex_u64(b, r->offset, 16);
            cm_text_putc(b, ' ');
            const cm_reloc_info *info = cm_reloc_info_for(o->arch, r->kind);
            const char *rn = info ? info->elf_name : cm_reloc_kind_name(r->kind);
            size_t c0 = b->len;
            cm_text_puts(b, rn);
            while (b->len - c0 < 18) cm_text_putc(b, ' ');
            if (r->sym < o->nsym && o->syms[r->sym].name[0])
                cm_text_puts(b, o->syms[r->sym].name);
            else
                cm_text_puts(b, "*ABS*");
            if (r->addend) {
                cm_text_puts(b, r->addend < 0 ? "-0x" : "+0x");
                uint64_t mag = r->addend < 0 ? (uint64_t)(-r->addend)
                                             : (uint64_t)r->addend;
                cm_text_hex_u64(b, mag, 0);
            }
            cm_text_putc(b, '\n');
        }
    }
}

static void dump_contents(cm_bytes *b, const cm_obj *o) {
    for (size_t si = 0; si < o->nsec; si++) {
        const cm_section *s = &o->secs[si];
        if (s->kind == CM_SEC_NOBITS || s->size == 0 || !s->data) continue;
        if (!(s->flags & CM_SEC_F_ALLOC)) continue;
        cm_text_puts(b, "\nContents of section ");
        cm_text_puts(b, s->name);
        cm_text_puts(b, ":\n");
        for (uint64_t off = 0; off < s->size; off += 16) {
            cm_text_putc(b, ' ');
            cm_text_hex_u64(b, s->vaddr + off, 4);
            cm_text_putc(b, ' ');
            for (uint64_t j = 0; j < 16; j++) {
                if (off + j < s->size) {
                    cm_text_hex_u64(b, s->data[off + j], 2);
                } else {
                    cm_text_puts(b, "  ");
                }
                if (j % 2 == 1) cm_text_putc(b, ' ');
            }
            cm_text_putc(b, ' ');
            for (uint64_t j = 0; j < 16 && off + j < s->size; j++) {
                uint8_t c = s->data[off + j];
                cm_text_putc(b, (c >= 0x20 && c < 0x7f) ? (char)c : '.');
            }
            cm_text_putc(b, '\n');
        }
    }
}

// Disassembly placeholder until the MC decoder is wired (docs/07 §5): emit a
// per-byte view of executable sections with interleaved reloc annotations.
static void dump_disasm(cm_bytes *b, const cm_obj *o, bool all) {
    for (size_t si = 0; si < o->nsec; si++) {
        const cm_section *s = &o->secs[si];
        if (s->kind == CM_SEC_NOBITS || s->size == 0 || !s->data) continue;
        if (!all && !cm_bin_sec_is_text(s)) continue;
        cm_text_puts(b, "\nDisassembly of section ");
        cm_text_puts(b, s->name);
        cm_text_puts(b, ":\n");
        for (uint64_t off = 0; off < s->size; off++) {
            // label any symbol that starts here
            for (size_t k = 0; k < o->nsym; k++) {
                const cm_symbol *sym = &o->syms[k];
                if (sym->section == si && sym->value == off && sym->name[0]) {
                    cm_text_putc(b, '\n');
                    cm_text_hex_u64(b, s->vaddr + off, 16);
                    cm_text_puts(b, " <");
                    cm_text_puts(b, sym->name);
                    cm_text_puts(b, ">:\n");
                }
            }
            cm_text_puts(b, "  ");
            cm_text_hex_u64(b, s->vaddr + off, 6);
            cm_text_puts(b, ":\t");
            cm_text_hex_u64(b, s->data[off], 2);
            // reloc starting at this offset
            for (size_t ri = 0; ri < s->nreloc; ri++) {
                const cm_reloc *r = &s->relocs[ri];
                if (r->offset != off) continue;
                cm_text_puts(b, "\t# ");
                const cm_reloc_info *info = cm_reloc_info_for(o->arch, r->kind);
                cm_text_puts(b, info ? info->elf_name : cm_reloc_kind_name(r->kind));
                cm_text_putc(b, ' ');
                if (r->sym < o->nsym && o->syms[r->sym].name[0])
                    cm_text_puts(b, o->syms[r->sym].name);
            }
            cm_text_putc(b, '\n');
        }
    }
}

static void usage(FILE *f) {
    fputs("cmobjdump — dump & disassemble (docs/08 §8.2)\n"
          "usage: cmobjdump [options] file...\n"
          "  -h sections  -t symbols  -r relocs  -s contents  -d disasm  -D disasm-all\n"
          "  -x (all)  --format=cmo|elf|auto  --help\n", f);
}

int main(int argc, char **argv) {
    cm_arena *arena = cm_arena_create(0);
    if (!arena) { fprintf(stderr, "cmobjdump: out of memory\n"); return 1; }

    od_opts opt = {0};
    cm_bin_fmt_pref pref = CM_BIN_FMT_AUTO;
    const char *files[256]; int nfiles = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if      (strcmp(a, "-h") == 0) opt.secs = true;
        else if (strcmp(a, "-t") == 0) opt.syms = true;
        else if (strcmp(a, "-r") == 0) opt.relocs = true;
        else if (strcmp(a, "-s") == 0) opt.contents = true;
        else if (strcmp(a, "-d") == 0) opt.disasm = true;
        else if (strcmp(a, "-D") == 0) { opt.disasm = opt.disasm_all = true; }
        else if (strcmp(a, "-x") == 0) { opt.secs = opt.syms = opt.relocs = true; }
        else if (strcmp(a, "--format=elf") == 0) pref = CM_BIN_FMT_ELF;
        else if (strcmp(a, "--format=cmo") == 0) pref = CM_BIN_FMT_CMO;
        else if (strcmp(a, "--format=auto") == 0) pref = CM_BIN_FMT_AUTO;
        else if (strcmp(a, "--demangle") == 0) { /* no-op */ }
        else if (strcmp(a, "--help") == 0) { usage(stdout); return 0; }
        else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "cmobjdump: unknown option '%s'\n", a); return 2;
        } else if (nfiles < 256) files[nfiles++] = a;
    }
    if (nfiles == 0) { fprintf(stderr, "cmobjdump: no input file\n"); usage(stderr); return 2; }
    if (!(opt.secs || opt.syms || opt.relocs || opt.contents || opt.disasm)) {
        fprintf(stderr, "cmobjdump: nothing to do (pass -h/-t/-r/-s/-d)\n"); return 2;
    }

    int rc = 0;
    for (int fi = 0; fi < nfiles; fi++) {
        cm_obj *o = nullptr;
        if (cm_bin_load("cmobjdump", files[fi], pref, arena, &o) != CM_OK) { rc = 1; continue; }
        cm_bytes out; cm_bytes_init(&out, arena);
        dump_filehdr(&out, o, files[fi]);
        if (opt.secs)     dump_sections(&out, o);
        if (opt.syms)     dump_symtab(&out, o);
        if (opt.relocs)   dump_relocs(&out, o);
        if (opt.contents) dump_contents(&out, o);
        if (opt.disasm)   dump_disasm(&out, o, opt.disasm_all);
        if (cm_bin_emit_stdout(&out) != CM_OK) rc = 1;
    }
    return rc;
}
