// cmstrings_main.c — printable strings (rivals strings), docs/08 §8.7.
//
// Scans for runs of >= N (default 4) printable bytes. -n N min length, -t d|o|x
// offset radix, -a whole file (default for raw files). Format-agnostic at the
// byte level; -d/object-awareness restricts to loaded data sections.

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
#include "cm_io.h"

#include "cm_bintool.h"

typedef enum { OFF_NONE, OFF_DEC, OFF_OCT, OFF_HEX } off_radix;

static bool printable(uint8_t c) {
    return (c >= 0x20 && c < 0x7f) || c == '\t';
}

static void emit_offset(cm_bytes *b, uint64_t off, off_radix rx) {
    switch (rx) {
        case OFF_NONE: return;
        case OFF_DEC: cm_text_u64_pad(b, off, 7); break;
        case OFF_OCT: cm_text_putc(b, '0'); cm_text_u64(b, off); break;
        case OFF_HEX: cm_text_hex_u64(b, off, 7); break;
    }
    cm_text_putc(b, ' ');
}

// Scan a byte span; emit runs of >= minlen printable bytes. `base` is added to
// the in-span offset for reporting.
static void scan_span(cm_bytes *b, const uint8_t *data, size_t len,
                      uint64_t base, size_t minlen, off_radix rx) {
    size_t i = 0;
    while (i < len) {
        size_t start = i;
        while (i < len && printable(data[i])) i++;
        size_t runlen = i - start;
        if (runlen >= minlen) {
            emit_offset(b, base + start, rx);
            cm_text_write(b, (const char *)(data + start), runlen);
            cm_text_putc(b, '\n');
        }
        if (i < len && !printable(data[i])) i++;
        if (i == start) i++;   // guard against no-progress
    }
}

static void usage(FILE *f) {
    fputs("cmstrings — printable strings (docs/08 §8.7)\n"
          "usage: cmstrings [-a] [-n N] [-t d|o|x] file...\n", f);
}

int main(int argc, char **argv) {
    cm_arena *arena = cm_arena_create(0);
    if (!arena) { fprintf(stderr, "cmstrings: out of memory\n"); return 1; }

    size_t minlen = 4;
    off_radix rx = OFF_NONE;
    bool whole = false;   // -a : scan whole file (default true for non-objects)
    bool sectioned = false;
    const char *files[256]; int nfiles = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if      (strcmp(a, "-a") == 0) whole = true;
        else if (strcmp(a, "-") == 0)  sectioned = true;
        else if (strcmp(a, "-n") == 0 && i + 1 < argc) { minlen = (size_t)strtoul(argv[++i], nullptr, 10); }
        else if (strncmp(a, "-n", 2) == 0 && a[2]) { minlen = (size_t)strtoul(a + 2, nullptr, 10); }
        else if (strcmp(a, "-t") == 0 && i + 1 < argc) {
            char c = argv[++i][0];
            rx = (c == 'o') ? OFF_OCT : (c == 'x') ? OFF_HEX : OFF_DEC;
        }
        else if (strcmp(a, "--help") == 0) { usage(stdout); return 0; }
        else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "cmstrings: unknown option '%s'\n", a); return 2;
        } else if (nfiles < 256) files[nfiles++] = a;
    }
    if (minlen == 0) minlen = 1;
    if (nfiles == 0) { fprintf(stderr, "cmstrings: no input file\n"); usage(stderr); return 2; }

    int rc = 0;
    cm_bytes out; cm_bytes_init(&out, arena);
    for (int fi = 0; fi < nfiles; fi++) {
        cm_span sp;
        if (cm_read_file(arena, files[fi], &sp) != CM_OK) {
            fprintf(stderr, "cmstrings: %s: cannot read\n", files[fi]); rc = 1; continue;
        }
        cm_format fmt = cm_obj_sniff(sp.data, sp.len);
        if (sectioned && !whole && fmt != CM_FMT_UNKNOWN) {
            cm_obj *o = nullptr;
            if (cm_bin_load("cmstrings", files[fi], CM_BIN_FMT_AUTO, arena, &o) == CM_OK) {
                for (size_t si = 0; si < o->nsec; si++) {
                    const cm_section *s = &o->secs[si];
                    if (!(s->flags & CM_SEC_F_ALLOC) || !s->data) continue;
                    scan_span(&out, s->data, s->size, s->vaddr, minlen, rx);
                }
                continue;
            }
        }
        scan_span(&out, sp.data, sp.len, 0, minlen, rx);
    }
    if (cm_bin_emit_stdout(&out) != CM_OK) rc = 1;
    return rc;
}
