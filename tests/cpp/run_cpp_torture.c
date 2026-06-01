// run_cpp_torture.c — the cmcpp preprocessor torture harness (docs/04 §4.12,
// docs/12 M1 gate). Single TU, host stdio only (this is a test runner, not a
// toolchain artifact — its OWN output need not be hermetic; what it VERIFIES is
// the byte-stability of cmcpp's output).
//
// For each declared case it:
//   1. runs `cmcpp <flags> -P cases/<name>.c`, capturing stdout to out/.cppt.a;
//   2. runs it AGAIN to out/.cppt.b and asserts the two are byte-identical
//      (the determinism double-run, docs/12 M1);
//   3. for accept cases: diffs stdout against cases/<name>.expected (byte-exact)
//      and asserts exit code 0;
//      for reject cases: asserts a nonzero exit code (the diagnostic is the
//      product; we do not pin its bytes here).
//
// Usage: run_cpp_torture <cmcpp-binary> <tests-dir>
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
    const char *name;     // base name (cases/<name>.c)
    const char *flags;    // space-separated extra flags ("" for none)
    int         expect_ok;// 1 => expect exit 0 + golden match; 0 => expect failure
    int         check_stderr; // 1 => also byte-compare stderr to cases/<name>.stderr
} cpp_case;

// The torture table. Each accept case has a frozen cases/<name>.expected golden.
static const cpp_case CASES[] = {
    { "va_opt",          "-std=c23",   1, 0 },
    { "paste",           "-std=c23",   1, 0 },
    { "stringize",       "-std=c23",   1, 0 },
    { "hideset",         "-std=c23",   1, 0 },
    { "funclike",        "-std=c23",   1, 0 },
    { "gnu_comma",       "-std=gnu23", 1, 0 },
    { "cond",            "-std=c23",   1, 0 },
    { "elifdef",         "-std=c23",   1, 0 },
    { "nested",          "-std=c23",   1, 0 },
    { "predef",          "-std=c23",   1, 0 },
    { "predef_gnu",      "-std=gnu23", 1, 0 },
    { "literals",        "-std=c23",   1, 0 },
    { "include",         "-std=c23 -I.", 1, 0 },
    { "embed",           "-std=c23 -I.", 1, 0 },
    { "pragma",          "-std=gnu23", 1, 0 },
    { "digraph",         "-std=c23",   1, 0 },
    { "err_error",       "-std=c23",   0, 0 },
    { "err_unterminated","-std=c23",   0, 0 },
    { "err_badinclude",  "-std=c23",   0, 0 },
    // Expansion-stack rendering (docs/03 §6.3, docs/12 M1): a bad paste inside a
    // macro body must render an "expanded from macro 'INNER'" provenance note.
    // We byte-compare stderr to a frozen golden AND double-run for determinism.
    { "err_macro_expansion", "-std=c23", 0, 1 },
};
enum { N_CASES = (int)(sizeof CASES / sizeof CASES[0]) };

// Split a flags string into argv tokens (mutates `buf`). Returns the count.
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

