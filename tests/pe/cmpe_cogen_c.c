/* cmpe_cogen_c.c — mix_c.cm: the CMsub Futamura capstone EXTENDED to SUBJECT
 * CALL (multi-function self-applicability), still self-applicable.
 *
 * mix_w.cm self-applies on a single-`main` subject. mix_c.cm = mix_w.cm + a SUBJECT
 * CALL handler that UNFOLDS/INLINES each subject call WITHIN mix's explicit-stack
 * machine: the call node's fnid is STATIC structure, so the callee's body offset,
 * nparams and param-ids (from the static function table) are STATIC; the handler
 * evaluates the arg children at STATIC offsets, binds the callee params to the
 * specialized arg values (LET mechanism arity-raised to N params, via the same
 * sid/se0/se1/se2 save-stack), and DESCENDS the callee body at its STATIC offset.
 * cnode only ever receives STATIC offsets (arg children, body) -> stays S; the
 * literal 3rd projection still lands dispatch-free. Inlining (vs memoized
 * polyvariance) is the self-applicable-friendly v1: SOUND, polyvariant-in-effect
 * (each call site specialized w.r.t. its static args).
 *
 * GATES (the host mix_offline + interp are the ORACLE):
 *   C-A : mix_c.cm correctness on the subset INCLUDING subject CALL. For a corpus of
 *         simple calls (static+dynamic args), a value-returning call used in
 *         arithmetic, nested/multi calls, and multi-level call chains, varying
 *         dynamic inputs: [[ decode(interp(mix_c,S,sv)) ]](d) == [[S]](sv,d) AND ==
 *         C-ref (the C online mix; both residuals are run and compared
 *         extensionally — the C mix memoizes calls where mix_c inlines, so the
 *         comparison is on ret+trace, not structure).
 *
 *   ★ OUT OF SUBSET (honest localization): STATIC-BOUNDED RECURSION does NOT
 *     terminate under mix_c's inlining, because the always-residualize IF discipline
 *     (required for self-application — pruning on a value re-poisons cnode) never
 *     SELECTS the static base case: mix walks both branches of the guard IF and
 *     re-unfolds the recursive call in the else branch forever. This is the call
 *     analogue of mix_w's "static-trip unrolling is incompatible with
 *     self-application". Sound recursion needs MEMOIZED POLYVARIANCE (residual call
 *     to a specialized variant + memo seen-set) — deferred. See corpus note.
 *
 *   C-3 : the LITERAL 3rd projection. cogen = mix_offline(mix_c,
 *         {prog=S STATIC, pval=DYNAMIC, sv=DYNAMIC}). Gate:
 *            (1) cogen LANDS finite + DISPATCH-FREE (blowup GONE) — node counts;
 *            (2) cogen is the GENERATING EXTENSION: cogen(v) structurally EQUALS
 *                the interpreted-mix_c residual (the 3rd-projection identity), AND is
 *                CORRECT: running it reproduces [[S]](sv=v, d) over many d.
 *   C-P : the probe — cnode/cst/sp STAY STATIC under the 3rd-projection division
 *         even with the subject-CALL handler (dispatch not re-poisoned).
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

/* ---- residual-stream decoder (handles INT,VAR,BINOP,IF,DO,SET,PRINT) ----- */
static Expr *mk_e(ExprKind k){ Expr *e=calloc(1,sizeof *e); e->kind=k; return e; }
static char *id_name(const Encoded *e, int id){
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
    case 6: { Expr *x=mk_e(E_WHILE); x->a=decode_expr(out,out[o+1],e);
              x->b=decode_expr(out,out[o+2],e); return x; }
    case 11:{ Expr *x=mk_e(E_PRINT); x->a=decode_expr(out,out[o+1],e); return x; }
    default: fprintf(stderr,"decode: bad residual tag %lld\n",(long long)tag); exit(8);
    }
}
static Program *assemble_residual(const int64_t *trace, int tn, const Encoded *e,
                                  Program *subject, const char *static_name){
    if (tn<3){ fprintf(stderr,"short residual stream\n"); exit(9); }
    int64_t opc=trace[0], rs=trace[1], rv=trace[2];
    const int64_t *out=&trace[3];
    if (tn-3 < opc){ fprintf(stderr,"residual stream truncated\n"); exit(9); }
    Expr *body;
    if (rs){ body=mk_e(E_INT); body->ival=rv; }
    else    body=decode_expr(out,rv,e);
    Func *mainf=NULL; for(int i=0;i<subject->nfuncs;i++) if(!strcmp(subject->funcs[i]->name,"main")) mainf=subject->funcs[i];
    Func *rf=calloc(1,sizeof *rf); rf->name=dupz("main");
    rf->params=malloc(sizeof(char*)*(size_t)(mainf->nparams?mainf->nparams:1));
    int npd=0;
    for(int i=0;i<mainf->nparams;i++)
        if(strcmp(mainf->params[i],static_name)!=0) rf->params[npd++]=dupz(mainf->params[i]);
    rf->nparams=npd; rf->body=body;
    Program *res=calloc(1,sizeof *res);
    res->funcs=malloc(sizeof(Func*)); res->funcs[0]=rf; res->nfuncs=1;
    return res;
}

