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
    CM_MODE_PREPROCESS,   // -E : preprocess to stdout / -o
} cm_run_mode;

// Input-file classification (gcc-style driver: dispatch on extension).
typedef enum {
    CM_IN_C = 0,   // .c   : preprocess + compile
    CM_IN_ASM,     // .s   : assemble (cmas), no preprocess
    CM_IN_ASM_CPP, // .S   : preprocess then assemble
    CM_IN_OBJECT,  // .o   : link input
    CM_IN_ARCHIVE, // .a   : link input
    CM_IN_OTHER,   // unrecognized: pass to link
} cm_in_kind;

typedef struct {
    const char *path;
    cm_in_kind  kind;
} cm_input;

// -M dependency-generation request (kbuild .d fragments).
typedef struct {
    bool        enabled;     // any of -M/-MM/-MD/-MMD seen
    bool        to_file;     // -MD/-MMD: write .d alongside, keep compiling
    bool        system_too;  // -M/-MD include system headers; -MM/-MMD skip them
    bool        phony;       // -MP: emit phony targets for headers
    const char *mf;          // -MF <file>: explicit dep-file path
    const char *target;      // -MT/-MQ: explicit target name (else derived)
} cm_depgen;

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
    // --- driver/link state (multi-input, gcc-compatible link flow) -----------
    bool              nostdlib;        // -nostdlib  : no crt0, no default libc
    bool              nostartfiles;    // -nostartfiles : no crt0 (keep libc)
    bool              shared;          // -shared
    bool              pie;             // -pie
    bool              static_link;     // -static (default for our exe link)
    bool              pic;             // -fPIC/-fPIE seen
    const char       *entry;           // -e <sym>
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
        { "compare-distinct-pointer-types", CM_WG_COMPARE_DISTINCT_POINTER_TYPES },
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

typedef struct { cm_incdir_class cls; const char *path; bool sys; } cm_incadd;

// Warning-flag state, applied to the diag policy after engine init. -Wall and
// -Wextra are bundles that enable a fixed set of groups; per-group -W<name> /
// -Wno-<name> override afterward in command-line order (last wins).
typedef struct {
    bool w_all, w_extra, w_error_all, w_off;
    // per-group desired enable; 0 = unset, +1 enable, -1 disable.
    int8_t enable[CM_WG__COUNT];
    bool   werror[CM_WG__COUNT];
} cm_warnstate;

// Everything a single-file compile needs, captured once from argv. compile_one()
// reads it read-only so each input gets an identical, independent compilation.
typedef struct {
    cm_langopts        lo;
    cm_opts            opts;
    cm_warnstate       warn;
    const cm_vec      *defines;   // char *
    const cm_vec      *undefs;    // char *
    const cm_vec      *incadds;   // cm_incadd
    const cm_vec      *ub_ovs;    // cm_compile_ub_override
    const cm_depgen   *dep;
} cm_job;

// Compile (or preprocess) ONE input file. `input` is the source path; `out_path`
// is where to write the object/asm/text (nullptr -> stdout for text modes, or a
// derived .o for -c). `run_mode` is the effective mode for THIS file. For the
// default exe flow the caller passes CM_MODE_OBJECT + a temp .o and links later.
// Returns 0 on success, non-zero on error. Self-contained (fresh arena/interner)
// so multi-file compiles cannot bleed state — and a single -c invocation is
// byte-identical to the historical one-file path.
static int compile_one(const cm_job *job, const char *input,
                       const char *out_path, cm_run_mode run_mode);

// ---------------------------------------------------------------------------
// Dependency-file (.d) generation (-M family). Collects the primary input plus
// every header the preprocessor loaded (system headers filtered for -MM/-MMD),
// sorted+deduped for determinism, and writes a makefile fragment
// "target.o: foo.c foo.h ...". -MP appends phony header targets.
// ---------------------------------------------------------------------------
static int cmp_cstr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void emit_dep_escaped(cm_bytes *b, const char *s) {
    for (const char *p = s; *p; p++) {
        if (*p == ' ' || *p == '\t' || *p == '#' || *p == '$' || *p == ':')
            cm_bytes_write(b, (const uint8_t *)"\\", 1);
        if (*p == '$') cm_bytes_write(b, (const uint8_t *)"$", 1);
        cm_bytes_write(b, (const uint8_t *)p, 1);
    }
}

