// cmcpp_main.c — the standalone cmcpp preprocessor driver (docs/04 §4.11).
//
// A thin CLI over the shared preprocessor driver (cm_cppdrv): it parses options,
// wires the diag engine + search paths, runs the driver, and renders the result
// (-E text, -dM/-dD macro dump). The reusable pipeline lives in cm_cppdrv.c so
// cmcpp and the M2 parse driver (cmparse) share one preprocessor.
//
// All output bytes go through cm_textout/cm_bytesink (no host printf), so the
// result is byte-stable (docs/02 §7, docs/13 §00-OQ4). No global mutable state.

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
#include "cm_vector.h"
#include "cm_interner.h"
#include "cm_bytesink.h"
#include "cm_textout.h"
#include "cm_io.h"

#include "cm_loc.h"
#include "cm_source.h"
#include "cm_diag.h"
#include "cm_diag_engine.h"
#include "cm_diag_render.h"

#include "cm_lex.h"
#include "cm_ppout.h"
#include "cm_cppdrv.h"

typedef struct {
    const char *input;
    const char *output;
    bool        dM, dD, E;
    bool        line_markers;
} cm_opts;

static void usage(FILE *f) {
    fputs("cmcpp — cm C preprocessor (docs/04 §4)\n"
          "usage: cmcpp [options] file\n"
          "  -E                preprocess to stdout (default)\n"
          "  -dM               dump the macro table (sorted) instead of text\n"
          "  -dD               like -E but also emit #define lines\n"
          "  -D NAME[=val]     define a macro\n"
          "  -U NAME           undefine a macro\n"
          "  -I dir            add an angle/user include dir\n"
          "  -iquote dir       add a quote include dir\n"
          "  -isystem dir      add a system include dir\n"
          "  -nostdinc         do not add built-in system dirs\n"
          "  -std=<c89|c99|c11|c17|c23|gnu*>  select the language standard\n"
          "  -finput-charset=utf-8   (utf-8 only; else error)\n"
          "  -pedantic / -pedantic-errors\n"
          "  -fdollars-in-identifiers / -ftrigraphs\n"
          "  -P                suppress line markers\n"
          "  -o file           write output to file (default stdout)\n",
          f);
}

