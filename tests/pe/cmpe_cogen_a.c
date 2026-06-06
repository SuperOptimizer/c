/* cmpe_cogen_a.c — mix_a.cm: SUBJECT ARRAYS for the self-applicable mix.
 *
 * mix_a.cm = mix_m2.cm (memoized polyvariance + recursion) + subject anew/aref/
 * aset (the last CMsub feature). The array is ARITY-RAISED into a STATIC HANDLE
 * (id/length/static-content-flag/base — all in id-indexed STATIC arrays
 * ais/astc/alen/acb) and DYNAMIC CONTENTS (a flat `acont` store whose values are
 * the dynamic pval under self-application). The fold-vs-residualize decision is
 * an OUTPUT decision keyed ONLY on STATIC quantities (astc[id], and the index
 * child's TAG — a LITERAL index folds, reading its value from the STATIC prog
 * structure; a non-literal/dynamic index residualizes). A dynamic index, dynamic
 * init/value, or an array touched inside a residualized loop LIFTS the array
 * (emits a residual anew + per-element aset reconstructing current contents) and
 * forces contents dynamic — congruence — while keeping the array STRUCTURE
 * static. No value ever reaches cnode, so the AST-walk dispatch stays static.
 *
 * The residual is MULTI-FUNCTION; the output stream protocol carries a variant
 * table (fnid, ndyn, param-ids, bodyoff) before the main root, decoded here into
 * a multi-function Program (main + variant_k functions), and the residual now
 * also contains ANEW/AREF/ASET nodes (decoder extended for tags 8/9/10).
 *
 * GATES (host mix_offline + interp = ORACLE):
 *   M-A : mix_a.cm correctness on the subset INCL. ARRAYS. A corpus with a static
 *         array+static indices (folds), a static array+dynamic index (lifted ->
 *         residual aref), a dynamic-content array, aset/aref store-load, an array
 *         in a loop (sum a[i]), a dynamic-index write: [[decode(interp(mix_a,S,
 *         sv))]](d) == [[S]](sv,d) AND == C-ref. Vary dynamic inputs AND indices.
 *   M-3 : the LITERAL 3rd projection of mix_a WITH ARRAYS. cogen = mix_offline(
 *         mix_a, {prog=S STATIC, pval=DYNAMIC, sv=DYNAMIC}). cnode/cst/sp + the
 *         memo/array control stay STATIC; cogen lands dispatch-free; MIRAGE CHECK:
 *         run cogen as a compiler, run its emitted residual == [[S]](sv,d).
 */
#include "cmpe_bta.h"
#include "cmpe_encode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------- string utilities --------------------------------------------- */
static char *slurp(const char *path){
    FILE *f=fopen(path,"rb"); if(!f){ fprintf(stderr,"cannot open %s\n",path); exit(7);}
    fseek(f,0,SEEK_END); long n=ftell(f); fseek(f,0,SEEK_SET);
    char *b=malloc((size_t)n+1); size_t r=fread(b,1,(size_t)n,f); b[r]='\0'; fclose(f); return b;
}
static char *replace_all(const char *s, const char *pat, const char *rep){
    size_t lp=strlen(pat), lr=strlen(rep), cap=strlen(s)+1, n=0;
    char *out=malloc(cap);
    for (const char *q=s; *q; ){
        if (strncmp(q,pat,lp)==0){
            if (n+lr+1>cap){ while(n+lr+1>cap) cap*=2; out=realloc(out,cap);}
            memcpy(out+n,rep,lr); n+=lr; q+=lp;
        } else { if (n+2>cap){ cap*=2; out=realloc(out,cap);} out[n++]=*q++; }
    }
    out[n]='\0'; return out;
}
typedef struct { char *b; size_t n, cap; } SB;
static void sbs(SB *s,const char *t){ size_t L=strlen(t);
    if(s->n+L+1>s->cap){ while(s->n+L+1>s->cap) s->cap=s->cap?s->cap*2:1024; s->b=realloc(s->b,s->cap);}
    memcpy(s->b+s->n,t,L); s->n+=L; s->b[s->n]='\0'; }