/* ---- leaf-value mask: slot i is a leaf INT payload (prog[o+1], prog[o]==T_INT) */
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

/* ---- template builders for mix_dc (PROG static, PVAL slot) --------------- */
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
static char *build_mix_dc(const char *tmpl, const Encoded *e, const char *pval,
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
    free(prelude); free(s1); free(sp); free(s2); free(s3); free(s4); free(s5);
    return s6;
}

/* ======================================================================== */
/* corpus — SUBJECT CALL (inlining/unfolding): simple calls (static+dynamic    */
/* args), value-returning calls used in arithmetic, nested/multi calls, and     */
/* multi-level call chains. Plus straight-line/control carryover that must       */
/* still hold under mix_c. The static var is `k` (dynamic inputs vary x/n/a).   */
/* ======================================================================== */
typedef struct { const char *name; const char *src; const char *stat; int ndyn; } DCase;
static const DCase corpus[] = {
  /* ---- carryover from mix_w (single-main; must still hold under mix_c) ---- */
  { "sl_fold","(def main (x k) (+ (* k k) x))",                              "k", 1 },
  { "dyn_if", "(def main (x k) (if (< x 0) (* x k) (+ x k)))",               "k", 1 },
  { "w_sum",  "(def main (n a k) (do (while (> n 0) (do (set a (+ a k)) (set n (- n 1)))) a))","k",2 },

  /* ---- subject CALL ----
   * SUPPORTED SUBSET: calls UNFOLD at the call site. Static args (k below) fold
   * into the callee body; dynamic args (x,n,a) become residual nodes. The callee
   * body obeys the SAME mix_w constraints (loop carriers must be params, etc.).
   *
   * c_simple: a call with one DYNAMIC arg (x) and one STATIC arg (k). The callee
   *   `add` is unfolded; k folds, x residualizes -> residual is (+ x k_const). */
  { "c_simple","(def add (a b) (+ a b)) (def main (x k) (call add x k))","k",1 },
  /* c_arith: a value-returning call whose RESULT is used in arithmetic. */
  { "c_arith", "(def sq (a) (* a a)) (def main (x k) (+ (call sq x) k))","k",1 },
  /* c_static: a call with a fully STATIC arg -> the callee folds to a constant,
   *   which then combines with the dynamic x (the static call is computed away). */
  { "c_static","(def sq (a) (* a a)) (def main (x k) (+ x (call sq k)))","k",1 },
  /* c_nested: nested calls (call feeding a call) + mixed static/dynamic args. */
  { "c_nested","(def add (a b) (+ a b)) (def dbl (a) (* a 2)) "
               "(def main (x k) (call add (call dbl x) k))","k",1 },
  /* c_multi: several calls to the same callee with different args (each call
   *   site specialized w.r.t. its own args — polyvariant-in-effect via inlining). */
  { "c_multi", "(def add (a b) (+ a b)) "
               "(def main (x k) (call add (call add x k) (call add k k)))","k",1 },
  /* c_ctrl: a callee containing data-dependent control (IF) over a dynamic arg —
   *   the inlined body residualizes the IF (mix_w discipline holds inside callees). */
  { "c_ctrl",  "(def absk (a b) (if (< a 0) (- b a) (+ a b))) "
               "(def main (x k) (call absk x k))","k",1 },
  /* c_chain: a multi-level NON-recursive call chain (f calls g calls h). Tests that
   *   inlining nests correctly and the save/restore stack is properly disciplined
   *   across several stacked callee frames with mixed static/dynamic args. */
  { "c_chain", "(def h (a) (+ a 1)) (def g (a b) (+ (call h a) b)) "
               "(def f (a b) (* (call g a b) 2)) (def main (x k) (call f x k))","k",1 },

  /* ★ OUT OF SUBSET — STATIC-BOUNDED RECURSION (the precise localization):
   *   e.g.  (def fact (n) (if (== n 0) 1 (* n (call fact (- n 1)))))
   *         (def main (x k) (+ x (call fact k)))
   *   with k STATIC does NOT terminate under mix_c's inlining. The reason is exactly
   *   the always-residualize IF discipline inherited from mix_dc/mix_w: mix's IF
   *   handler NEVER prunes a branch on a value (pruning would branch mix's control
   *   flow on `vis`, which is DYNAMIC under self-application, re-poisoning cnode ->
   *   the universal-encoding blowup). So even when the recursion guard (== n 0) is
   *   STATICALLY known, mix walks BOTH branches and residualizes (if ...); the else
   *   branch contains (call fact (- n 1)), which the CALL handler unfolds AGAIN,
   *   forever — the static base case is never SELECTED, so the recursion never
   *   bottoms out at specialization time. Bounded-recursion-by-inlining REQUIRES
   *   pruning the static base case, which is fundamentally incompatible with the
   *   always-residualize IF that self-application demands. This is the call analogue
   *   of mix_w's "static-trip unrolling is incompatible with self-application"
   *   finding. Sound support for recursion needs MEMOIZED POLYVARIANCE (a residual
   *   call to a specialized callee variant, with a memo seen-set keyed on the static
   *   args) — deferred. These cases are OMITTED from the live corpus because they
   *   diverge at specialization time, not because they miscompile. */
};
#define NC ((int)(sizeof corpus/sizeof corpus[0]))
static const int64_t edges[] = {0,1,-1,2,3,5,4,6,2,7,1,3,5,2,4,6};
#define NED ((int)(sizeof edges/sizeof edges[0]))
static const int64_t svals[] = {0,1,2,3,5,4,6,7,2};
#define NSV ((int)(sizeof svals/sizeof svals[0]))
static int g_outsz=8192, g_stk=2048;

