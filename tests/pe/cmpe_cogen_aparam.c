/* cmpe_cogen_aparam.c — ARRAY-VALUED (per-leaf-independent) dynamic cogen inputs.
 *
 * Closes item (b) of docs/pe/POINTERS.md's predecessor list (the pe-futamura
 * "remaining" list): make the cogen take GENUINELY array-valued, per-leaf-
 * INDEPENDENT dynamic generation-time inputs, instead of a single scalar shift
 * (a1) applied UNIFORMLY to every encoded leaf.
 *
 * THE GAP (verified, see the report): in cmpe_cogen_a.c, `pval_prelude(e,"a1")`
 * builds each leaf cell as `(aset pval i (+ a1 <staticval_i>))`. The cogen reads
 * each leaf INDEPENDENTLY at a STATIC index — `vval[vp] = pval[off+1]` — so the
 * cells are structurally independent; but they are all INITIALIZED from ONE
 * scalar a1. The cogen's generation-time dynamic input is therefore 1-D: it can
 * only reach leaf vectors of the form (v0+a1, v1+a1, ...). Two literals 3 and 7
 * can become (8,12) but NEVER (3,99). That is a real REPRESENTATIONAL gap (not a
 * soundness gap — the existing M-3 mirage always drives sh=0, where every leaf
 * takes its true static value and the residual is correct).
 *
 * THE FIX — ARRAY-VALUED pval: give each of the N integer-literal leaves its OWN
 * dynamic cogen param. `pval_prelude_arr` emits `(aset pval off_j a{4+j})` for the
 * j-th leaf, and `widen_main_params` widens the parsed mix's `main` to
 * (a0 a1 a2 a3 a4 .. a{3+N}). a0=sv (the prog-STATIC division leaves it dynamic),
 * a1..a3 unused, a4.. are the N independent leaf values. The cogen is then a real
 * compiler of arity 4+N whose generation-time input is a genuine array of N
 * independent dynamic leaves.
 *
 * INVARIANT PRESERVED: leaf values flow ONLY into the value stack `vval`, never
 * into `cnode`/`cst`/`sp`/`tag` — exactly as the scalar path. Array-valued pval
 * must NOT poison the AST-walk; the gate ASSERTS cnode==cst==sp==S (if it didn't,
 * that is the finding). Measured: cnode stays S; dispatch burns away.
 *
 * GATES:
 *   M-AP : array-pval correctness. For each multi-literal subject, the array-cogen
 *          driven at the TRUE static-leaf vector emits a residual == [[S]] over a
 *          static(sv) x dynamic grid, AND == the interpreted-mix residual
 *          (generating-extension identity).
 *   M-IND: INDEPENDENCE. Drive a single leaf to a NEW value (the others held);
 *          the array-cogen output == the residual of the subject with that ONE
 *          literal replaced (and != the original residual), and RUNS == [[S']].
 *          This is what the scalar shift CANNOT express. (mirage: cogen RUN as a
 *          compiler, output RUN vs oracle — not structural-only.)
 */
#include "cmpe_bta.h"
#include "cmpe_encode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------- string utilities (mirror cmpe_cogen_a.c) --------------------- */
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