static void sbi(SB *s,int64_t v){ char t[32]; snprintf(t,sizeof t,"%lld",(long long)v); sbs(s,t); }
static char *dupz(const char *s){ size_t L=strlen(s)+1; char *r=malloc(L); memcpy(r,s,L); return r; }

static bool traces_eq(const Trace *a, const Trace *b){
    if (a->n!=b->n) return false;
    for (int i=0;i<a->n;i++) if (a->vals[i]!=b->vals[i]) return false;
    return true;
}

/* ---- residual-stream decoder (multi-function: main + variant_k) ---------- */
static Expr *mk_e(ExprKind k){ Expr *e=calloc(1,sizeof *e); e->kind=k; return e; }
static char *id_name(const Encoded *e, int id){
    if (id>=0 && id<e->nnames){ size_t L=strlen(e->names[id])+1; char *r=malloc(L); memcpy(r,e->names[id],L); return r; }
    char b[32]; snprintf(b,sizeof b,"_v%d",id); size_t L=strlen(b)+1; char *r=malloc(L); memcpy(r,b,L); return r;
}
static char *variant_name(int vidx){
    char b[32]; snprintf(b,sizeof b,"variant_%d",vidx); return dupz(b);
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
    case 6: { Expr *x=mk_e(E_WHILE); x->a=decode_expr(out,out[o+1],e);
              x->b=decode_expr(out,out[o+2],e); return x; }
    case 7: { Expr *x=mk_e(E_SET); x->name=id_name(e,(int)out[o+1]);
              x->a=decode_expr(out,out[o+2],e); return x; }
    case 8: { Expr *x=mk_e(E_ANEW); x->name=id_name(e,(int)out[o+1]);
              x->a=decode_expr(out,out[o+2],e); x->b=decode_expr(out,out[o+3],e); return x; }
    case 9: { Expr *x=mk_e(E_AREF); x->name=id_name(e,(int)out[o+1]);
              x->a=decode_expr(out,out[o+2],e); return x; }
    case 10:{ Expr *x=mk_e(E_ASET); x->name=id_name(e,(int)out[o+1]);
              x->a=decode_expr(out,out[o+2],e); x->b=decode_expr(out,out[o+3],e); return x; }
    case 11:{ Expr *x=mk_e(E_PRINT); x->a=decode_expr(out,out[o+1],e); return x; }
    case 12:{ Expr *x=mk_e(E_CALL); x->name=variant_name((int)out[o+1]);
              int nk=(int)out[o+2]; x->nkids=nk; x->kids=malloc(sizeof(Expr*)*(size_t)(nk?nk:1));
              for (int i=0;i<nk;i++) x->kids[i]=decode_expr(out,out[o+3+i],e); return x; }
    default: fprintf(stderr,"decode: bad residual tag %lld\n",(long long)tag); exit(8);
    }
}
/* Multi-function stream layout:
 *   t[0]=op  t[1]=nvar
 *   then per variant k: fnid, ndyn, ndyn*param-id, bodyoff
 *   then rootstatic, rootval
 *   then out[0..op)
 */