// Build a makefile-fragment dep list from the preprocessor's loaded-file set
// (primary + headers). Filters system headers for -MM/-MMD, sorts+dedups for
// determinism, emits "target: dep dep ...", and (with -MP) phony header targets.
static void build_dep_bytes(cm_bytes *db, cm_arena *arena, cm_interner *in,
                            const cm_vec *files, const cm_depgen *dep,
                            const char *target) {
    cm_vec deps; cm_vec_init(&deps, sizeof(char *), arena);
    // The primary source is the first real file the preprocessor opened; capture
    // it BEFORE sorting so -MP can skip exactly it (gcc emits phony targets for
    // every prerequisite EXCEPT the main source, regardless of sort position).
    const char *primary = nullptr;
    CM_VEC_FOREACH(files, cm_cppdrv_file, f) {
        if (!dep->system_too && f->is_system) continue;
        size_t nl = 0;
        const char *nm = cm_intern_str(in, f->name, &nl);
        // f->name already holds the full path the preprocessor opened (primary
        // input or resolved header). Skip pseudo-files like "<built-in>" /
        // "<command-line>" which are not real dependencies.
        if (!nm || nl == 0 || nm[0] == '<') continue;
        char *full = cm_arena_alloc(arena, nl + 1, 1);
        memcpy(full, nm, nl); full[nl] = '\0';
        if (!primary) primary = full;
        cm_vec_push_value(&deps, &full);
    }
    if (deps.len > 1) qsort(deps.data, deps.len, sizeof(char *), cmp_cstr);
    emit_dep_escaped(db, target);
    cm_bytes_write(db, (const uint8_t *)":", 1);
    const char *prev = nullptr;
    for (size_t k = 0; k < deps.len; k++) {
        const char *dp = CM_VEC_AT(&deps, char *, k);
        if (prev && strcmp(prev, dp) == 0) continue;
        prev = dp;
        cm_bytes_write(db, (const uint8_t *)" ", 1);
        emit_dep_escaped(db, dp);
    }
    cm_bytes_write(db, (const uint8_t *)"\n", 1);
    if (dep->phony) {
        prev = nullptr;
        for (size_t k = 0; k < deps.len; k++) {
            const char *dp = CM_VEC_AT(&deps, char *, k);
            if (prev && strcmp(prev, dp) == 0) continue;
            prev = dp;
            // gcc -MP emits a phony target for every prerequisite EXCEPT the
            // main source file itself (compare by identity to the captured
            // primary, not by sort position which is non-deterministic here).
            if (primary && strcmp(dp, primary) == 0) continue;
            emit_dep_escaped(db, dp);
            cm_bytes_write(db, (const uint8_t *)":\n", 2);
        }
    }
}

// Derive a default dep target/output name: strip dir + replace ext with .o.
static const char *replace_ext(cm_arena *a, const char *path, const char *ext) {
    const char *base = path;
    for (const char *p = path; *p; p++) if (*p == '/') base = p + 1;
    const char *dot = nullptr;
    for (const char *p = base; *p; p++) if (*p == '.') dot = p;
    size_t stem = dot ? (size_t)(dot - base) : strlen(base);
    size_t n = stem + strlen(ext) + 1;
    char *out = cm_arena_alloc(a, n, 1);
    memcpy(out, base, stem);
    strcpy(out + stem, ext);
    return out;
}

// Derive the implicit .d path for -MD/-MMD: same directory and stem as the
// output object, with `.d` swapped in (gcc places foo.d next to foo.o). Unlike
// replace_ext this PRESERVES any leading directory of `path` so that
// `-c a.c -o sub/x.o -MD` writes sub/x.d, not x.d in the cwd.
static const char *dep_path_keepdir(cm_arena *a, const char *path,
                                    const char *ext) {
    const char *slash = nullptr;
    for (const char *p = path; *p; p++) if (*p == '/') slash = p;
    if (!slash) return replace_ext(a, path, ext);  // no directory: cwd stem.d
    size_t dirlen = (size_t)(slash - path) + 1;     // include the '/'
    const char *stem = replace_ext(a, slash + 1, ext);
    size_t n = dirlen + strlen(stem) + 1;
    char *out = cm_arena_alloc(a, n, 1);
    memcpy(out, path, dirlen);
    strcpy(out + dirlen, stem);
    return out;
}

// Classify an input file by its extension (gcc-style driver dispatch).
static cm_in_kind classify_input(const char *path) {
    const char *dot = nullptr;
    for (const char *p = path; *p; p++) if (*p == '.') dot = p;
    if (!dot) return CM_IN_OTHER;
    if (strcmp(dot, ".c") == 0) return CM_IN_C;
    if (strcmp(dot, ".s") == 0) return CM_IN_ASM;
    if (strcmp(dot, ".S") == 0 || strcmp(dot, ".sx") == 0) return CM_IN_ASM_CPP;
    if (strcmp(dot, ".o") == 0) return CM_IN_OBJECT;
    if (strcmp(dot, ".a") == 0) return CM_IN_ARCHIVE;
    return CM_IN_OTHER;
}

