// cmcc_main.c — the cm C frontend driver (docs/04 §6 + §8, docs/12 M3 gate).
//
// Pipeline: cm_cppdrv (preprocess to a pp-token buffer) -> phase-7a converter
// (pp-token -> cm_token) -> cm_parser (full C23 + GNU grammar -> AST) ->
// cm_sema_run (M3 verified typed AST: fills types, inserts CM_AST_IMPLICIT_CONV,
// checks Constraints, evaluates constant expressions, checks initializers).
//
// Modes:
//   -fsyntax-only : run cpp -> parse -> SEMA; report pass/fail with diagnostics.
//   --dump-ast    : run sema then dump the FILLED typed AST (with inserted convs).
//   --dump-ast=parse-only : dump the parse-only AST (no sema; matches M2 goldens).
//
// out/cmparse remains the parse-only M2 conformance driver; this is the proper
// frontend. All output goes through cm_textout/cm_bytesink; no global mutable
// state (docs/02 §7, docs/13 §00-OQ4).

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

#include "cm_pptok.h"
#include "cm_token.h"
#include "cm_ast.h"
#include "cm_parser.h"
#include "cm_ast_dump.h"

#include "cm_target_layout.h"
#include "cm_type.h"
#include "cm_sema.h"

// ---------------------------------------------------------------------------
// pp-token source: replay the cm_ppout buffer one token at a time.
// ---------------------------------------------------------------------------
typedef struct {
    const cm_ppout *po;
    size_t          idx;
    size_t          count;
} cm_pp_replay;

static cm_pptok pp_replay_next(void *ctx) {
    cm_pp_replay *r = ctx;
    if (r->idx >= r->count) return (cm_pptok){ .kind = CM_PPTOK_EOF };
    return *cm_ppout_at(r->po, r->idx++);
}

static cm_token tok_from_converter(void *ctx) {
    return cm_token_next((cm_token_converter *)ctx);
}

// ---------------------------------------------------------------------------
// CLI.
// ---------------------------------------------------------------------------
typedef struct {
    const char *input;
    const char *output;
    bool        dump_ast;
    bool        dump_parse_only;   // --dump-ast=parse-only: skip sema
    bool        fsyntax_only;
    bool        show_locs;
} cm_opts;

static void usage(FILE *f) {
    fputs("cmcc — cm C frontend (docs/04 §6 + §8)\n"
          "usage: cmcc [options] file\n"
          "  -fsyntax-only     cpp + parse + SEMA; diagnose only, no output\n"
          "  --dump-ast        run sema, then emit the typed AST (with convs)\n"
          "  --dump-ast=parse-only  emit the parse-only AST (no sema)\n"
          "  --dump-ast-locs   --dump-ast with source-loc annotations\n"
          "  -D NAME[=val] / -U NAME / -I dir / -iquote dir / -isystem dir\n"
          "  -std=<c89|c99|c11|c17|c23|gnu*>\n"
          "  -pedantic / -pedantic-errors\n"
          "  -o file           write the dump to file (default stdout)\n",
          f);
}

static const char *std_label(const cm_langopts *lo) {
    switch (lo->std) {
        case CM_STD_C89: return lo->gnu ? "gnu89" : "c89";
        case CM_STD_C99: return lo->gnu ? "gnu99" : "c99";
        case CM_STD_C11: return lo->gnu ? "gnu11" : "c11";
        case CM_STD_C17: return lo->gnu ? "gnu17" : "c17";
        case CM_STD_C23: return lo->gnu ? "gnu23" : "c23";
    }
    return "?";
}