static Program *assemble_residual(const int64_t *t, int tn, const Encoded *e,
                                  Program *subject, const char *static_name){
    if (tn<2){ fprintf(stderr,"short residual stream\n"); exit(9); }
    int64_t opc=t[0]; int nvar=(int)t[1];
    int idx=2;
    /* per-variant header */
    typedef struct { int vidx; int ndyn; int *pids; int64_t bodyoff; } VH;
    VH *vh=calloc((size_t)(nvar?nvar:1),sizeof *vh);
    for (int k=0;k<nvar;k++){
        if (idx+2>tn){ fprintf(stderr,"variant header truncated\n"); exit(9); }
        /* fnid (orig) ignored for decode; vidx is positional k */
        idx++;                       /* fnid */
        int ndyn=(int)t[idx++];
        vh[k].vidx=k; vh[k].ndyn=ndyn;
        vh[k].pids=malloc(sizeof(int)*(size_t)(ndyn?ndyn:1));
        for (int j=0;j<ndyn;j++) vh[k].pids[j]=(int)t[idx++];
        vh[k].bodyoff=t[idx++];
    }
    if (idx+2>tn){ fprintf(stderr,"residual stream missing root\n"); exit(9); }
    int64_t rs=t[idx++], rv=t[idx++];
    const int64_t *out=&t[idx];
    if (tn-idx < opc){ fprintf(stderr,"residual stream truncated (out)\n"); exit(9); }

    Func *mainf=NULL; for(int i=0;i<subject->nfuncs;i++) if(!strcmp(subject->funcs[i]->name,"main")) mainf=subject->funcs[i];
    int nfuncs=1+nvar;
    Program *res=calloc(1,sizeof *res);
    res->funcs=malloc(sizeof(Func*)*(size_t)nfuncs); res->nfuncs=nfuncs;

    /* main */
    Expr *body;
    if (rs){ body=mk_e(E_INT); body->ival=rv; }
    else    body=decode_expr(out,rv,e);
    Func *rf=calloc(1,sizeof *rf); rf->name=dupz("main");
    rf->params=malloc(sizeof(char*)*(size_t)(mainf->nparams?mainf->nparams:1));
    int npd=0;
    for(int i=0;i<mainf->nparams;i++)
        if(strcmp(mainf->params[i],static_name)!=0) rf->params[npd++]=dupz(mainf->params[i]);
    rf->nparams=npd; rf->body=body;
    res->funcs[0]=rf;

    /* variants */
    for (int k=0;k<nvar;k++){
        Func *vf=calloc(1,sizeof *vf); vf->name=variant_name(k);
        vf->nparams=vh[k].ndyn;
        vf->params=malloc(sizeof(char*)*(size_t)(vh[k].ndyn?vh[k].ndyn:1));
        for (int j=0;j<vh[k].ndyn;j++) vf->params[j]=id_name(e,vh[k].pids[j]);
        vf->body=decode_expr(out,vh[k].bodyoff,e);
        res->funcs[1+k]=vf;
        free(vh[k].pids);
    }
    free(vh);
    return res;
}

/* ---- leaf-value mask ----------------------------------------------------- */
static void mark_leaf(const Encoded *e, char *isv){
    int base=ENC_FUNC_BASE;
    int *work=malloc(sizeof(int)*(size_t)(e->n+1)); int wn=0;
    for(int f=0; f<e->nfuncs; f++) work[wn++]=(int)e->data[base+f*ENC_FW+1];
    char *seen=calloc((size_t)e->n,1);
    while(wn){
        int o=work[--wn];
        if(o<0||o>=e->n||seen[o]) continue; seen[o]=1;
        int64_t tag=e->data[o];
        switch(tag){
        case T_INT: isv[o+1]=1; break;
        case T_VAR: break;
        case T_BINOP: work[wn++]=(int)e->data[o+2]; work[wn++]=(int)e->data[o+3]; break;
        case T_IF: work[wn++]=(int)e->data[o+1]; work[wn++]=(int)e->data[o+2]; work[wn++]=(int)e->data[o+3]; break;
        case T_LET: work[wn++]=(int)e->data[o+2]; work[wn++]=(int)e->data[o+3]; break;
        case T_DO: { int nk=(int)e->data[o+1]; for(int i=0;i<nk;i++) work[wn++]=(int)e->data[o+2+i]; break; }
        case T_WHILE: work[wn++]=(int)e->data[o+1]; work[wn++]=(int)e->data[o+2]; break;
        case T_SET: work[wn++]=(int)e->data[o+2]; break;
        case T_ANEW: work[wn++]=(int)e->data[o+2]; work[wn++]=(int)e->data[o+3]; break;
        case T_AREF: work[wn++]=(int)e->data[o+2]; break;
        case T_ASET: work[wn++]=(int)e->data[o+2]; work[wn++]=(int)e->data[o+3]; break;
        case T_PRINT: work[wn++]=(int)e->data[o+1]; break;
        case T_CALL: { int nk=(int)e->data[o+2]; for(int i=0;i<nk;i++) work[wn++]=(int)e->data[o+3+i]; break; }
        default: break;
        }
    }
    free(work); free(seen);
}

