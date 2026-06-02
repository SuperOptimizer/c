// cmnm_main.c — list symbols (rivals nm), docs/08 §8.1.
//
// Output: "value type name", one per line. GNU nm type letters; uppercase=global,
// lowercase=local. Default sort by name (stable). Bimodal (CMO + ELF) via
// cm_obj_sniff. Deterministic: all output through cm_textout.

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
#include "cm_sort.h"

#include "cm_bintool.h"

typedef struct {
    bool numeric;       // -n sort by value
    bool reverse;       // -r
    bool no_sort;       // -p definition order
    bool externs_only;  // -g
    bool undef_only;    // -u
    bool defined_only;  // --defined-only
    bool show_size;     // -S print size column
    bool prefix_file;   // -A / -o
} cmnm_opts;

typedef struct {
    const cm_obj *obj;
    cmnm_opts     opts;
} sort_ctx;

// Ordering record kept stable: carries the original index as a tiebreak.
typedef struct {
    uint32_t idx;       // model symbol index
} symref;

static int cmp_by_name(const void *a, const void *b, void *vctx) {
    const sort_ctx *c = vctx;
    const symref *ra = a, *rb = b;
    const cm_symbol *sa = &c->obj->syms[ra->idx];
    const cm_symbol *sb = &c->obj->syms[rb->idx];
    int r = strcmp(sa->name, sb->name);
    if (r == 0) {
        if (sa->value < sb->value) r = -1;
        else if (sa->value > sb->value) r = 1;
        else r = (ra->idx < rb->idx) ? -1 : (ra->idx > rb->idx);
    }
    return c->opts.reverse ? -r : r;
}

static int cmp_by_value(const void *a, const void *b, void *vctx) {
    const sort_ctx *c = vctx;
    const symref *ra = a, *rb = b;
    const cm_symbol *sa = &c->obj->syms[ra->idx];
    const cm_symbol *sb = &c->obj->syms[rb->idx];
    int r = 0;
    if (sa->value < sb->value) r = -1;
    else if (sa->value > sb->value) r = 1;
    else r = strcmp(sa->name, sb->name);
    if (r == 0) r = (ra->idx < rb->idx) ? -1 : (ra->idx > rb->idx);
    return c->opts.reverse ? -r : r;
}

static bool keep_symbol(const cm_obj *o, const cm_symbol *s, const cmnm_opts *op) {
    if (s->name[0] == '\0') return false;          // anonymous
    if (s->type == CM_SYM_SECTION || s->type == CM_SYM_FILE) return false;
    bool undef = (s->section == CM_SHN_UNDEF);
    if (op->undef_only && !undef) return false;
    if (op->defined_only && undef) return false;
    if (op->externs_only && s->bind == CM_BIND_LOCAL) return false;
    (void)o;
    return true;
}

static void emit_symbol(cm_bytes *b, const cm_obj *o, const cm_symbol *s,
                        const cmnm_opts *op, const char *fname) {
    if (op->prefix_file && fname) {
        cm_text_puts(b, fname);
        cm_text_puts(b, ": ");
    }
    char letter = cm_bin_nm_letter(o, s);
    bool undef = (s->section == CM_SHN_UNDEF);

    if (undef) {
        // nm prints spaces for the value of an undefined symbol.
        cm_text_puts(b, "                ");
    } else {
        cm_text_hex_u64(b, s->value, 16);
    }
    if (op->show_size) {
        cm_text_putc(b, ' ');
        cm_text_hex_u64(b, s->size, 16);
    }
    cm_text_putc(b, ' ');
    cm_text_putc(b, letter);
    cm_text_putc(b, ' ');
    cm_text_puts(b, s->name);
    cm_text_putc(b, '\n');
}

static void usage(FILE *f) {
    fputs("cmnm — list object symbols (docs/08 §8.1)\n"
          "usage: cmnm [options] file...\n"
          "  -n  sort by value   -r reverse   -p no sort (definition order)\n"
          "  -g  externals only  -u undefined only  --defined-only\n"
          "  -S  show size        -A/-o prefix filename\n"
          "  --format=cmo|elf|auto   --help\n", f);
}

int main(int argc, char **argv) {
    cm_arena *arena = cm_arena_create(0);
    if (!arena) { fprintf(stderr, "cmnm: out of memory\n"); return 1; }

    cmnm_opts opts = {0};
    cm_bin_fmt_pref pref = CM_BIN_FMT_AUTO;
    const char *files[256];
    int nfiles = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if      (strcmp(a, "-n") == 0) opts.numeric = true;
        else if (strcmp(a, "-r") == 0) opts.reverse = true;
        else if (strcmp(a, "-p") == 0) opts.no_sort = true;
        else if (strcmp(a, "-g") == 0) opts.externs_only = true;
        else if (strcmp(a, "-u") == 0) opts.undef_only = true;
        else if (strcmp(a, "--defined-only") == 0) opts.defined_only = true;
        else if (strcmp(a, "-S") == 0) opts.show_size = true;
        else if (strcmp(a, "-A") == 0 || strcmp(a, "-o") == 0) opts.prefix_file = true;
        else if (strcmp(a, "--format=elf") == 0) pref = CM_BIN_FMT_ELF;
        else if (strcmp(a, "--format=cmo") == 0) pref = CM_BIN_FMT_CMO;
        else if (strcmp(a, "--format=auto") == 0) pref = CM_BIN_FMT_AUTO;
        else if (strcmp(a, "--demangle") == 0) { /* C: no-op */ }
        else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) { usage(stdout); return 0; }
        else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "cmnm: unknown option '%s'\n", a); return 2;
        } else if (nfiles < 256) {
            files[nfiles++] = a;
        }
    }
    if (nfiles == 0) { fprintf(stderr, "cmnm: no input file\n"); usage(stderr); return 2; }

    int rc = 0;
    for (int fi = 0; fi < nfiles; fi++) {
        cm_obj *o = nullptr;
        if (cm_bin_load("cmnm", files[fi], pref, arena, &o) != CM_OK) { rc = 1; continue; }

        if (nfiles > 1 && !opts.prefix_file) {
            printf("\n%s:\n", files[fi]);
        }

        symref *refs = CM_ARENA_NEW_N(arena, symref, o->nsym ? o->nsym : 1);
        size_t n = 0;
        for (size_t i = 0; i < o->nsym; i++) {
            if (keep_symbol(o, &o->syms[i], &opts)) refs[n++].idx = (uint32_t)i;
        }

        sort_ctx ctx = { .obj = o, .opts = opts };
        if (!opts.no_sort && n > 1) {
            (void)cm_sort_stable(refs, n, sizeof(symref),
                    opts.numeric ? cmp_by_value : cmp_by_name, &ctx);
        }

        cm_bytes out; cm_bytes_init(&out, arena);
        for (size_t i = 0; i < n; i++) {
            emit_symbol(&out, o, &o->syms[refs[i].idx], &opts, files[fi]);
        }
        if (cm_bin_emit_stdout(&out) != CM_OK) rc = 1;
    }
    return rc;
}
