/* cmpe_ptr_store_oracle.c — Rung-2 oracle test for the POINTER STORE.
 *
 * Verifies the reference interpreter's (setp p e) == *p = e semantics against
 * HAND-COMPUTED expected values, independent of any specializer. The crux is
 * ALIASING-TO-THE-VARIABLE: because a pointer's loc-id IS the pointee variable's
 * own env cell, a store through the pointer mutates the variable, so a later read
 * of the VARIABLE (not just via *p) must observe the new value. This is the
 * ground truth the mix_ps.cm self-application gate (cmpe_cogen_ps.c) checks.
 *
 * Semantics under test (rung 2: *p = e store, strong update, singleton points-to):
 *   (setp p e) -> writes e into the cell named by loc-id p; returns e.
 *   OOB loc-id store -> no-op (totality, mirrors array OOB-write).
 *   read-back: store via *p, read via (deref p) AND via the variable name.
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
    printf("  %-34s ret=%-6lld want=%-6lld %s%s\n",
           note, (long long)r.ret, (long long)want_ret,
           ok ? "OK" : "FAIL", r.timed_out ? " (timeout)" : "");
    if (!ok) g_fail++;
    free(r.trace.vals);
    free_program(p);
}

static void check_roundtrip(const char *src, const char *note){
    Program *p = parse_program(src);
    char *s = print_program_str(p);
    Program *p2 = parse_program(s);
    char *s2 = print_program_str(p2);
    int ok = strcmp(s, s2) == 0;
    printf("  roundtrip %-22s %s\n", note, ok ? "OK" : "FAIL");
    if (!ok){ g_fail++; printf("    a=%s    b=%s\n", s, s2); }
    free(s); free(s2); free_program(p); free_program(p2);
}

int main(void){
    printf("POINTER STORE ORACLE — interp (setp p e) == *p=e vs hand-computed\n");
    printf("------------------------------------------------------------------\n");

    int64_t a1[1] = {0};

    /* (1) store then deref the SAME pointer: *p=5; *p == 5. */
    check("(def main (x) (let (y 0) (let (p (addr y)) (do (setp p 5) (deref p)))))",
          a1,1, 5, "*p=5; *p");

    /* (2) ALIASING-TO-THE-VARIABLE: p=&y; *p=7; read y (the VARIABLE) == 7.
     *     The store must be visible through the variable name, not just *p. */
    check("(def main (x) (let (y 0) (let (p (addr y)) (do (setp p 7) y))))",
          a1,1, 7, "p=&y; *p=7; read y (var)");

    /* (3) store-via-pointer then read both ways must agree: *p + y, *p=9 -> 18. */
    check("(def main (x) (let (y 0) (let (p (addr y)) (do (setp p 9) (+ (deref p) y)))))",
          a1,1, 18, "*p=9; (+ *p y) both see 9");

    /* (4) (do (setp (addr x) 5) (deref (addr x))) == 5 — anonymous addr each time. */
    check("(def main (x) (do (setp (addr x) 5) (deref (addr x))))",
          a1,1, 5, "(setp &x 5)(deref &x)");

    /* (5) store through an ALIASED pointer copy: q=&y; p=q; *p=7; y == 7. */
    check("(def main (x) (let (y 0) (let (q (addr y)) (let (p q) "
          "(do (setp p 7) y)))))", a1,1, 7, "q=&y; p=q; *p=7; y");

    /* (6) store a DYNAMIC (param-derived) value: *p = x+1; *p. x=4 -> 5. */
    { int64_t a[1]={4};
      check("(def main (x) (let (y 0) (let (p (addr y)) (do (setp p (+ x 1)) (deref p)))))",
            a,1, 5, "*p=x+1; *p, x=4"); }

    /* (7) STORE IN A LOOP: p=&s; while i<n: *p = *p + i ; i++. n=4 -> s=0+0+1+2+3=6.
     *     The store mutates s each trip via the pointer; read s after. */
    { int64_t a[1]={4};
      check("(def main (n) (let (s 0) (let (i 0) (let (p (addr s)) "
            "(do (while (< i n) (do (setp p (+ (deref p) i)) (set i (+ i 1)))) s)))))",
            a,1, 6, "loop: *p=*p+i ; read s, n=4"); }

    /* (8) overwrite via pointer overrides an earlier direct set: y:=3 then *p=8; y. */
    check("(def main (x) (let (y 0) (let (p (addr y)) (do (set y 3) (setp p 8) y))))",
          a1,1, 8, "y:=3; *p=8; y");

    /* (9) two distinct pointers, independent strong updates: *p=1,*q=2; *p*10+*q. */
    check("(def main (x) (let (y 0) (let (z 0) (let (p (addr y)) (let (q (addr z)) "
          "(do (setp p 1) (setp q 2) (+ (* (deref p) 10) (deref q))))))))",
          a1,1, 12, "*p=1;*q=2; *p*10+*q");

    /* (10) setp returns the stored value: (+ (setp p 6) 1) == 7. */
    check("(def main (x) (let (y 0) (let (p (addr y)) (+ (setp p 6) 1))))",
          a1,1, 7, "(+ (setp p 6) 1) == 7");

    /* (11) store through &x where x is the dynamic param: *(&x)=11; x. -> 11. */
    { int64_t a[1]={4};
      check("(def main (x) (do (setp (addr x) 11) x))", a,1, 11, "*(&x)=11; x"); }

    printf("------------------------------------------------------------------\n");
    check_roundtrip("(def main (x) (let (y 0) (let (p (addr y)) (do (setp p 5) (deref p)))))",
                    "store");
    check_roundtrip("(def main (x) (setp (addr x) (+ x 1)))", "store-dyn");

    printf("------------------------------------------------------------------\n");
    printf("POINTER STORE ORACLE: %s\n", g_fail==0 ? "PASS" : "FAIL");
    return g_fail==0 ? 0 : 1;
}
