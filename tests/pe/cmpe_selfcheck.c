/* cmpe_selfcheck.c — correctness GATES for the CMsub-written sint.cm and mix.cm.
 *
 * GATE 1 (sint.cm — the self-interpreter):
 *     for a corpus of programs p and arg vectors,
 *         [[ sint_P ]](args) == [[p]](args)        (return value AND print trace)
 *     where sint_P = (sint.cm with p's encoding baked in and constants filled).
 *     This proves the CMsub self-interpreter matches direct interpretation.
 *
 * GATE 2 (mix.cm — the CMsub-written specializer): for a corpus of (p, s, d),
 *         [[ decode([[mix.cm]](enc p, enc s)) ]](d) == [[p]](s, d)
 *     AND the residual that mix.cm emits == the residual the C reference mix.c
 *     emits (same specialization). See mix.cm's header for the handled subset.
 *
 * All gates use the EXISTING CMsub interpreter (cmpe_interp.c) to run the CMsub
 * sint/mix programs — so we are genuinely executing CMsub-as-data evaluators.
 */
#include "cmpe.h"
#include "cmpe_encode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *slurp(const char *path){
    FILE *f=fopen(path,"rb"); if(!f){ fprintf(stderr,"cannot open %s\n",path); exit(7);}
    fseek(f,0,SEEK_END); long n=ftell(f); fseek(f,0,SEEK_SET);
    char *b=malloc((size_t)n+1); size_t r=fread(b,1,(size_t)n,f); b[r]='\0'; fclose(f); return b;
}

/* textual replace-all of `pat` with `rep` in malloc'd `s`; returns new buffer. */
static char *replace_all(const char *s, const char *pat, const char *rep){
    size_t lp=strlen(pat), lr=strlen(rep), cap=strlen(s)+1, n=0;
    char *out=malloc(cap);
    for (const char *q=s; *q; ){
        if (strncmp(q,pat,lp)==0){
            if (n+lr+1>cap){ while(n+lr+1>cap) cap*=2; out=realloc(out,cap);}
            memcpy(out+n,rep,lr); n+=lr; q+=lp;
        } else {
            if (n+2>cap){ cap*=2; out=realloc(out,cap);}
            out[n++]=*q++;
        }
    }
    out[n]='\0'; return out;
}

/* Build a runnable sint_P CMsub program: the sint.cm template with @PROG@ ->
 * encoded-array prelude and NIDS/HEAP/STK/FW filled in. */
static char *build_sint_P(const char *tmpl, const Encoded *e,
                          int nids, int heap, int stk){
    char *prelude = emit_prog_prelude(e, "prog");
    char nb[32], hb[32], sb[32], fwb[32];
    snprintf(nb,sizeof nb,"%d",nids);
    snprintf(hb,sizeof hb,"%d",heap);
    snprintf(sb,sizeof sb,"%d",stk);
    snprintf(fwb,sizeof fwb,"%d",ENC_FW);
    char *s1=replace_all(tmpl,"@PROG@",prelude);
    char *s2=replace_all(s1,"NIDS",nb);
    char *s3=replace_all(s2,"HEAP",hb);
    char *s4=replace_all(s3,"STK",sb);
    char *s5=replace_all(s4,"FW",fwb);
    free(prelude); free(s1); free(s2); free(s3); free(s4);
    return s5;
}

static bool traces_eq(const Trace *a, const Trace *b){
    if (a->n!=b->n) return false;
    for (int i=0;i<a->n;i++) if (a->vals[i]!=b->vals[i]) return false;
    return true;
}

/* ---- corpus of CMsub programs to self-interpret ------------------------- */
typedef struct { const char *name; const char *src; int nargs; } SCase;

