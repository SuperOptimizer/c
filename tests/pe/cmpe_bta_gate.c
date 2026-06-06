/* cmpe_bta_gate.c — PE2 gates: BTA congruence + offline differential.
 *
 * For each corpus case:
 *   1. derive the entry BT division from the static bindings (bound param => S,
 *      the rest => D), run the congruent BTA;
 *   2. CONGRUENCE CHECKER must pass (no S node with a D dependency);
 *   3. specialize OFFLINE: p_s = mix_offline(p, bta, s);
 *   4. round-trip the residual through print+parse (re-emittable CMsub);
 *   5. DIFFERENTIAL: for MANY dynamic vectors d, assert
 *          [[p_s]](d) == [[p]](s + d)     (return value AND print trace)
 *   6. DETERMINISM: a second BTA+offline run yields a byte-identical residual.
 *
 * A failure at step 2 or 5 is the cardinal sin guard.
 */
#include "cmpe_bta.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *name;
    const char *src;
    Binding     binds[8];
    int         nbinds;
    int         ndyn;
    const char *note;
} Case;

static uint64_t g_lcg = 0x123456789abcdef0ULL;
static int64_t next_rand(void){
    g_lcg=g_lcg*6364136223846793005ULL+1442695040888963407ULL;
    int64_t v=(int64_t)(g_lcg>>11); return v%257-128;
}

static int build_full_args(Program *p,const Binding *binds,int nbinds,
                           const int64_t *dyn,int ndyn,int64_t *out,int outcap){
    Func *main=NULL;
    for(int i=0;i<p->nfuncs;i++) if(strcmp(p->funcs[i]->name,"main")==0) main=p->funcs[i];
    if(!main){ fprintf(stderr,"no main\n"); exit(5);}
    if(main->nparams>outcap){ fprintf(stderr,"too many params\n"); exit(5);}
    int di=0;
    for(int i=0;i<main->nparams;i++){
        const char *pn=main->params[i]; bool st=false;
        for(int j=0;j<nbinds;j++) if(strcmp(binds[j].name,pn)==0){ out[i]=binds[j].val; st=true; break; }
        if(!st){ if(di>=ndyn){ fprintf(stderr,"dyn underflow\n"); exit(5);} out[i]=dyn[di++]; }
    }
    return main->nparams;
}

static bool traces_equal(const Trace *a,const Trace *b){
    if(a->n!=b->n) return false;
    for(int i=0;i<a->n;i++) if(a->vals[i]!=b->vals[i]) return false;
    return true;
}

#define NVEC 200

/* build a BTDivision from the static bindings (static param names). */
static BTDivision make_div(const Case *c, const char **buf){
    int k=0; for(int i=0;i<c->nbinds;i++) buf[k++]=c->binds[i].name;
    BTDivision d; d.static_params=buf; d.nstatic=k; return d;
}

static bool run_case(const Case *c,int *on,int *rn,bool *cong_ok,bool *det_ok){
    Program *p=parse_program(c->src);
    const char *spbuf[8];
    BTDivision div=make_div(c,spbuf);

    BTA *bta=bta_run(p,&div);
    *cong_ok = bta_check_congruent(bta,p);

    Program *ps=mix_offline(p,bta,c->binds,c->nbinds,0);

    /* determinism: re-run BTA + offline, compare residual source text. */
    char *s1=print_program_str(ps);
    BTA *bta2=bta_run(p,&div);
    Program *ps2=mix_offline(p,bta2,c->binds,c->nbinds,0);
    char *s2=print_program_str(ps2);
    *det_ok = (strcmp(s1,s2)==0);
    bta_free(bta2); free_program(ps2);

    /* re-emittable check */
    Program *psr=parse_program(s1);

    if(on) *on=(int)program_node_count(p);
    if(rn) *rn=(int)program_node_count(ps);

    bool ok=true;
    int64_t dyn[8], full[16];
    static const int64_t edges[]={0,1,-1,2,-2,5,-5,127,-128,42,100,-100,3,7};
    int nedge=(int)(sizeof edges/sizeof edges[0]);
    for(int v=0;v<NVEC&&ok;v++){
        for(int k=0;k<c->ndyn;k++){ if(v<nedge) dyn[k]=edges[(v+k)%nedge]; else dyn[k]=next_rand(); }
        int nfull=build_full_args(p,c->binds,c->nbinds,dyn,c->ndyn,full,16);
        RunResult ro=interp_program(p,full,nfull,50000000L);
        if(ro.timed_out){ free(ro.trace.vals); continue; }
        RunResult rs=interp_program(ps,dyn,c->ndyn,50000000L);
        if(ro.ret!=rs.ret||!traces_equal(&ro.trace,&rs.trace)||rs.timed_out){
            fprintf(stderr,"  [FAIL] case '%s' vec#%d dyn=[",c->name,v);
            for(int k=0;k<c->ndyn;k++) fprintf(stderr,"%s%lld",k?",":"",(long long)dyn[k]);
            fprintf(stderr,"] orig.ret=%lld res.ret=%lld trace %d/%d%s\n",
                (long long)ro.ret,(long long)rs.ret,ro.trace.n,rs.trace.n,
                rs.timed_out?" RES-TIMEOUT":"");
            ok=false;
        }
        free(ro.trace.vals); free(rs.trace.vals);
    }

    free(s1); free(s2);
    free_program(psr); free_program(ps); bta_free(bta); free_program(p);
    return ok;
}

