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
// mkstemps() is a GNU/BSD extension (used by the driver for the temp object
// file): expose it from <stdlib.h> when building against glibc/musl.
#  ifndef _GNU_SOURCE
#    define _GNU_SOURCE 1
#  endif
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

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
#include "cm_wgroups.h"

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

// Backend seam: opaque-pointer boundary into lower -> verify -> -S / dump-cmir
// (cm_compile.c). This header pulls NO cm_type, so it is safe alongside
// cm_sema.h / cm_type.h in this TU.
#include "cm_compile.h"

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
typedef enum {
    CM_MODE_SYNTAX = 0,   // -fsyntax-only (cpp+parse+sema, diagnose only)
    CM_MODE_DUMP_AST,     // --dump-ast / --dump-ast=parse-only
    CM_MODE_DUMP_CMIR,    // --dump-cmir
    CM_MODE_ASM,          // -S : emit our .s text
    CM_MODE_OBJECT,       // -c : CMIR -> MC -> cm_obj -> ELF (integrated emitter)
    CM_MODE_EXE,          // default with codegen target: .s -> .o -> static ELF
} cm_run_mode;

typedef struct {
    const char       *input;
    const char       *output;
    bool              dump_parse_only;   // --dump-ast=parse-only: skip sema
    bool              show_locs;
    cm_run_mode       mode;
    cm_compile_target target;
    bool              target_set;
    cm_compile_optlevel optlevel;     // -O level (default O0)
    bool              verify_each;    // -fverify-each (verify between passes)
    cm_compile_objfmt objfmt;         // -fmt / target-implied object container
    bool              objfmt_set;     // explicit -fmt overrides target default
    bool              debug;          // -g : emit DWARF debug info (M8e)
    bool              lto;            // -flto : embed serialized CMIR (M8f)
    uint32_t          sanitize;       // -fsanitize=... check bits (CM_SAN_*)
} cm_opts;

static void usage(FILE *f) {
    fputs("cmcc — cm C compiler (docs/04 §6 + §8, docs/12 M4)\n"
          "usage: cmcc [options] file\n"
          "  -fsyntax-only     cpp + parse + SEMA; diagnose only, no output\n"
          "  --dump-ast        run sema, then emit the typed AST (with convs)\n"
          "  --dump-ast=parse-only  emit the parse-only AST (no sema)\n"
          "  --dump-ast-locs   --dump-ast with source-loc annotations\n"
          "  --dump-cmir       lower to CMIR, verify, print CMIR text\n"
          "  -S                emit our -S assembly text for the target\n"
          "  -c                compile to a relocatable ELF object (cm emitter)\n"
          "  (default w/ codegen) link a static ELF executable (cmas + cmld)\n"
          "  -target T-linux   T in {x86_64, aarch64} (default x86_64)\n"
          "  -fmt F            object container F in {elf, macho, coff, cmo}\n"
          "  (an -target *-apple-* triple implies -fmt macho;\n"
          "   a *-windows-* triple implies -fmt coff)\n"
          "  -D NAME[=val] / -U NAME / -I dir / -iquote dir / -isystem dir\n"
          "  -std=<c89|c99|c11|c17|c23|gnu*>\n"
          "  -pedantic / -pedantic-errors\n"
          "  -O0/-O1/-O2/-O3/-Os/-Oz/-Ofast  optimization level (docs/06 §9)\n"
          "  -f<assume> / -fno-<assume>      UB-assumption override (§9.1)\n"
          "  -ffast-math / -fno-fast-math    aggressive math assumptions\n"
          "  -fverify-each     run the CMIR verifier between every opt pass\n"
          "  -fsanitize=undefined   insert UBSan runtime checks (per-check names\n"
          "                    too: signed-integer-overflow, divide, shift, null,\n"
          "                    alignment, bounds, unreachable, vla-bound, bool)\n"
          "  -fsanitize-trap   abort on the first sanitizer report (vs recover)\n"
          "  -o file           write output to file (default stdout for text)\n",
          f);
}

