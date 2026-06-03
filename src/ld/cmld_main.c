// cmld_main.c — the cmld binary: a GNU-ld-compatible argv front-end over the
// static linker core (docs/09 §5.7). Drop-in argv so the driver / build systems
// invoke it like `ld`. Static slice: -static is the default and only mode.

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

#include "cmld.h"
#include "cm_arena.h"
#include "cm_vector.h"

static void usage(FILE *f) {
    fputs("cmld — cm static linker (docs/09 §5)\n"
          "usage: cmld [options] input.o ... [-l name] -o out\n"
          "  -o FILE                  output executable (required)\n"
          "  -e SYM / --entry SYM     entry symbol (default _start)\n"
          "  -L DIR                   add library search path (for -l)\n"
          "  -l NAME                  link libNAME.a from the search path\n"
          "  -m x86_64 | aarch64      target arch (else inferred)\n"
          "  -static                  static link (default; accepted no-op)\n"
          "  --whole-archive          pull every member of following archives\n"
          "  --no-whole-archive       restore default archive pulling\n"
          "  --allow-multiple-definition / -z muldefs\n"
          "  --gc-sections            (recognized; no-op in this slice)\n"
          "  -Ttext ADDR / --image-base ADDR   set the load base\n"
          "  --help / --version\n",
          f);
}

// Resolve a -lNAME into a path: search each -L dir for libNAME.a (then .so,
// which this static slice will still read as an archive only).
static const char *find_lib(cm_arena *a, const char *name, const cm_vec *paths,
                            bool allow_shared) {
    // Search each -L dir: prefer lib<name>.so (when dynamic linking is allowed),
    // else lib<name>.a (GNU ld default search order is .so then .a per -L dir).
    for (size_t i = 0; i < paths->len; i++) {
        const char *dir = CM_VEC_AT(paths, const char *, i);
        size_t need = strlen(dir) + 5 + strlen(name) + 4 + 1;
        if (allow_shared) {
            char *p = cm_arena_alloc(a, need, 1);
            snprintf(p, need, "%s/lib%s.so", dir, name);
            FILE *f = fopen(p, "rb");
            if (f) { fclose(f); return p; }
        }
        char *p = cm_arena_alloc(a, need, 1);
        snprintf(p, need, "%s/lib%s.a", dir, name);
        FILE *f = fopen(p, "rb");
        if (f) { fclose(f); return p; }
    }
    return nullptr;
}

static uint64_t parse_u64(const char *s) {
    return (uint64_t)strtoull(s, nullptr, 0);
}

