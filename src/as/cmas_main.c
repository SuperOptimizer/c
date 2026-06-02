// cmas_main.c — the cmas assembler driver (docs/09 §3; docs/12 M6).
//
// cmas: assembly text -> ONE relocatable object (ELF default, CMO under
// --format=cmo). It is the standalone GNU-`as` analogue and the second consumer
// of the shared MC encoder (cm_mc_encode.h) after the integrated emitter. The
// asm-path equivalence invariant (docs/01 §4) requires cmas to parse exactly
// what `cmcc -S` emits and produce byte-identical objects; both flow through the
// same neutral cm_emit_unit + the same object writer.
//
// Usage:  cmas [-o OUT] [-target x86_64|aarch64] [--format=elf|cmo] FILE.s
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

#include "cm_status.h"
#include "cm_arena.h"
#include "cm_io.h"

#include "cm_objemit.h"      // cm_emit_unit, cm_emit_write_object
#include "cm_asm_parse.h"

static void usage(FILE *f) {
    fputs("usage: cmas [-o OUT] [-target x86_64|aarch64] [--format=elf|cmo] FILE.s\n", f);
}

int main(int argc, char **argv) {
    const char *out_path = "a.out.o";
    const char *in_path = nullptr;
    cm_asm_options opts = { .target = CM_ASM_X86_64, .intel_syntax = false };
    cm_emit_format fmt = CM_EMIT_FMT_ELF;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (strcmp(a, "-target") == 0 && i + 1 < argc) {
            const char *t = argv[++i];
            if (strncmp(t, "x86_64", 6) == 0 || strncmp(t, "x86-64", 6) == 0)
                opts.target = CM_ASM_X86_64;
            else if (strncmp(t, "aarch64", 7) == 0 || strncmp(t, "arm64", 5) == 0)
                opts.target = CM_ASM_AARCH64;
            else { fprintf(stderr, "cmas: unknown target '%s'\n", t); return 2; }
        } else if (strcmp(a, "--format=elf") == 0) {
            fmt = CM_EMIT_FMT_ELF;
        } else if (strcmp(a, "--format=cmo") == 0) {
            fmt = CM_EMIT_FMT_CMO;
        } else if (strcmp(a, "-msyntax=intel") == 0) {
            opts.intel_syntax = true;
        } else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            usage(stdout); return 0;
        } else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "cmas: unknown option '%s'\n", a); usage(stderr); return 2;
        } else {
            if (in_path) { fprintf(stderr, "cmas: multiple inputs\n"); return 2; }
            in_path = a;
        }
    }
    if (!in_path) { usage(stderr); return 2; }

    cm_arena *arena = cm_arena_create(1u << 20);
    if (!arena) { fprintf(stderr, "cmas: out of memory\n"); return 1; }

    cm_span src;
    if (cm_read_file(arena, in_path, &src) != CM_OK) {
        fprintf(stderr, "cmas: cannot read '%s'\n", in_path);
        cm_arena_destroy(arena);
        return 1;
    }

    cm_emit_unit unit;
    memset(&unit, 0, sizeof unit);
    cm_status st = cm_asm_parse(arena, &opts, in_path, src.data, src.len, &unit, nullptr);
    if (st != CM_OK) {
        fprintf(stderr, "cmas: %s: assembly error\n", in_path);
        cm_arena_destroy(arena);
        return 1;
    }

    const uint8_t *data = nullptr; size_t len = 0;
    st = cm_emit_write_object(arena, &unit, fmt, &data, &len);
    if (st != CM_OK) {
        fprintf(stderr, "cmas: %s: object emission failed\n", in_path);
        cm_arena_destroy(arena);
        return 1;
    }

    if (cm_write_file_atomic(out_path, data, len) != CM_OK) {
        fprintf(stderr, "cmas: cannot write '%s'\n", out_path);
        cm_arena_destroy(arena);
        return 1;
    }

    cm_arena_destroy(arena);
    return 0;
}