int main(int argc, char **argv) {
    cm_arena *arena = cm_arena_create(0);
    if (!arena) { fprintf(stderr, "cmcc: out of memory\n"); return 1; }

    cm_langopts lo = cm_langopts_default();
    cm_opts opts = { .mode = CM_MODE_SYNTAX, .target = CM_COMPILE_X86_64_LINUX,
                     .static_link = true };
    bool mode_explicit = false;

    cm_vec defines;  cm_vec_init(&defines, sizeof(char *), arena);
    cm_vec undefs;   cm_vec_init(&undefs, sizeof(char *), arena);
    typedef cm_incadd incadd;
    cm_vec incadds; cm_vec_init(&incadds, sizeof(incadd), arena);
    cm_vec ub_ovs;  cm_vec_init(&ub_ovs, sizeof(cm_compile_ub_override), arena);

    // Multi-input + link state (gcc-style driver).
    cm_vec inputs;   cm_vec_init(&inputs, sizeof(cm_input), arena);
    cm_vec linkargs; cm_vec_init(&linkargs, sizeof(char *), arena);   // -l/-L/-Wl payload, in order
    cm_depgen dep = {0};

    cm_warnstate warn = {0};

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--dump-ast") == 0) { opts.mode = CM_MODE_DUMP_AST; mode_explicit = true; }
        else if (strcmp(a, "--dump-ast=parse-only") == 0) { opts.mode = CM_MODE_DUMP_AST; opts.dump_parse_only = true; mode_explicit = true; }
        else if (strcmp(a, "--dump-ast-locs") == 0) { opts.mode = CM_MODE_DUMP_AST; opts.show_locs = true; mode_explicit = true; }
        else if (strcmp(a, "--dump-cmir") == 0) { opts.mode = CM_MODE_DUMP_CMIR; mode_explicit = true; }
        else if (strcmp(a, "-S") == 0) { opts.mode = CM_MODE_ASM; mode_explicit = true; }
        else if (strcmp(a, "-c") == 0) { opts.mode = CM_MODE_OBJECT; mode_explicit = true; }
        else if (strcmp(a, "-E") == 0) { opts.mode = CM_MODE_PREPROCESS; mode_explicit = true; }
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
        // -Wp,<opt>[,<opt>...] : pass options to the preprocessor. kbuild drives
        // dep-gen this way: -Wp,-MD,<depfile>. Translate the dep-relevant
        // preprocessor options into our -M family so the .d fragment is produced.
        // NOTE: must precede the generic -W<x> catch-all below.
        else if (strncmp(a, "-Wp,", 4) == 0) {
            const char *p = a + 4;
            char *buf = cm_arena_alloc(arena, strlen(p) + 1, 1);
            strcpy(buf, p);
            char *toks[16]; int nt = 0;
            for (char *tok = buf, *q = buf;; q++) {
                if (*q == ',' || *q == '\0') {
                    bool last = (*q == '\0');
                    *q = '\0';
                    if (*tok && nt < 16) toks[nt++] = tok;
                    tok = q + 1;
                    if (last) break;
                }
            }
            for (int t = 0; t < nt; t++) {
                char *w = toks[t];
                if      (strcmp(w, "-MD") == 0)  { dep.enabled = true; dep.to_file = true; dep.system_too = true; }
                else if (strcmp(w, "-MMD") == 0) { dep.enabled = true; dep.to_file = true; dep.system_too = false; }
                else if (strcmp(w, "-MP") == 0)  { dep.phony = true; }
                else if (strcmp(w, "-MT") == 0 && t + 1 < nt) { dep.target = toks[++t]; }
                else if (strcmp(w, "-MF") == 0 && t + 1 < nt) { dep.mf = toks[++t]; }
                else if (strcmp(w, "-D") == 0 && t + 1 < nt)  { char *s = toks[++t]; cm_vec_push_value(&defines, &s); }
                else if (strncmp(w, "-D", 2) == 0 && w[2])     { char *s = w + 2; cm_vec_push_value(&defines, &s); }
                else if (strcmp(w, "-I") == 0 && t + 1 < nt)  { incadd ia = { CM_INCDIR_ANGLE, toks[++t], false }; cm_vec_push_value(&incadds, &ia); }
                else if (strncmp(w, "-I", 2) == 0 && w[2])     { incadd ia = { CM_INCDIR_ANGLE, w + 2, false }; cm_vec_push_value(&incadds, &ia); }
                // -Wp,-MD,<file> : the token after -MD/-MMD is the dep-file path.
                else if (t > 0 && (strcmp(toks[t-1], "-MD") == 0 || strcmp(toks[t-1], "-MMD") == 0)) {
                    dep.mf = w;
                }
                // other preprocessor opts: accepted no-op (gcc-compat).
            }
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
        // --- dependency generation (-M family) -------------------------------
        else if (strcmp(a, "-M") == 0)  { dep.enabled = true; dep.system_too = true;  opts.mode = CM_MODE_PREPROCESS; mode_explicit = true; }
        else if (strcmp(a, "-MM") == 0) { dep.enabled = true; dep.system_too = false; opts.mode = CM_MODE_PREPROCESS; mode_explicit = true; }
        else if (strcmp(a, "-MD") == 0)  { dep.enabled = true; dep.to_file = true; dep.system_too = true; }
        else if (strcmp(a, "-MMD") == 0) { dep.enabled = true; dep.to_file = true; dep.system_too = false; }
        else if (strcmp(a, "-MP") == 0)  { dep.phony = true; }
        else if (strcmp(a, "-MF") == 0 && i + 1 < argc) { dep.mf = argv[++i]; }
        else if ((strcmp(a, "-MT") == 0 || strcmp(a, "-MQ") == 0) && i + 1 < argc) { dep.target = argv[++i]; }
        else if (strcmp(a, "-MG") == 0)  { /* missing-header tolerance: accepted no-op */ }
        // --- link flags routed to cmld (recorded in argv order) --------------
        else if (strcmp(a, "-L") == 0 && i + 1 < argc) { char *s = (char*)"-L"; cm_vec_push_value(&linkargs, &s); s = argv[++i]; cm_vec_push_value(&linkargs, &s); }
        else if (strncmp(a, "-L", 2) == 0 && a[2]) { char *s = (char*)a; cm_vec_push_value(&linkargs, &s); }
        else if (strcmp(a, "-l") == 0 && i + 1 < argc) { char *s = (char*)"-l"; cm_vec_push_value(&linkargs, &s); s = argv[++i]; cm_vec_push_value(&linkargs, &s); }
        else if (strncmp(a, "-l", 2) == 0 && a[2]) { char *s = (char*)a; cm_vec_push_value(&linkargs, &s); }
        // -nostdinc: cm has no implicit system include path (all headers come via
        // -I/-isystem), so this is a no-op for us. Accept it (kbuild passes it).
        else if (strcmp(a, "-nostdinc") == 0 || strcmp(a, "-nostdinc++") == 0 ||
                 strcmp(a, "-undef") == 0) { /* accepted no-op */ }
        else if (strncmp(a, "-Wl,", 4) == 0) {
            // -Wl,opt[,opt...] : split on commas, pass each through to cmld.
            const char *p = a + 4;
            char *buf = cm_arena_alloc(arena, strlen(p) + 1, 1);
            strcpy(buf, p);
            for (char *tok = buf, *q = buf;; q++) {
                if (*q == ',' || *q == '\0') {
                    bool last = (*q == '\0');
                    *q = '\0';
                    if (*tok) { char *s = tok; cm_vec_push_value(&linkargs, &s); }
                    tok = q + 1;
                    if (last) break;
                }
            }
        }
        else if (strcmp(a, "-Xlinker") == 0 && i + 1 < argc) { char *s = argv[++i]; cm_vec_push_value(&linkargs, &s); }
        else if (strcmp(a, "-e") == 0 && i + 1 < argc) { opts.entry = argv[++i]; }
        else if (strcmp(a, "-static") == 0) { opts.static_link = true; }
        else if (strcmp(a, "-shared") == 0) { opts.shared = true; opts.static_link = false; }
        else if (strcmp(a, "-pie") == 0) { opts.pie = true; }
        else if (strcmp(a, "-no-pie") == 0 || strcmp(a, "-nopie") == 0) { opts.pie = false; }
        else if (strcmp(a, "-nostdlib") == 0) { opts.nostdlib = true; }
        else if (strcmp(a, "-nostartfiles") == 0) { opts.nostartfiles = true; }
        else if (strcmp(a, "-nodefaultlibs") == 0) { opts.nostdlib = true; }
        else if (strcmp(a, "-rdynamic") == 0 || strcmp(a, "-pipe") == 0 ||
                 strcmp(a, "-s") == 0) { /* accepted no-op */ }
        // -print-* basics (gcc-compat introspection; print and exit).
        else if (strcmp(a, "-print-search-dirs") == 0) {
            printf("install: out/\nprograms: out/\nlibraries: out/\n"); return 0;
        }
        else if (strncmp(a, "-print-prog-name=", 17) == 0) {
            const char *n = a + 17;
            if      (strcmp(n, "as") == 0) printf("%s\n", env_or("CM_AS", "out/cmas"));
            else if (strcmp(n, "ld") == 0) printf("%s\n", env_or("CM_LD", "out/cmld"));
            else printf("%s\n", n);
            return 0;
        }
        else if (strncmp(a, "-print-file-name=", 17) == 0) { printf("%s\n", a + 17); return 0; }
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
        else if (a[0] == '@' && a[1]) {
            // Response file: read whitespace-separated args. Kept simple (no
            // quoting) since kbuild's @file fragments are plain token lists.
            cm_span rf;
            if (cm_read_file(arena, a + 1, &rf) != CM_OK) {
                fprintf(stderr, "cmcc: cannot read response file '%s'\n", a + 1);
                return 1;
            }
            // Tokenize in place and classify as inputs (response files in
            // practice list source/object inputs for the link/compile sets).
            // cm_read_file's buffer is arena-owned and writable below.
            char *txt = (char *)rf.data;
            for (size_t k = 0; k < rf.len; k++)
                if (txt[k] == '\n' || txt[k] == '\t' || txt[k] == '\r') txt[k] = ' ';
            for (size_t k = 0; k < rf.len;) {
                while (k < rf.len && txt[k] == ' ') k++;
                size_t s = k;
                while (k < rf.len && txt[k] != ' ') k++;
                if (k > s) {
                    txt[k] = '\0';
                    cm_input in_ = { txt + s, classify_input(txt + s) };
                    cm_vec_push_value(&inputs, &in_);
                }
                k++;
            }
        }
        else if (a[0] == '-' && a[1] != '\0') {
            // gcc-compat: unknown -W/-f are warn-and-ignore, not a hard error.
            if (a[1] == 'W' || a[1] == 'f' || a[1] == 'm') { /* silently accept */ }
            else { fprintf(stderr, "cmcc: unknown option '%s'\n", a); return 2; }
        }
        else {
            cm_input in_ = { a, classify_input(a) };
            cm_vec_push_value(&inputs, &in_);
            opts.input = a;   // back-compat: last source is the "primary" input
        }
    }

    // Default mode: if a -target was given but no explicit stage, build an exe.
    // Otherwise (pure frontend invocation) keep -fsyntax-only — UNLESS there are
    // .o/.a link inputs, in which case the default action is to link (gcc-style).
    if (!mode_explicit) {
        bool any_source = false, any_link = false;
        CM_VEC_FOREACH(&inputs, cm_input, it) {
            if (it->kind == CM_IN_C || it->kind == CM_IN_ASM || it->kind == CM_IN_ASM_CPP)
                any_source = true;
            if (it->kind == CM_IN_OBJECT || it->kind == CM_IN_ARCHIVE) any_link = true;
        }
        if (opts.target_set || any_link) opts.mode = CM_MODE_EXE;
        else opts.mode = any_source ? CM_MODE_SYNTAX : CM_MODE_SYNTAX;
        (void)any_source;
    }

    if (inputs.len == 0) { fprintf(stderr, "cmcc: no input file\n"); usage(stderr); return 2; }
    if (lo.std == CM_STD_C89 && !lo.gnu) lo.digraphs = false;

    // -o with multiple compiled outputs (-c/-S/-E across many sources) is invalid
    // (matches gcc). It only names a single object/asm/exe.
    if (opts.output && inputs.len > 1 &&
        (opts.mode == CM_MODE_OBJECT || opts.mode == CM_MODE_ASM)) {
        size_t nsrc = 0;
        CM_VEC_FOREACH(&inputs, cm_input, it)
            if (it->kind == CM_IN_C || it->kind == CM_IN_ASM_CPP) nsrc++;
        if (nsrc > 1) {
            fprintf(stderr, "cmcc: -o cannot be used with -c/-S and multiple inputs\n");
            return 2;
        }
    }

    cm_job job = { .lo = lo, .opts = opts, .warn = warn, .defines = &defines,
                   .undefs = &undefs, .incadds = &incadds, .ub_ovs = &ub_ovs,
                   .dep = &dep };

    // ----- frontend-only / preprocess / dump modes: per-source, then exit -----
    if (opts.mode == CM_MODE_SYNTAX || opts.mode == CM_MODE_DUMP_AST ||
        opts.mode == CM_MODE_DUMP_CMIR || opts.mode == CM_MODE_ASM ||
        opts.mode == CM_MODE_PREPROCESS) {
        int rc = 0;
        CM_VEC_FOREACH(&inputs, cm_input, it) {
            if (it->kind != CM_IN_C && it->kind != CM_IN_ASM_CPP &&
                it->kind != CM_IN_ASM) continue;
            // -o names a single output; with N sources it applies to stdout text
            // only when there is exactly one. Otherwise default per-source naming.
            const char *out = opts.output;
            if (opts.mode == CM_MODE_ASM && inputs.len > 1)
                out = replace_ext(arena, it->path, ".s");
            int r = compile_one(&job, it->path, out, opts.mode);
            if (r != 0) rc = r;
        }
        return rc;
    }

    // ----- -c : compile each source to a .o (no link) -------------------------
    if (opts.mode == CM_MODE_OBJECT) {
        int rc = 0;
        CM_VEC_FOREACH(&inputs, cm_input, it) {
            if (it->kind != CM_IN_C && it->kind != CM_IN_ASM_CPP) {
                if (it->kind == CM_IN_ASM)
                    fprintf(stderr, "cmcc: -c on .s assembly not yet supported: %s\n", it->path);
                continue;
            }
            // Single source + -o uses the named object (byte-identical to the
            // historical one-file path). Many sources -> foo.c => foo.o.
            const char *out = (opts.output && inputs.len == 1)
                                  ? opts.output : replace_ext(arena, it->path, ".o");
            int r = compile_one(&job, it->path, out, CM_MODE_OBJECT);
            if (r != 0) rc = r;
        }
        return rc;
    }

    // ----- default / -shared : compile all sources, then LINK ------------------
    // Compile each .c/.S to a temp .o; collect those plus given .o/.a in argv
    // order as the link set. Then drive cmas (crt) + cmld (objects + libs).
    const char *as_tool = env_or("CM_AS", "out/cmas");
    const char *ld_tool = env_or("CM_LD", "out/cmld");
    const char *as_arch = (opts.target == CM_COMPILE_AARCH64_LINUX) ? "aarch64" : "x86_64";
    const char *rtdir = env_or("CM_RT_DIR", "src/rt");

    cm_vec linkobjs; cm_vec_init(&linkobjs, sizeof(char *), arena);  // .o / .a paths in order
    int rc = 0;
    CM_VEC_FOREACH(&inputs, cm_input, it) {
        if (it->kind == CM_IN_C || it->kind == CM_IN_ASM_CPP) {
            char *tmp = cm_arena_alloc(arena, sizeof "/tmp/cmccXXXXXX.o", 1);
            strcpy(tmp, "/tmp/cmccXXXXXX.o");
            int ofd = mkstemps(tmp, 2);
            if (ofd < 0) { fprintf(stderr, "cmcc: cannot make temp .o\n"); return 1; }
            close(ofd);
            int r = compile_one(&job, it->path, tmp, CM_MODE_OBJECT);
            if (r != 0) { rc = r; continue; }
            char *s = tmp; cm_vec_push_value(&linkobjs, &s);
        } else if (it->kind == CM_IN_OBJECT || it->kind == CM_IN_ARCHIVE ||
                   it->kind == CM_IN_OTHER) {
            char *s = (char *)it->path; cm_vec_push_value(&linkobjs, &s);
        } else if (it->kind == CM_IN_ASM) {
            // .s : assemble directly with cmas to a temp .o (no preprocess).
            char *tmp = cm_arena_alloc(arena, sizeof "/tmp/cmccXXXXXX.o", 1);
            strcpy(tmp, "/tmp/cmccXXXXXX.o");
            int ofd = mkstemps(tmp, 2);
            if (ofd < 0) { fprintf(stderr, "cmcc: cannot make temp .o\n"); return 1; }
            close(ofd);
            char cmd[2048];
            snprintf(cmd, sizeof cmd, "'%s' -target %s '%s' -o '%s'",
                     as_tool, as_arch, it->path, tmp);
            if (run_shell(cmd) != 0) { fprintf(stderr, "cmcc: assemble failed: %s\n", it->path); rc = 1; continue; }
            char *s = tmp; cm_vec_push_value(&linkobjs, &s);
        }
    }
    if (rc != 0) return rc;

    // crt selection. Default: the minimal freestanding crt0 (preserves the
    // codegen-gate exit-code behavior of the historic single-file exe path).
    // -nostdlib/-nostartfiles suppress it.
    const char *crt0_o = nullptr;
    if (!opts.nostdlib && !opts.nostartfiles && !opts.shared) {
        const char *crt0_s = (opts.target == CM_COMPILE_AARCH64_LINUX)
                                 ? "crt0_aarch64.s" : "crt0_x86_64.s";
        char *cpath = cm_arena_alloc(arena, sizeof "/tmp/cmccrt0XXXXXX.o", 1);
        strcpy(cpath, "/tmp/cmccrt0XXXXXX.o");
        int cfd = mkstemps(cpath, 2);
        if (cfd < 0) { fprintf(stderr, "cmcc: cannot make temp crt0.o\n"); return 1; }
        close(cfd);
        char cmd[2048];
        snprintf(cmd, sizeof cmd, "'%s' -target %s '%s/%s' -o '%s'",
                 as_tool, as_arch, rtdir, crt0_s, cpath);
        if (run_shell(cmd) != 0) { fprintf(stderr, "cmcc: crt0 assemble failed\n"); return 1; }
        crt0_o = cpath;
    }

    // Build the cmld command. Order: [-m arch] [-static|-shared|-pie] -e <entry>
    //   -o <exe> [crt0] <objects/archives in order> [-L/-l/-Wl pass-through]
    // The default libc archive (out/libcmc.a, when present) is appended unless
    // -nostdlib, giving a runnable libc-linked program.
    cm_bytes cmd; cm_bytes_init(&cmd, arena);
    char tmp[2560];
    const char *exe = opts.output ? opts.output : "a.out";
    snprintf(tmp, sizeof tmp, "'%s' -m %s ", ld_tool, as_arch);
    cm_bytes_write(&cmd, (const uint8_t *)tmp, strlen(tmp));
    if (opts.shared)      cm_bytes_write(&cmd, (const uint8_t *)"-shared ", 8);
    else if (opts.pie)    cm_bytes_write(&cmd, (const uint8_t *)"-pie ", 5);
    else                  cm_bytes_write(&cmd, (const uint8_t *)"-static ", 8);
    {
        const char *entry = opts.entry ? opts.entry : "_start";
        snprintf(tmp, sizeof tmp, "-e %s -o '%s' ", entry, exe);
        cm_bytes_write(&cmd, (const uint8_t *)tmp, strlen(tmp));
    }
    if (crt0_o) {
        snprintf(tmp, sizeof tmp, "'%s' ", crt0_o);
        cm_bytes_write(&cmd, (const uint8_t *)tmp, strlen(tmp));
    }
    for (size_t k = 0; k < linkobjs.len; k++) {
        snprintf(tmp, sizeof tmp, "'%s' ", CM_VEC_AT(&linkobjs, char *, k));
        cm_bytes_write(&cmd, (const uint8_t *)tmp, strlen(tmp));
    }
    // User -L/-l/-Wl pass-through (argv order preserved).
    for (size_t k = 0; k < linkargs.len; k++) {
        snprintf(tmp, sizeof tmp, "'%s' ", CM_VEC_AT(&linkargs, char *, k));
        cm_bytes_write(&cmd, (const uint8_t *)tmp, strlen(tmp));
    }
    // Default libc (out/libcmc.a) so 'cm foo.c -o foo' links a runnable program.
    if (!opts.nostdlib) {
        const char *libc = env_or("CM_LIBC", "out/libcmc.a");
        FILE *lf = fopen(libc, "rb");
        if (lf) {
            fclose(lf);
            snprintf(tmp, sizeof tmp, "'%s' ", libc);
            cm_bytes_write(&cmd, (const uint8_t *)tmp, strlen(tmp));
        }
    }
    cm_bytes_write(&cmd, (const uint8_t *)"", 1);  // NUL-terminate
    if (run_shell((const char *)cmd.data) != 0) {
        fprintf(stderr, "cmcc: link failed\n"); return 1;
    }
    return 0;
}