/* same corpus as the online gate (cmpe_harness.c) */
static const Case corpus[] = {
  { "pow_static_n",
    "(def main (b n)"
    " (let (acc 1) (let (i 0)"
    "  (do (while (< i n) (do (set acc (* acc b)) (set i (+ i 1)))) acc))))",
    {{"n",6}},1,1,"static loop fully unrolled (n=6)" },
  { "pow_both_dynamic",
    "(def main (b n)"
    " (let (acc 1) (let (i 0)"
    "  (do (while (< i n) (do (set acc (* acc b)) (set i (+ i 1)))) acc))))",
    {{0}},0,2,"dynamic loop residualized" },
  { "static_dynamic_if",
    "(def main (x k)"
    " (if (> k 3) (if (< x 0) (* x x) (+ x 100)) (- x 1)))",
    {{"k",5}},1,1,"outer if folds, inner residualizes" },
  { "static_dynamic_if_else",
    "(def main (x k)"
    " (if (> k 3) (if (< x 0) (* x x) (+ x 100)) (- x 1)))",
    {{"k",1}},1,1,"outer if folds to else" },
  { "poly_recursion_sum",
    "(def sum (i n acc) (if (> i n) acc (call sum (+ i 1) n (+ acc i))))"
    "(def main (base) (call sum 1 5 base))",
    {{0}},0,1,"polyvariant recursion -> call chain" },
  { "poly_recursion_static_base",
    "(def sum (i n acc) (if (> i n) acc (call sum (+ i 1) n (+ acc i))))"
    "(def main (base mul) (call sum 1 base (* base mul)))",
    {{"base",4}},1,1,"base static, mul dynamic" },
  { "array_lookup_dynamic_idx",
    "(def main (idx)"
    " (do (anew t 4 0) (aset t 0 10) (aset t 1 20) (aset t 2 30)"
    "     (aset t 3 40) (aref t idx)))",
    {{0}},0,1,"static table, lifted by dynamic index" },
  { "array_dynamic_writes",
    "(def main (a b)"
    " (do (anew t 3 0) (aset t 0 a) (aset t 1 b) (aset t 2 (+ a b))"
    "     (+ (aref t 0) (+ (aref t 1) (aref t 2)))))",
    {{0}},0,2,"dynamic array from the start" },
  { "nested_static_calls",
    "(def sq (x) (* x x))"
    "(def f (a) (+ (call sq a) (call sq (+ a 1))))"
    "(def main (d) (+ d (call f 3)))",
    {{0}},0,1,"static inner call folds" },
  { "static_loop_with_print",
    "(def main (d)"
    " (let (i 0) (do (while (< i 3) (do (print (* i 10)) (set i (+ i 1)))) (+ d 1))))",
    {{0}},0,1,"unrolled loop preserves print trace" },
  { "div_mod_by_zero_total",
    "(def main (d) (+ (/ d 0) (% 7 d)))",
    {{0}},0,1,"totality: /0 and %0 = 0" },
  { "mutated_param",
    "(def g (x d) (do (set x (+ x d)) (set x (* x 2)) x))"
    "(def main (d) (call g 5 d))",
    {{0}},0,1,"static-but-mutated param -> residual var" },
  { "while_dynamic_trip",
    "(def main (n)"
    " (let (s 0) (let (i 0) (do (while (< i n) (do (set s (+ s i)) (set i (+ i 1)))) s))))",
    {{0}},0,1,"dynamic trip -> residual loop" },
  { "mixed_static_dynamic_arith",
    "(def main (x) (+ (* 3 4) (+ x (- (* 10 10) x))))",
    {{0}},0,1,"constant folding of static subexprs" },
  { "shadowing_let",
    "(def main (x) (let (a (* x 2)) (let (a (+ a 1)) (* a a))))",
    {{0}},0,1,"let shadowing with dynamic binding" },
};

int main(void){
    int npass=0,nfail=0,ncong=0,ndet=0;
    long ton=0,trn=0;
    int n=(int)(sizeof corpus/sizeof corpus[0]);
    printf("CMsub OFFLINE BTA gate: %d cases x %d dynamic vectors each\n",n,NVEC);
    printf("  checks: [C]ongruent BTA  [D]eterministic residual  [diff] correctness\n");
    printf("------------------------------------------------------------------\n");
    for(int i=0;i<n;i++){
        int on=0,rn=0; bool cong=false,det=false;
        bool ok=run_case(&corpus[i],&on,&rn,&cong,&det);
        ton+=on; trn+=rn;
        if(cong) ncong++; if(det) ndet++;
        if(ok&&cong&&det) npass++; else nfail++;
        printf("  %-28s %s  C=%s D=%s  [nodes %d->%d]  %s\n",
               corpus[i].name, (ok&&cong&&det)?"PASS":"FAIL",
               cong?"ok":"BAD", det?"ok":"BAD", on,rn, corpus[i].note);
    }
    printf("------------------------------------------------------------------\n");
    printf("RESULT: %d/%d cases PASS  (%d fail)\n",npass,n,nfail);
    printf("  congruence-checker: %d/%d   determinism: %d/%d\n",ncong,n,ndet,n);
    printf("  total residual nodes %ld vs original %ld\n",trn,ton);
    return nfail==0?0:1;
}
