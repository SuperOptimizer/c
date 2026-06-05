// run_sema_conformance.c — the cm M3 semantic-analysis conformance harness
// (docs/04 §8, docs/12 M3 gate). Single TU, host stdio only (this is a test
// runner, not a toolchain artifact — its OWN output need not be hermetic; what it
// VERIFIES is that cmcc's -fsyntax-only ACCEPTS well-formed C23+GNU with zero
// diagnostics, REJECTS each ill-formed case with the RIGHT diagnostic, gates
// features by -std, and is byte-deterministic across a double run).
//
// For each declared case it runs `cmcc -fsyntax-only <flags> cases/<name>.c`
// twice (capturing stderr), asserts the two stderr streams are byte-identical
// (determinism, docs/12 M3), then:
//   - ACCEPT: asserts exit 0 AND empty stderr (zero diagnostics).
//   - REJECT: asserts a NONZERO exit, that stderr CONTAINS the expected
//     diagnostic substring, and that the diagnostics are BOUNDED (no cascade).
//
// Usage: run_sema_conformance <cmcc-binary> <tests-dir>
//
// The case list is a fixed table (never a dir-walk) so the run order is
// deterministic regardless of filesystem iteration (docs/02 §7).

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
#include <sys/wait.h>
#include <unistd.h>

typedef enum { SEMA_ACCEPT = 0, SEMA_REJECT = 1 } sema_mode;

typedef struct {
    const char *name;      // base name (cases/<name>.c)
    const char *flags;     // space-separated extra flags
    sema_mode   mode;      // ACCEPT (zero diag, exit 0) / REJECT (exit!=0 + expect)
    const char *expect;    // REJECT: required stderr substring (the diagnostic)
} sema_case;

// The conformance table. ACCEPT: must type-check with ZERO errors AND no
// diagnostics. REJECT: one well-defined constraint/gating violation each, checked
// against the expected diagnostic substring.
static const sema_case CASES[] = {
    // ---------------- must-ACCEPT: well-formed C23 + GNU ----------------
    { "acc_uac",        "-std=c23",   SEMA_ACCEPT, nullptr },  // usual arithmetic conv
    { "acc_ptr",        "-std=c23",   SEMA_ACCEPT, nullptr },  // pointer arithmetic
    { "acc_ptr_const",  "-std=c23",   SEMA_ACCEPT, nullptr },  // ptr-const placement
    { "acc_generic",    "-std=c23",   SEMA_ACCEPT, nullptr },  // _Generic selection
    { "acc_constexpr",  "-std=c23",   SEMA_ACCEPT, nullptr },  // constexpr + auto
    { "acc_bitint",     "-std=c23",   SEMA_ACCEPT, nullptr },  // _BitInt arithmetic
    { "acc_init",       "-std=c23",   SEMA_ACCEPT, nullptr },  // designated/compound init
    { "acc_enum",       "-std=c23",   SEMA_ACCEPT, nullptr },  // enum + exhaustive switch
    { "acc_attr",       "-std=gnu23", SEMA_ACCEPT, nullptr },  // attribute semantics
    { "acc_lineage",    "-std=c23",   SEMA_ACCEPT, nullptr },  // std lineage features
    { "acc_conv",       "-std=c23",   SEMA_ACCEPT, nullptr },  // implicit conversions
    { "acc_ptr_cmp_qual","-std=c23",  SEMA_ACCEPT, nullptr },  // ptr compare up to quals
    { "acc_constexpr_use","-std=c23", SEMA_ACCEPT, nullptr },  // constexpr in const-expr

    // ---------------- must-REJECT: one constraint violation each --------
    { "rej_const_assign",  "-std=c23", SEMA_REJECT,
      "assignment to a 'const'-qualified type" },
    { "rej_const_deref",   "-std=c23", SEMA_REJECT,
      "assignment to a 'const'-qualified type" },
    { "rej_undeclared",    "-std=c23", SEMA_REJECT,
      "use of undeclared identifier" },
    { "rej_dup_case",      "-std=c23", SEMA_REJECT,
      "duplicate case value" },
    { "rej_redecl",        "-std=c23", SEMA_REJECT,
      "conflicting types for redeclaration" },
    { "rej_static_assert", "-std=c23", SEMA_REJECT,
      "static assertion failed" },
    { "rej_nonconst_case", "-std=c23", SEMA_REJECT,
      "not an integer constant expression" },
    { "rej_narrowing",     "-std=c23", SEMA_REJECT,
      "narrows to the target type" },
    { "rej_too_few_args",  "-std=c23", SEMA_REJECT,
      "too few arguments to function call" },
    { "rej_return_type",   "-std=c23", SEMA_REJECT,
      "incompatible with the function return type" },
    { "rej_tag_mismatch",  "-std=c23", SEMA_REJECT,
      "different kind" },
    { "rej_no_member",     "-std=c23", SEMA_REJECT,
      "no member named" },
    { "rej_array_neg",     "-std=c23", SEMA_REJECT,
      "array size is negative" },
    { "rej_struct_arith",  "-std=c23", SEMA_REJECT,
      "not an arithmetic type" },
    { "rej_ptr_cmp_distinct",
      "-std=c23 -Werror=compare-distinct-pointer-types", SEMA_REJECT,
      "comparison of distinct pointer types lacks a cast" },

    // ---------------- -std gating ---------------------------------------
    // A C23 feature rejected under an older standard.
    { "std_constexpr_c11", "-std=c11", SEMA_REJECT,
      "expected ';'" },
    // The same source ACCEPTS under C23.
    { "std_constexpr_c11", "-std=c23", SEMA_ACCEPT, nullptr },
    // A pre-C11 extension flagged as an error under -pedantic-errors.
    { "std_typedef_c99",   "-std=c99 -pedantic-errors", SEMA_REJECT,
      "redefinition of typedef is a C11 feature" },
    // The same source ACCEPTS under C11.
    { "std_typedef_c99",   "-std=c11", SEMA_ACCEPT, nullptr },
};
enum { N_CASES = (int)(sizeof CASES / sizeof CASES[0]) };

