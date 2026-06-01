// run_parse_conformance.c — the cm M2 parser conformance harness (docs/04 §6,
// docs/12 M2 gate). Single TU, host stdio only (this is a test runner, not a
// toolchain artifact — its OWN output need not be hermetic; what it VERIFIES is
// the byte-stability of cmparse's --dump-ast and the bounded-diagnostics of the
// reject set).
//
// For each declared case it:
//   1. runs `cmparse <flags> --dump-ast cases/<name>.c`, capturing stdout to
//      out/.pconf.a;
//   2. runs it AGAIN to out/.pconf.b and asserts the two are byte-identical
//      (the determinism double-run, docs/12 M2);
//   3. for accept cases: diffs stdout against cases/<name>.expected (byte-exact)
//      and asserts exit code 0;
//      for reject cases: asserts a NONZERO exit code AND that the captured
//      diagnostics are BOUNDED (a finite, small number of lines — the parser
//      must not cascade), without pinning the exact bytes.
//
// Usage: run_parse_conformance <cmparse-binary> <tests-dir>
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

typedef struct {
    const char *name;      // base name (cases/<name>.c)
    const char *flags;     // space-separated extra flags ("" for none)
    int         expect_ok; // 1 => expect exit 0 + golden match; 0 => expect reject
} parse_case;

// The conformance table. Accept cases each have a frozen cases/<name>.expected
// --dump-ast golden. Reject cases exercise the §6.9 bounded-recovery contract.
static const parse_case CASES[] = {
    // --- must-ACCEPT: full C23 + GNU syntax ---
    { "basic_decls",        "-std=c23",   1 },
    { "declarators",        "-std=c23",   1 },   // func returning ptr-to-array, etc.
    { "typedef_yes",        "-std=c23",   1 },   // T*a;  where T IS a typedef
    { "typedef_no",         "-std=c23",   1 },   // T*a;  where T is NOT a typedef
    { "exprs",              "-std=c23",   1 },   // precedence, ternary, comma, casts
    { "statements",         "-std=c23",   1 },   // if/for/while/switch/goto/labels
    { "generic",            "-std=c23",   1 },   // _Generic
    { "designated_init",    "-std=c23",   1 },   // designators + compound literals
    { "record_enum",        "-std=c23",   1 },   // struct/union/enum, bitfields
    { "bitint_typeof",      "-std=c23",   1 },   // _BitInt(N), typeof
    { "attributes",         "-std=gnu23", 1 },   // [[..]] and __attribute__
    { "stmt_expr",          "-std=gnu23", 1 },   // GNU ({...}) statement-expression
    { "computed_goto",      "-std=gnu23", 1 },   // GNU &&label / goto *e
    { "case_range",         "-std=gnu23", 1 },   // GNU case lo ... hi
    { "knr",                "-std=gnu17", 1 },   // K&R function (gnu17 only)
    { "nested_func",        "-std=gnu23", 1 },   // GNU nested function definition

    // --- must-REJECT: syntax errors, bounded non-cascading diagnostics ---
    { "err_missing_semi",   "-std=c23",   0 },
    { "err_unbalanced",     "-std=c23",   0 },
    { "err_bad_expr",       "-std=c23",   0 },
    { "err_garbage",        "-std=c23",   0 },
};
enum { N_CASES = (int)(sizeof CASES / sizeof CASES[0]) };

// A reject case may emit at most this many diagnostic lines before we call the
// recovery "cascading". The parser's own cap is 64 errors (docs/04 §6.9); each
// error here renders to ~3 lines (message + source + caret), so 250 lines is a
// generous-but-finite ceiling that still catches an unbounded cascade.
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

