// cmobjcopy_main.c — copy / convert / transform (rivals objcopy), docs/08 §8.3.
// cmstrip is a thin front-end over this same transform core (shared via the
// cm_objcopy_run entry below).
//
// Format conversion -O elf|cmo is the canonical ELF<->CMO path (read -> transform
// -> verify -> write). Section ops (--remove-section, --only-section,
// --rename-section) and symbol ops (--strip-all, --strip-debug, --globalize/
// --localize/--weaken, --keep-symbol) operate on the model, which is re-verified
// before write. Deterministic output (sorted symtab, no timestamps).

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
#include "cm_io.h"
#include "cm_object.h"

#include "cm_objcopy.h"

static void usage(FILE *f) {
    fputs("cmobjcopy — copy/convert/transform objects (docs/08 §8.3)\n"
          "usage: cmobjcopy [options] in [out]\n"
          "  -O elf|cmo                 output format\n"
          "  -R/--remove-section NAME   drop a section\n"
          "  -j/--only-section NAME     keep only this section\n"
          "  --rename-section OLD=NEW   rename a section\n"
          "  --strip-all  --strip-debug --strip-unneeded\n"
          "  -K/--keep-symbol NAME      keep only/never strip NAME\n"
          "  -L/--localize-symbol NAME  --globalize-symbol NAME  -W/--weaken-symbol NAME\n",
          f);
}

int main(int argc, char **argv) {
    cm_arena *arena = cm_arena_create(0);
    if (!arena) { fprintf(stderr, "cmobjcopy: out of memory\n"); return 1; }

    cm_objcopy_cfg cfg;
    cm_objcopy_cfg_init(&cfg, arena);
    const char *infile = nullptr, *outfile = nullptr;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-O") == 0 && i + 1 < argc) {
            const char *f = argv[++i];
            if (strcmp(f, "elf") == 0) cfg.out_fmt = CM_FMT_ELF;
            else if (strcmp(f, "cmo") == 0) cfg.out_fmt = CM_FMT_CMO;
            else { fprintf(stderr, "cmobjcopy: bad -O format '%s'\n", f); return 2; }
        }
        else if ((strcmp(a, "-R") == 0 || strcmp(a, "--remove-section") == 0) && i + 1 < argc)
            cm_objcopy_add_remove_section(&cfg, argv[++i]);
        else if ((strcmp(a, "-j") == 0 || strcmp(a, "--only-section") == 0) && i + 1 < argc)
            cm_objcopy_add_only_section(&cfg, argv[++i]);
        else if (strcmp(a, "--rename-section") == 0 && i + 1 < argc)
            cm_objcopy_add_rename_section(&cfg, argv[++i]);
        else if (strcmp(a, "--strip-all") == 0) cfg.strip_all = true;
        else if (strcmp(a, "--strip-debug") == 0 || strcmp(a, "-g") == 0) cfg.strip_debug = true;
        else if (strcmp(a, "--strip-unneeded") == 0) cfg.strip_unneeded = true;
        else if ((strcmp(a, "-K") == 0 || strcmp(a, "--keep-symbol") == 0) && i + 1 < argc)
            cm_objcopy_add_keep_symbol(&cfg, argv[++i]);
        else if ((strcmp(a, "-L") == 0 || strcmp(a, "--localize-symbol") == 0) && i + 1 < argc)
            cm_objcopy_add_sym_action(&cfg, argv[++i], CM_OBJCOPY_LOCALIZE);
        else if (strcmp(a, "--globalize-symbol") == 0 && i + 1 < argc)
            cm_objcopy_add_sym_action(&cfg, argv[++i], CM_OBJCOPY_GLOBALIZE);
        else if ((strcmp(a, "-W") == 0 || strcmp(a, "--weaken-symbol") == 0) && i + 1 < argc)
            cm_objcopy_add_sym_action(&cfg, argv[++i], CM_OBJCOPY_WEAKEN);
        else if (strcmp(a, "--keep-cmir") == 0) cfg.keep_cmir = true;
        else if (strcmp(a, "--help") == 0) { usage(stdout); return 0; }
        else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "cmobjcopy: unknown option '%s'\n", a); return 2;
        }
        else if (!infile) infile = a;
        else if (!outfile) outfile = a;
    }
    if (!infile) { fprintf(stderr, "cmobjcopy: no input file\n"); usage(stderr); return 2; }
    if (!outfile) outfile = infile;   // in-place edit like objcopy

    return cm_objcopy_run("cmobjcopy", infile, outfile, &cfg, arena) == CM_OK ? 0 : 1;
}