// ===========================================================================
// compile_one — preprocess/compile ONE source file. Self-contained: it creates
// a fresh arena + interner so each input is an independent compilation. The -c /
// single-source path here is byte-identical to the historic one-file cmcc body.
// ===========================================================================
static int compile_one(const cm_job *job, const char *input,
                       const char *out_path, cm_run_mode run_mode) {
    cm_arena *arena = cm_arena_create(0);
    if (!arena) { fprintf(stderr, "cmcc: out of memory\n"); return 1; }
    cm_interner *in = cm_interner_create(arena);

    cm_langopts lo = job->lo;
    const cm_opts *opts = &job->opts;
    const cm_warnstate *warn = &job->warn;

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

    {
        static const uint32_t in_wall[] = {
            CM_WG_UNUSED_VARIABLE, CM_WG_UNUSED_FUNCTION, CM_WG_IMPLICIT_INT,
            CM_WG_IMPLICIT_FUNCTION, CM_WG_RETURN_TYPE, CM_WG_UNINITIALIZED,
            CM_WG_PARENTHESES, CM_WG_SWITCH, CM_WG_MISSING_RETURN,
        };
        static const uint32_t in_wextra[] = {
            CM_WG_UNUSED_PARAMETER, CM_WG_SIGN_COMPARE,
        };
        for (size_t k = 0; k < sizeof in_wall / sizeof in_wall[0]; k++)
            cm_diag_policy_disable(&ecfg.policy, in_wall[k]);
        for (size_t k = 0; k < sizeof in_wextra / sizeof in_wextra[0]; k++)
            cm_diag_policy_disable(&ecfg.policy, in_wextra[k]);
        if (warn->w_all || warn->w_extra)
            for (size_t k = 0; k < sizeof in_wall / sizeof in_wall[0]; k++)
                cm_diag_policy_enable(&ecfg.policy, in_wall[k]);
        if (warn->w_extra)
            for (size_t k = 0; k < sizeof in_wextra / sizeof in_wextra[0]; k++)
                cm_diag_policy_enable(&ecfg.policy, in_wextra[k]);
        for (uint32_t g = 1; g < CM_WG__COUNT; g++) {
            if (warn->enable[g] > 0) cm_diag_policy_enable(&ecfg.policy, g);
            else if (warn->enable[g] < 0) cm_diag_policy_disable(&ecfg.policy, g);
            if (warn->werror[g]) cm_diag_policy_werror(&ecfg.policy, g);
        }
        if (warn->w_error_all) cm_diag_policy_werror_all(&ecfg.policy);
        if (warn->w_off) cm_diag_policy_w_off(&ecfg.policy);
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
    CM_VEC_FOREACH(job->incadds, cm_incadd, ia) {
        cm_search_paths_add(d.sp, ia->cls, ia->path, strlen(ia->path), ia->sys);
    }

    if (cm_cppdrv_setup(&d) != CM_OK) {
        fprintf(stderr, "cmcc: cannot set up preprocessor\n"); return 1;
    }
    if (opts->target == CM_COMPILE_AARCH64_LINUX) {
        cm_cppdrv_undef(&d, "__x86_64__");
        cm_cppdrv_define(&d, "__aarch64__=1");
        cm_cppdrv_define(&d, "__ARM_ARCH=8");
        cm_cppdrv_define(&d, "__ARM_ARCH_8A__=1");
    }
    for (size_t i2 = 0; i2 < job->defines->len; i2++)
        cm_cppdrv_define(&d, CM_VEC_AT(job->defines, char *, i2));
    for (size_t i2 = 0; i2 < job->undefs->len; i2++)
        cm_cppdrv_undef(&d, CM_VEC_AT(job->undefs, char *, i2));

    if (cm_cppdrv_run(&d, input) != CM_OK) {
        fprintf(stderr, "cmcc: cannot open '%s'\n", input);
        return 1;
    }

    // ----- -E / -M : preprocess-only outputs (no parse/sema) -----------------
    if (run_mode == CM_MODE_PREPROCESS) {
        const cm_depgen *dep = job->dep;
        if (dep->enabled) {
            cm_bytes db; cm_bytes_init(&db, arena);
            const char *tgt = dep->target ? dep->target
                                          : replace_ext(arena, input, ".o");
            build_dep_bytes(&db, arena, in, &d.files, dep, tgt);
            const char *dpath = dep->mf;
            if (!dpath && dep->to_file)
                dpath = out_path ? dep_path_keepdir(arena, out_path, ".d")
                                 : replace_ext(arena, input, ".d");
            if (dpath) {
                if (cm_write_file_atomic(dpath, db.data, db.len) != CM_OK) {
                    fprintf(stderr, "cmcc: cannot write dep file '%s'\n", dpath); return 1;
                }
            } else {
                fwrite(db.data, 1, db.len, stdout);
            }
            if (!dep->to_file) return 0;   // -M/-MM: stop after deps
        }
        // -E text reconstruction.
        cm_bytes outbuf; cm_bytes_init(&outbuf, arena);
        cm_ppout_render_cfg pcfg = { .line_markers = true, .use_presumed = true };
        if (cm_ppout_render(d.out, &d.sm, pcfg, &outbuf) != CM_OK) {
            pcfg.line_markers = false;
            (void)cm_ppout_render(d.out, nullptr, pcfg, &outbuf);
        }
        if (out_path) {
            if (cm_write_file_atomic(out_path, outbuf.data, outbuf.len) != CM_OK) {
                fprintf(stderr, "cmcc: cannot write '%s'\n", out_path); return 1;
            }
        } else {
            fwrite(outbuf.data, 1, outbuf.len, stdout);
        }
        return d.had_error ? 1 : 0;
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

    cm_ast_ctx *ast_ctx = cm_parser_ast_ctx(p);
    bool run_sema = !(run_mode == CM_MODE_DUMP_AST && opts->dump_parse_only);
    if (run_sema && tu && pstat == CM_OK) {
        cm_type_ctx *types = cm_ast_ctx_types(ast_ctx);
        cm_target_id sema_tid = (opts->target == CM_COMPILE_AARCH64_LINUX)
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

    if (run_mode == CM_MODE_DUMP_AST) {
        cm_bytes outbuf; cm_bytes_init(&outbuf, arena);
        cm_ast_dump_opts dopts = { .show_locs = opts->show_locs };
        const char *tgt_label = (opts->target == CM_COMPILE_AARCH64_LINUX)
                                    ? "aarch64-linux" : "x86_64-linux";
        cm_ast_dump(&outbuf, tu, in, std_label(&d.lo), tgt_label, &dopts);
        if (out_path) {
            if (cm_write_file_atomic(out_path, outbuf.data, outbuf.len) != CM_OK) {
                fprintf(stderr, "cmcc: cannot write '%s'\n", out_path); return 1;
            }
        } else {
            fwrite(outbuf.data, 1, outbuf.len, stdout);
        }
        return frontend_failed ? 1 : 0;
    }

    if (run_mode == CM_MODE_SYNTAX)
        return frontend_failed ? 1 : 0;

    if (frontend_failed) return 1;
    if (!tu) { fprintf(stderr, "cmcc: no translation unit\n"); return 1; }

    cm_compile_stage stage;
    if (run_mode == CM_MODE_DUMP_CMIR)      stage = CM_STAGE_DUMP_CMIR;
    else if (run_mode == CM_MODE_ASM)       stage = CM_STAGE_ASM;
    else                                    stage = CM_STAGE_OBJECT;  // -c / exe
    uint32_t ub_bits = cm_compile_resolve_ub(
        opts->optlevel,
        (const cm_compile_ub_override *)job->ub_ovs->data, job->ub_ovs->len);
    const char *comp_dir = getenv("PWD");
    if (!comp_dir || !comp_dir[0]) comp_dir = ".";
    cm_compile_opts copts = { .target = opts->target, .stage = stage,
                              .verify_full = true,
                              .optlevel = opts->optlevel,
                              .ub_bits = ub_bits,
                              .verify_each = opts->verify_each,
                              .objfmt = opts->lto ? CM_OBJFMT_CMO : opts->objfmt,
                              .debug = opts->debug && stage == CM_STAGE_OBJECT,
                              .lto = opts->lto && stage == CM_STAGE_OBJECT,
                              .sanitize = opts->sanitize,
                              .srcmgr = &d.sm,
                              .debug_main_file = input,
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

    if (run_mode == CM_MODE_DUMP_CMIR || run_mode == CM_MODE_ASM) {
        if (out_path) {
            if (cm_write_file_atomic(out_path, cgbuf.data, cgbuf.len) != CM_OK) {
                fprintf(stderr, "cmcc: cannot write '%s'\n", out_path); return 1;
            }
        } else {
            fwrite(cgbuf.data, 1, cgbuf.len, stdout);
        }
        return 0;
    }

    // -c : write the object to out_path (the driver passes either -o's name for a
    // single source, foo.o for many sources, or a temp for the exe link input).
    const char *o_path = out_path;
    if (!o_path) { fprintf(stderr, "cmcc: no object output path\n"); return 1; }
    if (cm_write_file_atomic(o_path, cgbuf.data, cgbuf.len) != CM_OK) {
        fprintf(stderr, "cmcc: cannot write object '%s'\n", o_path);
        return 1;
    }

    // Optional -MD/-MMD side-output of the .d while compiling (kbuild flow).
    if (job->dep->enabled && job->dep->to_file) {
        cm_bytes db; cm_bytes_init(&db, arena);
        const char *tgt = job->dep->target ? job->dep->target : o_path;
        build_dep_bytes(&db, arena, in, &d.files, job->dep, tgt);
        const char *dpath = job->dep->mf ? job->dep->mf
                                         : dep_path_keepdir(arena, o_path, ".d");
        if (cm_write_file_atomic(dpath, db.data, db.len) != CM_OK) {
            fprintf(stderr, "cmcc: cannot write dep file '%s'\n", dpath); return 1;
        }
    }
    return 0;
}