/* ---- template builders --------------------------------------------------- */
static char *senv_fixed(const Encoded *e, const char *sname, int64_t v, int nids){
    int sid=-1; for(int i=0;i<e->nnames;i++) if(!strcmp(e->names[i],sname)) sid=i;
    SB s={0}; sbs(&s,"(anew sstat "); sbi(&s,nids); sbs(&s," 0)\n");
    sbs(&s,"(anew sv "); sbi(&s,nids); sbs(&s," 0)\n");
    if(sid>=0){ sbs(&s,"(aset sstat "); sbi(&s,sid); sbs(&s," 1)\n");
                sbs(&s,"(aset sv "); sbi(&s,sid); sbs(&s," "); sbi(&s,v); sbs(&s,")\n"); }
    return s.b?s.b:dupz("");
}
static char *senv_dyn(const Encoded *e, const char *sname, int nids){
    int sid=-1; for(int i=0;i<e->nnames;i++) if(!strcmp(e->names[i],sname)) sid=i;
    SB s={0}; sbs(&s,"(anew sstat "); sbi(&s,nids); sbs(&s," 0)\n");
    sbs(&s,"(anew sv "); sbi(&s,nids); sbs(&s," 0)\n");
    if(sid>=0){ sbs(&s,"(aset sstat "); sbi(&s,sid); sbs(&s," 1)\n");
                sbs(&s,"(aset sv "); sbi(&s,sid); sbs(&s," a0)\n"); }
    return s.b?s.b:dupz("");
}
static char *pval_prelude(const Encoded *e, const char *dyn){
    char *isv=calloc((size_t)e->n,1); mark_leaf(e,isv);
    SB s={0}; sbs(&s,"(anew pval "); sbi(&s,e->n); sbs(&s," 0)\n");
    for(int i=0;i<e->n;i++) if(isv[i]){
        sbs(&s,"(aset pval "); sbi(&s,i); sbs(&s," (+ "); sbs(&s,dyn); sbs(&s," "); sbi(&s,e->data[i]); sbs(&s,"))\n");
    }
    free(isv);
    return s.b?s.b:dupz("");
}
static char *build_mix(const char *tmpl, const Encoded *e, const char *pval,
                       const char *senv, int nids, int outsz, int stk){
    char *prelude=emit_prog_prelude(e,"prog");
    char nb[32],ob[32],sb[32],fwb[32];
    snprintf(nb,sizeof nb,"%d",nids); snprintf(ob,sizeof ob,"%d",outsz);
    snprintf(sb,sizeof sb,"%d",stk);  snprintf(fwb,sizeof fwb,"%d",ENC_FW);
    char *s1=replace_all(tmpl,"@PROG@",prelude);
    char *sp=replace_all(s1,"@PVAL@",pval);
    char *s2=replace_all(sp,"@SENV@",senv);
    char *s3=replace_all(s2,"NIDS",nb); char *s4=replace_all(s3,"OUTSZ",ob);
    char *s5=replace_all(s4,"STK",sb);  char *s6=replace_all(s5,"FW",fwb);
    /* HEAP: flat subject-array element store (acont/acois). Sized generously. */
    char hb[32]; snprintf(hb,sizeof hb,"%d",outsz);
    char *s7=replace_all(s6,"HEAP",hb);
    free(prelude); free(s1); free(sp); free(s2); free(s3); free(s4); free(s5); free(s6);
    return s7;
}