/* ---- residual-stream decoder (multi-function — same protocol as cogen_a) -- */
static Expr *mk_e(ExprKind k){ Expr *e=calloc(1,sizeof *e); e->kind=k; return e; }
static char *id_name(const Encoded *e, int id){
    if (id>=0 && id<e->nnames){ size_t L=strlen(e->names[id])+1; char *r=malloc(L); memcpy(r,e->names[id],L); return r; }
    char b[32]; snprintf(b,sizeof b,"_v%d",id); size_t L=strlen(b)+1; char *r=malloc(L); memcpy(r,b,L); return r;
}
static char *variant_name(int vidx){ char b[32]; snprintf(b,sizeof b,"variant_%d",vidx); return dupz(b); }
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
static Program *assemble_residual(const int64_t *t, int tn, const Encoded *e,
                                  Program *subject, const char *static_name){
    if (tn<2){ fprintf(stderr,"short residual stream\n"); exit(9); }
    int64_t opc=t[0]; int nvar=(int)t[1];
    int idx=2;
    typedef struct { int vidx; int ndyn; int *pids; int64_t bodyoff; } VH;
    VH *vh=calloc((size_t)(nvar?nvar:1),sizeof *vh);
    for (int k=0;k<nvar;k++){
        if (idx+2>tn){ fprintf(stderr,"variant header truncated\n"); exit(9); }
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

/* ---- leaf-value mask (identical to cmpe_cogen_a.c) ----------------------- */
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
/* Collect the leaf cell offsets (pval indices) in encounter order — the SAME
 * order pval_prelude_arr assigns dynamic params, so leaf j <-> param a{4+j}. */
static int collect_leaves(const Encoded *e, int *idxs){
    char *isv=calloc((size_t)e->n,1); mark_leaf(e,isv);
    int n=0; for(int i=0;i<e->n;i++) if(isv[i]) idxs[n++]=i;
    free(isv); return n;
}

/* ---- template builders --------------------------------------------------- */
static char *senv_dyn(const Encoded *e, const char *sname, int nids){
    int sid=-1; for(int i=0;i<e->nnames;i++) if(!strcmp(e->names[i],sname)) sid=i;
    SB s={0}; sbs(&s,"(anew sstat "); sbi(&s,nids); sbs(&s," 0)\n");
    sbs(&s,"(anew sv "); sbi(&s,nids); sbs(&s," 0)\n");
    if(sid>=0){ sbs(&s,"(aset sstat "); sbi(&s,sid); sbs(&s," 1)\n");
                sbs(&s,"(aset sv "); sbi(&s,sid); sbs(&s," a0)\n"); }
    return s.b?s.b:dupz("");
}
/* SCALAR-shift pval (carryover, for the interpreted-mix ORACLE at shift 0). */
static char *pval_prelude(const Encoded *e, const char *dyn){
    char *isv=calloc((size_t)e->n,1); mark_leaf(e,isv);
    SB s={0}; sbs(&s,"(anew pval "); sbi(&s,e->n); sbs(&s," 0)\n");
    for(int i=0;i<e->n;i++) if(isv[i]){
        sbs(&s,"(aset pval "); sbi(&s,i); sbs(&s," (+ "); sbs(&s,dyn); sbs(&s," "); sbi(&s,e->data[i]); sbs(&s,"))\n");
    }
    free(isv);
    return s.b?s.b:dupz("");
}
/* ARRAY-VALUED pval: each leaf j gets its OWN dynamic param a{4+j}. */
static char *pval_prelude_arr(const Encoded *e, int *nleaf){
    int idxs[256]; int n=collect_leaves(e,idxs);
    SB s={0}; sbs(&s,"(anew pval "); sbi(&s,e->n); sbs(&s," 0)\n");
    for(int j=0;j<n;j++){
        char pn[16]; snprintf(pn,sizeof pn,"a%d",4+j);
        sbs(&s,"(aset pval "); sbi(&s,idxs[j]); sbs(&s," "); sbs(&s,pn); sbs(&s,")\n");
    }
    *nleaf=n; return s.b?s.b:dupz("");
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
    char hb[32]; snprintf(hb,sizeof hb,"%d",outsz);
    char *s7=replace_all(s6,"HEAP",hb);
    free(prelude); free(s1); free(sp); free(s2); free(s3); free(s4); free(s5); free(s6);
    return s7;
}
/* Widen the PARSED mix's `main` to (a0 a1 a2 a3 a4 .. a{3+nleaf}). Additive: it
 * mutates the parsed Program ONLY, never mix_a.cm. main has no static params
 * under the {prog STATIC} division, so every added param is DYNAMIC. */
static void widen_main_params(Program *mixp, int nleaf){
    for(int i=0;i<mixp->nfuncs;i++){
        Func *f=mixp->funcs[i];
        if(strcmp(f->name,"main")) continue;
        int total=4+nleaf;
        char **np=malloc(sizeof(char*)*(size_t)(total?total:1));
        for(int k=0;k<4 && k<f->nparams;k++) np[k]=f->params[k];
        for(int k=f->nparams;k<4;k++){ char b[16]; snprintf(b,sizeof b,"a%d",k); np[k]=dupz(b); }
        for(int k=4;k<total;k++){ char b[16]; snprintf(b,sizeof b,"a%d",k); np[k]=dupz(b); }
        free(f->params); f->params=np; f->nparams=total; return;
    }
}

static int g_outsz=200000, g_stk=20000;

/* ======================================================================== */
/* corpus — subjects with MULTIPLE distinct integer literals that the residual */
/* treats as INDEPENDENT dynamic leaves. `pidx` = which leaf to perturb for the */
/* independence test; `pnew` = the new value; `psrc` = the same subject with    */
/* that one literal replaced (the oracle for the perturbed run).                */
/* ======================================================================== */
typedef struct {
    const char *name; const char *src; const char *stat; int ndyn;
    int64_t pold; int64_t pnew; const char *psrc; /* perturb the leaf whose true value==pold */
} APCase;
static const APCase corpus[] = {
  /* (1) two literals in an affine form: (x*3)+7. perturb the leaf valued 7 -> 99.
   *     (3 and 7 are distinct, each unique.) */
  { "two_lit","(def main (x k) (+ (+ (* x 3) 7) (* k 0)))","k",1,
     7, 99, "(def main (x k) (+ (+ (* x 3) 99) (* k 0)))" },
  /* (2) three independent literals: x*2 + x*5 + 9. perturb the leaf valued 5->50. */
  { "three_lit","(def main (x k) (+ (+ (* x 2) (* x 5)) (+ 9 (* k 0))))","k",1,
     5, 50, "(def main (x k) (+ (+ (* x 2) (* x 50)) (+ 9 (* k 0))))" },
  /* (3) literals in both branches of an IF on a dynamic cond: distinct per arm.
   *     perturb the else-literal valued 40 -> 41. */
  { "if_lits","(def main (x k) (+ (if x 10 40) (* k 0)))","k",1,
     40, 41, "(def main (x k) (+ (if x 10 41) (* k 0)))" },
  /* (4) literal inside a residual array (dynamic index lifts it): a[j]=j+13. the
   *     constant 13 is the (unique-valued) leaf; perturb 13 -> 7. main (i s k):
   *     i,s dynamic, dynamic index i lifts the array -> residual aref. */
  { "arr_lit","(def main (i s k) (do (anew a 3 0) (aset a 0 (+ 0 13)) "
              "(aset a 1 (+ 1 13)) (aset a 2 (+ 2 13)) "
              "(do (set s (aref a i)) (+ s (* k 0)))))","k",2,
     13, 7, "(def main (i s k) (do (anew a 3 0) (aset a 0 (+ 0 7)) "
              "(aset a 1 (+ 1 7)) (aset a 2 (+ 2 7)) "
              "(do (set s (aref a i)) (+ s (* k 0)))))" },
};
#define NC ((int)(sizeof corpus/sizeof corpus[0]))
static const int64_t edges[] = {0,1,2,3,5,4,6,7,1,3,2};
#define NED ((int)(sizeof edges/sizeof edges[0]))
static const int64_t svals[] = {0,1,2,3,5};
#define NSV ((int)(sizeof svals/sizeof svals[0]))

/* Build the ARRAY-PVAL cogen for subject S (encoded e). Returns cogen + nleaf +
 * the leaf-offset vector + the true static leaf values. */
typedef struct { Program *cogen; int nleaf; int leafoff[256]; int64_t truev[256];
                 BTA *bta; Program *mixp; char *mP, *senv, *pval; } Cog;
static Cog build_arr_cogen(const char *tmpl, Encoded *e, const char *sname,
                           bool *cnode_s, bool *cst_s, bool *sp_s, bool *cong_o){
    Cog c={0};
    int nids=e->nids<1?1:e->nids;
    c.senv=senv_dyn(e,sname,nids);
    c.pval=pval_prelude_arr(e,&c.nleaf);
    c.mP=build_mix(tmpl,e,c.pval,c.senv,nids,g_outsz,g_stk);
    c.mixp=parse_program(c.mP);
    widen_main_params(c.mixp,c.nleaf);
    BTDivision div={NULL,0};
    c.bta=bta_run(c.mixp,&div);
    bool cong=bta_check_congruent(c.bta,c.mixp);
    BT cnode=bta_of_var(c.bta,"main","cnode");
    BT cst=bta_of_var(c.bta,"main","cst");
    BT sp=bta_of_var(c.bta,"main","sp");
    *cnode_s=(cnode==BT_S); *cst_s=(cst==BT_S); *sp_s=(sp==BT_S); *cong_o=cong;
    bool can = cong && cnode==BT_S && cst==BT_S && sp==BT_S;
    c.cogen = can ? mix_offline(c.mixp,c.bta,NULL,0,0) : NULL;
    /* leaf offsets + true static values */
    c.nleaf=collect_leaves(e,c.leafoff);
    for(int j=0;j<c.nleaf;j++) c.truev[j]=e->data[c.leafoff[j]];
    return c;
}
static void free_cog(Cog *c){
    if(c->cogen) free_program(c->cogen);
    bta_free(c->bta); free_program(c->mixp);
    free(c->mP); free(c->senv); free(c->pval);
}
/* Run the array-cogen with a per-leaf value vector. sv goes in a0. */
static Program *run_arr_cogen(Cog *c, int64_t sv, const int64_t *leafvals,
                              Encoded *e, Program *S, const char *sname){
    int total=4+c->nleaf;
    int64_t *a=calloc((size_t)(total?total:1),sizeof *a);
    a[0]=sv;
    for(int j=0;j<c->nleaf;j++) a[4+j]=leafvals[j];
    RunResult r=interp_program(c->cogen,a,total,2000000000L);
    if(r.timed_out){ fprintf(stderr,"array-cogen timed out\n"); exit(9); }
    Program *res=assemble_residual(r.trace.vals,r.trace.n,e,S,sname);
    free(r.trace.vals); free(a);
    return res;
}
static bool has_walk_dispatch(Program *p){
    char *s=print_program_str(p);
    bool d = strstr(s,"prog")!=NULL || strstr(s,"cnode")!=NULL ||
             strstr(s,"cst")!=NULL  || strstr(s," tag")!=NULL || strstr(s," off")!=NULL;
    free(s);
    return d;
}
/* interpreted-mix ORACLE residual (scalar-shift path, shift=0) for gen-ext id. */
static Program *run_mix_oracle(const char *tmpl, Program *S, Encoded *e,
                               const char *sname, int64_t v){
    int nids=e->nids<1?1:e->nids;
    int sid=-1; for(int i=0;i<e->nnames;i++) if(!strcmp(e->names[i],sname)) sid=i;
    SB s={0}; sbs(&s,"(anew sstat "); sbi(&s,nids); sbs(&s," 0)\n");
    sbs(&s,"(anew sv "); sbi(&s,nids); sbs(&s," 0)\n");
    if(sid>=0){ sbs(&s,"(aset sstat "); sbi(&s,sid); sbs(&s," 1)\n");
                sbs(&s,"(aset sv "); sbi(&s,sid); sbs(&s," "); sbi(&s,v); sbs(&s,")\n"); }
    char *senv=s.b?s.b:dupz("");
    char *pval=pval_prelude(e,"0");
    char *mP=build_mix(tmpl,e,pval,senv,nids,g_outsz,g_stk);
    Program *mix_m=parse_program(mP);
    int64_t z[4]={0,0,0,0};
    RunResult r=interp_program(mix_m,z,4,2000000000L);
    if(r.timed_out){ fprintf(stderr,"oracle mix timed out\n"); exit(9); }
    Program *res=assemble_residual(r.trace.vals,r.trace.n,e,S,sname);
    free(r.trace.vals); free_program(mix_m); free(mP); free(senv); free(pval);
    return res;
}

/* Run residual `res` and subject `S` over the dynamic grid; sv fixed to v. */
static bool grid_eq(Program *res, Program *S, const APCase *c, int64_t v,
                    const char *sname){
    Func *mf=NULL; for(int i=0;i<S->nfuncs;i++) if(!strcmp(S->funcs[i]->name,"main")) mf=S->funcs[i];
    for(int vi=0; vi<NED; vi++){
        int64_t dyn[4]; for(int k=0;k<c->ndyn;k++) dyn[k]=edges[(vi+k)%NED];
        int64_t full[8]; int di=0;
        for(int i=0;i<mf->nparams;i++)
            full[i]= (!strcmp(mf->params[i],sname))? v : dyn[di++];
        RunResult ro=interp_program(S,full,mf->nparams,50000000L);
        if(ro.timed_out){ free(ro.trace.vals); continue; }
        RunResult rr=interp_program(res,dyn,c->ndyn,50000000L);
        bool bad = ro.ret!=rr.ret || !traces_eq(&ro.trace,&rr.trace) || rr.timed_out;
        free(ro.trace.vals); free(rr.trace.vals);
        if(bad) return false;
    }
    return true;
}

/* ======================================================================== */
/* GATE M-AP — array-pval correctness + gen-ext identity.                     */
/* ======================================================================== */
static bool gateMAP(const char *tmpl){
    int landed=0, correct=0;
    printf("GATE M-AP — ARRAY-VALUED (per-leaf-INDEPENDENT) pval cogen correctness.\n");
    printf("  cogen = mix_offline(mix_a, {prog STATIC, pval=N INDEPENDENT dyn leaves, sv DYN}).\n");
    printf("  Each leaf j is its OWN cogen param a{4+j}; cogen arity = 4+N.\n");
    printf("--------------------------------------------------------------------\n");
    printf("  %-10s cong cnode cst sp nleaf land disp genext correct\n","subject");
    for(int ci=0;ci<NC;ci++){
        const APCase *c=&corpus[ci];
        Program *S=parse_program(c->src);
        Encoded *e=encode_program(S);
        bool cn,cs,sp,cong;
        Cog cg=build_arr_cogen(tmpl,e,c->stat,&cn,&cs,&sp,&cong);
        bool disp_gone = cg.cogen && !has_walk_dispatch(cg.cogen);
        bool landed_b = cg.cogen && disp_gone;
        bool genext=landed_b, ok=landed_b;
        for(int si=0; si<NSV && genext; si++){
            int64_t v=svals[si];
            Program *cgr=run_arr_cogen(&cg,v,cg.truev,e,S,c->stat); /* TRUE leaves */
            Program *mi=run_mix_oracle(tmpl,S,e,c->stat,v);
            char *as=print_program_str(cgr), *bs=print_program_str(mi);
            if(strcmp(as,bs)!=0){
                printf("  [FAIL genext] %-10s v=%lld\n",c->name,(long long)v);
                genext=false; ok=false;
            }
            free(as); free(bs);
            if(ok && !grid_eq(cgr,S,c,v,c->stat)){
                printf("  [FAIL cogen-out!=[[S]]] %-10s v=%lld\n",c->name,(long long)v);
                ok=false;
            }
            free_program(cgr); free_program(mi);
        }
        printf("  %-10s %s    %s    %s  %s  %2d   %s   %s    %s    %s\n",
               c->name, cong?"y":"N", cn?"S":"D", cs?"S":"D", sp?"S":"D",
               cg.nleaf, landed_b?"y":"N", disp_gone?"y":"N",
               genext?"y":"N", ok?"y":"N");
        if(landed_b) landed++;
        if(ok) correct++;
        free_cog(&cg); free_encoded(e); free_program(S);
    }
    printf("--------------------------------------------------------------------\n");
    printf("GATE M-AP RESULT: %d/%d landed dispatch-free; %d/%d RUNNABLE & CORRECT\n\n",
           landed,NC,correct,NC);
    return landed==NC && correct==NC;
}

/* ======================================================================== */
/* GATE M-IND — INDEPENDENCE: drive ONE leaf to a NEW value; the array-cogen   */
/* output == the residual of the subject with that ONE literal replaced, and   */
/* RUNS == [[S']]. This is the thing the scalar shift CANNOT express.          */
/* ======================================================================== */
static bool gateIND(const char *tmpl){
    int pass=0;
    printf("GATE M-IND — PER-LEAF INDEPENDENCE (the representational gap the scalar shift left).\n");
    printf("  Drive leaf p to a NEW value v'; hold the rest at true. The array-cogen output\n");
    printf("  == residual of S' (S with literal p replaced by v') AND RUNS == [[S']]. AND it\n");
    printf("  DIFFERS from the original residual (so the leaf really moved independently).\n");
    printf("--------------------------------------------------------------------\n");
    printf("  %-10s lit->new   matches-S'  differs-orig  runs==[[S']]\n","subject");
    for(int ci=0;ci<NC;ci++){
        const APCase *c=&corpus[ci];
        Program *S=parse_program(c->src);
        Encoded *e=encode_program(S);
        bool cn,cs,sp,cong;
        Cog cg=build_arr_cogen(tmpl,e,c->stat,&cn,&cs,&sp,&cong);
        bool ok = cg.cogen!=NULL;
        /* perturbed leaf vector: every leaf whose TRUE value == pold -> pnew (the
         * other leaves held). This matches psrc, which replaces that literal
         * textually; the cells are still driven INDEPENDENTLY per-leaf. */
        int64_t pv[256]; int nhit=0;
        for(int j=0;j<cg.nleaf;j++){ pv[j]=cg.truev[j];
            if(cg.truev[j]==c->pold){ pv[j]=c->pnew; nhit++; } }
        if(nhit==0) ok=false;

        /* oracle: the perturbed subject S' and its own array-cogen residual */
        Program *Sp=parse_program(c->psrc);
        Encoded *ep=encode_program(Sp);
        bool cn2,cs2,sp2,cong2;
        Cog cgp=build_arr_cogen(tmpl,ep,c->stat,&cn2,&cs2,&sp2,&cong2);

        bool matches=false, differs=false, runs=false;
        if(ok && cgp.cogen){
            int64_t sv=0;
            Program *r_pert = run_arr_cogen(&cg,sv,pv,e,S,c->stat);       /* orig cogen, perturbed leaves */
            Program *r_orig = run_arr_cogen(&cg,sv,cg.truev,e,S,c->stat); /* orig cogen, true leaves */
            Program *r_sp   = run_arr_cogen(&cgp,sv,cgp.truev,ep,Sp,c->stat); /* S' cogen, S' true leaves */
            char *a=print_program_str(r_pert), *b=print_program_str(r_sp), *d=print_program_str(r_orig);
            matches=(strcmp(a,b)==0);
            differs=(strcmp(a,d)!=0);
            /* RUN the perturbed residual == [[S']] over the grid */
            runs = grid_eq(r_pert,Sp,c,sv,c->stat);
            free(a); free(b); free(d);
            free_program(r_pert); free_program(r_orig); free_program(r_sp);
        }
        bool good = ok && matches && differs && runs;
        printf("  %-10s %lld->%-4lld    %s          %s           %s\n",
               c->name, (long long)c->pold, (long long)c->pnew,
               matches?"y":"N", differs?"y":"N", runs?"y":"N");
        if(good) pass++;
        free_cog(&cgp); free_encoded(ep); free_program(Sp);
        free_cog(&cg); free_encoded(e); free_program(S);
    }
    printf("--------------------------------------------------------------------\n");
    printf("GATE M-IND RESULT: %d/%d subjects: one leaf moved INDEPENDENTLY (matches S',\n",pass,NC);
    printf("  differs from original, residual RUNS == [[S']]) — unreachable by scalar shift.\n\n");
    return pass==NC;
}

int main(int argc, char **argv){
    const char *path = argc>1?argv[1]:"mix_a.cm";
    char *t=slurp(path);
    bool ap=gateMAP(t);
    bool ind=gateIND(t);
    free(t);
    printf("====================================================================\n");
    printf("ARRAY-VALUED (PER-LEAF-INDEPENDENT) COGEN INPUTS (item b, mix_a.cm):\n");
    printf("  GATE M-AP  (array-pval cogen correct, == [[S]] AND == interp-mix):    %s\n", ap?"PASS":"FAIL");
    printf("  GATE M-IND (one leaf moves independently, == [[S']], scalar can't):   %s\n", ind?"PASS":"FAIL");
    return (ap&&ind) ? 0 : 1;
}