// A reject case may emit at most this many diagnostic lines before we call it a
// cascade. Each diagnostic renders to ~3 lines; 250 is a generous-but-finite cap.
enum { MAX_REJECT_DIAG_LINES = 250 };

static int split_flags(char *buf, const char **out, int cap) {
    int n = 0;
    char *p = buf;
    while (*p && n < cap) {
        while (*p == ' ') p++;
        if (!*p) break;
        out[n++] = p;
        while (*p && *p != ' ') p++;
        if (*p) *p++ = '\0';
    }
    return n;
}

static int run_case(const char *cmcc_abs, const char *tests_dir,
                    const sema_case *c, const char *errpath_abs) {
    char flagbuf[256];
    snprintf(flagbuf, sizeof flagbuf, "%s", c->flags);
    const char *fl[32];
    int nfl = split_flags(flagbuf, fl, 32);

    char inpath[512];
    snprintf(inpath, sizeof inpath, "cases/%s.c", c->name);

    const char *argv[64];
    int ai = 0;
    argv[ai++] = cmcc_abs;
    argv[ai++] = "-fsyntax-only";
    for (int i = 0; i < nfl; i++) argv[ai++] = fl[i];
    argv[ai++] = inpath;
    argv[ai] = nullptr;

    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (chdir(tests_dir) != 0) _exit(127);
        FILE *of = freopen("/dev/null", "wb", stdout);
        (void)of;
        FILE *ef = freopen(errpath_abs, "wb", stderr);
        if (!ef) _exit(127);
        execv(cmcc_abs, (char *const *)argv);
        _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static char *slurp(const char *path, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return nullptr;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return nullptr; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return nullptr; }
    rewind(f);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return nullptr; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = '\0';
    *len_out = n;
    return buf;
}

static int bytes_equal(const char *a, size_t na, const char *b, size_t nb) {
    return na == nb && memcmp(a, b, na) == 0;
}