// Run cmcpp for a case, redirecting stdout to `outpath`. Returns the exit code,
// or -1 on spawn failure. The working directory is `tests_dir` so relative
// includes (-I.) resolve against the case files.
static int run_case(const char *cmcpp_abs, const char *tests_dir,
                    const cpp_case *c, const char *outpath_abs,
                    const char *errpath_abs) {
    char flagbuf[256];
    snprintf(flagbuf, sizeof flagbuf, "%s", c->flags);
    const char *fl[32];
    int nfl = split_flags(flagbuf, fl, 32);

    char inpath[512];
    snprintf(inpath, sizeof inpath, "cases/%s.c", c->name);

    const char *argv[64];
    int ai = 0;
    argv[ai++] = cmcpp_abs;
    argv[ai++] = "-P";
    for (int i = 0; i < nfl; i++) argv[ai++] = fl[i];
    argv[ai++] = inpath;
    argv[ai] = nullptr;

    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (chdir(tests_dir) != 0) _exit(127);
        FILE *of = freopen(outpath_abs, "wb", stdout);
        if (!of) _exit(127);
        // Capture child stderr to a file (errpath_abs) when a golden compares it;
        // otherwise discard so reject-case diagnostics don't clutter the runner.
        FILE *ef = freopen(errpath_abs ? errpath_abs : "/dev/null", "wb", stderr);
        (void)ef;
        execv(cmcpp_abs, (char *const *)argv);
        _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// Read a whole file into a malloc'd buffer. Returns length, or SIZE_MAX on error.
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

// Make an absolute path from a possibly-relative one (cwd-based).
static void abspath(const char *p, char *out, size_t cap) {
    if (p[0] == '/') { snprintf(out, cap, "%s", p); return; }
    char cwd[1024];
    if (!getcwd(cwd, sizeof cwd)) { snprintf(out, cap, "%s", p); return; }
    snprintf(out, cap, "%s/%s", cwd, p);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <cmcpp-binary> <tests-dir>\n", argv[0]);
        return 2;
    }
    char cmcpp_abs[1024], a_abs[1024], b_abs[1024], ea_abs[1024], eb_abs[1024];
    abspath(argv[1], cmcpp_abs, sizeof cmcpp_abs);
    const char *tests_dir = argv[2];
    abspath("out/.cppt.a", a_abs, sizeof a_abs);
    abspath("out/.cppt.b", b_abs, sizeof b_abs);
    abspath("out/.cppt.ea", ea_abs, sizeof ea_abs);
    abspath("out/.cppt.eb", eb_abs, sizeof eb_abs);

    int failures = 0;
    // Deterministic output epoch so __DATE__/__TIME__ (if a case used them) and
    // any timestamped behavior is byte-stable across runs.
    setenv("SOURCE_DATE_EPOCH", "0", 1);

    for (int i = 0; i < N_CASES; i++) {
        const cpp_case *c = &CASES[i];

        const char *ea = c->check_stderr ? ea_abs : nullptr;
        const char *eb = c->check_stderr ? eb_abs : nullptr;
        int rc1 = run_case(cmcpp_abs, tests_dir, c, a_abs, ea);
        int rc2 = run_case(cmcpp_abs, tests_dir, c, b_abs, eb);

        size_t na = 0, nb = 0;
        char *oa = slurp(a_abs, &na);
        char *ob = slurp(b_abs, &nb);
        if (!oa || !ob) {
            fprintf(stderr, "FAIL %-18s: could not capture output\n", c->name);
            failures++; free(oa); free(ob); continue;
        }

        // Determinism: the two independent runs must be byte-identical.
        if (rc1 != rc2 || !bytes_equal(oa, na, ob, nb)) {
            fprintf(stderr, "FAIL %-18s: non-deterministic output across runs\n",
                    c->name);
            failures++; free(oa); free(ob); continue;
        }

        // Expansion-stack (or any stderr) golden: both runs' stderr must be
        // byte-identical to each other AND to the frozen cases/<name>.stderr.
        if (c->check_stderr) {
            size_t nea = 0, neb = 0;
            char *sea = slurp(ea_abs, &nea);
            char *seb = slurp(eb_abs, &neb);
            if (!sea || !seb || !bytes_equal(sea, nea, seb, neb)) {
                fprintf(stderr, "FAIL %-18s: non-deterministic stderr\n", c->name);
                failures++; free(sea); free(seb); free(oa); free(ob); continue;
            }
            char errgold[512];
            snprintf(errgold, sizeof errgold, "%s/cases/%s.stderr",
                     tests_dir, c->name);
            size_t ng = 0;
            char *gold = slurp(errgold, &ng);
            if (!gold || !bytes_equal(sea, nea, gold, ng)) {
                fprintf(stderr, "FAIL %-18s: stderr != golden\n", c->name);
                failures++; free(gold); free(sea); free(seb);
                free(oa); free(ob); continue;
            }
            free(gold); free(sea); free(seb);
        }

        if (c->expect_ok) {
            if (rc1 != 0) {
                fprintf(stderr, "FAIL %-18s: expected success, got exit %d\n",
                        c->name, rc1);
                failures++; free(oa); free(ob); continue;
            }
            char goldpath[512];
            snprintf(goldpath, sizeof goldpath, "%s/cases/%s.expected",
                     tests_dir, c->name);
            size_t ng = 0;
            char *gold = slurp(goldpath, &ng);
            if (!gold) {
                fprintf(stderr, "FAIL %-18s: missing golden %s\n",
                        c->name, goldpath);
                failures++; free(oa); free(ob); continue;
            }
            if (!bytes_equal(oa, na, gold, ng)) {
                fprintf(stderr, "FAIL %-18s: output != golden\n", c->name);
                failures++; free(gold); free(oa); free(ob); continue;
            }
            free(gold);
            fprintf(stderr, "ok   %-18s\n", c->name);
        } else {
            if (rc1 == 0) {
                fprintf(stderr, "FAIL %-18s: expected failure, got exit 0\n",
                        c->name);
                failures++; free(oa); free(ob); continue;
            }
            fprintf(stderr, "ok   %-18s (rejected as expected)\n", c->name);
        }
        free(oa); free(ob);
    }

    if (failures) {
        fprintf(stderr, "\ncpp-torture: %d/%d cases FAILED\n", failures, N_CASES);
        return 1;
    }
    fprintf(stderr, "\ncpp-torture: all %d cases passed (determinism verified)\n",
            N_CASES);
    return 0;
}
