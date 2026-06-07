/* cmpe_cogen_hp.c — mix_hp.cm: THE HEAP / RECURSIVE-DATA RUNG (THE WALL).
 *
 * The rung that defeated C-Mix and Tempo (no published work self-applies
 * mix(mix,mix) across a malloc'd recursive heap). A 2-field cons cell allocated
 * at a STATIC allocation SITE: (cons a b)/(car p)/(cdr p)/(setcar p v)/(setcdr
 * p v), tags 19/20/21/22/23.
 *
 * THE k=0 SUMMARY MODEL: every concrete cell from a cons SITE shares ONE abstract
 * summary location whose CONTENTS are DYNAMIC. So every heap access RESIDUALIZES
 * (car/cdr read the unknown summary value — like rung-3 multi-target deref;
 * setcar/setcdr WEAK-update). The allocation-site SHAPE (which cons sites exist,
 * how their cdrs link) is STATIC program structure recovered in the residual;
 * NO heap VALUE ever reaches cnode. The tag-19..23 dispatch is on the STATIC
 * `tag`/`state`, children descend at STATIC prog offsets — exactly the PRINT/
 * BINOP residualize discipline. THE BET (HEAP.md): the site shape stays static
 * under self-application, so cnode stays static and the literal 3rd projection
 * lands. It DOES — verified below for 16/16 subjects.
 *
 * HEAP IDENTITY (the one subtlety that bit, then fixed): a cons cell has
 * IDENTITY. A dynamic-init let-local p=(cons ...) is FORCED to residualize as a
 * (let p (cons ..) ..) so all (var p) uses share ONE allocation — otherwise the
 * decoder would expand the shared residual-stream DAG into DUPLICATE (cons ..)
 * trees, making distinct cells, so (setcar p v) and a later (car p) would touch
 * DIFFERENT cells. The force decision is on STATIC program structure (the init's
 * tag == 19), so cnode is not poisoned. Mirrored in the C-ref mix() E_LET.
 *
 * THE HEADLINE subjects (both LAND, mirage-verified): hp_listsum — a static-shape
 * 3-cell list with DYNAMIC contents summed by a statically-bounded traversal: the
 * shape/traversal stay static program structure, the contents residualize; and
 * hp_walk — a recursive cdr-walk that RESIDUALIZES into a variant function (does
 * NOT unroll — the mix_w lesson respected) while the sum residualizes.
 *
 * GATES: M-A (decode(interp(mix_hp,S,sv))==[[S]]==C-ref over the grid, heap +
 * carryover subjects) and M-3 (literal 3rd projection: cnode STATIC, dispatch-
 * gone, mirage: run cogen + its output residual vs the oracle).
 *
 * ---- inherited design notes from the prior rungs (mix_ll/mix_p/...) ----------
 * cmpe_cogen_ll.c — mix_ll.cm: RESIDUAL-LET EMISSION FOR DYNAMIC LET-LOCALS.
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
    case 16:{ Expr *x=mk_e(E_SNEW); x->name=id_name(e,(int)out[o+1]);
              x->ival=out[o+2]; x->a=decode_expr(out,out[o+3],e); return x; }
    case 17:{ Expr *x=mk_e(E_SGET); x->name=id_name(e,(int)out[o+1]);
              x->ival=out[o+2]; return x; }
    case 18:{ Expr *x=mk_e(E_SSET); x->name=id_name(e,(int)out[o+1]);
              x->ival=out[o+2]; x->a=decode_expr(out,out[o+3],e); return x; }
    /* HEAP: [19,caroff,cdroff] / [20,ptroff] / [21,ptroff] / [22,ptroff,valoff] / [23,...] */
    case 19:{ Expr *x=mk_e(E_CONS); x->a=decode_expr(out,out[o+1],e);
              x->b=decode_expr(out,out[o+2],e); return x; }
    case 20:{ Expr *x=mk_e(E_CAR); x->a=decode_expr(out,out[o+1],e); return x; }
    case 21:{ Expr *x=mk_e(E_CDR); x->a=decode_expr(out,out[o+1],e); return x; }
    case 22:{ Expr *x=mk_e(E_SETCAR); x->a=decode_expr(out,out[o+1],e);
              x->b=decode_expr(out,out[o+2],e); return x; }
    case 23:{ Expr *x=mk_e(E_SETCDR); x->a=decode_expr(out,out[o+1],e);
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
        case T_SNEW: work[wn++]=(int)e->data[o+3]; break;  /* [16,nameid,NF,initoff] NF static */
        case T_SGET: break;                                /* [17,nameid,f] f static, no child */
        case T_SSET: work[wn++]=(int)e->data[o+3]; break;  /* [18,nameid,f,valoff] f static */
        case T_CONS: work[wn++]=(int)e->data[o+1]; work[wn++]=(int)e->data[o+2]; break; /* [19,caroff,cdroff] */
        case T_CAR: case T_CDR: work[wn++]=(int)e->data[o+1]; break;                    /* [20/21,ptroff] */
        case T_SETCAR: case T_SETCDR: work[wn++]=(int)e->data[o+1]; work[wn++]=(int)e->data[o+2]; break; /* [22/23,...] */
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
    /* HEAP: flat subject-array element store (acont). Sized generously (dynamic). */
    char hb[32]; snprintf(hb,sizeof hb,"%d",outsz);
    char *s7=replace_all(s6,"HEAP",hb);
    /* ACSZ: the per-element STATIC is-static flag store (acois). Must stay a
     * STATIC array so the per-field fold decision (aref acois ...) folds offline —
     * the offline mix only keeps arrays < 100000 elements static, so acois gets a
     * SMALL dedicated size (the total #struct/array elements in a subject is tiny),
     * UNLIKE acont which holds dynamic values and is HEAP-sized. */
    char *s8=replace_all(s7,"ACSZ","8000");
    free(prelude); free(s1); free(sp); free(s2); free(s3); free(s4); free(s5); free(s6); free(s7);
    return s8;
}

