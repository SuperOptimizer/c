/* cmpe_harness.c — the differential CORRECTNESS GATE for mix.
 *
 * The PE analog of the self-host gate. For each corpus triple (program p,
 * static bindings s, dynamic-arg generators), we compute  p_s = mix(p, s),
 * then assert for MANY dynamic vectors d:
 *
 *     [[p_s]](d)  ==  [[p]](s + d)          (return value AND print trace)
 *
 * A failure here is the cardinal sin (residual computes a different function),
 * so the gate must pass on the ENTIRE corpus. We also re-parse the residual via
 * print_program_str -> parse_program to confirm the residual is well-formed,
 * re-emittable CMsub (output language subset of input language).
 *
 * Determinism: dynamic vectors come from a fixed LCG seed; no wall-clock, no
 * randomness that varies run to run.
 */
#include "cmpe.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- a corpus entry ----------------------------------------------------- */
typedef struct {
    const char *name;
    const char *src;        /* CMsub program text                          */
    Binding     binds[8];   /* static bindings for main's params           */
    int         nbinds;
    /* main param order: the static-bound names are filled by s; the rest are
     * dynamic and supplied in the order they appear in main's params. */
    int         ndyn;       /* number of dynamic args main takes            */
    const char *note;
} Case;

/* deterministic pseudo-random dynamic value generator */
static uint64_t g_lcg = 0x123456789abcdef0ULL;
static int64_t next_rand(void) {
    g_lcg = g_lcg * 6364136223846793005ULL + 1442695040888963407ULL;
    /* spread across a useful range incl. negatives and small values */
    int64_t v = (int64_t)(g_lcg >> 11);
    return v % 257 - 128;   /* [-128,128] — small so loops/arrays exercise */
}

/* Build the full argument vector for [[p]](s+d): we must place static values
 * and dynamic values in the ORIGINAL main parameter order. We re-parse main to
 * get its param names, match static bindings by name, fill the rest from d. */
static int build_full_args(Program *p, const Binding *binds, int nbinds,
                           const int64_t *dyn, int ndyn,
                           int64_t *out, int outcap) {
    /* find main */
    Func *main = NULL;
    for (int i=0;i<p->nfuncs;i++) if (strcmp(p->funcs[i]->name,"main")==0) main=p->funcs[i];
    if (!main) { fprintf(stderr,"no main\n"); exit(5); }
    if (main->nparams > outcap) { fprintf(stderr,"too many params\n"); exit(5); }
    int di=0;
    for (int i=0;i<main->nparams;i++) {
        const char *pn = main->params[i];
        bool isstat=false;
        for (int j=0;j<nbinds;j++) if (strcmp(binds[j].name,pn)==0){ out[i]=binds[j].val; isstat=true; break; }
        if (!isstat) {
            if (di>=ndyn){ fprintf(stderr,"dyn arg underflow\n"); exit(5);}
            out[i]=dyn[di++];
        }
    }
    return main->nparams;
}

static bool traces_equal(const Trace *a, const Trace *b) {
    if (a->n != b->n) return false;
    for (int i=0;i<a->n;i++) if (a->vals[i]!=b->vals[i]) return false;
    return true;
}

#define NVEC 200

static bool run_case(const Case *c, int *out_orig_nodes, int *out_res_nodes,
                     long *out_orig_steps_total, long *out_res_steps_total) {
    Program *p = parse_program(c->src);

    /* specialize */
    Program *ps = mix(p, c->binds, c->nbinds, 0);

    /* round-trip the residual through the printer+parser (re-emittable check) */
    char *res_src = print_program_str(ps);
    Program *ps2 = parse_program(res_src);   /* aborts on malformed residual */

    if (out_orig_nodes) *out_orig_nodes = (int)program_node_count(p);
    if (out_res_nodes)  *out_res_nodes  = (int)program_node_count(ps);

    bool ok = true;
    int64_t dyn[8];
    int64_t full[16];
    long orig_steps_total=0, res_steps_total=0;

    /* edge vectors first, then random */
    static const int64_t edges[] = {0,1,-1,2,-2,5,-5,127,-128,42,100,-100,3,7};
    int nedge = (int)(sizeof edges/sizeof edges[0]);

    for (int v=0; v<NVEC && ok; v++) {
        for (int k=0;k<c->ndyn;k++) {
            if (v < nedge) dyn[k] = edges[(v+k) % nedge];
            else           dyn[k] = next_rand();
        }
        int nfull = build_full_args(p, c->binds, c->nbinds, dyn, c->ndyn, full, 16);

        /* [[p]](s+d) — use a generous step budget; skip if it times out */
        RunResult ro = interp_program(p, full, nfull, 50000000L);
        if (ro.timed_out) { free(ro.trace.vals); continue; }

        /* [[p_s]](d) */
        RunResult rs = interp_program(ps, dyn, c->ndyn, 50000000L);

        long ro_steps = 0, rs_steps = 0; (void)ro_steps;(void)rs_steps;

        if (ro.ret != rs.ret || !traces_equal(&ro.trace, &rs.trace) || rs.timed_out) {
            fprintf(stderr, "  [FAIL] case '%s' vec#%d: dyn=[", c->name, v);
            for (int k=0;k<c->ndyn;k++) fprintf(stderr,"%s%lld",k?",":"",(long long)dyn[k]);
            fprintf(stderr, "] orig.ret=%lld res.ret=%lld trace.n %d/%d%s\n",
                    (long long)ro.ret,(long long)rs.ret, ro.trace.n, rs.trace.n,
                    rs.timed_out?" RES-TIMEOUT":"");
            ok=false;
        }
        free(ro.trace.vals); free(rs.trace.vals);
        (void)orig_steps_total;(void)res_steps_total;
    }
    if (out_orig_steps_total) *out_orig_steps_total=0;
    if (out_res_steps_total)  *out_res_steps_total=0;

    free(res_src);
    free_program(ps2);
    free_program(ps);
    free_program(p);
    return ok;
}

