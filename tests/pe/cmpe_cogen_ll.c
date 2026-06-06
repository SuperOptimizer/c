/* cmpe_cogen_ll.c — mix_ll.cm: RESIDUAL-LET EMISSION FOR DYNAMIC LET-LOCALS.
 *
 * THE BOUNDARY THIS CLOSES: across the whole mix ladder, a let-local that becomes
 * DYNAMIC (its init is dynamic, OR it is force-dynamic'd by a SET / dynamic store /
 * loop) had to be a residual-VISIBLE main PARAM, because the self-applicable mix
 * FOLDED every let-local and never emitted a residual `(let)` declaration. So a
 * dynamic let-local produced an undeclared (set y ...) / out-of-scope (var y).
 * mix_ll.cm adds RESIDUAL-LET EMISSION mirroring the C-ref mix() E_LET case: when a
 * let-var is statically-determined dynamic (a STATIC program-point property,
 * computed by the SAME force-dynamic pre-walk the WHILE handler uses), the LET
 * handler emits a residual `(let name init body)`, binds the env cell to a residual
 * `(var name)`, and specializes the body into its OWN nested residual buffer so any
 * (set name ...) nest inside the residual let. When static, it folds as before.
 *
 * THE CRUX (cnode stays static): the fold-vs-emit decision is keyed on a STATIC
 * program-point property (the let-var's force-dynamic flag, from a structural
 * pre-walk over the static prog offsets) — never on a runtime value, exactly like
 * the WHILE/IF residualization and the array-lift. An OUTPUT decision, so
 * cnode/cst/sp stay STATIC and the literal 3rd projection still lands.
 *
 * --- carried from mix_ps.cm (SUBJECT POINTER STORE, rung 2) ---
 * mix_p.cm = mix_a.cm (memoized polyvariance + recursion + subject arrays) +
 * subject (addr x)/(deref p) (tags 13/14). A pointer is binding-time-
 * heterogeneous data: a STATIC abstract-location-id (the pointee's name-id — a
 * compile-time name, exactly like an array handle) + DYNAMIC pointee CONTENTS.
 * THE TRICK applied to pointers: the loc-id gets its OWN STATIC lane (vptr/vlid
 * on the value stack, eptr/elid on the env), NEVER entering the DYNAMIC value
 * stack vval. So:
 *   * (addr x)  -> push a STATIC pointer (vptr=1, vlid=x's name-id from prog).
 *   * (deref p) with a STATIC pointer (singleton points-to):
 *       - pointee STATIC  (eis[lid]=1) -> FOLD: the CONTENTS value (evl[lid], the
 *         arity-raised dynamic pval) flows to vval, vis=1 — like aref on a
 *         literal index. cnode never sees a value.
 *       - pointee DYNAMIC (eis[lid]=0) -> RESIDUALIZE a read: share the pointee's
 *         (var lid) residual node.
 *   * a NON-static pointer (out of rung-1 subset) residualizes (deref <p>).
 * The fold/residualize decision is on STATIC quantities (vptr, eis[lid]) ONLY,
 * so cnode/cst/sp + the pointer lanes (vptr/vlid/eptr/elid) stay STATIC and the
 * literal 3rd projection lands. Strong updates / singleton points-to only;
 * *p=e stores, multi-target pointers, **p, p->f, ptr arithmetic are DEFERRED.
 *
 * The residual stream is the same MULTI-FUNCTION protocol as mix_a; the decoder
 * is extended for tags 13/14 (ADDR/DEREF).
 *
 * GATES (host mix_offline + interp = ORACLE):
 *   M-A : mix_p.cm correctness on the subset INCL. POINTERS. A corpus with a
 *         static-pointee deref (folds to a constant), a dynamic-pointee deref
 *         (residualizes to a var read), a pointer through a let, deref in an
 *         arithmetic context, and deref of a pointer to a loop-carried dynamic
 *         local: [[decode(interp(mix_p,S,sv))]](d) == [[S]](sv,d) AND == C-ref.
 *   M-3 : the LITERAL 3rd projection of mix_p WITH POINTERS. cogen = mix_offline(
 *         mix_p, {prog=S STATIC, pval=DYNAMIC, sv=DYNAMIC}). cnode/cst/sp + the
 *         pointer lanes vptr/vlid/eptr/elid stay STATIC; cogen lands dispatch-
 *         free; MIRAGE CHECK: run cogen as a compiler, run its emitted residual
 *         == [[S]](sv,d), and cogen == the interpreted-mix residual.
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
    case 4: { Expr *x=mk_e(E_LET); x->name=id_name(e,(int)out[o+1]);
              x->a=decode_expr(out,out[o+2],e); x->b=decode_expr(out,out[o+3],e); return x; }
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
    case 13:{ Expr *x=mk_e(E_ADDR); x->name=id_name(e,(int)out[o+1]); return x; }
    case 14:{ Expr *x=mk_e(E_DEREF); x->a=decode_expr(out,out[o+1],e); return x; }
    case 15:{ Expr *x=mk_e(E_SETP); x->a=decode_expr(out,out[o+1],e);
              x->b=decode_expr(out,out[o+2],e); return x; }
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
        case T_ADDR: break;                              /* [13,nameid] : no value leaf */
        case T_DEREF: work[wn++]=(int)e->data[o+1]; break; /* [14,ptroff] */
        case T_SETP: work[wn++]=(int)e->data[o+1]; work[wn++]=(int)e->data[o+2]; break; /* [15,ptroff,valoff] */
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
  /* ---- carryover: prior non-pointer subjects must still hold ---- */
  { "sl_fold","(def main (x k) (+ (* k k) x))","k",1,false },
  { "c_simple","(def add (a b) (+ a b)) (def main (x k) (call add x k))","k",1,false },
  { "fact_dyn","(def fact (n) (if (== n 0) 1 (* n (call fact (- n 1))))) "
               "(def main (x k) (+ (call fact x) k))","k",1,true },
  /* carryover: a subject array still works in mix_p (additive over mix_a). */
  { "a_staticfold","(def main (x k) (do (anew a 3 0) (aset a 0 k) (aset a 1 7) "
                    "(+ (aref a 0) (+ (aref a 1) x))))","k",1,false },

  /* ════════════════ SUBJECT POINTERS (the new feature: rung 1) ════════════
   * &local-scalar + single-level *p read. The loc-id (pointee name-id) is a
   * STATIC points-to SHAPE; only the pointee CONTENTS flow dynamically.        */

  /* (1) STATIC pointee: p=&y, y=k(static). *p FOLDS to the constant k.
   *     A static-pointee deref must fold to a constant (no residual deref). */
  { "p_staticfold","(def main (x k) (let (y k) (let (p (addr y)) (deref p))))","k",1,false },

  /* (2) DYNAMIC pointee: p=&x, x is the dynamic main param. *p RESIDUALIZES to
   *     a (var x) read — x is residual-visible (a residual main param).        */
  { "p_dynparam","(def main (x k) (let (p (addr x)) (deref p)))","k",1,false },

  /* (3) deref in an ARITHMETIC context, static pointee: (+ *p x), y=k(static).
   *     *p folds to k; residual is (+ k x).                                    */
  { "p_arith","(def main (x k) (let (y k) (let (p (addr y)) (+ (deref p) x))))","k",1,false },

  /* (4) pointer passed through a LET (alias copy): q=&y; p=q; *p. Folds to k.
   *     Exercises the static loc-id surviving a let-of-pointer (q->p).         */
  { "p_letthru","(def main (x k) (let (y k) (let (q (addr y)) (let (p q) (deref p)))))","k",1,false },

  /* (5) deref RESIDUALIZE in an arithmetic context: p=&x (dyn pointee), (+ *p k).
   *     *p -> (var x); k folds; residual is (+ x k).                           */
  { "p_dynarith","(def main (x k) (let (p (addr x)) (+ (deref p) k)))","k",1,false },

  /* (6) deref of a pointer to a LOOP-CARRIED (dynamic) local. i,n dynamic main
   *     params (the WHILE idiom: forced-dynamic loop vars must be residual-
   *     visible). p=&i held OUTSIDE the loop; the points-to SHAPE (loc-id i)
   *     stays STATIC across the loop while i's CONTENTS go dynamic. *p reads i
   *     in BOTH the cond and the tail -> residualizes to (var i). main (i n k). */
  { "p_loopcarried","(def main (i n k) (let (p (addr i)) "
                     "(do (while (< (deref p) n) (set i (+ i 1))) (+ (deref p) k))))","k",2,false },

  /* (7) static pointee via a derived chain: z=(+ y 1), y=k. *(&z) folds to k+1.*/
  { "p_chain","(def main (x k) (let (y k) (let (z (+ y 1)) (let (p (addr z)) (deref p)))))","k",1,false },

  /* ════════════════ SUBJECT POINTER STORE (the new feature: rung 2) ═══════════
   * *p = e write, STRONG UPDATE, singleton points-to. A store routes the VALUE
   * through dynamic/residual; the loc-id stays STATIC. The crux is ALIASING-TO-
   * THE-VARIABLE: a store through &x mutates x's cell, so a later read of the
   * VARIABLE x must see the new binding time (loc-id == x's name-id).            */

  /* (s1) STATIC store FOLDS: *(&y)=5; *(&y). y static -> the store strong-updates
   *      the spec-time contents; the deref folds to 5. No residual at all.       */
  { "ps_staticfold","(def main (x k) (let (y k) (let (p (addr y)) "
                     "(do (setp p 5) (deref p)))))","k",1,false },

  /* (s2) ALIASING-TO-THE-VARIABLE (static): *(&y)=5; read y (the VARIABLE).
   *      The store through the pointer must be visible via the variable name.
   *      Folds to 5 (y was static, strong-updated to a static value).            */
  { "ps_aliasvar","(def main (x k) (let (y k) (let (p (addr y)) "
                   "(do (setp p 5) y))))","k",1,false },

  /* (s3) DYNAMIC store RESIDUALIZES + propagates dynamic to the VARIABLE.
   *      The pointee is the MAIN PARAM d (residual-visible, like rung-1's
   *      dynamic-pointee subjects). p=&d; *p = d+k (k static); read d (variable).
   *      The store residualizes (set d (+ d k)); d stays dynamic; a later read of
   *      d sees (var d). Residual: (do (set d (+ d k)) d).                       */
  { "ps_dynstore","(def main (d k) (let (p (addr d)) "
                   "(do (setp p (+ d k)) d)))","k",1,false },

  /* (s4) DYNAMIC store then read via *p (not the variable): same dynamic flip,
   *      read-back through the pointer must ALSO see the updated (var d). p=&d;
   *      *p = d+1; *p. Residual: (do (set d (+ d 1)) d).                         */
  { "ps_dynderef","(def main (d k) (let (p (addr d)) "
                  "(do (setp p (+ d 1)) (deref p))))","k",1,false },

  /* (s5) store through an ALIASED pointer copy to a dynamic param: q=&d; p=q;
   *      *p = d+k (k static). Aliasing via the copied loc-id + dynamic store.
   *      Residual: (do (set d (+ d k)) d).                                       */
  { "ps_aliascopy","(def main (d k) (let (q (addr d)) (let (p q) "
                    "(do (setp p (+ d k)) d))))","k",1,false },

  /* (s6) STORE IN A LOOP (dynamic): while i<n: *(&s)=*(&s)+i; i++. s,i,n dynamic.
   *      The literal (setp (addr s) ...) lets collect_assigned mark exactly s
   *      dynamic (precise aliasing); the loop + store residualize. main(s i n k). */
  { "ps_loopstore","(def main (s i n k) "
                    "(do (while (< i n) (do (setp (addr s) (+ (deref (addr s)) i)) (set i (+ i 1)))) "
                    "(+ s k)))","k",3,false },

  /* (s7) static store OVERRIDES an earlier static set, read via variable:
   *      y:=3; *(&y)=8; y. Both static -> folds to 8.                           */
  { "ps_override","(def main (x k) (let (y k) (let (p (addr y)) "
                  "(do (set y 3) (setp p 8) y))))","k",1,false },

  /* (s8) setp's VALUE is e: (+ (setp p 6) k). Static store -> (+ 6 k) folds.    */
  { "ps_value","(def main (x k) (let (y 0) (let (p (addr y)) (+ (setp p 6) k))))","k",1,false },

  /* (s9) DYNAMIC store to a main param, then a SECOND read of the variable in
   *      arithmetic: *(&d)=d+1; (+ d k). d dynamic -> (do (set d (+ d 1)) (+ d k)).*/
  { "ps_dynarith","(def main (d k) (let (p (addr d)) "
                   "(do (setp p (+ d 1)) (+ d k))))","k",1,false },

  /* ════════════ DYNAMIC LET-LOCALS (the new feature: residual-let emission) ════
   * A let-local that becomes DYNAMIC must be residualized as a `(let)` declaration
   * in the residual — NOT folded. The decision is keyed on the let-var's STATIC
   * force-dynamic flag (an OUTPUT decision), so cnode stays static. These are the
   * subjects the PRIOR mix_ps.cm could NOT handle (it folded the local).            */

  /* (ll1) DYNAMIC LET INIT: y = x+1 (x dynamic). (+ y k), k static. The init is
   *       dynamic so y binds dynamic; (+ y k) folds k -> (+ (+ x 1) 3). The C-ref
   *       inlines the dynamic init at the use; we must MATCH it.                    */
  { "ll_dyninit","(def main (x k) (let (y (+ x 1)) (+ y k)))","k",1,false },

  /* (ll2) THE CLASSIC: a loop ACCUMULATOR that is a genuine LET-LOCAL (NOT a main
   *       param — what mix_w forced to be a param). s starts static 0, the dynamic-
   *       trip while force-dynamics it; it MUST residualize as (let (s 0) (do (while
   *       ...) (+ s k))). i,n dynamic params.                                       */
  { "ll_loopacc","(def main (i n k) (let (s 0) "
                  "(do (while (< i n) (do (set s (+ s i)) (set i (+ i 1)))) (+ s k))))","k",2,false },

  /* (ll3) FORCED DYNAMIC UNDER A DYNAMIC IF: let-local y=k(static); under a dynamic
   *       cond it is assigned a DYNAMIC value (set y (+ c k)). That flips y dynamic,
   *       so it residualizes as (let (y k) (do (if (< c 1) (set y (+ c k)) 0) (+ y k))).*/
  { "ll_dynif","(def main (c k) (let (y k) "
                "(do (if (< c 1) (set y (+ c k)) 0) (+ y k))))","k",1,false },

  /* (ll4) THE RUNG-2 BOUNDARY now in subset: a DYNAMIC STORE through &s where s is a
   *       LET-LOCAL. (let (s k) (do (setp (addr s) (+ d 1)) s)). The store flips the
   *       let-local s dynamic; it must residualize as a (let (s k) (do (set s ...) s)).*/
  { "ll_letstore","(def main (d k) (let (s k) "
                   "(do (setp (addr s) (+ d 1)) s)))","k",1,false },

  /* (ll5) STORE-IN-LOOP with a LET-LOCAL accumulator: combines the loop force-dyn
   *       and the &s store, with s a genuine let-local. (let (s 0) (do (while (< i n)
   *       (do (setp (addr s) (+ *(&s) i)) (set i (+ i 1)))) (+ s k))). i,n dynamic.   */
  { "ll_loopstore","(def main (i n k) (let (s 0) "
                    "(do (while (< i n) (do (setp (addr s) (+ (deref (addr s)) i)) (set i (+ i 1)))) "
                    "(+ s k))))","k",2,false },

  /* (ll6) NESTED DYNAMIC LETS: y=x+1 (dyn), z=y+k (dyn). (+ z y). Both let-locals
   *       are dynamic; the residual must keep both in scope.                         */
  { "ll_nested","(def main (x k) (let (y (+ x 1)) (let (z (+ y k)) (+ z y))))","k",1,false },

  /* (ll7) STATIC LET-LOCAL still FOLDS (regression): y=k(static), never reassigned.
   *       (+ y x). Must NOT emit a residual let — pure fold (+ 3 x).                 */
  { "ll_staticfold","(def main (x k) (let (y k) (+ y x)))","k",1,false },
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
    printf("GATE M-A — mix_ll.cm correctness (subset INCL. DYNAMIC LET-LOCALS)\n");
    printf("  [[ decode(interp(mix_ll,S,sv)) ]](d) == [[S]](sv,d) AND == C-ref mix\n");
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
    printf("GATE M-3 — LITERAL 3RD PROJECTION of mix_ll (RESIDUAL-LET EMISSION).\n");
    printf("  cogen = mix_offline(mix_ll, {prog=S STATIC, pval=DYNAMIC, sv=DYNAMIC}).\n");
    printf("  A pointer = a STATIC points-to SHAPE (loc-id == pointee name-id, carried\n");
    printf("  on the eptr/elid + vptr/vlid STATIC lanes) + DYNAMIC pointee CONTENTS\n");
    printf("  (in evl/vval). The loc-id NEVER enters vval, so the fold/residualize\n");
    printf("  decision (vptr, eis[lid]) stays STATIC -> cnode stays static -> lands.\n");
    printf("--------------------------------------------------------------------\n");
    printf("  %-13s cong vptr vlid eptr elid tag cnode cst sp land disp gen-ext correct nfn\n","subject");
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
        /* memo-control vars (from mix_a) must also stay STATIC; verified in the
         * `can` gate via the carried memo machinery — asserted, not printed. */
        BT caris=bta_of_var(bta,"main","caris"), okv=bta_of_var(bta,"main","ok");
        BT vidx=bta_of_var(bta,"main","vidx"), miss=bta_of_var(bta,"main","miss");
        bool memo_static = caris==BT_S && okv==BT_S && vidx==BT_S && miss==BT_S;
        if(getenv("PROBE_ARR")){
          const char*vs[]={"ais","astc","alen","acb","acont","acois","acp","off","state","vp","sp","op","ns"};
          for(int q=0;q<13;q++) printf("    [%s]=%s",vs[q], bta_of_var(bta,"main",vs[q])==BT_S?"S":"D");
          printf("\n");
        }
        /* POINTER LANES: the rung-1 novelty. The points-to SHAPE (loc-id) lives
         * on vptr/vlid (value stack) + eptr/elid (env) and MUST stay STATIC —
         * that is exactly the cnode-stays-static discipline applied to pointers.
         * Assert it: if any lane poisons to D, the representation failed. */
        BT vptr=bta_of_var(bta,"main","vptr"), vlid=bta_of_var(bta,"main","vlid");
        BT eptr=bta_of_var(bta,"main","eptr"), elid=bta_of_var(bta,"main","elid");
        /* rung-2 SETP store: the dedicated STATIC pointer-lane save slots must also
         * stay STATIC (they feed the env-array INDEX lid). */
        BT spvp=bta_of_var(bta,"main","spvp"), spvl=bta_of_var(bta,"main","spvl");
        bool ptr_lanes_static = vptr==BT_S && vlid==BT_S && eptr==BT_S && elid==BT_S
                                && spvp==BT_S && spvl==BT_S;
        if(getenv("PROBE_PTR"))
          printf("    [vptr]=%s [vlid]=%s [eptr]=%s [elid]=%s [spvp]=%s [spvl]=%s\n",
                 vptr==BT_S?"S":"D", vlid==BT_S?"S":"D", eptr==BT_S?"S":"D", elid==BT_S?"S":"D",
                 spvp==BT_S?"S":"D", spvl==BT_S?"S":"D");
        bool can = cong && cnode==BT_S && cst==BT_S && sp==BT_S
                   && ptr_lanes_static && memo_static && tag==BT_S;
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
        printf("  %-13s %s    %s    %s    %s    %s   %s  %s    %s  %s  %s    %s   %s     %s   %d\n",
               c->name, cong?"y":"N",
               vptr==BT_S?"S":"D", vlid==BT_S?"S":"D", eptr==BT_S?"S":"D",
               elid==BT_S?"S":"D", tag==BT_S?"S":"D",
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
    const char *path = argc>1?argv[1]:"mix_ll.cm";
    char *t=slurp(path);
    bool a=gateMA(t);
    bool m=gateM3(t);
    free(t);
    printf("====================================================================\n");
    printf("CMsub SELF-APPLICABLE MIX WITH RESIDUAL-LET EMISSION (mix_ll.cm):\n");
    printf("  GATE M-A (mix_ll correct incl. DYNAMIC LET-LOCALS, == [[S]] AND == C-ref): %s\n", a?"PASS":"FAIL");
    printf("  GATE M-3 (LITERAL 3rd projection lands w/ residual-let + cogen RUNNABLE):  %s\n", m?"PASS":"FAIL");
    return (a&&m) ? 0 : 1;
}
