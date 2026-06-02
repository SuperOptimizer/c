// cmsize_main.c — section sizes (rivals size), docs/08 §8.6.
//
// Default Berkeley format (text data bss dec hex filename); -A System V (per
// section). text=ALLOC+EXEC, data=ALLOC+WRITE non-bss, bss=NOBITS+ALLOC. Bimodal.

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

typedef enum { RADIX_DEC, RADIX_OCT, RADIX_HEX } radix;

static void put_radix(cm_bytes *b, uint64_t v, radix r, size_t w) {
    if (r == RADIX_HEX) { cm_text_puts(b, "0x"); cm_text_hex_u64(b, v, 0); }
    else if (r == RADIX_OCT) { cm_text_putc(b, '0'); cm_text_u64(b, v); }
    else cm_text_u64_pad(b, v, w);
}

static void sum_classes(const cm_obj *o, uint64_t *text, uint64_t *data,
                        uint64_t *bss) {
    *text = *data = *bss = 0;
    for (size_t i = 0; i < o->nsec; i++) {
        const cm_section *s = &o->secs[i];
        if (cm_bin_sec_is_bss(s)) *bss += s->size;
        else if (cm_bin_sec_is_text(s)) *text += s->size;
        else if (cm_bin_sec_is_data(s)) *data += s->size;
    }
}

static void berkeley_header(cm_bytes *b) {
    cm_text_puts(b, "   text\t   data\t    bss\t    dec\t    hex\tfilename\n");
}

static void berkeley_row(cm_bytes *b, const cm_obj *o, const char *fname,
                         radix r) {
    uint64_t t, d, s; sum_classes(o, &t, &d, &s);
    uint64_t dec = t + d + s;
    put_radix(b, t, r, 7); cm_text_putc(b, '\t');
    put_radix(b, d, r, 7); cm_text_putc(b, '\t');
    put_radix(b, s, r, 7); cm_text_putc(b, '\t');
    cm_text_u64_pad(b, dec, 7); cm_text_putc(b, '\t');
    cm_text_hex_u64(b, dec, 0); cm_text_putc(b, '\t');
    cm_text_puts(b, fname);
    cm_text_putc(b, '\n');
}

static void sysv(cm_bytes *b, const cm_obj *o, const char *fname, radix r) {
    cm_text_puts(b, fname);
    cm_text_puts(b, "  :\nsection\t\tsize\t   addr\n");
    uint64_t total = 0;
    for (size_t i = 0; i < o->nsec; i++) {
        const cm_section *s = &o->secs[i];
        if (!(s->flags & CM_SEC_F_ALLOC)) continue;
        cm_text_puts(b, s->name);
        cm_text_putc(b, '\t');
        put_radix(b, s->size, r, 0);
        cm_text_putc(b, '\t');
        put_radix(b, s->vaddr, r, 0);
        cm_text_putc(b, '\n');
        total += s->size;
    }
    cm_text_puts(b, "Total\t\t");
    put_radix(b, total, r, 0);
    cm_text_puts(b, "\n\n");
}

static void usage(FILE *f) {
    fputs("cmsize — section sizes (docs/08 §8.6)\n"
          "usage: cmsize [-A] [-d|-o|-x] file...\n", f);
}

int main(int argc, char **argv) {
    cm_arena *arena = cm_arena_create(0);
    if (!arena) { fprintf(stderr, "cmsize: out of memory\n"); return 1; }

    bool sysv_fmt = false;
    radix r = RADIX_DEC;
    cm_bin_fmt_pref pref = CM_BIN_FMT_AUTO;
    const char *files[256]; int nfiles = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if      (strcmp(a, "-A") == 0) sysv_fmt = true;
        else if (strcmp(a, "-B") == 0) sysv_fmt = false;
        else if (strcmp(a, "-d") == 0) r = RADIX_DEC;
        else if (strcmp(a, "-o") == 0) r = RADIX_OCT;
        else if (strcmp(a, "-x") == 0) r = RADIX_HEX;
        else if (strcmp(a, "--format=elf") == 0) pref = CM_BIN_FMT_ELF;
        else if (strcmp(a, "--format=cmo") == 0) pref = CM_BIN_FMT_CMO;
        else if (strcmp(a, "--help") == 0) { usage(stdout); return 0; }
        else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "cmsize: unknown option '%s'\n", a); return 2;
        } else if (nfiles < 256) files[nfiles++] = a;
    }
    if (nfiles == 0) { fprintf(stderr, "cmsize: no input file\n"); usage(stderr); return 2; }

    cm_bytes out; cm_bytes_init(&out, arena);
    if (!sysv_fmt) berkeley_header(&out);

    int rc = 0;
    for (int fi = 0; fi < nfiles; fi++) {
        cm_obj *o = nullptr;
        if (cm_bin_load("cmsize", files[fi], pref, arena, &o) != CM_OK) { rc = 1; continue; }
        if (sysv_fmt) sysv(&out, o, files[fi], r);
        else          berkeley_row(&out, o, files[fi], r);
    }
    if (cm_bin_emit_stdout(&out) != CM_OK) rc = 1;
    return rc;
}
