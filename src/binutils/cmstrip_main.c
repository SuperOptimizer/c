// cmstrip_main.c — remove symbols/debug (rivals strip), docs/08 §8.5.
//
// A configuration subset of the cm_objcopy transform core: --strip-all (default),
// --strip-debug, --strip-unneeded, -K/--keep-symbol, -R/--remove-section, -g.
// Preserves allocatable sections; re-verifies and re-emits deterministically.
// Works on CMO and ELF.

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
#include "cm_objcopy.h"

static void usage(FILE *f) {
    fputs("cmstrip — remove symbols/debug (docs/08 §8.5)\n"
          "usage: cmstrip [options] file...\n"
          "  --strip-all (default)  --strip-debug/-g  --strip-unneeded\n"
          "  -K/--keep-symbol NAME  -R/--remove-section NAME  -o OUT\n", f);
}

int main(int argc, char **argv) {
    cm_arena *arena = cm_arena_create(0);
    if (!arena) { fprintf(stderr, "cmstrip: out of memory\n"); return 1; }

    cm_objcopy_cfg cfg;
    cm_objcopy_cfg_init(&cfg, arena);
    cfg.strip_all = true;         // default mode for strip
    const char *outfile = nullptr;
    const char *files[256]; int nfiles = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if      (strcmp(a, "--strip-all") == 0 || strcmp(a, "-s") == 0) { cfg.strip_all = true; cfg.strip_debug = false; }
        else if (strcmp(a, "--strip-debug") == 0 || strcmp(a, "-g") == 0 || strcmp(a, "-d") == 0) { cfg.strip_all = false; cfg.strip_debug = true; }
        else if (strcmp(a, "--strip-unneeded") == 0) { cfg.strip_all = false; cfg.strip_unneeded = true; }
        else if ((strcmp(a, "-K") == 0 || strcmp(a, "--keep-symbol") == 0) && i + 1 < argc)
            cm_objcopy_add_keep_symbol(&cfg, argv[++i]);
        else if ((strcmp(a, "-R") == 0 || strcmp(a, "--remove-section") == 0) && i + 1 < argc)
            cm_objcopy_add_remove_section(&cfg, argv[++i]);
        else if (strcmp(a, "-o") == 0 && i + 1 < argc) outfile = argv[++i];
        else if (strcmp(a, "--help") == 0) { usage(stdout); return 0; }
        else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "cmstrip: unknown option '%s'\n", a); return 2;
        } else if (nfiles < 256) files[nfiles++] = a;
    }
    if (nfiles == 0) { fprintf(stderr, "cmstrip: no input file\n"); usage(stderr); return 2; }
    if (outfile && nfiles != 1) {
        fprintf(stderr, "cmstrip: -o requires exactly one input file\n"); return 2;
    }

    int rc = 0;
    for (int fi = 0; fi < nfiles; fi++) {
        const char *out = outfile ? outfile : files[fi];   // in-place by default
        if (cm_objcopy_run("cmstrip", files[fi], out, &cfg, arena) != CM_OK) rc = 1;
    }
    return rc;
}
