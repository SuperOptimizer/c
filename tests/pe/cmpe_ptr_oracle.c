/* cmpe_ptr_oracle.c — Step-1 oracle test for the POINTER rung.
 *
 * Verifies the reference interpreter's (addr x)/(deref p) semantics against
 * HAND-COMPUTED expected values, independent of any specializer. This is the
 * ground truth the mix_p.cm self-application gate (cmpe_cogen_p.c) compares
 * against, so it must be pinned first.
 *
 * Semantics under test (rung 1: &local-scalar + single-level *p read):
 *   (addr x) -> a loc-id (a stable name for x's cell)
 *   (deref p) -> the scalar living at that cell
 *   singleton points-to; the pointer is a plain int64 value, passable through
 *   let / binop contexts; OOB deref -> 0 (totality).
 */
#include "cmpe.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0;
static void check(const char *src, const int64_t *args, int nargs,
                  int64_t want_ret, const char *note){
    Program *p = parse_program(src);
    RunResult r = interp_program(p, args, nargs, 50000000L);
    int ok = (!r.timed_out && r.ret == want_ret);
    printf("  %-30s ret=%-6lld want=%-6lld %s%s\n",
           note, (long long)r.ret, (long long)want_ret,
           ok ? "OK" : "FAIL", r.timed_out ? " (timeout)" : "");
    if (!ok) g_fail++;
    free(r.trace.vals);
    free_program(p);
}

/* also verify the parse->print round-trip preserves addr/deref syntax. */
static void check_roundtrip(const char *src, const char *note){
    Program *p = parse_program(src);
    char *s = print_program_str(p);
    Program *p2 = parse_program(s);
    char *s2 = print_program_str(p2);
    int ok = strcmp(s, s2) == 0;
    printf("  roundtrip %-20s %s\n", note, ok ? "OK" : "FAIL");
    if (!ok){ g_fail++; printf("    a=%s    b=%s\n", s, s2); }
    free(s); free(s2); free_program(p); free_program(p2);
}

int main(void){
    printf("POINTER ORACLE — interp (addr x)/(deref p) vs hand-computed\n");
    printf("------------------------------------------------------------\n");

    int64_t a1[1] = {0};
    int64_t a2[2] = {0,0};

    /* (1) addr+deref of a let-local: *(&y) == y. y=7 -> 7. */
    check("(def main (x) (let (y 7) (deref (addr y))))", a1,1, 7,
          "deref(addr y), y=7");

    /* (2) deref a pointer passed through a let: p=&y; *p == y. y=11 -> 11. */
    check("(def main (x) (let (y 11) (let (p (addr y)) (deref p))))", a1,1, 11,
          "p=&y; *p, y=11");

    /* (3) deref in an arithmetic context: *p + x. y=5, x=3 -> 8. */
    { int64_t a[1]={3};
      check("(def main (x) (let (y 5) (let (p (addr y)) (+ (deref p) x))))",
            a,1, 8, "*p + x, y=5 x=3"); }

    /* (4) pointer to a MUTATED local (set y ...): *p sees the update. y:=20 ->20 */
    check("(def main (x) (let (y 1) (let (p (addr y)) (do (set y 20) (deref p)))))",
          a1,1, 20, "set y 20; *p");

    /* (5) pointer to a dynamic (param) local: *(&x) == x. x=42 -> 42. */
    { int64_t a[1]={42};
      check("(def main (x) (deref (addr x)))", a,1, 42, "*(&x), x=42"); }

    /* (6) deref of a pointer to a loop-carried local: sum via *p each trip.
     *     main(n)=: s=0,i=0,p=&s; while i<n: s += *p... (here just read-after) .
     *     Simpler loop-carried check: i counts to n via *(&i). n=4 -> i ends 4. */
    { int64_t a[1]={4};
      check("(def main (n) (let (i 0) (let (p (addr i)) "
            "(do (while (< (deref p) n) (set i (+ i 1))) (deref p)))))",
            a,1, 4, "while(*p<n) i++ ; *p, n=4"); }

    /* (7) two pointers to two distinct locals (singleton each): *p + *q. */
    check("(def main (x) (let (y 3) (let (z 9) (let (p (addr y)) (let (q (addr z)) "
          "(+ (deref p) (deref q)))))))", a1,1, 12, "*p + *q (y=3,z=9)");

    /* (8) deref drives an IF condition: if *p then 100 else 200. y=0 -> 200. */
    check("(def main (x) (let (y 0) (let (p (addr y)) (if (deref p) 100 200))))",
          a1,1, 200, "if *p ... , y=0");

    (void)a2;
    printf("------------------------------------------------------------\n");
    check_roundtrip("(def main (x) (let (y 7) (deref (addr y))))", "basic");
    check_roundtrip("(def main (x) (+ (deref (addr x)) (addr x)))", "nested");

    printf("------------------------------------------------------------\n");
    printf("POINTER ORACLE: %s\n", g_fail==0 ? "PASS" : "FAIL");
    return g_fail==0 ? 0 : 1;
}