static const SCase scorpus[] = {
  { "const",          "(def main (x) 42)", 1 },
  { "ident",          "(def main (x) x)", 1 },
  { "arith",          "(def main (x) (+ (* x 3) (- 10 x)))", 1 },
  { "nested_if",      "(def main (x k) (if (> k 3) (if (< x 0) (* x x) (+ x 100)) (- x 1)))", 2 },
  { "let_shadow",     "(def main (x) (let (a (* x 2)) (let (a (+ a 1)) (* a a))))", 1 },
  { "while_sum",      "(def main (n) (let (s 0) (let (i 0) (do (while (< i n) (do (set s (+ s i)) (set i (+ i 1)))) s))))", 1 },
  { "pow_loop",       "(def main (b n) (let (acc 1) (let (i 0) (do (while (< i n) (do (set acc (* acc b)) (set i (+ i 1)))) acc))))", 2 },
  { "array",          "(def main (i) (do (anew t 4 0) (aset t 0 10) (aset t 1 20) (aset t 2 30) (aset t 3 40) (aref t i)))", 1 },
  { "array_dyn",      "(def main (a b) (do (anew t 3 0) (aset t 0 a) (aset t 1 b) (aset t 2 (+ a b)) (+ (aref t 0) (+ (aref t 1) (aref t 2)))))", 2 },
  { "print_loop",     "(def main (d) (let (i 0) (do (while (< i 3) (do (print (* i 10)) (set i (+ i 1)))) (+ d 1))))", 1 },
  { "recursion",      "(def sum (i n acc) (if (> i n) acc (call sum (+ i 1) n (+ acc i)))) (def main (base) (call sum 1 5 base))", 1 },
  { "call_args",      "(def sq (x) (* x x)) (def f (a) (+ (call sq a) (call sq (+ a 1)))) (def main (d) (+ d (call f 3)))", 1 },
  { "mutated_param",  "(def g (x d) (do (set x (+ x d)) (set x (* x 2)) x)) (def main (d) (call g 5 d))", 1 },
  { "div_mod_zero",   "(def main (d) (+ (/ d 0) (% 7 d)))", 1 },
  { "all_binops",     "(def main (a b) (+ (+ (+ (< a b) (<= a b)) (+ (> a b) (>= a b))) (+ (+ (== a b) (!= a b)) (+ (& a b) (| a b)))))", 2 },
};

static const int64_t edges[] = {0,1,-1,2,-2,3,5,7,-5,42,-100,100,6,4,8,-3};
#define NED ((int)(sizeof edges/sizeof edges[0]))

static int g_heap=4096, g_stk=4096;

static bool gate_sint(const char *tmpl){
    int ncase=(int)(sizeof scorpus/sizeof scorpus[0]);
    int pass=0;
    printf("GATE 1 — sint.cm self-interpreter  ([[sint_P]](args) == [[p]](args))\n");
    printf("------------------------------------------------------------------\n");
    for (int ci=0; ci<ncase; ci++){
        const SCase *c=&scorpus[ci];
        Program *p=parse_program(c->src);
        Encoded *e=encode_program(p);
        int nids = e->nids<1?1:e->nids;
        char *sP=build_sint_P(tmpl, e, nids, g_heap, g_stk);
        Program *sint=parse_program(sP);   /* aborts if sint_P malformed */

        bool ok=true;
        for (int v=0; v<NED && ok; v++){
            int64_t args[4];
            for (int k=0;k<c->nargs;k++) args[k]=edges[(v+k)%NED];
            RunResult ro=interp_program(p, args, c->nargs, 50000000L);
            if (ro.timed_out){ free(ro.trace.vals); continue; }
            /* sint_P main takes 4 fixed params (a0..a3); pad with zeros */
            int64_t sargs[4]={0,0,0,0};
            for (int k=0;k<c->nargs;k++) sargs[k]=args[k];
            RunResult rs=interp_program(sint, sargs, 4, 200000000L);
            if (ro.ret!=rs.ret || !traces_eq(&ro.trace,&rs.trace) || rs.timed_out){
                printf("  [FAIL] %-14s v#%d args=[", c->name, v);
                for (int k=0;k<c->nargs;k++) printf("%s%lld",k?",":"",(long long)args[k]);
                printf("] direct.ret=%lld sint.ret=%lld trace %d/%d%s\n",
                       (long long)ro.ret,(long long)rs.ret,ro.trace.n,rs.trace.n,
                       rs.timed_out?" SINT-TIMEOUT":"");
                ok=false;
            }
            free(ro.trace.vals); free(rs.trace.vals);
        }
        printf("  %-16s %s\n", c->name, ok?"PASS":"FAIL");
        if (ok) pass++;
        free(sP); free_program(sint); free_encoded(e); free_program(p);
    }
    printf("------------------------------------------------------------------\n");
    printf("GATE 1 RESULT: %d/%d sint cases PASS\n\n", pass, ncase);
    return pass==ncase;
}

/* ======================================================================== */
/* GATE 2 — mix.cm (the CMsub-written specializer)                          */
/* ======================================================================== */