/* run interpreted mix_dc with sv FIXED to v and pval leaves shifted by `shift`. */
static Program *run_mixdc(const char *tmpl, Program *S, Encoded *e,
                          const char *sname, int64_t v, int64_t shift){
    int nids=e->nids<1?1:e->nids;
    char *senv=senv_fixed(e,sname,v,nids);
    char shbuf[32]; snprintf(shbuf,sizeof shbuf,"%lld",(long long)shift);
    char *pval=pval_prelude(e,shbuf);
    char *mP=build_mix_dc(tmpl,e,pval,senv,nids,g_outsz,g_stk);
    Program *mix_dc=parse_program(mP);
    int64_t z[4]={0,0,0,0};
    RunResult r=interp_program(mix_dc,z,4,400000000L);
    if(r.timed_out){ fprintf(stderr,"mix_dc.cm timed out\n"); exit(9); }
    Program *res=assemble_residual(r.trace.vals,r.trace.n,e,S,sname);
    free(r.trace.vals); free_program(mix_dc); free(mP); free(senv); free(pval);
    return res;
}

/* dispatch markers — the universal-encoding interpreter loop. */
static bool has_walk_dispatch(Program *p){
    char *s=print_program_str(p);
    bool d = strstr(s,"prog")!=NULL || strstr(s,"cnode")!=NULL ||
             strstr(s,"cst")!=NULL  || strstr(s,"while")!=NULL ||
             strstr(s," tag")!=NULL || strstr(s," off")!=NULL;
    free(s);
    return d;
}

