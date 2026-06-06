/* cmpe_struct_oracle.c — oracle test for the STRUCT rung.
 *
 * Verifies the reference interpreter's (snew s NF init)/(sget s f)/(sset s f e)
 * semantics against HAND-COMPUTED expected values, independent of any specializer.
 * This is the ground truth the mix_st.cm self-application gate (cmpe_cogen_st.c)
 * compares against, so it must be pinned first.
 *
 * Semantics under test (fixed-shape struct, ALWAYS-STATIC field literal index):
 *   (snew s NF init) -> allocate a struct s of NF fields, each = init
 *   (sget s f)       -> read field f (f a STATIC literal), OOB field -> 0
 *   (sset s f e)     -> write field f (f a STATIC literal), OOB field -> no-op,
 *                       returns the stored value
 * A struct is a contiguous group of NF scalar cells (the array cell machinery,
 * accessed by a static field index). The PARTIALLY-STATIC property (one field
 * static, another dynamic) is a property of the SPECIALIZER, not the interpreter
 * — here every value is concrete, so we simply check the round-trips are correct.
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
    printf("STRUCT ORACLE — interp (snew/sget/sset) vs hand-computed\n");
    printf("------------------------------------------------------------\n");

    int64_t a1[1] = {0};

    /* (1) snew + sget the init value: s has 2 fields each init 7; sget s 0 -> 7. */
    check("(def main (x) (do (snew s 2 7) (sget s 0)))", a1,1, 7,
          "snew s 2 7; sget s 0");

    /* (2) sset then sget the same field: field 1 := 5; read it -> 5. */
    check("(def main (x) (do (snew s 2 0) (sset s 1 5) (sget s 1)))", a1,1, 5,
          "sset s 1 5; sget s 1");

    /* (3) two distinct fields hold distinct values (no cross-field clobber).
     *     field0:=3, field1:=9 -> sget0 + sget1 = 12. */
    check("(def main (x) (do (snew s 2 0) (sset s 0 3) (sset s 1 9) "
          "(+ (sget s 0) (sget s 1))))", a1,1, 12,
          "two fields independent (3,9)->12");

    /* (4) PARTIALLY-STATIC shape (at the value level): field0 holds a constant,
     *     field1 holds the dynamic param x. sget0 + sget1 = 10 + x. x=4 -> 14. */
    { int64_t a[1]={4};
      check("(def main (x) (do (snew s 2 0) (sset s 0 10) (sset s 1 x) "
            "(+ (sget s 0) (sget s 1))))", a,1, 14,
            "field0 static(10) field1 dyn(x=4)->14"); }

    /* (5) OOB field read -> 0 (totality): a 2-field struct, sget field 5 -> 0. */
    check("(def main (x) (do (snew s 2 7) (sget s 5)))", a1,1, 0,
          "OOB sget s 5 -> 0");

    /* (6) OOB field write -> no-op (totality): sset field 9 then read field 0
     *     (unchanged at init 1) -> 1. */
    check("(def main (x) (do (snew s 2 1) (sset s 9 42) (sget s 0)))", a1,1, 1,
          "OOB sset s 9 no-op; sget s 0 ->1");

    /* (7) struct field ACCUMULATED IN A LOOP: field0 sums 0..n-1. n=5 -> 10. */
    { int64_t a[1]={5};
      check("(def main (n) (do (snew s 1 0) (let (i 0) "
            "(do (while (< i n) (do (sset s 0 (+ (sget s 0) i)) (set i (+ i 1)))) "
            "(sget s 0)))))", a,1, 10,
            "loop accumulate field0, n=5 -> 10"); }

    /* (8) struct field drives an IF condition: field0=0 -> else branch (200). */
    check("(def main (x) (do (snew s 1 0) (if (sget s 0) 100 200)))", a1,1, 200,
          "if (sget s 0) ... , field0=0");

    /* (9) strong update: overwrite a field's value, read sees the latest. */
    check("(def main (x) (do (snew s 1 1) (sset s 0 8) (sset s 0 3) (sget s 0)))",
          a1,1, 3, "double sset -> latest (3)");

    /* (10) field value carrying a dynamic computed expr: field0 := x*x+1, read
     *      back. x=3 -> 10. */
    { int64_t a[1]={3};
      check("(def main (x) (do (snew s 1 0) (sset s 0 (+ (* x x) 1)) (sget s 0)))",
            a,1, 10, "field0:=x*x+1, x=3 ->10"); }

    printf("------------------------------------------------------------\n");
    check_roundtrip("(def main (x) (do (snew s 2 7) (sget s 0)))", "basic");
    check_roundtrip("(def main (x) (do (snew s 3 0) (sset s 1 (+ x 1)) (sget s 1)))",
                    "with-expr");

    printf("------------------------------------------------------------\n");
    printf("STRUCT ORACLE: %s\n", g_fail==0 ? "PASS" : "FAIL");
    return g_fail==0 ? 0 : 1;
}