int main(int argc, char **argv) {
    cm_arena *arena = cm_arena_create(0);
    if (!arena) { fprintf(stderr, "cmld: out of memory\n"); return 1; }

    cm_vec inputs; cm_vec_init(&inputs, sizeof(const char *), arena);
    cm_vec libpaths; cm_vec_init(&libpaths, sizeof(const char *), arena);

    cm_ld_options opts = { .entry = nullptr, .lto_opt_level = 2 };
    bool whole = false;
    bool static_link = false;

    // Inputs are order-significant (archive semantics, §5.1). We append archives
    // and objects to `inputs` in argv order; -l libraries resolve immediately so
    // their position in the link order is preserved.
    typedef struct { const char *path; bool whole; } pending_input;
    cm_vec pend; cm_vec_init(&pend, sizeof(pending_input), arena);

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-o") == 0 && i + 1 < argc) opts.output_path = argv[++i];
        else if (strncmp(a, "-o", 2) == 0 && a[2]) opts.output_path = a + 2;
        else if ((strcmp(a, "-e") == 0 || strcmp(a, "--entry") == 0) && i + 1 < argc)
            opts.entry = argv[++i];
        else if (strcmp(a, "-L") == 0 && i + 1 < argc) {
            const char *d = argv[++i]; cm_vec_push_value(&libpaths, &d);
        } else if (strncmp(a, "-L", 2) == 0 && a[2]) {
            const char *d = a + 2; cm_vec_push_value(&libpaths, &d);
        } else if (strcmp(a, "-l") == 0 && i + 1 < argc) {
            // Resolve at this argv position so the link order is preserved.
            const char *name = argv[++i];
            const char *p = find_lib(arena, name, &libpaths, !static_link);
            if (!p) { fprintf(stderr, "cmld: cannot find -l%s\n", name); return 1; }
            pending_input pi = { p, whole }; cm_vec_push_value(&pend, &pi);
        } else if (strncmp(a, "-l", 2) == 0 && a[2]) {
            const char *p = find_lib(arena, a + 2, &libpaths, !static_link);
            if (!p) { fprintf(stderr, "cmld: cannot find -l%s\n", a + 2); return 1; }
            pending_input pi = { p, whole }; cm_vec_push_value(&pend, &pi);
        } else if (strcmp(a, "-m") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strstr(m, "aarch64") || strstr(m, "arm64")) { opts.arch = CM_ARCH_AARCH64; opts.arch_set = true; }
            else if (strstr(m, "x86_64") || strstr(m, "elf_x86_64")) { opts.arch = CM_ARCH_X86_64; opts.arch_set = true; }
            else { fprintf(stderr, "cmld: unknown -m '%s'\n", m); return 2; }
        } else if (strcmp(a, "-static") == 0 || strcmp(a, "-Bstatic") == 0) {
            static_link = true;
        } else if (strcmp(a, "-shared") == 0) {
            opts.shared = true;
        } else if (strcmp(a, "-pie") == 0 || strcmp(a, "--pie") == 0) {
            opts.pie = true;
        } else if (strcmp(a, "-no-pie") == 0 || strcmp(a, "--no-pie") == 0 ||
                   strcmp(a, "-nopie") == 0) {
            opts.no_pie = true;
        } else if ((strcmp(a, "-soname") == 0 || strcmp(a, "-h") == 0) && i + 1 < argc) {
            opts.soname = argv[++i];
        } else if (strncmp(a, "-soname=", 8) == 0) {
            opts.soname = a + 8;
        } else if (strcmp(a, "--dynamic-linker") == 0 && i + 1 < argc) {
            opts.dynamic_linker = argv[++i];
        } else if (strncmp(a, "--dynamic-linker=", 17) == 0) {
            opts.dynamic_linker = a + 17;
        } else if (strcmp(a, "--whole-archive") == 0) {
            whole = true;
        } else if (strcmp(a, "--no-whole-archive") == 0) {
            whole = false;
        } else if (strcmp(a, "--allow-multiple-definition") == 0) {
            opts.allow_multiple_def = true;
        } else if (strcmp(a, "-z") == 0 && i + 1 < argc) {
            const char *z = argv[++i];
            if (strcmp(z, "muldefs") == 0) opts.allow_multiple_def = true;
            else if (strcmp(z, "now") == 0) opts.bind_now = true;
            /* other -z keywords accepted as no-ops in this slice */
        } else if (strcmp(a, "-flto") == 0 || strcmp(a, "--lto") == 0) {
            /* LTO is auto-detected from .cmir inputs; this just keeps the
               default merged -O level. Accepted for driver/build symmetry. */
        } else if (strncmp(a, "-flto=", 6) == 0) {
            unsigned long v = strtoul(a + 6, nullptr, 10);
            opts.lto_opt_level = (uint8_t)(v > 3 ? 3 : v);
        } else if (strcmp(a, "-fno-lto") == 0) {
            /* no-op: detection is driven by the .cmir section, not this flag */
        } else if (strcmp(a, "--gc-sections") == 0) {
            opts.gc_sections = true;
        } else if (strcmp(a, "--no-gc-sections") == 0) {
            opts.gc_sections = false;
        } else if (strcmp(a, "-Ttext") == 0 && i + 1 < argc) {
            opts.image_base = parse_u64(argv[++i]);
        } else if (strcmp(a, "--image-base") == 0 && i + 1 < argc) {
            opts.image_base = parse_u64(argv[++i]);
        } else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            usage(stdout); return 0;
        } else if (strcmp(a, "--version") == 0) {
            fputs("cmld (cm toolchain) 0\n", stdout); return 0;
        } else if (a[0] == '-' && a[1] != '\0') {
            // Accept-and-ignore benign linker flags the driver may pass through.
            if (strcmp(a, "--eh-frame-hdr") == 0 || strcmp(a, "-nostdlib") == 0 ||
                strncmp(a, "--hash-style", 12) == 0 || strcmp(a, "--build-id") == 0)
                continue;
            fprintf(stderr, "cmld: unknown option '%s'\n", a);
            return 2;
        } else {
            pending_input pi = { a, whole }; cm_vec_push_value(&pend, &pi);
        }
    }

    if (!opts.output_path) { fprintf(stderr, "cmld: no -o output\n"); usage(stderr); return 2; }
    if (pend.len == 0) { fprintf(stderr, "cmld: no input files\n"); return 2; }

    // Flatten the pending inputs into the path array. whole-archive is a global
    // flag in this slice (mixed per-input whole-archive is a later refinement);
    // if any input requested it, enable it.
    for (size_t i = 0; i < pend.len; i++) {
        pending_input *pi = (pending_input *)cm_vec_at(&pend, i);
        if (pi->whole) opts.whole_archive = true;
        cm_vec_push_value(&inputs, &pi->path);
    }
    opts.inputs = (const char **)inputs.data;
    opts.n_inputs = inputs.len;

    cm_status st = cm_ld_link(&opts);
    cm_arena_destroy(arena);
    return st == CM_OK ? 0 : 1;
}
