/* cmpe_hp3_oracle.c — HEAP rung-3 (k>=1 precise cells) oracle: CONCRETE
 * cons/car/cdr/setcar/setcdr + precise-cell + k=1-tree ground truth.
 *
 * The interp is CONCRETE (a cons is a cons); precise-vs-summary is a SPEC-TIME
 * property, not an interp one. This oracle confirms the concrete ground truth
 * the k>=1 gate (cmpe_cogen_hp3.c) specializes against — fresh-cell field reads,
 * a both-static cell, a small tree read at the root, and (regression) a loop-
 * built list summed by a dynamic-length walk (must stay a summary).
 *
 * The interp is CONCRETE: (cons a b) makes a REAL 2-field heap record with a
 * REAL address; car/cdr read its fields; setcar/setcdr mutate them. A list is a
 * chain of real cells linked by cdr. Summary-ness (one abstract cell per cons
 * SITE, k=0) is a SPEC-TIME / BTA property, NOT an interp property — exactly as
 * multi-target-ness was concrete-at-runtime in rung 3. So the interp needs only
 * a real (fixed-capacity) heap; this oracle confirms the concrete ground truth
 * the heap self-application gate (cmpe_cogen_hp.c) specializes against:
 *   - cons/car/cdr round-trips,
 *   - setcar/setcdr mutation read back,
 *   - a STATIC-SHAPE list with DYNAMIC contents summed by a statically-bounded
 *     traversal (the headline subject: shape static, contents residualize),
 *   - a recursive cdr-walk down a fixed-length list.
 */
#include "cmpe.h"
#include <stdio.h>
#include <stdlib.h>

static int g_fail = 0;
static void check(const char *src, const int64_t *args, int nargs,
                  int64_t want_ret, const char *note){
    Program *p = parse_program(src);
    RunResult r = interp_program(p, args, nargs, 50000000L);
    int ok = (!r.timed_out && r.ret == want_ret);
    printf("  %-44s ret=%-9lld want=%-9lld %s%s\n",
           note, (long long)r.ret, (long long)want_ret,
           ok ? "OK" : "FAIL", r.timed_out ? " (timeout)" : "");
    if (!ok) g_fail++;
    free(r.trace.vals);
    free_program(p);
}