/* ======================================================================== */
/* corpus — prior call corpus (now MEMOIZED) + RECURSIVE subjects.            */
/* ======================================================================== */
typedef struct { const char *name; const char *src; const char *stat; int ndyn; bool rec; } MCase;
static const MCase corpus[] = {
  /* ---- carryover: a couple of prior non-array subjects must still hold ---- */
  { "sl_fold","(def main (x k) (+ (* k k) x))","k",1,false },
  { "c_simple","(def add (a b) (+ a b)) (def main (x k) (call add x k))","k",1,false },
  { "fact_dyn","(def fact (n) (if (== n 0) 1 (* n (call fact (- n 1))))) "
               "(def main (x k) (+ (call fact x) k))","k",1,true },

  /* ════════════════ SUBJECT ARRAYS (the new feature) ════════════════════ */
  /* (1) STATIC array, STATIC indices -> folds entirely to a constant + x.
   *     a[0]=k(static), a[1]=7; read a[0]+a[1] -> static fold, no residual array. */
  { "a_staticfold","(def main (x k) (do (anew a 3 0) (aset a 0 k) (aset a 1 7) "
                    "(+ (aref a 0) (+ (aref a 1) x))))","k",1,false },
  /* (2) STATIC-content array, DYNAMIC index -> lifted to residual array + (aref a x). */
  { "a_dynidx","(def main (x k) (do (anew a 4 0) (aset a 0 k) (aset a 1 (+ k 1)) "
               "(aset a 2 (+ k 2)) (aset a 3 (+ k 3)) (aref a x)))","k",1,false },
  /* (3) DYNAMIC-content array (anew init is dynamic x): lifts at anew. read a[0]. */
  { "a_dyncontent","(def main (x k) (do (anew a 2 x) (+ (aref a 0) k)))","k",1,false },
  /* (4) aset then aref store-load (dynamic value into static index) -> residual. */
  { "a_storeload","(def main (x k) (do (anew a 2 0) (aset a 0 (+ x k)) (aref a 0)))","k",1,false },
  /* (5) ARRAY IN A LOOP — the classic: sum a[i] for i in 0..n. Loop-carried vars
   *     (i counter, s accumulator) are main PARAMS (the established WHILE idiom:
   *     a forced-dynamic loop var must be residual-visible, i.e. a dynamic param —
   *     a LET-local counter is the pre-existing mix_w out-of-subset boundary, NOT
   *     an array limitation). a[j]=k+j (static contents); the dynamic index `i`
   *     lifts the array; the residual is (residual array)+(residual while reading
   *     (aref a i)). Static param k folds into the contents. main (i s k). */
  { "a_loopsum","(def main (i s k) (do (anew a 5 0) (aset a 0 k) (aset a 1 (+ k 1)) "
                "(aset a 2 (+ k 2)) (aset a 3 (+ k 3)) (aset a 4 (+ k 4)) "
                "(do (while (< i 5) (do (set s (+ s (aref a i))) (set i (+ i 1)))) s)))","k",2,false },
  /* (6) dynamic-index WRITE then read: a[x]=k+1 (dyn idx) -> lift; then a[0] read. */
  { "a_dynwrite","(def main (x k) (do (anew a 4 9) (aset a x (+ k 1)) (+ (aref a 0) (aref a x))))","k",1,false },
  /* (7) static array fully static -> folds to pure constant (no residual array, no x). */
  { "a_allstatic","(def main (x k) (do (anew a 2 0) (aset a 0 5) (aset a 1 6) "
                  "(+ (aref a 0) (aref a 1))))","k",1,false },
};
#define NC ((int)(sizeof corpus/sizeof corpus[0]))
static const int64_t edges[] = {0,1,2,3,5,4,6,7,8,9,10,1,3,2};
#define NED ((int)(sizeof edges/sizeof edges[0]))
static const int64_t svals[] = {0,1,2,3,5,4,6};
#define NSV ((int)(sizeof svals/sizeof svals[0]))
static int g_outsz=200000, g_stk=20000;

/* run interpreted mix_m with sv FIXED to v and pval leaves shifted by `shift`. */
static Program *run_mix(const char *tmpl, Program *S, Encoded *e,
                        const char *sname, int64_t v, int64_t shift){
    int nids=e->nids<1?1:e->nids;
    char *senv=senv_fixed(e,sname,v,nids);
    char shbuf[32]; snprintf(shbuf,sizeof shbuf,"%lld",(long long)shift);
    char *pval=pval_prelude(e,shbuf);
    char *mP=build_mix(tmpl,e,pval,senv,nids,g_outsz,g_stk);
    Program *mix_m=parse_program(mP);
    int64_t z[4]={0,0,0,0};
    RunResult r=interp_program(mix_m,z,4,2000000000L);
    if(r.timed_out){ fprintf(stderr,"mix_m.cm timed out on %s\n",sname); exit(9); }
    Program *res=assemble_residual(r.trace.vals,r.trace.n,e,S,sname);
    free(r.trace.vals); free_program(mix_m); free(mP); free(senv); free(pval);
    return res;
}