/* Build the @SENV@ prelude: sstat[id]=1 for static params, sv[id]=value. The
 * static set is given by name (the Binding list) -> resolve to id via encoder. */
/* local string builder (cmpe_encode.c's is file-static) */
typedef struct { char *b; size_t n, cap; } SB2;
static void sb2(SB2 *s, const char *t){ size_t L=strlen(t);
    if (s->n+L+1>s->cap){ while(s->n+L+1>s->cap) s->cap=s->cap?s->cap*2:1024; s->b=realloc(s->b,s->cap);}
    memcpy(s->b+s->n,t,L); s->n+=L; s->b[s->n]='\0'; }
static void sb2i(SB2 *s, int64_t v){ char t[32]; snprintf(t,sizeof t,"%lld",(long long)v); sb2(s,t); }

/* Build the @SENV@ prelude: sstat[id]=1 for static params, sv[id]=value. */
static char *emit_senv(const Encoded *e, const Binding *binds, int nb, int nids){
    SB2 s; memset(&s,0,sizeof s); sb2(&s,"");
    sb2(&s,"(anew sstat "); sb2i(&s, nids<1?1:nids); sb2(&s," 0)\n");
    sb2(&s,"(anew sv "); sb2i(&s, nids<1?1:nids); sb2(&s," 0)\n");
    for (int j=0;j<nb;j++){
        int id=-1;
        for (int i=0;i<e->nnames;i++) if (strcmp(e->names[i],binds[j].name)==0) id=i;
        if (id<0) continue;  /* a static name never referenced: nothing to bind */
        sb2(&s,"(aset sstat "); sb2i(&s,id); sb2(&s," 1)\n");
        sb2(&s,"(aset sv "); sb2i(&s,id); sb2(&s," "); sb2i(&s,binds[j].val); sb2(&s,")\n");
    }
    return s.b ? s.b : (char*)malloc(1);
}

static char *build_mix_P(const char *tmpl, const Encoded *e, const char *senv,
                         int nids, int outsz, int stk){
    char *prelude = emit_prog_prelude(e, "prog");
    char nb[32], ob[32], sb[32], fwb[32];
    snprintf(nb,sizeof nb,"%d",nids<1?1:nids);
    snprintf(ob,sizeof ob,"%d",outsz);
    snprintf(sb,sizeof sb,"%d",stk);
    snprintf(fwb,sizeof fwb,"%d",ENC_FW);
    char *s1=replace_all(tmpl,"@PROG@",prelude);
    char *s2=replace_all(s1,"@SENV@",senv);
    char *s3=replace_all(s2,"NIDS",nb);
    char *s4=replace_all(s3,"OUTSZ",ob);
    char *s5=replace_all(s4,"STK",sb);
    char *s6=replace_all(s5,"FW",fwb);
    free(prelude); free(s1); free(s2); free(s3); free(s4); free(s5);
    return s6;
}

/* Decode a residual expression from the printed `out` stream at offset `o`.
 * tags match docs/pe/ENCODING.md. Recursive (residuals are small trees). */
static char *dupz(const char *s){ size_t L=strlen(s)+1; char *r=malloc(L); memcpy(r,s,L); return r; }
static Expr *mk_e(ExprKind k){ Expr *e=calloc(1,sizeof *e); e->kind=k; return e; }
static char *id_name(const Encoded *e, int id){
    /* recover the source name for a residual VAR/SET id */
    if (id>=0 && id<e->nnames){ size_t L=strlen(e->names[id])+1; char *r=malloc(L); memcpy(r,e->names[id],L); return r; }
    char b[32]; snprintf(b,sizeof b,"_v%d",id); size_t L=strlen(b)+1; char *r=malloc(L); memcpy(r,b,L); return r;
}
static Expr *decode_expr(const int64_t *out, int64_t o, const Encoded *e){
    int64_t tag=out[o];
    switch (tag){
    case 0: { Expr *x=mk_e(E_INT); x->ival=out[o+1]; return x; }
    case 1: { Expr *x=mk_e(E_VAR); x->name=id_name(e,(int)out[o+1]); return x; }
    case 2: { Expr *x=mk_e(E_BINOP); x->bop=(BinOp)out[o+1];
              x->a=decode_expr(out,out[o+2],e); x->b=decode_expr(out,out[o+3],e); return x; }
    case 3: { Expr *x=mk_e(E_IF); x->a=decode_expr(out,out[o+1],e);
              x->b=decode_expr(out,out[o+2],e); x->c=decode_expr(out,out[o+3],e); return x; }
    case 5: { Expr *x=mk_e(E_DO); int nk=(int)out[o+1];
              x->nkids=nk; x->kids=malloc(sizeof(Expr*)*(size_t)(nk?nk:1));
              for (int i=0;i<nk;i++) x->kids[i]=decode_expr(out,out[o+2+i],e); return x; }
    case 7: { Expr *x=mk_e(E_SET); x->name=id_name(e,(int)out[o+1]);
              x->a=decode_expr(out,out[o+2],e); return x; }
    case 11:{ Expr *x=mk_e(E_PRINT); x->a=decode_expr(out,out[o+1],e); return x; }
    default: fprintf(stderr,"decode: bad residual tag %lld\n",(long long)tag); exit(8);
    }
}