int main(int argc, char **argv) {
    cm_arena *arena = cm_arena_create(0);
    if (!arena) { fprintf(stderr, "cmcpp: out of memory\n"); return 1; }
    cm_interner *in = cm_interner_create(arena);

    cm_langopts lo = cm_langopts_default();
    cm_opts opts = { .E = true, .line_markers = true };

    cm_vec defines;  cm_vec_init(&defines, sizeof(char *), arena);
    cm_vec undefs;   cm_vec_init(&undefs, sizeof(char *), arena);

    bool nostdinc = false;
    typedef struct { cm_incdir_class cls; const char *path; bool sys; } incadd;
    cm_vec incadds; cm_vec_init(&incadds, sizeof(incadd), arena);

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-E") == 0) { opts.E = true; }
        else if (strcmp(a, "-dM") == 0) { opts.dM = true; }
        else if (strcmp(a, "-dD") == 0) { opts.dD = true; }
        else if (strcmp(a, "-P") == 0) { opts.line_markers = false; }
        else if (strcmp(a, "-nostdinc") == 0) { nostdinc = true; }
        else if (strcmp(a, "-pedantic") == 0) { lo.pedantic = true; }
        else if (strcmp(a, "-pedantic-errors") == 0) {
            lo.pedantic = true; lo.pedantic_errors = true;
        }
        else if (strcmp(a, "-fdollars-in-identifiers") == 0) { lo.dollar_in_ident = true; }
        else if (strcmp(a, "-ftrigraphs") == 0 || strcmp(a, "-trigraphs") == 0) { lo.trigraphs = true; }
        else if (strcmp(a, "-o") == 0 && i + 1 < argc) { opts.output = argv[++i]; }
        else if (strncmp(a, "-o", 2) == 0 && a[2]) { opts.output = a + 2; }
        else if (strcmp(a, "-D") == 0 && i + 1 < argc) { char *s = argv[++i]; cm_vec_push_value(&defines, &s); }
        else if (strncmp(a, "-D", 2) == 0 && a[2]) { const char *s = a + 2; cm_vec_push_value(&defines, &s); }
        else if (strcmp(a, "-U") == 0 && i + 1 < argc) { char *s = argv[++i]; cm_vec_push_value(&undefs, &s); }
        else if (strncmp(a, "-U", 2) == 0 && a[2]) { const char *s = a + 2; cm_vec_push_value(&undefs, &s); }
        else if (strcmp(a, "-I") == 0 && i + 1 < argc) { incadd ia = { CM_INCDIR_ANGLE, argv[++i], false }; cm_vec_push_value(&incadds, &ia); }
        else if (strncmp(a, "-I", 2) == 0 && a[2]) { incadd ia = { CM_INCDIR_ANGLE, a + 2, false }; cm_vec_push_value(&incadds, &ia); }
        else if (strcmp(a, "-iquote") == 0 && i + 1 < argc) { incadd ia = { CM_INCDIR_QUOTE, argv[++i], false }; cm_vec_push_value(&incadds, &ia); }
        else if (strcmp(a, "-isystem") == 0 && i + 1 < argc) { incadd ia = { CM_INCDIR_SYSTEM, argv[++i], true }; cm_vec_push_value(&incadds, &ia); }
        else if (strncmp(a, "-std=", 5) == 0) {
            const char *s = a + 5;
            bool gnu = (strncmp(s, "gnu", 3) == 0);
            const char *num = gnu ? s + 3 : (s[0] == 'c' ? s + 1 : s);
            lo.gnu = gnu;
            if      (strcmp(num, "89") == 0 || strcmp(num, "90") == 0) lo.std = CM_STD_C89;
            else if (strcmp(num, "99") == 0) lo.std = CM_STD_C99;
            else if (strcmp(num, "11") == 0) lo.std = CM_STD_C11;
            else if (strcmp(num, "17") == 0 || strcmp(num, "18") == 0) lo.std = CM_STD_C17;
            else if (strcmp(num, "23") == 0 || strcmp(num, "2x") == 0) lo.std = CM_STD_C23;
            else { fprintf(stderr, "cmcpp: unknown -std=%s\n", s); return 2; }
        }
        else if (strncmp(a, "-finput-charset=", 16) == 0) {
            const char *cs = a + 16;
            if (strcmp(cs, "utf-8") != 0 && strcmp(cs, "UTF-8") != 0) {
                fprintf(stderr, "cmcpp: error: -finput-charset only supports utf-8 (got '%s')\n", cs);
                return 1;
            }
        }
        else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) { usage(stdout); return 0; }
        else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "cmcpp: unknown option '%s'\n", a);
            return 2;
        }
        else { opts.input = a; }
    }

    if (!opts.input) { fprintf(stderr, "cmcpp: no input file\n"); usage(stderr); return 2; }

    if (lo.std == CM_STD_C89 && !lo.gnu) lo.digraphs = false;

    cm_cppdrv d;
    cm_cppdrv_init(&d, arena, in, lo);

    // diag engine -> text sink on stderr (color never for determinism in tests).
    cm_text_sink tsink;
    cm_render_cfg rcfg = cm_render_cfg_default(2);
    rcfg.color = CM_COLOR_NEVER;
    if (cm_text_sink_init(&tsink, arena, &d.sm, rcfg, 2) != CM_OK) {
        fprintf(stderr, "cmcpp: cannot init diagnostics\n"); return 1;
    }
    cm_diag_engine eng;
    cm_diag_engine_cfg ecfg = { .arena = arena, .srcmgr = &d.sm,
                                .sink = cm_text_sink_as_sink(&tsink),
                                .error_limit = CM_DIAG_DEFAULT_ERROR_LIMIT };
    cm_diag_policy_init(&ecfg.policy);
    if (lo.pedantic) cm_diag_policy_pedantic(&ecfg.policy, lo.pedantic_errors);
    if (cm_diag_engine_init(&eng, &ecfg) != CM_OK) {
        fprintf(stderr, "cmcpp: cannot init diag engine\n"); return 1;
    }
    d.dg = &eng;

    if (cm_search_paths_create(&d.sp, arena, in) != CM_OK) {
        fprintf(stderr, "cmcpp: cannot create search paths\n"); return 1;
    }
    CM_VEC_FOREACH(&incadds, incadd, ia) {
        cm_search_paths_add(d.sp, ia->cls, ia->path, strlen(ia->path), ia->sys);
    }
    (void)nostdinc;

    if (cm_cppdrv_setup(&d) != CM_OK) {
        fprintf(stderr, "cmcpp: cannot set up preprocessor\n"); return 1;
    }
    for (size_t i2 = 0; i2 < defines.len; i2++) {
        cm_cppdrv_define(&d, CM_VEC_AT(&defines, char *, i2));
    }
    for (size_t i2 = 0; i2 < undefs.len; i2++) {
        cm_cppdrv_undef(&d, CM_VEC_AT(&undefs, char *, i2));
    }

    if (cm_cppdrv_run(&d, opts.input) != CM_OK) {
        fprintf(stderr, "cmcpp: cannot open '%s'\n", opts.input);
        return 1;
    }

    cm_diag_engine_flush(&eng);

    // build the output bytes
    cm_bytes outbuf; cm_bytes_init(&outbuf, arena);
    if (opts.dM) {
        cm_cppdrv_dump_macros(&d, &outbuf);
    } else {
        cm_ppout_render_cfg pcfg = { .line_markers = opts.line_markers,
                                     .use_presumed = true };
        if (cm_ppout_render(d.out, &d.sm, pcfg, &outbuf) != CM_OK) {
            pcfg.line_markers = false;
            (void)cm_ppout_render(d.out, nullptr, pcfg, &outbuf);
        }
        if (opts.dD) {
            cm_bytes mb; cm_bytes_init(&mb, arena);
            cm_cppdrv_dump_macros(&d, &mb);
            cm_bytes_write(&mb, outbuf.data, outbuf.len);
            outbuf = mb;
        }
    }

    if (opts.output) {
        if (cm_write_file_atomic(opts.output, outbuf.data, outbuf.len) != CM_OK) {
            fprintf(stderr, "cmcpp: cannot write '%s'\n", opts.output);
            return 1;
        }
    } else {
        fwrite(outbuf.data, 1, outbuf.len, stdout);
    }

    bool failed = d.had_error || cm_diag_error_count(&eng) > 0 ||
                  cm_diag_has_fatal(&eng);
    return failed ? 1 : 0;
}