static int count_lines(const char *s, size_t n) {
    int lines = 0;
    for (size_t i = 0; i < n; i++) if (s[i] == '\n') lines++;
    return lines;
}

static void abspath(const char *p, char *out, size_t cap) {
    if (p[0] == '/') { snprintf(out, cap, "%s", p); return; }
    char cwd[1024];
    if (!getcwd(cwd, sizeof cwd)) { snprintf(out, cap, "%s", p); return; }
    snprintf(out, cap, "%s/%s", cwd, p);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <cmcc-binary> <tests-dir>\n", argv[0]);
        return 2;
    }
    char cm_abs[1024], ea_abs[1024], eb_abs[1024];
    abspath(argv[1], cm_abs, sizeof cm_abs);
    const char *tests_dir = argv[2];
    abspath("out/.sconf.ea", ea_abs, sizeof ea_abs);
    abspath("out/.sconf.eb", eb_abs, sizeof eb_abs);

    int failures = 0;
    setenv("SOURCE_DATE_EPOCH", "0", 1);

    for (int i = 0; i < N_CASES; i++) {
        const sema_case *c = &CASES[i];

        int rc1 = run_case(cm_abs, tests_dir, c, ea_abs);
        int rc2 = run_case(cm_abs, tests_dir, c, eb_abs);

        size_t nea = 0, neb = 0;
        char *sea = slurp(ea_abs, &nea);
        char *seb = slurp(eb_abs, &neb);
        if (!sea || !seb) {
            fprintf(stderr, "FAIL %-20s: could not capture stderr\n", c->name);
            failures++; free(sea); free(seb); continue;
        }

        // Determinism: the two independent runs must be byte-identical.
        if (rc1 != rc2 || !bytes_equal(sea, nea, seb, neb)) {
            fprintf(stderr, "FAIL %-20s: non-deterministic across runs\n", c->name);
            failures++; free(sea); free(seb); continue;
        }

        if (c->mode == SEMA_ACCEPT) {
            if (rc1 != 0) {
                fprintf(stderr,
                        "FAIL %-20s (%s): expected accept, got exit %d\n%.*s",
                        c->name, c->flags, rc1, (int)nea, sea);
                failures++; free(sea); free(seb); continue;
            }
            if (nea != 0) {
                fprintf(stderr,
                        "FAIL %-20s (%s): accept case emitted diagnostics:\n%.*s",
                        c->name, c->flags, (int)nea, sea);
                failures++; free(sea); free(seb); continue;
            }
            fprintf(stderr, "ok   %-20s (%s) accept\n", c->name, c->flags);
        } else {
            if (rc1 == 0) {
                fprintf(stderr, "FAIL %-20s (%s): expected reject, got exit 0\n",
                        c->name, c->flags);
                failures++; free(sea); free(seb); continue;
            }
            int diag_lines = count_lines(sea, nea);
            if (diag_lines > MAX_REJECT_DIAG_LINES) {
                fprintf(stderr, "FAIL %-20s (%s): cascading diagnostics (%d lines)\n",
                        c->name, c->flags, diag_lines);
                failures++; free(sea); free(seb); continue;
            }
            if (!c->expect || !strstr(sea, c->expect)) {
                fprintf(stderr,
                        "FAIL %-20s (%s): missing expected diagnostic '%s'\n%.*s",
                        c->name, c->flags, c->expect ? c->expect : "(null)",
                        (int)nea, sea);
                failures++; free(sea); free(seb); continue;
            }
            fprintf(stderr, "ok   %-20s (%s) reject [%d diag lines]\n",
                    c->name, c->flags, diag_lines);
        }
        free(sea); free(seb);
    }

    if (failures) {
        fprintf(stderr, "\nsema-conformance: %d/%d cases FAILED\n",
                failures, N_CASES);
        return 1;
    }
    fprintf(stderr,
            "\nsema-conformance: all %d cases passed (determinism verified)\n",
            N_CASES);
    return 0;
}