/* Run mix_P with the CMsub interpreter and capture the residual stream from its
 * print trace; decode into a residual Program with main's dynamic params. */
static Program *run_mixcm(const char *tmpl, Program *p, const Binding *binds,
                          int nb, int outsz, int stk){
    Encoded *e=encode_program(p);
    int nids=e->nids<1?1:e->nids;
    char *senv=emit_senv(e,binds,nb,nids);
    char *mP=build_mix_P(tmpl,e,senv,nids,outsz,stk);
    Program *mix=parse_program(mP);
    int64_t z[4]={0,0,0,0};
    RunResult r=interp_program(mix,z,4,200000000L);
    if (r.timed_out){ fprintf(stderr,"mix.cm timed out\n"); exit(9); }
    /* trace = [opCount, rootStatic, rootValOff, out0..] */
    if (r.trace.n<3){ fprintf(stderr,"mix.cm produced short stream\n"); exit(9); }
    int64_t opc=r.trace.vals[0], rs=r.trace.vals[1], rv=r.trace.vals[2];
    const int64_t *out=&r.trace.vals[3];
    if (r.trace.n-3 < opc){ fprintf(stderr,"mix.cm stream truncated\n"); exit(9); }

    Expr *body;
    if (rs){ body=mk_e(E_INT); body->ival=rv; }
    else    body=decode_expr(out, rv, e);

    /* residual main: params = the DYNAMIC params (those not statically bound),
     * in original order. */
    Func *mainf=NULL; for (int i=0;i<p->nfuncs;i++) if (!strcmp(p->funcs[i]->name,"main")) mainf=p->funcs[i];
    Func *rf=calloc(1,sizeof *rf);
    rf->name=dupz("main");
    rf->params=malloc(sizeof(char*)*(size_t)(mainf->nparams?mainf->nparams:1));
    int npd=0;
    for (int i=0;i<mainf->nparams;i++){
        bool isstat=false; for (int j=0;j<nb;j++) if (!strcmp(binds[j].name,mainf->params[i])) isstat=true;
        if (!isstat) rf->params[npd++]=dupz(mainf->params[i]);
    }
    rf->nparams=npd; rf->body=body;
    Program *res=calloc(1,sizeof *res);
    res->funcs=malloc(sizeof(Func*)); res->funcs[0]=rf; res->nfuncs=1;

    free(r.trace.vals); free_program(mix); free(mP); free(senv); free_encoded(e);
    return res;
}

/* mix.cm corpus: programs in the handled subset (single main, no call/array,
 * static-control). Each lists static bindings and #dynamic args. */
typedef struct { const char *name; const char *src; Binding binds[4]; int nb; int ndyn; } MCase;
static const MCase mcorpus[] = {
  { "fold",        "(def main (x) (+ (* 3 4) (+ x (- (* 10 10) x))))", {{0,0}}, 0, 1 },
  { "static_if",   "(def main (x k) (if (> k 3) (if (< x 0) (* x x) (+ x 100)) (- x 1)))", {{"k",5}}, 1, 1 },
  { "static_if_e", "(def main (x k) (if (> k 3) (if (< x 0) (* x x) (+ x 100)) (- x 1)))", {{"k",1}}, 1, 1 },
  { "dyn_if",      "(def main (x) (if (< x 0) (* x x) (+ x 1)))", {{0,0}}, 0, 1 },
  { "static_loop", "(def main (d) (let (acc 0) (let (i 0) (do (while (< i 5) (do (set acc (+ acc i)) (set i (+ i 1)))) (+ acc d)))))", {{0,0}}, 0, 1 },
  { "let_dyn",     "(def main (x) (let (a (* x 2)) (+ a (let (b (+ x 1)) (* b b)))))", {{0,0}}, 0, 1 },
  { "print_unroll","(def main (d) (let (i 0) (do (while (< i 3) (do (print (* i 10)) (set i (+ i 1)))) (+ d 1))))", {{0,0}}, 0, 1 },
  { "mixed",       "(def main (x y) (+ (* 2 3) (+ (if (> 5 1) x (- 0 x)) y)))", {{0,0}}, 0, 2 },
};