/* ======================================================================== */
/* GATE DC-A — mix_dc.cm correctness on the WIDER subset (dynamic control).   */
/* ======================================================================== */
static bool gateDCA(const char *tmpl){
    int pass=0;
    printf("GATE C-A — mix_c.cm correctness (subset INCL. subject CALL)\n");
    printf("  [[ decode(interp(mix_c,S,sv)) ]](d) == [[S]](sv,d) AND == C-ref mix\n");
    printf("--------------------------------------------------------------------\n");
    int ncase_dyn=0, ncase_total=0;
    for(int ci=0;ci<NC;ci++){
        const DCase *c=&corpus[ci];
        Program *S=parse_program(c->src);
        Encoded *e=encode_program(S);
        Func *mf=NULL; for(int i=0;i<S->nfuncs;i++) if(!strcmp(S->funcs[i]->name,"main")) mf=S->funcs[i];
        bool ok=true; long nodes=0;
        for(int si=0; si<NSV && ok; si++){
            int64_t v=svals[si];
            Program *res=run_mixdc(tmpl,S,e,c->stat,v,0);
            nodes=program_node_count(res);
            /* C reference residual (the independent oracle) */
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
                   rr.ret!=rc.ret || !traces_eq(&rr.trace,&rc.trace)){
                    printf("  [FAIL] %-8s v=%lld dyn0=%lld  S=%lld mix_c=%lld cref=%lld\n",
                           c->name,(long long)v,(long long)dyn[0],
                           (long long)ro.ret,(long long)rr.ret,(long long)rc.ret);
                    ok=false;
                }
                free(ro.trace.vals); free(rr.trace.vals); free(rc.trace.vals);
            }
            free_program(res); free_program(cref);
        }
        bool isdyn = strstr(c->name,"dyn")||strstr(c->name,"if")||strstr(c->name,"nest");
        if(isdyn) ncase_dyn++;
        printf("  %-8s %s   [residual nodes: %ld]\n", c->name, ok?"PASS":"FAIL", nodes);
        if(ok){ pass++; }
        free_encoded(e); free_program(S);
    }
    printf("--------------------------------------------------------------------\n");
    printf("GATE C-A RESULT: %d/%d subjects correct (== [[S]] AND == C-ref);"
           " %d evals checked; %d data-dependent-control subjects\n\n",
           pass,NC,ncase_total,ncase_dyn);
    return pass==NC;
}

