/* cmpe_mt_oracle.c — RUNG-3 oracle: MULTI-TARGET POINTERS / WEAK UPDATE.
 *
 * The interp is CONCRETE: a pointer is still a single runtime loc-id (an env
 * index). A multi-target pointer p = (if cond (addr x) (addr y)) evaluates to
 * x's OR y's loc-id depending on cond AT RUNTIME — the multi-target-ness is a
 * spec-time / BTA property, not a runtime one. So the interp needs NO new
 * machinery for rung 3; this oracle confirms the concrete semantics the mix_mt
 * self-application gate (cmpe_cogen_mt.c) specializes against:
 *   - (deref p) where p may point to {x,y}: reads the cell cond actually picks.
 *   - (setp p v)  WEAK UPDATE: writes the cell cond actually picks; reading
 *     BOTH x and y afterward confirms exactly one changed (the other intact),
 *     which is the concrete ground truth a SOUND weak update must preserve.
 *   - singleton pointers still strong-update (rung 1/2 unchanged).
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
    printf("  %-40s ret=%-7lld want=%-7lld %s%s\n",
           note, (long long)r.ret, (long long)want_ret,
           ok ? "OK" : "FAIL", r.timed_out ? " (timeout)" : "");
    if (!ok) g_fail++;
    free(r.trace.vals);
    free_program(p);
}

int main(void){
    printf("MULTI-TARGET POINTER ORACLE — interp weak-update vs hand-computed\n");
    printf("----------------------------------------------------------------\n");

    /* (1) deref of a may-{x,y} pointer: cond picks the cell. x=10,y=20. */
    const char *deref =
      "(def main (c) (let (x 10) (let (y 20) "
      "(let (p (if c (addr x) (addr y))) (deref p)))))";
    { int64_t a[1]={1}; check(deref,a,1,10,"c=1: *p reads x"); }
    { int64_t a[1]={0}; check(deref,a,1,20,"c=0: *p reads y"); }

    /* (2) WEAK UPDATE: *p=99; read x*1000+y. Exactly ONE of x,y changed —
     *     the one cond selected; the other keeps its original value. */
    const char *store =
      "(def main (c) (let (x 10) (let (y 20) "
      "(let (p (if c (addr x) (addr y))) (do (setp p 99) (+ (* x 1000) y))))))";
    { int64_t a[1]={1}; check(store,a,1,99020,"c=1: *p=99 -> x=99,y=20"); }
    { int64_t a[1]={0}; check(store,a,1,10099,"c=0: *p=99 -> x=10,y=99"); }

    /* (3) weak update then deref the SAME pointer: must read back 99 either way. */
    const char *storeback =
      "(def main (c) (let (x 10) (let (y 20) "
      "(let (p (if c (addr x) (addr y))) (do (setp p 99) (deref p))))))";
    { int64_t a[1]={1}; check(storeback,a,1,99,"c=1: *p=99; *p==99"); }
    { int64_t a[1]={0}; check(storeback,a,1,99,"c=0: *p=99; *p==99"); }

    /* (4) THREE-target {x,y,z} via nested if (c2 selects y vs z). x=1,y=2,z=3. */
    const char *three =
      "(def main (c d) (let (x 1) (let (y 2) (let (z 3) "
      "(let (p (if c (addr x) (if d (addr y) (addr z)))) (deref p))))))";
    { int64_t a[2]={1,0}; check(three,a,2,1,"c=1: *p reads x"); }
    { int64_t a[2]={0,1}; check(three,a,2,2,"c=0,d=1: *p reads y"); }
    { int64_t a[2]={0,0}; check(three,a,2,3,"c=0,d=0: *p reads z"); }

    /* (5) SINGLETON fast path unchanged: p=&x (no if) strong-updates. */
    const char *single =
      "(def main (c) (let (x 10) (let (p (addr x)) (do (setp p 7) x))))";
    { int64_t a[1]={1}; check(single,a,1,7,"singleton *p=7; read x==7"); }

    /* (6) weak update does NOT touch a third unrelated local w. x,y in set; w out.
     *     w stays 5 regardless of cond. read w. */
    const char *untouched =
      "(def main (c) (let (x 10) (let (y 20) (let (w 5) "
      "(let (p (if c (addr x) (addr y))) (do (setp p 99) w))))))";
    { int64_t a[1]={1}; check(untouched,a,1,5,"c=1: weak store leaves w==5"); }
    { int64_t a[1]={0}; check(untouched,a,1,5,"c=0: weak store leaves w==5"); }

    /* (7) value stored is DYNAMIC (param-derived): *p = c+50. c=1 -> x=51. */
    const char *dynval =
      "(def main (c) (let (x 10) (let (y 20) "
      "(let (p (if c (addr x) (addr y))) (do (setp p (+ c 50)) (+ (* x 1000) y))))))";
    { int64_t a[1]={1}; check(dynval,a,1,51020,"c=1: *p=c+50 -> x=51"); }
    { int64_t a[1]={0}; check(dynval,a,1,10050,"c=0: *p=c+50 -> y=50"); }

    printf("----------------------------------------------------------------\n");
    printf("MULTI-TARGET POINTER ORACLE: %s\n", g_fail==0 ? "PASS" : "FAIL");
    return g_fail==0 ? 0 : 1;
}