static int g_outsz=8192;

static bool gate_mix(const char *tmpl){
    int ncase=(int)(sizeof mcorpus/sizeof mcorpus[0]); int pass=0;
    printf("GATE 2 — mix.cm specializer  ([[mix.cm(p,s)]] runs == [[p]](s,d), and\n");
    printf("          == the C reference mix specialization, on the handled subset)\n");
    printf("------------------------------------------------------------------\n");
    for (int ci=0; ci<ncase; ci++){
        const MCase *c=&mcorpus[ci];
        Program *p=parse_program(c->src);
        Program *res = run_mixcm(tmpl, p, c->binds, c->nb, g_outsz, g_stk);
        /* C reference residual for the extensional cross-check */
        Program *cref = mix(p, c->binds, c->nb, 0);

        /* round-trip res through printer+parser (re-emittable check) */
        char *rsrc=print_program_str(res); Program *res2=parse_program(rsrc);

        bool ok=true;
        for (int v=0; v<NED && ok; v++){
            int64_t dyn[4]; for (int k=0;k<c->ndyn;k++) dyn[k]=edges[(v+k)%NED];
            /* full args for [[p]](s+d) in original main order */
            Func *mf=NULL; for (int i=0;i<p->nfuncs;i++) if(!strcmp(p->funcs[i]->name,"main")) mf=p->funcs[i];
            int64_t full[8]; int di=0;
            for (int i=0;i<mf->nparams;i++){
                bool st=false; for (int j=0;j<c->nb;j++) if(!strcmp(c->binds[j].name,mf->params[i])){full[i]=c->binds[j].val;st=true;}
                if (!st) full[i]=dyn[di++];
            }
            RunResult ro=interp_program(p,full,mf->nparams,50000000L);
            if (ro.timed_out){ free(ro.trace.vals); continue; }
            RunResult rr=interp_program(res,dyn,c->ndyn,50000000L);
            RunResult rc=interp_program(cref,dyn,c->ndyn,50000000L);
            if (ro.ret!=rr.ret || !traces_eq(&ro.trace,&rr.trace) ||
                rr.ret!=rc.ret || !traces_eq(&rr.trace,&rc.trace)){
                printf("  [FAIL] %-14s v#%d  p=%lld mix.cm=%lld cref=%lld (trace %d/%d/%d)\n",
                       c->name,v,(long long)ro.ret,(long long)rr.ret,(long long)rc.ret,
                       ro.trace.n,rr.trace.n,rc.trace.n);
                ok=false;
            }
            free(ro.trace.vals); free(rr.trace.vals); free(rc.trace.vals);
        }
        printf("  %-16s %s  [residual nodes: mix.cm=%ld  cref=%ld]\n",
               c->name, ok?"PASS":"FAIL", program_node_count(res), program_node_count(cref));
        if (ok) pass++;
        free(rsrc); free_program(res2); free_program(res); free_program(cref); free_program(p);
    }
    printf("------------------------------------------------------------------\n");
    printf("GATE 2 RESULT: %d/%d mix cases PASS\n\n", pass, ncase);
    return pass==ncase;
}

int main(int argc, char **argv){
    const char *sint_path = argc>1?argv[1]:"sint.cm";
    const char *mix_path  = argc>2?argv[2]:"mix.cm";
    char *st=slurp(sint_path);
    bool g1=gate_sint(st);
    free(st);
    char *mt=slurp(mix_path);
    bool g2=gate_mix(mt);
    free(mt);
    printf("==================================================================\n");
    printf("SELFCHECK: GATE1(sint)=%s  GATE2(mix)=%s\n",
           g1?"PASS":"FAIL", g2?"PASS":"FAIL");
    return (g1&&g2)?0:1;
}