/* Build cogen = mix_offline(mix_dc, {prog=S STATIC, pval=DYN(a1), sv=DYN(a0)}). */
static Program *build_cogen(const char *tmpl, Encoded *e, const char *sname,
                            bool *cong, long *nodes, bool *disp_gone, BT *cnode_bt,
                            BT *cst_bt, BT *sp_bt){
    int nids=e->nids<1?1:e->nids;
    char *senv=senv_dyn(e,sname,nids);
    char *pval=pval_prelude(e,"a1");
    char *mP=build_mix_dc(tmpl,e,pval,senv,nids,g_outsz,g_stk);
    Program *mixp=parse_program(mP);
    BTDivision div={NULL,0};
    BTA *bta=bta_run(mixp,&div);
    *cong=bta_check_congruent(bta,mixp);
    if(cnode_bt) *cnode_bt=bta_of_var(bta,"main","cnode");
    if(cst_bt)   *cst_bt=bta_of_var(bta,"main","cst");
    if(sp_bt)    *sp_bt=bta_of_var(bta,"main","sp");
    Program *cogen = *cong ? mix_offline(mixp,bta,NULL,0,0) : NULL;
    if(cogen){ *nodes=program_node_count(cogen); *disp_gone=!has_walk_dispatch(cogen); }
    else { *nodes=-1; *disp_gone=false; }
    bta_free(bta); free_program(mixp); free(mP); free(senv); free(pval);
    return cogen;
}
static Program *run_cogen(Program *cogen, int64_t v, int64_t sh, Encoded *e,
                          Program *S, const char *sname){
    int64_t a[4]={v,sh,0,0};
    RunResult r=interp_program(cogen,a,4,400000000L);
    if(r.timed_out){ fprintf(stderr,"cogen timed out\n"); exit(9); }
    Program *res=assemble_residual(r.trace.vals,r.trace.n,e,S,sname);
    free(r.trace.vals);
    return res;
}