/* ---- the corpus --------------------------------------------------------- */
static const Case corpus[] = {
  { "pow_static_n",
    "(def main (b n)"
    " (let (acc 1) (let (i 0)"
    "  (do (while (< i n) (do (set acc (* acc b)) (set i (+ i 1)))) acc))))",
    {{"n",6}}, 1, 1, "static loop fully unrolled (n=6)" },

  { "pow_both_dynamic",
    "(def main (b n)"
    " (let (acc 1) (let (i 0)"
    "  (do (while (< i n) (do (set acc (* acc b)) (set i (+ i 1)))) acc))))",
    {{0}}, 0, 2, "dynamic loop residualized (no static binding)" },

  { "static_dynamic_if",
    "(def main (x k)"
    " (if (> k 3) (if (< x 0) (* x x) (+ x 100)) (- x 1)))",
    {{"k",5}}, 1, 1, "outer if folds (k static), inner residualizes" },

  { "static_dynamic_if_else",
    "(def main (x k)"
    " (if (> k 3) (if (< x 0) (* x x) (+ x 100)) (- x 1)))",
    {{"k",1}}, 1, 1, "outer if folds to else-branch" },

  { "poly_recursion_sum",
    "(def sum (i n acc) (if (> i n) acc (call sum (+ i 1) n (+ acc i))))"
    "(def main (base) (call sum 1 5 base))",
    {{0}}, 0, 1, "polyvariant recursion specialized to a call chain" },

  { "poly_recursion_static_base",
    "(def sum (i n acc) (if (> i n) acc (call sum (+ i 1) n (+ acc i))))"
    "(def main (base mul) (call sum 1 base (* base mul)))",
    {{"base",4}}, 1, 1, "base static (loop bound + arg), mul dynamic" },

  { "array_lookup_dynamic_idx",
    "(def main (idx)"
    " (do (anew t 4 0) (aset t 0 10) (aset t 1 20) (aset t 2 30)"
    "     (aset t 3 40) (aref t idx)))",
    {{0}}, 0, 1, "static table built, lifted by dynamic index" },

  { "array_dynamic_writes",
    "(def main (a b)"
    " (do (anew t 3 0) (aset t 0 a) (aset t 1 b) (aset t 2 (+ a b))"
    "     (+ (aref t 0) (+ (aref t 1) (aref t 2)))))",
    {{0}}, 0, 2, "dynamic array from the start" },

  { "nested_static_calls",
    "(def sq (x) (* x x))"
    "(def f (a) (+ (call sq a) (call sq (+ a 1))))"
    "(def main (d) (+ d (call f 3)))",
    {{0}}, 0, 1, "static inner call folds to a constant" },

  { "static_loop_with_print",
    "(def main (d)"
    " (let (i 0) (do (while (< i 3) (do (print (* i 10)) (set i (+ i 1)))) (+ d 1))))",
    {{0}}, 0, 1, "unrolled loop preserves print trace order" },

  { "div_mod_by_zero_total",
    "(def main (d) (+ (/ d 0) (% 7 d)))",
    {{0}}, 0, 1, "totality: /0 and %0 defined as 0" },

  { "mutated_param",
    "(def g (x d) (do (set x (+ x d)) (set x (* x 2)) x))"
    "(def main (d) (call g 5 d))",
    {{0}}, 0, 1, "static-but-mutated param becomes residual variable" },

  { "while_dynamic_trip",
    "(def main (n)"
    " (let (s 0) (let (i 0) (do (while (< i n) (do (set s (+ s i)) (set i (+ i 1)))) s))))",
    {{0}}, 0, 1, "dynamic trip count -> residual loop (no unroll)" },

  { "mixed_static_dynamic_arith",
    "(def main (x) (+ (* 3 4) (+ x (- (* 10 10) x))))",
    {{0}}, 0, 1, "constant folding of static subexpressions" },

  { "shadowing_let",
    "(def main (x) (let (a (* x 2)) (let (a (+ a 1)) (* a a))))",
    {{0}}, 0, 1, "let shadowing with dynamic binding" },
};

int main(void) {
    int npass=0, nfail=0;
    long total_orig_nodes=0, total_res_nodes=0;
    int ncases = (int)(sizeof corpus/sizeof corpus[0]);
    printf("CMsub mix differential gate: %d cases x %d dynamic vectors each\n",
           ncases, NVEC);
    printf("------------------------------------------------------------------\n");
    for (int i=0;i<ncases;i++) {
        int on=0,rn=0; long os=0,rs=0;
        bool ok = run_case(&corpus[i], &on, &rn, &os, &rs);
        total_orig_nodes += on; total_res_nodes += rn;
        printf("  %-28s %s  [nodes %d->%d]  %s\n",
               corpus[i].name, ok?"PASS":"FAIL", on, rn, corpus[i].note);
        if (ok) npass++; else nfail++;
    }
    printf("------------------------------------------------------------------\n");
    printf("RESULT: %d/%d cases PASS  (%d fail)\n", npass, ncases, nfail);
    printf("total residual nodes %ld vs original %ld\n",
           total_res_nodes, total_orig_nodes);
    return nfail==0 ? 0 : 1;
}