static int run_case(const char *cmparse_abs, const char *tests_dir,
                    const parse_case *c, const char *outpath_abs,
                    const char *errpath_abs) {
    char flagbuf[256];
    snprintf(flagbuf, sizeof flagbuf, "%s", c->flags);
    const char *fl[32];
    int nfl = split_flags(flagbuf, fl, 32);

    char inpath[512];
    snprintf(inpath, sizeof inpath, "cases/%s.c", c->name);

    const char *argv[64];
    int ai = 0;
    argv[ai++] = cmparse_abs;
    argv[ai++] = "--dump-ast";
    for (int i = 0; i < nfl; i++) argv[ai++] = fl[i];
    argv[ai++] = inpath;
    argv[ai] = nullptr;

    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (chdir(tests_dir) != 0) _exit(127);
        FILE *of = freopen(outpath_abs, "wb", stdout);
        if (!of) _exit(127);
        FILE *ef = freopen(errpath_abs ? errpath_abs : "/dev/null", "wb", stderr);
        (void)ef;
        execv(cmparse_abs, (char *const *)argv);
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
        fprintf(stderr, "usage: %s <cmparse-binary> <tests-dir>\n", argv[0]);
        return 2;
    }
    char cm_abs[1024], a_abs[1024], b_abs[1024], ea_abs[1024], eb_abs[1024];
    abspath(argv[1], cm_abs, sizeof cm_abs);
    const char *tests_dir = argv[2];
    abspath("out/.pconf.a", a_abs, sizeof a_abs);
    abspath("out/.pconf.b", b_abs, sizeof b_abs);
    abspath("out/.pconf.ea", ea_abs, sizeof ea_abs);
    abspath("out/.pconf.eb", eb_abs, sizeof eb_abs);

    int failures = 0;
    setenv("SOURCE_DATE_EPOCH", "0", 1);

    for (int i = 0; i < N_CASES; i++) {
        const parse_case *c = &CASES[i];

        int rc1 = run_case(cm_abs, tests_dir, c, a_abs, ea_abs);
        int rc2 = run_case(cm_abs, tests_dir, c, b_abs, eb_abs);

        size_t na = 0, nb = 0;
        char *oa = slurp(a_abs, &na);
        char *ob = slurp(b_abs, &nb);
        if (!oa || !ob) {
            fprintf(stderr, "FAIL %-18s: could not capture output\n", c->name);
            failures++; free(oa); free(ob); continue;
        }

        // Determinism: the two independent runs must be byte-identical (stdout
        // for accept cases, and we also require stderr stability for all cases).
        size_t nea = 0, neb = 0;
        char *sea = slurp(ea_abs, &nea);
        char *seb = slurp(eb_abs, &neb);
        int stderr_det = (sea && seb && bytes_equal(sea, nea, seb, neb));

        if (rc1 != rc2 || !bytes_equal(oa, na, ob, nb) || !stderr_det) {
            fprintf(stderr, "FAIL %-18s: non-deterministic output across runs\n",
                    c->name);
            failures++; free(oa); free(ob); free(sea); free(seb); continue;
        }

        if (c->expect_ok) {
            if (rc1 != 0) {
                fprintf(stderr, "FAIL %-18s: expected success, got exit %d\n",
                        c->name, rc1);
                failures++; free(oa); free(ob); free(sea); free(seb); continue;
            }
            char goldpath[512];
            snprintf(goldpath, sizeof goldpath, "%s/cases/%s.expected",
                     tests_dir, c->name);
            size_t ng = 0;
            char *gold = slurp(goldpath, &ng);
            if (!gold) {
                fprintf(stderr, "FAIL %-18s: missing golden %s\n",
                        c->name, goldpath);
                failures++; free(oa); free(ob); free(sea); free(seb); continue;
            }
            if (!bytes_equal(oa, na, gold, ng)) {
                fprintf(stderr, "FAIL %-18s: dump != golden\n", c->name);
                failures++; free(gold); free(oa); free(ob);
                free(sea); free(seb); continue;
            }
            free(gold);
            fprintf(stderr, "ok   %-18s\n", c->name);
        } else {
            if (rc1 == 0) {
                fprintf(stderr, "FAIL %-18s: expected reject, got exit 0\n",
                        c->name);
                failures++; free(oa); free(ob); free(sea); free(seb); continue;
            }
            // Bounded, non-cascading: the diagnostic stream must be finite and
            // small (docs/04 §6.9). One bad token must not produce a flood.
            int diag_lines = sea ? count_lines(sea, nea) : 0;
            if (diag_lines > MAX_REJECT_DIAG_LINES) {
                fprintf(stderr, "FAIL %-18s: cascading diagnostics (%d lines)\n",
                        c->name, diag_lines);
                failures++; free(oa); free(ob); free(sea); free(seb); continue;
            }
            fprintf(stderr, "ok   %-18s (rejected, %d diag lines)\n",
                    c->name, diag_lines);
        }
        free(oa); free(ob); free(sea); free(seb);
    }

    if (failures) {
        fprintf(stderr, "\nparse-conformance: %d/%d cases FAILED\n",
                failures, N_CASES);
        return 1;
    }
    fprintf(stderr,
            "\nparse-conformance: all %d cases passed (determinism verified)\n",
            N_CASES);
    return 0;
}