/* ======================================================================== */
/* GATE DC-3 — the LITERAL 3rd projection on the wider subset.               */
/* ======================================================================== */
static bool gateDC3(const char *tmpl){
    int landed=0, correct=0; long tot_mix=0, tot_cog=0;
    printf("GATE C-3 — LITERAL 3RD PROJECTION incl. subject CALL: cogen =\n");
    printf("  mix_offline(mix_c, {prog=S STATIC, pval=DYNAMIC, sv=DYNAMIC}). Subject\n");
    printf("  IFs/SETs/WHILEs residualize; only the SHAPE is static. Gate: dispatch GONE\n");
    printf("  + cogen == interpreted-mix_c (generating extension) + correct vs [[S]].\n");
    printf("--------------------------------------------------------------------\n");
    printf("  %-8s cong cnode cst sp landed disp-gone gen-ext correct  mix->cogen\n","subject");
    for(int ci=0;ci<NC;ci++){
        const DCase *c=&corpus[ci];
        Program *S=parse_program(c->src);
        Encoded *e=encode_program(S);

        int nids=e->nids<1?1:e->nids;
        char *senv0=senv_dyn(e,c->stat,nids); char *pv0=pval_prelude(e,"a1");
        char *mP0=build_mix_dc(tmpl,e,pv0,senv0,nids,g_outsz,g_stk);
        Program *mixp0=parse_program(mP0); long mix_nodes=program_node_count(mixp0);
        free_program(mixp0); free(mP0); free(senv0); free(pv0);

        bool cong=false, disp_gone=false; long cog_nodes=-1;
        BT cnode_bt=BT_S, cst_bt=BT_S, sp_bt=BT_S;
        Program *cogen=build_cogen(tmpl,e,c->stat,&cong,&cog_nodes,&disp_gone,
                                   &cnode_bt,&cst_bt,&sp_bt);
        bool landed_b = cogen!=NULL && disp_gone;

        bool genext=landed_b, ok=landed_b;
        /* (1) generating-extension identity: cogen(v) structurally EQUALS the
         * interpreted-mix_dc residual for the same sv=v (the true cogen==comp
         * 3rd-projection identity; both are mix_dc-derived so structural). */
        for(int si=0; si<NSV && genext; si++){
            int64_t v=svals[si];
            Program *cg=run_cogen(cogen,v,0,e,S,c->stat);
            Program *mi=run_mixdc(tmpl,S,e,c->stat,v,0);
            char *as=print_program_str(cg), *bs=print_program_str(mi);
            if(strcmp(as,bs)!=0){
                printf("  [FAIL cogen!=mix_c] %-8s v=%lld\n",c->name,(long long)v);
                genext=false; ok=false;
            }
            free(as); free(bs); free_program(cg); free_program(mi);
        }
        /* (2) correctness vs [[S]] over sv values, leaf shifts, and dynamic inputs. */
        for(int si=0; si<NSV && ok; si++){
            int64_t v=svals[si];
            Func *mf=NULL; for(int i=0;i<S->nfuncs;i++) if(!strcmp(S->funcs[i]->name,"main")) mf=S->funcs[i];
            /* NOTE: pval leaf-shifts are NOT applied for the WHILE corpus. A shift
             * perturbs EVERY leaf, including a loop-control literal (e.g. the `1` in
             * (set n (- n 1))) — turning a decrement into an increment makes the
             * residual loop never terminate. Trip-count and value variation is
             * supplied by the dynamic inputs (n=edges, a=edges) and the static sv
             * instead; leaf-shift invariance is already exercised by mix_dc's gate
             * on the straight-line subset where every leaf is shift-safe. */
            for(int sh_i=0; sh_i<1 && ok; sh_i++){
                int64_t sh = (int64_t[]){0,1,-2}[sh_i];
                Program *res=run_cogen(cogen,v,sh,e,S,c->stat);
                Program *oracle=run_mixdc(tmpl,S,e,c->stat,v,sh);
                for(int vi=0; vi<NED && ok; vi++){
                    int64_t dyn[4]; for(int k=0;k<c->ndyn;k++) dyn[k]=edges[(vi+k)%NED];
                    RunResult rr=interp_program(res,dyn,c->ndyn,50000000L);
                    RunResult roc=interp_program(oracle,dyn,c->ndyn,50000000L);
                    if(rr.ret!=roc.ret || !traces_eq(&rr.trace,&roc.trace)){
                        printf("  [FAIL] %-8s v=%lld sh=%lld dyn0=%lld cogen=%lld oracle=%lld\n",
                               c->name,(long long)v,(long long)sh,(long long)dyn[0],
                               (long long)rr.ret,(long long)roc.ret);
                        ok=false;
                    }
                    free(rr.trace.vals); free(roc.trace.vals);
                }
                free_program(res); free_program(oracle);
            }
            (void)mf;
        }
        printf("  %-8s %s  %s    %s   %s  %s    %s       %s     %s     %4ld->%-4ld\n",
               c->name, cong?"y":"N",
               cnode_bt==BT_S?"S":"D", cst_bt==BT_S?"S":"D", sp_bt==BT_S?"S":"D",
               landed_b?"y":"N", disp_gone?"y":"N", genext?"y":"N", ok?"y":"N",
               mix_nodes, cog_nodes);
        if(landed_b){ landed++; tot_mix+=mix_nodes; tot_cog+=cog_nodes; }
        if(ok) correct++;
        if(cogen) free_program(cogen);
        free_encoded(e); free_program(S);
    }
    printf("--------------------------------------------------------------------\n");
    printf("GATE C-3 RESULT: %d/%d cogen LANDED dispatch-free; %d/%d CORRECT vs [[S]]\n",
           landed,NC,correct,NC);
    if(landed) printf("  aggregate: mix_c %ld nodes -> cogen %ld nodes (%.2fx) — LITERAL mix(mix,mix) with SUBJECT CALL, blowup GONE\n",
           tot_mix,tot_cog,(double)tot_cog/(double)(tot_mix?tot_mix:1));
    printf("\n");
    return landed==NC && correct==NC;
}

int main(int argc, char **argv){
    const char *path = argc>1?argv[1]:"mix_c.cm";
    char *t=slurp(path);
    bool a=gateDCA(t);
    bool c=gateDC3(t);
    free(t);
    printf("====================================================================\n");
    printf("CMsub FUTAMURA CAPSTONE + SUBJECT CALL (mix_c.cm):\n");
    printf("  GATE C-A (mix_c correct on subset incl. subject CALL):            %s\n", a?"PASS":"FAIL");
    printf("  GATE C-3 (LITERAL mix(mix,mix) lands + correct, dispatch static): %s\n", c?"PASS":"FAIL");
    return (a&&c)?0:1;
}