/* ======================================================================== */
/* corpus — prior call corpus (now MEMOIZED) + RECURSIVE subjects.            */
/* ======================================================================== */
typedef struct { const char *name; const char *src; const char *stat; int ndyn; bool rec; } MCase;
static const MCase corpus[] = {
  /* ════════════ CARRYOVER (prove no regression vs mix_mt) ═══════════════════
   * a scalar fold, a multi-function call, recursion, a subject array, a
   * dynamic-pointee deref, a dynamic let-local accumulator, a struct, a
   * multi-target weak update — all must still specialize correctly under
   * mix_hp (purely ADDITIVE over mix_mt).                                      */
  { "sl_fold","(def main (x k) (+ (* k k) x))","k",1,false },
  { "c_simple","(def add (a b) (+ a b)) (def main (x k) (call add x k))","k",1,false },
  { "fact_dyn","(def fact (n) (if (== n 0) 1 (* n (call fact (- n 1))))) "
               "(def main (x k) (+ (call fact x) k))","k",1,true },
  { "a_staticfold","(def main (x k) (do (anew a 3 0) (aset a 0 k) (aset a 1 7) "
                    "(+ (aref a 0) (+ (aref a 1) x))))","k",1,false },
  { "p_dynarith","(def main (x k) (let (p (addr x)) (+ (deref p) k)))","k",1,false },
  { "ll_loopacc","(def main (i n k) (let (s 0) "
                  "(do (while (< i n) (do (set s (+ s i)) (set i (+ i 1)))) (+ s k))))","k",2,false },
  { "st_partial","(def main (x k) (do (snew s 2 0) (sset s 0 k) (sset s 1 x) "
                  "(+ (sget s 0) (sget s 1))))","k",1,false },
  { "mt_deref","(def main (k c x y) (let (p (if c (addr x) (addr y))) (+ k (deref p))))",
                "k",3,false },

  /* ═══════════════ THE HEAP RUNG (the wall): k=0 SUMMARY NODES ════════════════
   * A 2-field cons cell allocated at a STATIC allocation SITE. Every concrete
   * cell from a cons SITE shares ONE abstract summary location whose CONTENTS
   * are DYNAMIC. So every heap access RESIDUALIZES (car/cdr read the unknown
   * summary value; setcar/setcdr weak-update). The static SHAPE (which cons
   * sites, how their cdrs link) is recovered as program structure in the
   * residual; the contents flow dynamically. k is the STATIC param.
   * THE BET: the allocation-site dispatch (tags 19..23) is STATIC program
   * structure, so cnode stays static and the literal 3rd projection lands. */

  /* (h1) ★ CONS + CAR: build a cell with a dynamic car, read it back. The car
   *      read RESIDUALIZES (summary value unknown). (+ k (car (cons x 0))).     */
  { "hp_carconscar","(def main (k x) (+ k (car (cons x 0))))","k",1,false },

  /* (h2) CONS + CDR: read the cdr field (dynamic). (+ k (cdr (cons 0 x))).      */
  { "hp_cdr","(def main (k x) (+ k (cdr (cons 0 x))))","k",1,false },

  /* (h3) SETCAR WEAK UPDATE: build a cell, overwrite its car with a dynamic
   *      value, read it back. The store + read both residualize. */
  { "hp_setcar","(def main (k x) (let (p (cons 1 2)) "
                 "(do (setcar p x) (+ k (car p)))))","k",1,false },

  /* (h4) SETCDR WEAK UPDATE then CDR read-back. */
  { "hp_setcdr","(def main (k x) (let (p (cons 1 2)) "
                 "(do (setcdr p x) (+ k (cdr p)))))","k",1,false },

  /* (h5) ★★ THE HEADLINE — STATIC-SHAPE LIST + DYNAMIC CONTENTS, summed by a
   *      STATICALLY-BOUNDED traversal. list = [x, x+1, x+2] (3-cell static shape,
   *      dynamic contents). Sum via car + car(cdr) + car(cdr(cdr)). The shape /
   *      traversal is static program structure; the contents residualize.
   *      Residual = (+ (+ (car L)(car(cdr L)))(car(cdr(cdr L)))) over a residual
   *      cons-list. == [[S]] = 3x+3+k.                                           */
  { "hp_listsum","(def main (k x) (let (l (cons x (cons (+ x 1) (cons (+ x 2) 0)))) "
                  "(+ k (+ (car l) (+ (car (cdr l)) (car (cdr (cdr l))))))))","k",1,false },

  /* (h6) ★ RECURSIVE CDR-WALK that must RESIDUALIZE (not unroll — the mix_w
   *      lesson). sumlist walks cdr until the null terminator. The list is a
   *      static-shape 4-cell list with dynamic contents; the recursion runs a
   *      statically-determined number of times but the SUM residualizes. */
  { "hp_walk","(def sumlist (p) (if (== p 0) 0 (+ (car p) (call sumlist (cdr p))))) "
              "(def main (k x) (+ k (call sumlist "
              "(cons x (cons (+ x 1) (cons (+ x 2) (cons (+ x 3) 0)))))))","k",1,true },

  /* (h7) CONS with a STATIC car (=k folds into the cell) + dynamic cdr; read the
   *      static-shape cell. car read still residualizes (summary semantics), so
   *      even the static-valued field becomes dynamic-on-read — the SOUND k=0
   *      base model (a summary node forgets which concrete cell / value). */
  { "hp_staticcar","(def main (k x) (let (p (cons k x)) (+ (car p) (cdr p))))","k",1,false },

  /* (h8) HEAP CELL WRITTEN IN A LOOP body (dynamic trip): the cons + setcar are
   *      under a residualized while. Forces the residual to keep the heap ops in
   *      the loop body. main(i n k). */
  { "hp_loop","(def main (i n k) (let (p (cons 0 0)) "
              "(do (while (< i n) (do (setcar p (+ (car p) i)) (set i (+ i 1)))) "
              "(+ k (car p)))))","k",2,false },

  /* ════════════ RUNG 2 — UNBOUNDED HEAP: a CONS INSIDE THE LOOP BODY ══════════
   * The TRUE summary-node stress: one cons SITE, runtime-many concrete cells.
   * `(while (< 0 n) (do (set p (cons x p)) ...))` builds a list of n nodes
   * (n DYNAMIC) at ONE static allocation site. The summary node now genuinely
   * stands for an UNBOUNDED, runtime-determined number of cells. The bet: the
   * SITE stays one static program point, so the cons-in-loop RESIDUALIZES into
   * a residual allocating loop (never unrolled/diverging), and the cell COUNT
   * never enters cnode. n is DYNAMIC -> the while residualizes (mix_w lesson).  */

  /* (u1) ★★ CONS-IN-A-LOOP then read head: build n nodes (each car=x) in a
   *      residual while, return car of the head (=x for n>=1, 0 for n=0). The
   *      build is an UNBOUNDED allocation at one site -> must residualize as a
   *      residual loop that allocates. == [[S]]: car=x if n>0 else 0.
   *      main(k n x); n,x dynamic; k static carrier (+k to keep grid uniform). */
  { "u_consloophead","(def main (k n x) (let (p 0) "
                      "(do (while (< 0 n) (do (set p (cons x p)) (set n (- n 1)))) "
                      "(+ k (car p)))))","k",2,false },

  /* (u2) ★★★ THE CRUX — DYNAMIC-LENGTH cdr-walk SUM. Build n nodes (each x) in
   *      a residual loop, then SUM via a recursive cdr-walk whose LENGTH is the
   *      DYNAMIC n. The walk must RESIDUALIZE (a residual recursive function),
   *      NOT unroll (n unknown -> unrolling would diverge). == [[S]] = n*x + k. */
  { "u_consloopsum","(def sumlist (p) (if (== p 0) 0 (+ (car p) (call sumlist (cdr p))))) "
                     "(def main (k n x) (let (p 0) "
                     "(do (while (< 0 n) (do (set p (cons x p)) (set n (- n 1)))) "
                     "(+ k (call sumlist p)))))","k",2,true },

  /* (u3) STATICALLY-BOUNDED build still works (no rung-1 regression): a fixed
   *      3-cons chain summed by a bounded traversal. Mirrors hp_listsum but kept
   *      here so the rung-2 grid proves the bounded case alongside the unbounded.
   *      == [[S]] = 3x+3+k. */
  { "u_boundedbuild","(def main (k x) (let (l (cons x (cons (+ x 1) (cons (+ x 2) 0)))) "
                      "(+ k (+ (car l) (+ (car (cdr l)) (car (cdr (cdr l))))))))","k",1,false },

  /* (u4) car(cdr head) of the n-list = x for n>=2, else 0 (n=0/1 edge). Same
   *      cons-in-loop build; reads the SECOND element to vary the residual shape
   *      and exercise the empty/singleton edges across the grid. */
  { "u_consloopsecond","(def main (k n x) (let (p 0) "
                        "(do (while (< 0 n) (do (set p (cons x p)) (set n (- n 1)))) "
                        "(+ k (car (cdr p))))))","k",2,false },

  /* ════════════ RUNG 3 — k>=1 PRECISE FRESH CELLS (this rung) ════════════════
   * A just-allocated let-local cons that does NOT escape into a loop/cdr-chain
   * is a PRECISE 2-field cell (like a struct): (car p)/(cdr p) FOLD a static
   * field; only a dynamic field residualizes. The precise-vs-summary trigger is
   * STATIC program structure (init is a cons AND the name is not loop-mutated).
   * These exercise the WIN while the rung-2 summaries above must STILL hold. */

  /* (k1) ★★ THE HEADLINE — fresh cell, STATIC field0 (=k) + DYNAMIC field1 (=x).
   *      k=0 residualized BOTH: (+ (car p)(cdr p)). k>=1: (car p) FOLDS to k, so
   *      the residual improves to (+ k (cdr p)). == [[S]] = k + x.               */
  { "k_staticcar","(def main (k x) (let (p (cons k x)) (+ (car p) (cdr p))))","k",1,false },

  /* (k2) BOTH fields static -> car+cdr fully FOLD to a constant (k=3 -> 3+5=8). */
  { "k_bothstatic","(def main (k x) (+ x (let (p (cons k 5)) (+ (car p) (cdr p)))))","k",1,false },

  /* (k3) STATIC car, the cell read at car only -> folds; no residual cons.      */
  { "k_caronly","(def main (k x) (+ x (let (p (cons k x)) (car p))))","k",1,false },

  /* (k4) k=1 TREE: root precise, interior summary. root cell t = (cons A B);
   *      (cdr t) reads field1 which is a SUMMARY cons VALUE -> residualizes. The
   *      near-root (car/cdr of t) classification is static; the interior cells
   *      reached THROUGH a field are summaries (the honest k=1 boundary). */
  { "k_treeroot","(def main (k x) (let (t (cons k (cons x 0))) (+ (car t) (car (cdr t)))))","k",1,false },

  /* (k5) STRONG UPDATE on a precise cell (straight-line): setcar to a static
   *      value -> strong-updates the field, later (car p) folds the NEW value.  */
  { "k_strongset","(def main (k x) (let (p (cons k x)) (do (setcar p 7) (+ (car p) (cdr p)))))","k",1,false },

  /* (k6) REGRESSION GUARD (mirror of u_consloopsum, kept adjacent): the loop-
   *      built unbounded list MUST stay a SUMMARY (residualize the walk). A
   *      precise-cell optimization must NOT break this. == [[S]] = n*x + k. */
  { "k_loopsum_guard","(def sumlist (p) (if (== p 0) 0 (+ (car p) (call sumlist (cdr p))))) "
                       "(def main (k n x) (let (p 0) "
                       "(do (while (< 0 n) (do (set p (cons x p)) (set n (- n 1)))) "
                       "(+ k (call sumlist p)))))","k",2,true },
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
    printf("GATE M-A — mix_hp.cm correctness (subset INCL. THE HEAP: cons/car/cdr/setcar/setcdr)\n");
    printf("  [[ decode(interp(mix_hp,S,sv)) ]](d) == [[S]](sv,d) AND == C-ref mix\n");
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
    printf("GATE M-3 — LITERAL 3RD PROJECTION of mix_hp (THE HEAP RUNG / THE WALL).\n");
    printf("  cogen = mix_offline(mix_hp, {prog=S STATIC, pval=DYNAMIC, sv=DYNAMIC}).\n");
    printf("  A cons cell = a k=0 allocation-site SUMMARY node: every cell from a cons\n");
    printf("  SITE shares ONE abstract location whose CONTENTS are DYNAMIC. car/cdr reads\n");
    printf("  RESIDUALIZE, setcar/setcdr WEAK-update. The allocation-site SHAPE (which\n");
    printf("  cons sites, how cdrs link) is STATIC program structure recovered in the\n");
    printf("  residual; NO heap value reaches cnode (tags 19..23 dispatch on STATIC tag).\n");
    printf("  THE BET: the site shape stays static -> cnode stays static -> 3rd proj lands.\n");
    printf("--------------------------------------------------------------------\n");
    printf("  %-13s cong vptr vmt emt smt tag cnode cst sp land disp gen-ext correct nfn\n","subject");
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
        /* STRUCT SHAPE LANES: the struct's SHAPE (which fields exist, their
         * per-field is-static flags, the residual-decl flag) is a compile-time
         * property and MUST stay STATIC — that is the cnode-stays-static discipline
         * applied to structs. The field VALUES flow through acont (contents) / vval,
         * never these lanes. If any poisons to D, partially-static structs would
         * poison cnode and the literal 3rd projection would NOT land. */
        BT isst=bta_of_var(bta,"main","isst"), sdcl=bta_of_var(bta,"main","sdcl");
        BT alen=bta_of_var(bta,"main","alen"), acb=bta_of_var(bta,"main","acb");
        BT acois=bta_of_var(bta,"main","acois"), astc=bta_of_var(bta,"main","astc");
        /* RUNG 3 (k>=1): the PRECISE-vs-SUMMARY CLASSIFICATION lane. eccons marks
         * a name as a precise fresh cons cell; it (and the struct field lanes
         * acois/acb carrying the per-field binding-times) MUST stay STATIC. THE
         * CRUX: if classifying a cell precise-vs-summary needed a runtime value,
         * eccons would go D -> poison cnode -> wall. It stays S. */
        BT eccons=bta_of_var(bta,"main","eccons");
        bool struct_lanes_static = isst==BT_S && sdcl==BT_S && alen==BT_S
                                   && acb==BT_S && acois==BT_S && astc==BT_S
                                   && eccons==BT_S;
        if(getenv("PROBE_ST"))
          printf("    [isst]=%s [sdcl]=%s [alen]=%s [acb]=%s [acois]=%s [astc]=%s [eccons]=%s\n",
                 isst==BT_S?"S":"D", sdcl==BT_S?"S":"D", alen==BT_S?"S":"D",
                 acb==BT_S?"S":"D", acois==BT_S?"S":"D", astc==BT_S?"S":"D",
                 eccons==BT_S?"S":"D");
        /* RUNG 3 — MULTI-TARGET POINTER-SET LANES. The crux of this rung: the
         * points-to SET is a STATIC compile-time property (from program structure),
         * carried on dedicated value/env/save lanes that MUST stay STATIC. If any
         * poisons to D, the multi-target representation would force cnode dynamic
         * (the exact poisoning chain rung 3 is built to test). vmt/vmc/vmtl/vmtr
         * (value stack), emt/emc/emtl/emtr (env), smt/smc/sml/smr (SETP save),
         * ifpt/iflt (IF fusion scratch). */
        BT vmt=bta_of_var(bta,"main","vmt"), vmc=bta_of_var(bta,"main","vmc");
        BT vmtl=bta_of_var(bta,"main","vmtl"), vmtr=bta_of_var(bta,"main","vmtr");
        BT emt=bta_of_var(bta,"main","emt"), emc=bta_of_var(bta,"main","emc");
        BT emtl=bta_of_var(bta,"main","emtl"), emtr=bta_of_var(bta,"main","emtr");
        BT smt=bta_of_var(bta,"main","smt"), smc=bta_of_var(bta,"main","smc");
        BT sml=bta_of_var(bta,"main","sml"), smr=bta_of_var(bta,"main","smr");
        BT ifpt=bta_of_var(bta,"main","ifpt"), iflt=bta_of_var(bta,"main","iflt");
        /* THE STATIC INVARIANT (the points-to SET): the multi-target FLAGS
         * (vmt/emt/smt/ifpt) and the target LOC-IDs (vmtl/vmtr/emtl/emtr/sml/smr/
         * iflt) — the loc-ids INDEX the env arrays (eis[lid]/eoff[lid]) so they
         * MUST be static, exactly as cnode-staticness demands. They ARE static.
         *
         * vmc/emc/smc (the SELECTION cond residual OFFSET) are DELIBERATELY on the
         * DYNAMIC-tainted lane and are NOT required static: they are residual
         * offsets that flow ONLY into `out` (never an (if vmc ...) control
         * decision), exactly like the IF handler's own `coff`/`eoff`/`toff`. This
         * is the rung-3 crux made concrete: the points-to SET is STATIC; the
         * SELECTION (which target) is DYNAMIC and RESIDUALIZES. A weak update's
         * decision (cardinality, set membership) is on the STATIC flags/loc-ids;
         * the selection never reaches cnode. */
        bool mt_lanes_static = vmt==BT_S && vmtl==BT_S && vmtr==BT_S
                               && emt==BT_S && emtl==BT_S && emtr==BT_S
                               && smt==BT_S && sml==BT_S && smr==BT_S
                               && ifpt==BT_S && iflt==BT_S;
        (void)vmc; (void)emc; (void)smc;  /* selection offsets: dynamic by design */
        if(getenv("PROBE_MT"))
          printf("    [vmt]=%s [vmc]=%s [vmtl]=%s [vmtr]=%s [emt]=%s [emc]=%s "
                 "[smt]=%s [smc]=%s [ifpt]=%s [iflt]=%s\n",
                 vmt==BT_S?"S":"D", vmc==BT_S?"S":"D", vmtl==BT_S?"S":"D", vmtr==BT_S?"S":"D",
                 emt==BT_S?"S":"D", emc==BT_S?"S":"D", smt==BT_S?"S":"D", smc==BT_S?"S":"D",
                 ifpt==BT_S?"S":"D", iflt==BT_S?"S":"D");
        bool can = cong && cnode==BT_S && cst==BT_S && sp==BT_S
                   && ptr_lanes_static && struct_lanes_static && mt_lanes_static
                   && memo_static && tag==BT_S;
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
        printf("  %-13s %s    %s    %s   %s   %s   %s   %s   %s  %s  %s    %s   %s     %s   %d\n",
               c->name, cong?"y":"N",
               vptr==BT_S?"S":"D", vmt==BT_S?"S":"D", emt==BT_S?"S":"D", smt==BT_S?"S":"D",
               tag==BT_S?"S":"D",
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
    const char *path = argc>1?argv[1]:"mix_hp3.cm";
    char *t=slurp(path);
    bool a=gateMA(t);
    bool m=gateM3(t);
    free(t);
    printf("====================================================================\n");
    printf("CMsub SELF-APPLICABLE MIX WITH A HEAP (mix_hp3.cm — RUNG 3: k>=1 PRECISE CELLS):\n");
    printf("  A fresh let-local (cons a b) that does not escape into a loop/cdr-chain is a\n");
    printf("  PRECISE 2-field cell (like a struct): (car p)/(cdr p) FOLD a static field;\n");
    printf("  a cell that escapes (loop-built list, cdr-chain) stays a k=0 SUMMARY and\n");
    printf("  residualizes. The precise-vs-summary classification is STATIC program\n");
    printf("  structure -> cnode stays static -> the literal 3rd projection still lands.\n");
    printf("  GATE M-A (precise fold + summary residualize correct, == [[S]] AND == C-ref): %s\n", a?"PASS":"FAIL");
    printf("  GATE M-3 (LITERAL 3rd projection lands w/ precise/summary lane STATIC, cnode STATIC + cogen RUNNABLE): %s\n", m?"PASS":"FAIL");
    return (a&&m) ? 0 : 1;
}