int main(int argc, char **argv) {
    cm_arena *arena = cm_arena_create(0);
    if (!arena) { fprintf(stderr, "cmcc: out of memory\n"); return 1; }
    cm_interner *in = cm_interner_create(arena);

    cm_langopts lo = cm_langopts_default();
    cm_opts opts = { .fsyntax_only = false, .dump_ast = false };

    cm_vec defines;  cm_vec_init(&defines, sizeof(char *), arena);
    cm_vec undefs;   cm_vec_init(&undefs, sizeof(char *), arena);
    typedef struct { cm_incdir_class cls; const char *path; bool sys; } incadd;
    cm_vec incadds; cm_vec_init(&incadds, sizeof(incadd), arena);

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--dump-ast") == 0) { opts.dump_ast = true; opts.fsyntax_only = false; }
        else if (strcmp(a, "--dump-ast=parse-only") == 0) { opts.dump_ast = true; opts.dump_parse_only = true; opts.fsyntax_only = false; }
        else if (strcmp(a, "--dump-ast-locs") == 0) { opts.dump_ast = true; opts.show_locs = true; opts.fsyntax_only = false; }
        else if (strcmp(a, "-fsyntax-only") == 0) { opts.fsyntax_only = true; opts.dump_ast = false; }
        else if (strcmp(a, "-pedantic") == 0) { lo.pedantic = true; }
        else if (strcmp(a, "-pedantic-errors") == 0) { lo.pedantic = true; lo.pedantic_errors = true; }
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
            else { fprintf(stderr, "cmcc: unknown -std=%s\n", s); return 2; }
        }
        else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) { usage(stdout); return 0; }
        else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "cmcc: unknown option '%s'\n", a);
            return 2;
        }
        else { opts.input = a; }
    }

    // Default mode when nothing requested: -fsyntax-only.
    if (!opts.dump_ast && !opts.fsyntax_only) opts.fsyntax_only = true;

    if (!opts.input) { fprintf(stderr, "cmcc: no input file\n"); usage(stderr); return 2; }
    if (lo.std == CM_STD_C89 && !lo.gnu) lo.digraphs = false;

    cm_cppdrv d;
    cm_cppdrv_init(&d, arena, in, lo);

    cm_text_sink tsink;
    cm_render_cfg rcfg = cm_render_cfg_default(2);
    rcfg.color = CM_COLOR_NEVER;
    if (cm_text_sink_init(&tsink, arena, &d.sm, rcfg, 2) != CM_OK) {
        fprintf(stderr, "cmcc: cannot init diagnostics\n"); return 1;
    }
    cm_diag_engine eng;
    cm_diag_engine_cfg ecfg = { .arena = arena, .srcmgr = &d.sm,
                                .sink = cm_text_sink_as_sink(&tsink),
                                .error_limit = CM_DIAG_DEFAULT_ERROR_LIMIT };
    cm_diag_policy_init(&ecfg.policy);
    if (lo.pedantic) cm_diag_policy_pedantic(&ecfg.policy, lo.pedantic_errors);
    if (cm_diag_engine_init(&eng, &ecfg) != CM_OK) {
        fprintf(stderr, "cmcc: cannot init diag engine\n"); return 1;
    }
    d.dg = &eng;

    if (cm_search_paths_create(&d.sp, arena, in) != CM_OK) {
        fprintf(stderr, "cmcc: cannot create search paths\n"); return 1;
    }
    CM_VEC_FOREACH(&incadds, incadd, ia) {
        cm_search_paths_add(d.sp, ia->cls, ia->path, strlen(ia->path), ia->sys);
    }

    if (cm_cppdrv_setup(&d) != CM_OK) {
        fprintf(stderr, "cmcc: cannot set up preprocessor\n"); return 1;
    }
    for (size_t i2 = 0; i2 < defines.len; i2++)
        cm_cppdrv_define(&d, CM_VEC_AT(&defines, char *, i2));
    for (size_t i2 = 0; i2 < undefs.len; i2++)
        cm_cppdrv_undef(&d, CM_VEC_AT(&undefs, char *, i2));

    if (cm_cppdrv_run(&d, opts.input) != CM_OK) {
        fprintf(stderr, "cmcc: cannot open '%s'\n", opts.input);
        return 1;
    }

    cm_pp_replay replay = { .po = d.out, .idx = 0,
                            .count = cm_ppout_count(d.out) };
    cm_token_converter *cv = nullptr;
    if (cm_token_converter_create(&cv, arena, &d.lo, in, &eng,
                                  pp_replay_next, &replay) != CM_OK) {
        fprintf(stderr, "cmcc: cannot create token converter\n"); return 1;
    }

    cm_parser *p = nullptr;
    cm_token_next_source psrc = { .next = tok_from_converter, .ctx = cv };
    if (cm_parse_create(&p, arena, &d.lo, in, &eng, psrc) != CM_OK) {
        fprintf(stderr, "cmcc: cannot create parser\n"); return 1;
    }

    cm_ast_node *tu = nullptr;
    cm_status pstat = cm_parse_translation_unit(p, &tu);

    // SEMA pass (unless parse-only dump). Reuse the parser's cm_type_ctx so the
    // canonical-type interning is shared between parse and sema.
    bool run_sema = !(opts.dump_ast && opts.dump_parse_only);
    if (run_sema && tu && pstat == CM_OK) {
        cm_type_ctx *types = cm_ast_ctx_types(cm_parser_ast_ctx(p));
        cm_target_layout tgt;
        if (!cm_target_layout_init(&tgt, cm_target_default())) {
            fprintf(stderr, "cmcc: cannot init target layout\n"); return 1;
        }
        cm_sema *sema = nullptr;
        if (cm_sema_create(&sema, arena, in, types, &d.lo, &tgt, &eng) != CM_OK) {
            fprintf(stderr, "cmcc: cannot create sema\n"); return 1;
        }
        (void)cm_sema_run(sema, tu);
        cm_sema_destroy(sema);
    }

    cm_diag_engine_flush(&eng);

    if (opts.dump_ast) {
        cm_bytes outbuf; cm_bytes_init(&outbuf, arena);
        cm_ast_dump_opts dopts = { .show_locs = opts.show_locs };
        cm_ast_dump(&outbuf, tu, in, std_label(&d.lo), "x86_64-linux", &dopts);
        if (opts.output) {
            if (cm_write_file_atomic(opts.output, outbuf.data, outbuf.len) != CM_OK) {
                fprintf(stderr, "cmcc: cannot write '%s'\n", opts.output);
                return 1;
            }
        } else {
            fwrite(outbuf.data, 1, outbuf.len, stdout);
        }
    }

    bool failed = d.had_error || pstat != CM_OK ||
                  cm_diag_error_count(&eng) > 0 || cm_diag_has_fatal(&eng);
    return failed ? 1 : 0;
}