int main(void){
    printf("HEAP ORACLE — concrete cons/car/cdr/setcar/setcdr vs hand-computed\n");
    printf("-----------------------------------------------------------------\n");

    /* (1) cons + car/cdr round-trip. p=(cons 7 9). car=7, cdr=9. */
    const char *rt =
      "(def main (n) (let (p (cons 7 9)) (+ (* (car p) 100) (cdr p))))";
    { int64_t a[1]={0}; check(rt,a,1,709,"(cons 7 9): car*100+cdr == 709"); }

    /* (2) car of a DYNAMIC content: (cons n (+ n 1)). n=5 -> car=5,cdr=6. */
    const char *dyn =
      "(def main (n) (let (p (cons n (+ n 1))) (+ (* (car p) 100) (cdr p))))";
    { int64_t a[1]={5}; check(dyn,a,1,506,"(cons n n+1): n=5 -> 506"); }
    { int64_t a[1]={8}; check(dyn,a,1,809,"(cons n n+1): n=8 -> 809"); }

    /* (3) setcar / setcdr mutation read back. */
    const char *mut =
      "(def main (n) (let (p (cons 1 2)) (do (setcar p 30) (setcdr p 40) "
      "(+ (* (car p) 100) (cdr p)))))";
    { int64_t a[1]={0}; check(mut,a,1,3040,"setcar 30; setcdr 40 -> 3040"); }

    /* (4) a 3-cell STATIC-SHAPE list with DYNAMIC contents; sum it with a
     *     statically-bounded traversal (car + car(cdr) + car(cdr(cdr))).
     *     list = [n, n+1, n+2]. sum = 3n+3.  n=10 -> 33. */
    const char *sum3 =
      "(def main (n) (let (l (cons n (cons (+ n 1) (cons (+ n 2) 0)))) "
      "(+ (car l) (+ (car (cdr l)) (car (cdr (cdr l)))))))";
    { int64_t a[1]={10}; check(sum3,a,1,33,"static-shape 3-list, dyn contents: 3n+3"); }
    { int64_t a[1]={0};  check(sum3,a,1,3, "n=0 -> 3"); }

    /* (5) recursive cdr-walk that SUMS a fixed-length (4) list. The list is
     *     built statically-shaped; sumlist walks cdr until the null (0)
     *     terminator. contents dynamic (n..n+3). sum = 4n+6. n=1 -> 10. */
    const char *walk =
      "(def sumlist (p) (if (== p 0) 0 (+ (car p) (call sumlist (cdr p)))))"
      "(def main (n) (let (l (cons n (cons (+ n 1) (cons (+ n 2) "
      "(cons (+ n 3) 0))))) (call sumlist l)))";
    { int64_t a[1]={1}; check(walk,a,1,10,"recursive cdr-walk sum: 4n+6, n=1 ->10"); }
    { int64_t a[1]={5}; check(walk,a,1,26,"recursive cdr-walk sum: n=5 ->26"); }

    /* (6) a RECURSIVE (self-loop) shape: build a 2-cell list, setcdr the tail
     *     back to the head -> a cycle. Walk it a STATICALLY-BOUNDED number of
     *     steps (3 cars) to confirm the cycle is concrete. head=10,next=20.
     *     cars: 10, 20, 10 -> sum 40. */
    const char *cyc =
      "(def main (n) (let (h (cons 10 0)) (let (t (cons 20 h)) "
      "(do (setcdr h t) "
      "(+ (car h) (+ (car (cdr h)) (car (cdr (cdr h)))))))))";
    { int64_t a[1]={0}; check(cyc,a,1,40,"cyclic self-loop shape, 3 cars -> 40"); }

    /* (7) null/OOB totality: car of null (0) -> 0; setcar of null -> no-op. */
    const char *nul =
      "(def main (n) (do (setcar 0 99) (+ (car 0) (cdr 0))))";
    { int64_t a[1]={0}; check(nul,a,1,0,"car/cdr/setcar of null -> 0 (totality)"); }

    /* ════════ RUNG 2 — UNBOUNDED HEAP: a CONS INSIDE THE LOOP BODY ════════ *
     * One allocation SITE, runtime-many concrete cells (n DYNAMIC). The
     * concrete heap handles this directly (real cells, real while). These
     * confirm the ground truth the rung-2 gate specializes against. */

    /* (8) cons-in-a-loop: build n nodes (each car=x), read car of the head.
     *     car=x for n>=1, 0 for n=0 (empty list -> null). */
    const char *clh =
      "(def main (n x) (let (p 0) (do "
      "(while (< 0 n) (do (set p (cons x p)) (set n (- n 1)))) (car p))))";
    { int64_t a[2]={5,7};  check(clh,a,2,7, "cons-in-loop, car head: n=5,x=7 -> 7"); }
    { int64_t a[2]={1,9};  check(clh,a,2,9, "cons-in-loop, car head: n=1,x=9 -> 9"); }
    { int64_t a[2]={0,7};  check(clh,a,2,0, "cons-in-loop, n=0 EDGE -> 0 (empty)"); }

    /* (9) cons-in-a-loop then DYNAMIC-LENGTH cdr-walk SUM. n nodes each x;
     *     sum = n*x. The walk length is the dynamic n. */
    const char *cls =
      "(def sumlist (p) (if (== p 0) 0 (+ (car p) (call sumlist (cdr p))))) "
      "(def main (n x) (let (p 0) (do "
      "(while (< 0 n) (do (set p (cons x p)) (set n (- n 1)))) (call sumlist p))))";
    { int64_t a[2]={5,7};  check(cls,a,2,35,"cons-in-loop + dyn-len walk sum: 5*7=35"); }
    { int64_t a[2]={3,10}; check(cls,a,2,30,"cons-in-loop + dyn-len walk sum: 3*10=30"); }
    { int64_t a[2]={0,7};  check(cls,a,2,0, "cons-in-loop + walk: n=0 EDGE -> 0"); }

    /* (10) car(cdr head): second element = x for n>=2, else 0. */
    const char *cl2 =
      "(def main (n x) (let (p 0) (do "
      "(while (< 0 n) (do (set p (cons x p)) (set n (- n 1)))) (car (cdr p)))))";
    { int64_t a[2]={3,7}; check(cl2,a,2,7,"cons-in-loop, car(cdr head): n=3,x=7 -> 7"); }
    { int64_t a[2]={1,7}; check(cl2,a,2,0,"cons-in-loop, car(cdr head): n=1 -> 0 (singleton)"); }

    /* ════════ RUNG 3 — k>=1 PRECISE FRESH CELLS (ground truth) ════════ */

    /* (k1) fresh cell, static car + dynamic cdr: car+cdr == k + x. */
    const char *kstatic =
      "(def main (k x) (let (p (cons k x)) (+ (car p) (cdr p))))";
    { int64_t a[2]={3,5};  check(kstatic,a,2,8, "precise cell car+cdr: k=3,x=5 -> 8"); }

    /* (k4) k=1 TREE: t=(cons k (cons x 0)); car t + car(cdr t) == k + x. */
    const char *ktree =
      "(def main (k x) (let (t (cons k (cons x 0))) (+ (car t) (car (cdr t)))))";
    { int64_t a[2]={4,6};  check(ktree,a,2,10,"k=1 tree root+near-root: 4+6 -> 10"); }

    /* (k5) straight-line strong update then read: setcar 7 -> 7 + cdr. */
    const char *kset =
      "(def main (k x) (let (p (cons k x)) (do (setcar p 7) (+ (car p) (cdr p)))))";
    { int64_t a[2]={3,5};  check(kset,a,2,12,"strong setcar 7 then car+cdr: 7+5 -> 12"); }

    printf("-----------------------------------------------------------------\n");
    printf("HEAP ORACLE: %s\n", g_fail==0 ? "PASS" : "FAIL");
    return g_fail==0 ? 0 : 1;
}