// ---------------------------------------------------------------------------
// Toolchain glue (M6): the -c fast path is the integrated object emitter
// (CMIR -> MC -> cm_obj -> ELF); the executable path assembles crt0 with OUR
// cmas and statically links with OUR cmld. NO system as/ld/clang/ld.lld is ever
// invoked for the cm object/link path. Tool paths are overridable via env
// (CM_AS/CM_LD) so the build/CI can point at a specific cm-tool build.
// ---------------------------------------------------------------------------
static const char *env_or(const char *name, const char *dflt) {
    const char *v = getenv(name);
    return (v && v[0]) ? v : dflt;
}

// Run a command (already a full shell command string). Returns its exit status,
// or -1 if it could not be launched. Diagnostic on failure goes to stderr (this
// is build glue, not compiler output, so plain stderr is acceptable here).
static int run_shell(const char *cmd) {
    int rc = system(cmd);
    if (rc == -1) return -1;
#if defined(WIFEXITED)
    if (WIFEXITED(rc)) return WEXITSTATUS(rc);
    return 1;
#else
    return rc;
#endif
}

// Map a -W<name> spelling to a canonical warning-group id, or 0 if unknown.
static uint32_t wgroup_from_name(const char *n) {
    struct { const char *name; uint32_t g; } map[] = {
        { "unused-variable",            CM_WG_UNUSED_VARIABLE },
        { "unused-function",            CM_WG_UNUSED_FUNCTION },
        { "unused-parameter",           CM_WG_UNUSED_PARAMETER },
        { "implicit-int",               CM_WG_IMPLICIT_INT },
        { "implicit-function-declaration", CM_WG_IMPLICIT_FUNCTION },
        { "implicit",                   CM_WG_IMPLICIT_FUNCTION },
        { "sign-compare",               CM_WG_SIGN_COMPARE },
        { "return-type",                CM_WG_RETURN_TYPE },
        { "uninitialized",              CM_WG_UNINITIALIZED },
        { "parentheses",                CM_WG_PARENTHESES },
        { "switch",                     CM_WG_SWITCH },
        { "attributes",                 CM_WG_ATTRIBUTES },
    };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (strcmp(n, map[i].name) == 0) return map[i].g;
    return 0;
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
    cm_opts opts = { .mode = CM_MODE_SYNTAX, .target = CM_COMPILE_X86_64_LINUX };
    bool mode_explicit = false;

    cm_vec defines;  cm_vec_init(&defines, sizeof(char *), arena);
    cm_vec undefs;   cm_vec_init(&undefs, sizeof(char *), arena);
    typedef struct { cm_incdir_class cls; const char *path; bool sys; } incadd;
    cm_vec incadds; cm_vec_init(&incadds, sizeof(incadd), arena);
    cm_vec ub_ovs;  cm_vec_init(&ub_ovs, sizeof(cm_compile_ub_override), arena);

    // Warning-flag state, applied to the diag policy after engine init. -Wall and
    // -Wextra are bundles that enable a fixed set of groups; per-group -W<name> /
    // -Wno-<name> override afterward in command-line order (last wins).
    struct {
        bool w_all, w_extra, w_error_all, w_off;
        // per-group desired enable; 0 = unset, +1 enable, -1 disable.
        int8_t enable[CM_WG__COUNT];
        bool   werror[CM_WG__COUNT];
    } warn = {0};

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--dump-ast") == 0) { opts.mode = CM_MODE_DUMP_AST; mode_explicit = true; }
        else if (strcmp(a, "--dump-ast=parse-only") == 0) { opts.mode = CM_MODE_DUMP_AST; opts.dump_parse_only = true; mode_explicit = true; }
        else if (strcmp(a, "--dump-ast-locs") == 0) { opts.mode = CM_MODE_DUMP_AST; opts.show_locs = true; mode_explicit = true; }
        else if (strcmp(a, "--dump-cmir") == 0) { opts.mode = CM_MODE_DUMP_CMIR; mode_explicit = true; }
        else if (strcmp(a, "-S") == 0) { opts.mode = CM_MODE_ASM; mode_explicit = true; }
        else if (strcmp(a, "-c") == 0) { opts.mode = CM_MODE_OBJECT; mode_explicit = true; }
        else if (strcmp(a, "-fsyntax-only") == 0) { opts.mode = CM_MODE_SYNTAX; mode_explicit = true; }
        else if ((strcmp(a, "-target") == 0 && i + 1 < argc) ||
                 strncmp(a, "-target=", 8) == 0) {
            const char *t = (a[7] == '=') ? a + 8 : argv[++i];
            if (strncmp(t, "x86_64", 6) == 0 || strncmp(t, "x86-64", 6) == 0)
                opts.target = CM_COMPILE_X86_64_LINUX;
            else if (strncmp(t, "aarch64", 7) == 0 || strncmp(t, "arm64", 5) == 0)
                opts.target = CM_COMPILE_AARCH64_LINUX;
            else { fprintf(stderr, "cmcc: unknown -target '%s'\n", t); return 2; }
            opts.target_set = true;
            // Object container implied by the triple's vendor/OS (overridable by
            // an explicit -fmt). apple/darwin/macho -> Mach-O; else ELF.
            if (!opts.objfmt_set) {
                if (strstr(t, "apple") || strstr(t, "darwin") || strstr(t, "macho"))
                    opts.objfmt = CM_OBJFMT_MACHO;
                else if (strstr(t, "windows") || strstr(t, "win32") ||
                         strstr(t, "mingw") || strstr(t, "coff") ||
                         strstr(t, "msvc"))
                    opts.objfmt = CM_OBJFMT_COFF;
                else opts.objfmt = CM_OBJFMT_ELF;
            }
        }
        else if (strcmp(a, "-fmt") == 0 && i + 1 < argc) {
            const char *f = argv[++i];
            if (strcmp(f, "elf") == 0) opts.objfmt = CM_OBJFMT_ELF;
            else if (strcmp(f, "macho") == 0 || strcmp(f, "mach-o") == 0)
                opts.objfmt = CM_OBJFMT_MACHO;
            else if (strcmp(f, "coff") == 0 || strcmp(f, "pe") == 0)
                opts.objfmt = CM_OBJFMT_COFF;
            else if (strcmp(f, "cmo") == 0) opts.objfmt = CM_OBJFMT_CMO;
            else { fprintf(stderr, "cmcc: unknown -fmt '%s'\n", f); return 2; }
            opts.objfmt_set = true;
        }
        else if (strcmp(a, "-pedantic") == 0) { lo.pedantic = true; }
        else if (strcmp(a, "-pedantic-errors") == 0) { lo.pedantic = true; lo.pedantic_errors = true; }
        // -W* warning controls. Bundles (-Wall/-Wextra) plus per-group enable/
        // disable and -Werror, accumulated and applied to the policy after init.
        else if (strcmp(a, "-w") == 0) { warn.w_off = true; }
        else if (strcmp(a, "-Wall") == 0) { warn.w_all = true; }
        else if (strcmp(a, "-Wextra") == 0 || strcmp(a, "-W") == 0) { warn.w_extra = true; }
        else if (strcmp(a, "-Werror") == 0) { warn.w_error_all = true; }
        else if (strcmp(a, "-Wno-error") == 0) { warn.w_error_all = false; }
        else if (strncmp(a, "-Werror=", 8) == 0) {
            uint32_t g = wgroup_from_name(a + 8);
            if (g) warn.werror[g] = true;
        }
        else if (strncmp(a, "-Wno-error=", 11) == 0) {
            uint32_t g = wgroup_from_name(a + 11);
            if (g) warn.werror[g] = false;
        }
        else if (strncmp(a, "-Wno-", 5) == 0) {
            uint32_t g = wgroup_from_name(a + 5);
            if (g) warn.enable[g] = -1;   // unknown -Wno-<x>: silently accept
        }
        else if (strncmp(a, "-W", 2) == 0 && a[2]) {
            uint32_t g = wgroup_from_name(a + 2);
            if (g) warn.enable[g] = 1;    // unknown -W<x>: silently accept (gcc-ish)
        }
        // -O levels (docs/06 §9). -O == -O1; -O0 default.
        else if (strcmp(a, "-O0") == 0) { opts.optlevel = CM_COMPILE_O0; }
        else if (strcmp(a, "-O1") == 0 || strcmp(a, "-O") == 0) { opts.optlevel = CM_COMPILE_O1; }
        else if (strcmp(a, "-O2") == 0) { opts.optlevel = CM_COMPILE_O2; }
        else if (strcmp(a, "-O3") == 0) { opts.optlevel = CM_COMPILE_O3; }
        else if (strcmp(a, "-Os") == 0) { opts.optlevel = CM_COMPILE_OS; }
        else if (strcmp(a, "-Oz") == 0) { opts.optlevel = CM_COMPILE_OZ; }
        else if (strcmp(a, "-Ofast") == 0) { opts.optlevel = CM_COMPILE_OFAST; }
        // CI verify-between-passes (docs/06 §8). Hard-fail on malformed IR.
        else if (strcmp(a, "-g") == 0 || strcmp(a, "-g2") == 0 ||
                 strcmp(a, "-ggdb") == 0) { opts.debug = true; }
        else if (strcmp(a, "-g0") == 0) { opts.debug = false; }
        else if (strcmp(a, "-flto") == 0) { opts.lto = true; }
        else if (strcmp(a, "-fno-lto") == 0) { opts.lto = false; }
        else if (strcmp(a, "-fverify-each") == 0) { opts.verify_each = true; }
        else if (strcmp(a, "-fno-verify-each") == 0) { opts.verify_each = false; }
        // -ffast-math: shorthand for the aggressive math assumption group.
        else if (strcmp(a, "-ffast-math") == 0) {
            static const char *const keys[] = { "finite-math-only",
                "associative-math", "reciprocal-math", "no-signed-zeros" };
            for (size_t k = 0; k < sizeof keys / sizeof keys[0]; k++) {
                cm_compile_ub_override o = { keys[k], true };
                cm_vec_push_value(&ub_ovs, &o);
            }
            cm_compile_ub_override ot = { "trapping-math", false };
            cm_vec_push_value(&ub_ovs, &ot);
        }
        else if (strcmp(a, "-fno-fast-math") == 0) {
            static const char *const keys[] = { "finite-math-only",
                "associative-math", "reciprocal-math", "no-signed-zeros" };
            for (size_t k = 0; k < sizeof keys / sizeof keys[0]; k++) {
                cm_compile_ub_override o = { keys[k], false };
                cm_vec_push_value(&ub_ovs, &o);
            }
            cm_compile_ub_override ot = { "trapping-math", true };
            cm_vec_push_value(&ub_ovs, &ot);
        }
        // -fsanitize= / -fno-sanitize= : enable/disable UBSan check classes.
        // Handled before the generic -f catch-all so the names are not mistaken
        // for UB-assumption keys. Resolved to CM_SAN_* bits across the seam.
        else if (strncmp(a, "-fsanitize=", 11) == 0) {
            opts.sanitize = cm_compile_sanitize_apply(opts.sanitize, a + 11, true);
        }
        else if (strncmp(a, "-fno-sanitize=", 14) == 0) {
            opts.sanitize = cm_compile_sanitize_apply(opts.sanitize, a + 14, false);
        }
        // Trap/recover mode. -fsanitize-trap[=...] / -fno-sanitize-recover ==> abort
        // on the first report; -fsanitize-recover / -fno-sanitize-trap ==> continue.
        else if (strcmp(a, "-fsanitize-trap") == 0 ||
                 strncmp(a, "-fsanitize-trap=", 16) == 0 ||
                 strcmp(a, "-fno-sanitize-recover") == 0 ||
                 strncmp(a, "-fno-sanitize-recover=", 22) == 0) {
            opts.sanitize |= CM_SAN_TRAP_FLAG;
        }
        else if (strcmp(a, "-fno-sanitize-trap") == 0 ||
                 strcmp(a, "-fsanitize-recover") == 0 ||
                 strncmp(a, "-fsanitize-recover=", 19) == 0) {
            opts.sanitize &= ~CM_SAN_TRAP_FLAG;
        }
        // -fno-KEY / -fKEY UB-assumption overrides (resolved across the seam).
        else if (strncmp(a, "-fno-", 5) == 0 && a[5]) {
            cm_compile_ub_override o = { a + 5, false };
            cm_vec_push_value(&ub_ovs, &o);
        }
        else if (strncmp(a, "-f", 2) == 0 && a[2]) {
            cm_compile_ub_override o = { a + 2, true };
            cm_vec_push_value(&ub_ovs, &o);
        }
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

    // Default mode: if a -target was given but no explicit stage, build an exe.
    // Otherwise (pure frontend invocation) keep -fsyntax-only.
    if (!mode_explicit) opts.mode = opts.target_set ? CM_MODE_EXE : CM_MODE_SYNTAX;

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

    // Apply the accumulated -W flags. -Wall-class groups default OFF so they only
    // fire when requested (matching gcc, where most of these are -Wall-gated);
    // -Wall/-Wextra enable their bundles, then per-group -W/-Wno- override.
    {
        // groups in -Wall.
        static const uint32_t in_wall[] = {
            CM_WG_UNUSED_VARIABLE, CM_WG_UNUSED_FUNCTION, CM_WG_IMPLICIT_INT,
            CM_WG_IMPLICIT_FUNCTION, CM_WG_RETURN_TYPE, CM_WG_UNINITIALIZED,
            CM_WG_PARENTHESES, CM_WG_SWITCH, CM_WG_MISSING_RETURN,
        };
        // groups added by -Wextra (on top of -Wall).
        static const uint32_t in_wextra[] = {
            CM_WG_UNUSED_PARAMETER, CM_WG_SIGN_COMPARE,
        };
        // Default the bundle groups to disabled (so they require opt-in).
        for (size_t k = 0; k < sizeof in_wall / sizeof in_wall[0]; k++)
            cm_diag_policy_disable(&ecfg.policy, in_wall[k]);
        for (size_t k = 0; k < sizeof in_wextra / sizeof in_wextra[0]; k++)
            cm_diag_policy_disable(&ecfg.policy, in_wextra[k]);
        if (warn.w_all || warn.w_extra)
            for (size_t k = 0; k < sizeof in_wall / sizeof in_wall[0]; k++)
                cm_diag_policy_enable(&ecfg.policy, in_wall[k]);
        if (warn.w_extra)
            for (size_t k = 0; k < sizeof in_wextra / sizeof in_wextra[0]; k++)
                cm_diag_policy_enable(&ecfg.policy, in_wextra[k]);
        // Per-group explicit overrides (command-line last-wins captured as state).
        for (uint32_t g = 1; g < CM_WG__COUNT; g++) {
            if (warn.enable[g] > 0) cm_diag_policy_enable(&ecfg.policy, g);
            else if (warn.enable[g] < 0) cm_diag_policy_disable(&ecfg.policy, g);
            if (warn.werror[g]) cm_diag_policy_werror(&ecfg.policy, g);
        }
        if (warn.w_error_all) cm_diag_policy_werror_all(&ecfg.policy);
        if (warn.w_off) cm_diag_policy_w_off(&ecfg.policy);
    }
#ifdef CM_DBG_DIAG
    { cm_status st = cm_diag_engine_init(&eng, &ecfg);
      fprintf(stderr, "DBG arena=%p ecfg.arena=%p lim=%u st=%d\n",
              (void*)arena, (void*)ecfg.arena, ecfg.error_limit, (int)st);
      if (st != CM_OK) return 1; }
#else
    if (cm_diag_engine_init(&eng, &ecfg) != CM_OK) {
        fprintf(stderr, "cmcc: cannot init diag engine\n"); return 1;
    }
#endif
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
    // Target-architecture predefines. The driver hardcodes __x86_64__; correct
    // it for an aarch64 target so __aarch64__ (and __ARM_ARCH) gate the way the
    // kernel and GNU inline-asm sources expect (the predefine list itself stays
    // x86-by-default for back-compat with the existing gates).
    if (opts.target == CM_COMPILE_AARCH64_LINUX) {
        cm_cppdrv_undef(&d, "__x86_64__");
        cm_cppdrv_define(&d, "__aarch64__=1");
        cm_cppdrv_define(&d, "__ARM_ARCH=8");
        cm_cppdrv_define(&d, "__ARM_ARCH_8A__=1");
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
    cm_ast_ctx *ast_ctx = cm_parser_ast_ctx(p);
    bool run_sema = !(opts.mode == CM_MODE_DUMP_AST && opts.dump_parse_only);
    if (run_sema && tu && pstat == CM_OK) {
        cm_type_ctx *types = cm_ast_ctx_types(ast_ctx);
        cm_target_id sema_tid = (opts.target == CM_COMPILE_AARCH64_LINUX)
                                    ? CM_TARGET_ARM64_LINUX
                                    : CM_TARGET_X86_64_LINUX;
        cm_target_layout tgt;
        if (!cm_target_layout_init(&tgt, sema_tid)) {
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

    bool frontend_failed = d.had_error || pstat != CM_OK ||
                           cm_diag_error_count(&eng) > 0 || cm_diag_has_fatal(&eng);

    // ----- AST dump mode (frontend-only output) -----------------------------
    if (opts.mode == CM_MODE_DUMP_AST) {
        cm_bytes outbuf; cm_bytes_init(&outbuf, arena);
        cm_ast_dump_opts dopts = { .show_locs = opts.show_locs };
        const char *tgt_label = (opts.target == CM_COMPILE_AARCH64_LINUX)
                                    ? "aarch64-linux" : "x86_64-linux";
        cm_ast_dump(&outbuf, tu, in, std_label(&d.lo), tgt_label, &dopts);
        if (opts.output) {
            if (cm_write_file_atomic(opts.output, outbuf.data, outbuf.len) != CM_OK) {
                fprintf(stderr, "cmcc: cannot write '%s'\n", opts.output);
                return 1;
            }
        } else {
            fwrite(outbuf.data, 1, outbuf.len, stdout);
        }
        return frontend_failed ? 1 : 0;
    }

    if (opts.mode == CM_MODE_SYNTAX)
        return frontend_failed ? 1 : 0;

    // ----- Codegen modes: require a clean frontend --------------------------
    if (frontend_failed) return 1;
    if (!tu) { fprintf(stderr, "cmcc: no translation unit\n"); return 1; }

    // Stage selection (docs/12 M6): -c and executable now use the INTEGRATED
    // object emitter (CM_STAGE_OBJECT) — CMIR -> MC -> cm_obj -> ELF — instead of
    // emitting -S text for a scaffolding assembler. --dump-cmir and -S keep their
    // text stages. The crt0 and final static link are driven by OUR cmas / cmld.
    cm_compile_stage stage;
    if (opts.mode == CM_MODE_DUMP_CMIR)      stage = CM_STAGE_DUMP_CMIR;
    else if (opts.mode == CM_MODE_ASM)       stage = CM_STAGE_ASM;
    else                                     stage = CM_STAGE_OBJECT;  // -c / exe
    uint32_t ub_bits = cm_compile_resolve_ub(
        opts.optlevel,
        (const cm_compile_ub_override *)ub_ovs.data, ub_ovs.len);
    // comp_dir for DW_AT_comp_dir. Use $PWD (portable, available in cmlibc's
    // getenv) and fall back to "." — avoids a getcwd dependency the self-host
    // libc does not provide.
    const char *comp_dir = getenv("PWD");
    if (!comp_dir || !comp_dir[0]) comp_dir = ".";
    cm_compile_opts copts = { .target = opts.target, .stage = stage,
                              .verify_full = true,
                              .optlevel = opts.optlevel,
                              .ub_bits = ub_bits,
                              .verify_each = opts.verify_each,
                              .objfmt = opts.lto ? CM_OBJFMT_CMO : opts.objfmt,
                              .debug = opts.debug && stage == CM_STAGE_OBJECT,
                              .lto = opts.lto && stage == CM_STAGE_OBJECT,
                              .sanitize = opts.sanitize,
                              .srcmgr = &d.sm,
                              .debug_main_file = opts.input,
                              .debug_comp_dir = comp_dir,
                              .debug_producer = "cmcc (cm toolchain) -g" };
    cm_bytes cgbuf; cm_bytes_init(&cgbuf, arena);
    cm_status cst = cm_compile_tu(arena, ast_ctx, in, tu, &copts, &cgbuf, &eng);
    cm_diag_engine_flush(&eng);
    if (cst != CM_OK) {
        fprintf(stderr, "cmcc: codegen failed (%s)\n",
                cst == CM_ERR_VERIFY ? "IR verification" : "lowering");
        return 1;
    }

    // --dump-cmir / -S : write the text and stop.
    if (opts.mode == CM_MODE_DUMP_CMIR || opts.mode == CM_MODE_ASM) {
        if (opts.output) {
            if (cm_write_file_atomic(opts.output, cgbuf.data, cgbuf.len) != CM_OK) {
                fprintf(stderr, "cmcc: cannot write '%s'\n", opts.output);
                return 1;
            }
        } else {
            fwrite(cgbuf.data, 1, cgbuf.len, stdout);
        }
        return 0;
    }

    // ----- -c / executable: drive OUR cmas + cmld (no scaffolding) ----------
    // cgbuf now holds the relocatable ELF object produced by the integrated
    // emitter (CM_STAGE_OBJECT). For -c we write it directly. For an executable
    // we assemble crt0 with OUR cmas and statically link with OUR cmld.
    const char *as_tool = env_or("CM_AS", "out/cmas");
    const char *ld_tool = env_or("CM_LD", "out/cmld");
    const char *as_arch = (opts.target == CM_COMPILE_AARCH64_LINUX) ? "aarch64" : "x86_64";

    // Object path: -o if given (for -c), else a temp for the exe link input.
    char o_tmp[] = "/tmp/cmccXXXXXX.o";
    const char *o_path;
    if (opts.mode == CM_MODE_OBJECT && opts.output) {
        o_path = opts.output;
    } else {
        int ofd = mkstemps(o_tmp, 2);
        if (ofd < 0) { fprintf(stderr, "cmcc: cannot make temp .o\n"); return 1; }
        close(ofd);
        o_path = o_tmp;
    }
    if (cm_write_file_atomic(o_path, cgbuf.data, cgbuf.len) != CM_OK) {
        fprintf(stderr, "cmcc: cannot write object '%s'\n", o_path);
        return 1;
    }

    if (opts.mode == CM_MODE_OBJECT) return 0;

    // Executable: assemble crt0 with cmas, then static-link with cmld.
    const char *rtdir = env_or("CM_RT_DIR", "src/rt");
    const char *crt0_s = (opts.target == CM_COMPILE_AARCH64_LINUX)
                             ? "crt0_aarch64.s" : "crt0_x86_64.s";
    char crt0_o[] = "/tmp/cmccrt0XXXXXX.o";
    int cfd = mkstemps(crt0_o, 2);
    if (cfd < 0) { fprintf(stderr, "cmcc: cannot make temp crt0.o\n"); return 1; }
    close(cfd);
    {
        char cmd[2048];
        snprintf(cmd, sizeof cmd, "'%s' -target %s '%s/%s' -o '%s'",
                 as_tool, as_arch, rtdir, crt0_s, crt0_o);
        int rc = run_shell(cmd);
        if (rc != 0) { fprintf(stderr, "cmcc: crt0 assemble failed (%d)\n", rc); return 1; }
    }
    {
        const char *exe = opts.output ? opts.output : "a.out";
        char cmd[2048];
        snprintf(cmd, sizeof cmd, "'%s' -static -e _start -o '%s' '%s' '%s'",
                 ld_tool, exe, crt0_o, o_path);
        int rc = run_shell(cmd);
        if (rc != 0) { fprintf(stderr, "cmcc: link failed (%d)\n", rc); return 1; }
    }
    return 0;
}