/* ======================================================================== */
/* GATE M-A — mix_m.cm correctness (subset INCL. RECURSION).                 */
/* ======================================================================== */
static bool gateMA(const char *tmpl){
    int pass=0, nrec=0, ncase_total=0;
    printf("GATE M-A — mix_a.cm correctness (subset INCL. SUBJECT ARRAYS anew/aref/aset)\n");
    printf("  [[ decode(interp(mix_a,S,sv)) ]](d) == [[S]](sv,d) AND == C-ref mix\n");
    printf("--------------------------------------------------------------------\n");
    for(int ci=0;ci<NC;ci++){
        const MCase *c=&corpus[ci];
        Program *S=parse_program(c->src);
        Encoded *e=encode_program(S);
        Func *mf=NULL; for(int i=0;i<S->nfuncs;i++) if(!strcmp(S->funcs[i]->name,"main")) mf=S->funcs[i];
        bool ok=true; long nodes=0; int nfuncs=0;
        for(int si=0; si<NSV && ok; si++){
            int64_t v=svals[si];
            Program *res=run_mix(tmpl,S,e,c->stat,v,0);
            nodes=program_node_count(res); nfuncs=res->nfuncs;
            if(si==0 && getenv("DUMP_RESIDUAL") && !strcmp(c->name,getenv("DUMP_RESIDUAL"))){
                char *s=print_program_str(res);
                printf("----- residual for %s (sv=%lld) -----\n%s\n-----\n",c->name,(long long)v,s);
                free(s);
            }
            Binding b={c->stat,v}; Program *cref=mix(S,&b,1,0);
            for(int vi=0; vi<NED && ok; vi++){
                int64_t dyn[4]; for(int k=0;k<c->ndyn;k++) dyn[k]=edges[(vi+k)%NED];
                int64_t full[8]; int di=0;
                for(int i=0;i<mf->nparams;i++)
                    full[i]= (!strcmp(mf->params[i],c->stat))? v : dyn[di++];
                RunResult ro=interp_program(S,full,mf->nparams,50000000L);
                if(ro.timed_out){ free(ro.trace.vals); continue; }
                RunResult rr=interp_program(res,dyn,c->ndyn,50000000L);
                RunResult rc=interp_program(cref,dyn,c->ndyn,50000000L);
                ncase_total++;
                if(ro.ret!=rr.ret || !traces_eq(&ro.trace,&rr.trace) ||
                   rr.ret!=rc.ret || !traces_eq(&rr.trace,&rc.trace) || rr.timed_out){
                    printf("  [FAIL] %-9s v=%lld dyn0=%lld  S=%lld mix_m=%lld cref=%lld%s\n",
                           c->name,(long long)v,(long long)dyn[0],
                           (long long)ro.ret,(long long)rr.ret,(long long)rc.ret,
                           rr.timed_out?" RES-TIMEOUT":"");
                    ok=false;
                }
                free(ro.trace.vals); free(rr.trace.vals); free(rc.trace.vals);
            }
            free_program(res); free_program(cref);
        }
        printf("  %-9s %s   [nodes %ld, %d funcs]%s\n", c->name, ok?"PASS":"FAIL",
               nodes, nfuncs, c->rec?"  (RECURSIVE)":"");
        if(ok){ pass++; if(c->rec) nrec++; }
        free_encoded(e); free_program(S);
    }
    printf("--------------------------------------------------------------------\n");
    printf("GATE M-A RESULT: %d/%d subjects correct (== [[S]] AND == C-ref); %d evals; "
           "recursive-subjects-passing tracked above\n\n", pass,NC,ncase_total);
    (void)nrec;
    return pass==NC;
}

/* ======================================================================== */
/* GATE M-3 — the LITERAL 3rd-projection PROBE on mix_m.                     */
/*   cogen = mix_offline(mix_m, {prog=S STATIC, pval=DYN, sv=DYN}).           */
/*   Report cnode/cst/sp + memo-control vars. Honest localization.           */
/* ======================================================================== */
static bool has_walk_dispatch(Program *p){
    char *s=print_program_str(p);
    bool d = strstr(s,"prog")!=NULL || strstr(s,"cnode")!=NULL ||
             strstr(s,"cst")!=NULL  || strstr(s," tag")!=NULL || strstr(s," off")!=NULL;
    free(s);
    return d;
}
/* The cogen, given the subject's static value `v` (a0) and the leaf-shift `sh`
 * (a1) at ITS run time, emits the residual stream. Decode it (multi-function)
 * into a Program — this is the MIRAGE CHECK: cogen is exercised AS A COMPILER. */
