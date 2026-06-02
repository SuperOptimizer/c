// cmaddr2line_main.c — address -> file:line (rivals addr2line), docs/08 §8.8.
//
// Maps a runtime/section address to file:line[:column] + function name using
// DWARF line tables + .symtab. The DWARF line-program reader is shared with 07's
// debug-info reader (not yet wired through the MC layer); until then this does
// the .symtab-driven half: it resolves the enclosing FUNC symbol (with -f) and
// reports "??:0" for the line when no debug line info is present — the documented
// best-effort path. Reads addresses from argv or stdin. Bimodal (ELF + CMO).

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

typedef struct {
    const char *exe;
    bool show_func;     // -f
    bool basenames;     // -s
    bool pretty;        // -p
    bool show_addr;     // -a
} a2l_opts;

// Resolve `addr` to the enclosing defined FUNC/OBJECT symbol, if any.
static const cm_symbol *resolve(const cm_obj *o, uint64_t addr) {
    const cm_symbol *best = nullptr;
    uint64_t best_val = 0;
    for (size_t i = 0; i < o->nsym; i++) {
        const cm_symbol *s = &o->syms[i];
        if (s->name[0] == '\0') continue;
        if (s->section >= o->nsec) continue;        // only section-relative defs
        if (s->type != CM_SYM_FUNC && s->type != CM_SYM_OBJECT) continue;
        uint64_t lo = s->value;
        uint64_t hi = s->value + (s->size ? s->size : 1);
        if (addr >= lo && addr < hi) {
            if (!best || lo >= best_val) { best = s; best_val = lo; }
        }
    }
    return best;
}

static void report(cm_bytes *b, const cm_obj *o, uint64_t addr,
                   const a2l_opts *op) {
    if (op->show_addr) {
        cm_text_puts(b, "0x");
        cm_text_hex_u64(b, addr, 0);
        cm_text_putc(b, op->pretty ? ' ' : '\n');
    }
    const cm_symbol *s = resolve(o, addr);
    if (op->show_func) {
        if (op->pretty) cm_text_puts(b, "");
        cm_text_puts(b, s ? s->name : "??");
        cm_text_putc(b, op->pretty ? ' ' : '\n');
        if (op->pretty) cm_text_puts(b, "at ");
    }
    // No DWARF line info wired yet => documented best-effort "??:0".
    cm_text_puts(b, "??:0\n");
}

static void usage(FILE *f) {
    fputs("cmaddr2line — address -> file:line (docs/08 §8.8)\n"
          "usage: cmaddr2line -e FILE [-f] [-s] [-p] [-a] addr...\n", f);
}

int main(int argc, char **argv) {
    cm_arena *arena = cm_arena_create(0);
    if (!arena) { fprintf(stderr, "cmaddr2line: out of memory\n"); return 1; }

    a2l_opts opt = {0};
    cm_bin_fmt_pref pref = CM_BIN_FMT_AUTO;
    const char *addrs[256]; int naddr = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if      (strcmp(a, "-e") == 0 && i + 1 < argc) opt.exe = argv[++i];
        else if (strncmp(a, "-e", 2) == 0 && a[2]) opt.exe = a + 2;
        else if (strcmp(a, "-f") == 0) opt.show_func = true;
        else if (strcmp(a, "-s") == 0) opt.basenames = true;
        else if (strcmp(a, "-p") == 0) opt.pretty = true;
        else if (strcmp(a, "-a") == 0) opt.show_addr = true;
        else if (strcmp(a, "-C") == 0) { /* demangle: C no-op */ }
        else if (strcmp(a, "-i") == 0) { /* inline frames: best-effort */ }
        else if (strcmp(a, "--llvm") == 0) { /* llvm style: accepted */ }
        else if (strcmp(a, "--format=elf") == 0) pref = CM_BIN_FMT_ELF;
        else if (strcmp(a, "--format=cmo") == 0) pref = CM_BIN_FMT_CMO;
        else if (strcmp(a, "--help") == 0) { usage(stdout); return 0; }
        else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "cmaddr2line: unknown option '%s'\n", a); return 2;
        } else if (naddr < 256) addrs[naddr++] = a;
    }
    if (!opt.exe) { fprintf(stderr, "cmaddr2line: missing -e FILE\n"); usage(stderr); return 2; }

    cm_obj *o = nullptr;
    if (cm_bin_load("cmaddr2line", opt.exe, pref, arena, &o) != CM_OK) return 1;

    cm_bytes out; cm_bytes_init(&out, arena);
    if (naddr > 0) {
        for (int i = 0; i < naddr; i++) {
            uint64_t v = (uint64_t)strtoull(addrs[i], nullptr, 0);
            report(&out, o, v, &opt);
        }
    } else {
        // read addresses from stdin
        char line[256];
        while (fgets(line, sizeof line, stdin)) {
            uint64_t v = (uint64_t)strtoull(line, nullptr, 0);
            report(&out, o, v, &opt);
        }
    }
    return cm_bin_emit_stdout(&out) == CM_OK ? 0 : 1;
}
