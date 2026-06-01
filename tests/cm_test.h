// cm_test.h — the owned, zero-dependency unit-test micro-harness (docs/11 §3.1).
//
// No external framework (that would violate the zero-dependency posture and
// could not run under cmcc). Tests self-register via a [[gnu::constructor]]
// (a GNU attribute cm must support anyway, docs/11 §3.1, so this dogfoods it).
// A single translation unit defines CM_TEST_MAIN to pull in the runner body.
//
// Determinism (docs/02 §7): the runner sorts the registered tests by
// (suite,name) with our own comparison before running, so test *order* is
// stable regardless of constructor/link order — and the pass/fail summary line
// is byte-stable across runs and hosts.
#ifndef CM_TEST_H
#define CM_TEST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct cm_t cm_t;                 // opaque per-test state (failure sink)
typedef void (*cm_test_fn)(cm_t *T);

// Register a test. Called from the per-test constructor; not for direct use.
void cm_test_register(const char *suite, const char *name, cm_test_fn fn);

// Record a boolean check. Returns the condition so callers can early-out.
bool cm_test_check(cm_t *T, bool cond, const char *expr,
                   const char *file, int line);
// Record an integer-equality check (renders both sides on failure).
bool cm_test_check_eq_i64(cm_t *T, int64_t a, int64_t b,
                          const char *ea, const char *eb,
                          const char *file, int line);
// Record a byte-span equality check (for golden/format comparisons).
bool cm_test_check_eq_bytes(cm_t *T, const void *a, size_t alen,
                            const void *b, size_t blen,
                            const char *ea, const char *eb,
                            const char *file, int line);

// Define + auto-register a test. Body follows the macro.
#define CM_TEST(suite, name)                                                  \
    static void cm_test_##suite##_##name(cm_t *T);                            \
    [[gnu::constructor]] static void cm_reg_##suite##_##name(void) {          \
        cm_test_register(#suite, #name, cm_test_##suite##_##name);            \
    }                                                                         \
    static void cm_test_##suite##_##name(cm_t *T)

#define CM_EXPECT(T, cond)      cm_test_check((T), (cond), #cond, __FILE__, __LINE__)
#define CM_EXPECT_EQ(T, a, b)   cm_test_check_eq_i64((T), (int64_t)(a), (int64_t)(b), \
                                                     #a, #b, __FILE__, __LINE__)
#define CM_EXPECT_EQ_BYTES(T, a, alen, b, blen)                               \
    cm_test_check_eq_bytes((T), (a), (alen), (b), (blen), #a, #b, __FILE__, __LINE__)

#endif // CM_TEST_H

// ---------------------------------------------------------------------------
// Runner body. Exactly ONE test TU defines CM_TEST_MAIN before including this
// header to emit the registry, the check helpers, and main().
// ---------------------------------------------------------------------------
#ifdef CM_TEST_MAIN
#ifndef CM_TEST_MAIN_EMITTED
#define CM_TEST_MAIN_EMITTED 1

#include <stdio.h>
#include <string.h>

#include "cm_sort.h"   // our own stable sort (no host qsort, docs/02 §3.5)

#define CM_TEST_MAX 1024

typedef struct {
    const char *suite;
    const char *name;
    cm_test_fn  fn;
} cm_test_entry;

struct cm_t {
    const char *suite;
    const char *name;
    unsigned    checks;
    unsigned    failures;
};

// The registry is a single TU-local table populated by constructors before
// main(). It is not global mutable state in the docs/02 §6 sense (it is build-
// time-only test scaffolding, never part of the toolchain), but we still keep it
// confined to this header's runner section.
static cm_test_entry cm_test_tab[CM_TEST_MAX];
static size_t        cm_test_count_v = 0;

void cm_test_register(const char *suite, const char *name, cm_test_fn fn) {
    if (cm_test_count_v >= CM_TEST_MAX) {
        fprintf(stderr, "cm_test: too many tests (max %d)\n", CM_TEST_MAX);
        return;
    }
    cm_test_tab[cm_test_count_v++] =
        (cm_test_entry){ .suite = suite, .name = name, .fn = fn };
}

bool cm_test_check(cm_t *T, bool cond, const char *expr,
                   const char *file, int line) {
    T->checks++;
    if (!cond) {
        T->failures++;
        fprintf(stderr, "  FAIL %s/%s: %s  (%s:%d)\n",
                T->suite, T->name, expr, file, line);
    }
    return cond;
}

bool cm_test_check_eq_i64(cm_t *T, int64_t a, int64_t b,
                          const char *ea, const char *eb,
                          const char *file, int line) {
    T->checks++;
    if (a != b) {
        T->failures++;
        fprintf(stderr,
                "  FAIL %s/%s: %s == %s  (%lld != %lld)  (%s:%d)\n",
                T->suite, T->name, ea, eb,
                (long long)a, (long long)b, file, line);
        return false;
    }
    return true;
}

bool cm_test_check_eq_bytes(cm_t *T, const void *a, size_t alen,
                            const void *b, size_t blen,
                            const char *ea, const char *eb,
                            const char *file, int line) {
    T->checks++;
    bool eq = (alen == blen) && (alen == 0 || memcmp(a, b, alen) == 0);
    if (!eq) {
        T->failures++;
        fprintf(stderr,
                "  FAIL %s/%s: bytes(%s) == bytes(%s)  (len %zu vs %zu)  (%s:%d)\n",
                T->suite, T->name, ea, eb, alen, blen, file, line);
    }
    return eq;
}

// Stable order: by suite, then name. Pure strcmp-style, host-independent.
static int cm_test_cmp(const void *pa, const void *pb, void *ctx) {
    (void)ctx;
    const cm_test_entry *a = (const cm_test_entry *)pa;
    const cm_test_entry *b = (const cm_test_entry *)pb;
    int c = strcmp(a->suite, b->suite);
    if (c != 0) return c;
    return strcmp(a->name, b->name);
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;

    // Deterministic test order regardless of constructor/link order.
    if (cm_test_count_v > 1) {
        cm_status ss = cm_sort_stable(cm_test_tab, cm_test_count_v,
                                      sizeof cm_test_tab[0], cm_test_cmp, nullptr);
        if (ss != CM_OK) {
            fprintf(stderr, "cm_test: could not sort test table\n");
            return 2;
        }
    }

    unsigned total_checks = 0, total_failures = 0, failed_tests = 0;
    for (size_t i = 0; i < cm_test_count_v; i++) {
        cm_t T = { .suite = cm_test_tab[i].suite,
                   .name  = cm_test_tab[i].name,
                   .checks = 0, .failures = 0 };
        cm_test_tab[i].fn(&T);
        total_checks   += T.checks;
        total_failures += T.failures;
        if (T.failures != 0) failed_tests++;
        printf("%s %s/%s (%u checks)\n",
               T.failures ? "FAIL" : "ok  ", T.suite, T.name, T.checks);
    }

    printf("summary: %zu tests, %u checks, %u failures (%u tests failed)\n",
           cm_test_count_v, total_checks, total_failures, failed_tests);
    return total_failures == 0 ? 0 : 1;
}

#endif // CM_TEST_MAIN_EMITTED
#endif // CM_TEST_MAIN