static Program *run_cogen(Program *cogen, int64_t v, int64_t sh, Encoded *e,
                          Program *S, const char *sname){
    int64_t a[4]={v,sh,0,0};
    RunResult r=interp_program(cogen,a,4,2000000000L);
    if(r.timed_out){ fprintf(stderr,"cogen timed out\n"); exit(9); }
    Program *res=assemble_residual(r.trace.vals,r.trace.n,e,S,sname);
    free(r.trace.vals);
    return res;
}

/* ======================================================================== */
/* GATE M-3 — the LITERAL 3rd projection of mix_m2 WITH RECURSION + MIRAGE.   */
/*   cogen = mix_offline(mix_m2, {prog=S STATIC, pval=DYN, sv=DYN}).          */
/*   (1) cnode/cst/sp/tag + memo-control (caris/ok/vidx/miss) STATIC;         */
/*   (2) dispatch GONE in cogen;                                              */
/*   (3) MIRAGE CHECK: run cogen as a compiler — cogen(v) == interpreted-mix  */
/*       (generating-extension identity) AND the residual it emits, RUN on    */
/*       dynamic inputs, == [[S]](sv,d). Verifies cogen is a REAL RUNNABLE    */
/*       compiler with the right arity + variant functions, not a degenerate  */
/*       residual.                                                            */
/* ======================================================================== */
static bool gateM3(const char *tmpl){
    int landed=0, correct=0, all=0;
    printf("GATE M-3 — LITERAL 3RD PROJECTION of mix_a (subject arrays + memoized polyvariance).\n");
    printf("  cogen = mix_offline(mix_a, {prog=S STATIC, pval=DYNAMIC, sv=DYNAMIC}).\n");
    printf("  Memo RE-KEYED on (fnid, arg-static-PATTERN); the static VALUES are folded\n");
    printf("  into the variant (mkpat/mkval split = The Trick on the memo key). So the\n");
    printf("  HIT/MISS test stays STATIC -> the memo decision is an OUTPUT decision\n");
    printf("  DECOUPLED from cnode -> the AST-walk stays static -> 3rd projection lands.\n");
    printf("--------------------------------------------------------------------\n");
    printf("  %-9s cong caris ok vidx miss tag cnode cst sp land disp gen-ext correct nfn\n","subject");
    for(int ci=0;ci<NC;ci++){
        const MCase *c=&corpus[ci];
        Program *S=parse_program(c->src);
        Encoded *e=encode_program(S);
        int nids=e->nids<1?1:e->nids;
        char *senv=senv_dyn(e,c->stat,nids);
        char *pval=pval_prelude(e,"a1");
        char *mP=build_mix(tmpl,e,pval,senv,nids,g_outsz,g_stk);
        Program *mixp=parse_program(mP);
        BTDivision div={NULL,0};
        BTA *bta=bta_run(mixp,&div);
        bool cong=bta_check_congruent(bta,mixp);
        BT cnode=bta_of_var(bta,"main","cnode");
        BT cst=bta_of_var(bta,"main","cst");
        BT sp=bta_of_var(bta,"main","sp");
        BT tag=bta_of_var(bta,"main","tag");
        BT caris=bta_of_var(bta,"main","caris");
        BT okv=bta_of_var(bta,"main","ok");
        BT vidx=bta_of_var(bta,"main","vidx");
        BT miss=bta_of_var(bta,"main","miss");
        if(getenv("PROBE_ARR")){
          const char*vs[]={"ais","astc","alen","acb","acont","acois","acp","off","state","vp","sp","op","ns"};
          for(int q=0;q<13;q++) printf("    [%s]=%s",vs[q], bta_of_var(bta,"main",vs[q])==BT_S?"S":"D");
          printf("\n");
        }
        bool can = cong && cnode==BT_S && cst==BT_S && sp==BT_S;
        Program *cogen = can ? mix_offline(mixp,bta,NULL,0,0) : NULL;
        bool disp_gone = cogen && !has_walk_dispatch(cogen);
        bool landed_b = cogen && disp_gone;

        /* ---- MIRAGE CHECK: cogen is a real runnable compiler ---- */
        bool genext=landed_b, ok=landed_b; int nfn=-1;
        Func *mf=NULL; for(int i=0;i<S->nfuncs;i++) if(!strcmp(S->funcs[i]->name,"main")) mf=S->funcs[i];
        for(int si=0; si<NSV && genext; si++){
            int64_t v=svals[si];
            /* (a) generating-extension identity: cogen(v) structurally == the
             *     residual the INTERPRETED mix_m2 produces for the same sv=v. */
            Program *cg=run_cogen(cogen,v,0,e,S,c->stat);
            Program *mi=run_mix(tmpl,S,e,c->stat,v,0);
            nfn=cg->nfuncs;
            char *as=print_program_str(cg), *bs=print_program_str(mi);
            if(strcmp(as,bs)!=0){
                if(genext){ printf("  [FAIL cogen!=mix] %-9s v=%lld\n",c->name,(long long)v); }
                genext=false; ok=false;
            }
            free(as); free(bs);
            /* (b) RUN cogen's emitted residual on dynamic inputs == [[S]](sv,d). */
            for(int vi=0; vi<NED && ok; vi++){
                int64_t dyn[4]; for(int k=0;k<c->ndyn;k++) dyn[k]=edges[(vi+k)%NED];
                int64_t full[8]; int di=0;
                for(int i=0;i<mf->nparams;i++)
                    full[i]= (!strcmp(mf->params[i],c->stat))? v : dyn[di++];
                RunResult ro=interp_program(S,full,mf->nparams,50000000L);
                if(ro.timed_out){ free(ro.trace.vals); continue; }
                RunResult rr=interp_program(cg,dyn,c->ndyn,50000000L);
                if(ro.ret!=rr.ret || !traces_eq(&ro.trace,&rr.trace) || rr.timed_out){
                    printf("  [FAIL cogen-out!=[[S]]] %-9s v=%lld dyn0=%lld  S=%lld cogen=%lld%s\n",
                           c->name,(long long)v,(long long)dyn[0],
                           (long long)ro.ret,(long long)rr.ret, rr.timed_out?" TIMEOUT":"");
                    ok=false;
                }
                free(ro.trace.vals); free(rr.trace.vals);
            }
            free_program(cg); free_program(mi);
        }
        printf("  %-9s %s    %s    %s  %s   %s    %s  %s    %s  %s  %s    %s   %s     %s   %d\n",
               c->name, cong?"y":"N",
               caris==BT_S?"S":"D", okv==BT_S?"S":"D", vidx==BT_S?"S":"D",
               miss==BT_S?"S":"D", tag==BT_S?"S":"D",
               cnode==BT_S?"S":"D", cst==BT_S?"S":"D", sp==BT_S?"S":"D",
               landed_b?"y":"N", disp_gone?"y":"N", genext?"y":"N", ok?"y":"N", nfn);
        if(landed_b) landed++;
        if(ok) correct++;
        all++;
        if(cogen) free_program(cogen);
        bta_free(bta); free_program(mixp); free(mP); free(senv); free(pval);
        free_encoded(e); free_program(S);
    }
    printf("--------------------------------------------------------------------\n");
    printf("GATE M-3 RESULT: %d/%d cogen landed dispatch-free; %d/%d cogen RUNNABLE & CORRECT\n",
           landed,all,correct,all);
    printf("  (mirage check: cogen decoded to a multi-function compiler — main + variant\n");
    printf("   fns — RUN as a compiler; its output residual RUN == [[S]]; cogen==interp-mix.)\n\n");
    return landed==all && correct==all;
}

int main(int argc, char **argv){
    const char *path = argc>1?argv[1]:"mix_a.cm";
    char *t=slurp(path);
    bool a=gateMA(t);
    bool m=gateM3(t);
    free(t);
    printf("====================================================================\n");
    printf("CMsub SELF-APPLICABLE MIX WITH SUBJECT ARRAYS (mix_a.cm):\n");
    printf("  GATE M-A (mix_a correct incl. ARRAYS, == [[S]] AND == C-ref):         %s\n", a?"PASS":"FAIL");
    printf("  GATE M-3 (LITERAL 3rd projection lands w/ ARRAYS + cogen RUNNABLE):   %s\n", m?"PASS":"FAIL");
    return (a&&m) ? 0 : 1;
}
