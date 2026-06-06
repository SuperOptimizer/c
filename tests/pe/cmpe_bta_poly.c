/* cmpe_bta_poly.c — the POLYVARIANT congruent binding-time analysis (route 2).
 *
 * A context = (func index, param-BT-pattern bitmask). The analysis discovers,
 * by a worklist starting from (main, entry-division-pattern), every context
 * reachable through calls: a call f a0.. in context X computes each arg BT under
 * X, forms the callee's param-BT-pattern from those arg BTs, and ensures the
 * context (f, that-pattern) exists (enqueue if new). Each context owns its own
 * node_bt / var_bt maps and runs the SAME monotone congruent S<D transfer as the
 * monovariant BTA (cmpe_bta.c) — so each context is independently congruent.
 *
 * This is strictly MORE PRECISE than monovariant: monovariant joins all call
 * patterns of a callee into one division; polyvariant keeps them apart. Where a
 * function is only ever called with one pattern (or is main), the polyvariant
 * result coincides exactly with the monovariant one — so it GENERALIZES it.
 *
 * Termination: 2^nparams patterns per function, finitely many functions => a
 * finite context set; the per-context fixpoint is monotone over the finite S<D
 * lattice. Both layers terminate.
 *
 * NOTE on scope (honest): polyvariance separates divisions BY FUNCTION PARAMETER
 * PATTERN. It does NOT split a single function body's internal program points by
 * an array-element binding-time. For an explicit-stack interpreter like mix_m —
 * essentially ONE `main` with all state in arrays — every function is reached
 * with exactly ONE pattern, so this polyvariant BTA discovers no extra contexts
 * inside main. See the report / cmpe_bta_poly_gate.c M-3P measurement.
 */
#include "cmpe_bta_poly.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static _Noreturn void pdie(const char *m){ fprintf(stderr,"cmpe: bta-poly error: %s\n",m); exit(6); }
static void *xp(size_t n){ void *p=malloc(n?n:1); if(!p) pdie("oom"); return p; }
static char *pdup(const char *s){ size_t n=strlen(s)+1; char *r=xp(n); memcpy(r,s,n); return r; }
static BT pjoin(BT a, BT b){ return (a==BT_D||b==BT_D)?BT_D:BT_S; }

/* ---- node-BT map (open-addressed, keyed by Expr*), one per context -------- */
typedef struct { const Expr *key; BT bt; } PNodeSlot;
typedef struct { PNodeSlot *s; size_t cap, n; } PNodeMap;
static void pnm_init(PNodeMap *m){ m->cap=256; m->n=0; m->s=xp(sizeof(PNodeSlot)*m->cap); memset(m->s,0,sizeof(PNodeSlot)*m->cap); }
static size_t pnm_hash(const Expr *e){ uintptr_t x=(uintptr_t)e; x^=x>>16; x*=0x9e3779b97f4a7c15ULL; return (size_t)(x>>17); }
static void pnm_grow(PNodeMap *m);
static BT *pnm_slot(PNodeMap *m, const Expr *e){
    if ((m->n+1)*4 >= m->cap*3) pnm_grow(m);
    size_t i=pnm_hash(e)&(m->cap-1);
    for(;;){
        if(m->s[i].key==e) return &m->s[i].bt;
        if(m->s[i].key==NULL){ m->s[i].key=e; m->s[i].bt=BT_S; m->n++; return &m->s[i].bt; }
        i=(i+1)&(m->cap-1);
    }
}
static void pnm_grow(PNodeMap *m){
    PNodeSlot *old=m->s; size_t oc=m->cap;
    m->cap*=2; m->n=0; m->s=xp(sizeof(PNodeSlot)*m->cap); memset(m->s,0,sizeof(PNodeSlot)*m->cap);
    for(size_t i=0;i<oc;i++) if(old[i].key){ BT *p=pnm_slot(m,old[i].key); *p=old[i].bt; }
    free(old);
}
static BT pnm_get(const PNodeMap *m, const Expr *e){
    size_t i=pnm_hash(e)&(m->cap-1);
    for(;;){
        if(m->s[i].key==e) return m->s[i].bt;
        if(m->s[i].key==NULL) return BT_S;
        i=(i+1)&(m->cap-1);
    }
}

/* ---- per-context var-BT map (keyed by name) ------------------------------- */
typedef struct { char *name; BT bt; } PVarEnt;
typedef struct { PVarEnt *v; int n, cap; } PVarMap;
static BT *pvm_slot(PVarMap *m, const char *name){
    for(int i=0;i<m->n;i++) if(strcmp(m->v[i].name,name)==0) return &m->v[i].bt;
    if(m->n==m->cap){ m->cap=m->cap?m->cap*2:8; m->v=realloc(m->v,sizeof(PVarEnt)*(size_t)m->cap); if(!m->v) pdie("oom"); }
    m->v[m->n].name=pdup(name); m->v[m->n].bt=BT_S; return &m->v[m->n++].bt;
}
static BT pvm_get(const PVarMap *m, const char *name){
    for(int i=0;i<m->n;i++) if(strcmp(m->v[i].name,name)==0) return m->v[i].bt;
    return BT_S;
}
static void pvm_free(PVarMap *m){ for(int i=0;i<m->n;i++) free(m->v[i].name); free(m->v); }

/* ---- a context: (func index, param-BT-pattern bitmask) -------------------- */
typedef struct {
    int       fi;          /* function index                                  */
    uint64_t  pattern;     /* bit i set => param i is D (else S)               */
    PNodeMap  nodes;
    PVarMap   vars;
} PCtx;

struct BTAP {
    Program *p;
    PCtx    *ctx; int nctx, ctxcap;
    bool     changed;
};

static int pfunc_index(Program *p, const char *name){
    for(int i=0;i<p->nfuncs;i++) if(strcmp(p->funcs[i]->name,name)==0) return i;
    return -1;
}

/* find/create the context (fi,pattern); returns its index, sets *isnew. */
static int ctx_intern(BTAP *b, int fi, uint64_t pattern, bool *isnew){
    for(int i=0;i<b->nctx;i++) if(b->ctx[i].fi==fi && b->ctx[i].pattern==pattern){ if(isnew)*isnew=false; return i; }
    if(b->nctx==b->ctxcap){ b->ctxcap=b->ctxcap?b->ctxcap*2:16; b->ctx=realloc(b->ctx,sizeof(PCtx)*(size_t)b->ctxcap); if(!b->ctx) pdie("oom"); }
    PCtx *c=&b->ctx[b->nctx]; memset(c,0,sizeof *c);
    c->fi=fi; c->pattern=pattern; pnm_init(&c->nodes);
    if(isnew)*isnew=true;
    return b->nctx++;
}

static BT raise_node(BTAP *b, int ci, const Expr *e, BT bt){
    BT *p=pnm_slot(&b->ctx[ci].nodes,e);
    BT nw=pjoin(*p,bt);
    if(nw!=*p){ *p=nw; b->changed=true; }
    return *p;
}
static void raise_var(BTAP *b, int ci, const char *name, BT bt){
    BT *p=pvm_slot(&b->ctx[ci].vars,name);
    BT nw=pjoin(*p,bt);
    if(nw!=*p){ *p=nw; b->changed=true; }
}

/* collect assigned vars (same over-approx scan as monovariant). */
static void pcollect_assigned(Expr *e, void (*cb)(void*,const char*), void *ctx){
    if(!e) return;
    if(e->kind==E_SET||e->kind==E_ASET||e->kind==E_SSET) cb(ctx,e->name);
    pcollect_assigned(e->a,cb,ctx); pcollect_assigned(e->b,cb,ctx); pcollect_assigned(e->c,cb,ctx);
    for(int i=0;i<e->nkids;i++) pcollect_assigned(e->kids[i],cb,ctx);
}
typedef struct { BTAP *b; int ci; } PAsg;
static void pforce_dyn(void *vctx, const char *name){ PAsg *a=vctx; raise_var(a->b,a->ci,name,BT_D); }

/* the per-context transfer (identical rules to cmpe_bta.c), with calls routed
 * to the callee CONTEXT determined by the arg BTs (polyvariance). */
static BT pbt_expr(BTAP *b, int ci, Expr *e){
    PCtx *c=&b->ctx[ci];
    switch(e->kind){
    case E_INT: return raise_node(b,ci,e,BT_S);
    case E_VAR: return raise_node(b,ci,e, pvm_get(&c->vars,e->name));
    case E_BINOP: { BT a=pbt_expr(b,ci,e->a), d=pbt_expr(b,ci,e->b); return raise_node(b,ci,e,pjoin(a,d)); }
    case E_IF: {
        BT cc=pbt_expr(b,ci,e->a);
        BT tb=pbt_expr(b,ci,e->b), eb=pbt_expr(b,ci,e->c);
        BT r=(cc==BT_D)?BT_D:pjoin(tb,eb);
        if(cc==BT_D){ PAsg ac={b,ci}; pcollect_assigned(e->b,pforce_dyn,&ac); pcollect_assigned(e->c,pforce_dyn,&ac); }
        return raise_node(b,ci,e,r);
    }
    case E_LET: { BT iv=pbt_expr(b,ci,e->a); raise_var(b,ci,e->name,iv); BT bb=pbt_expr(b,ci,e->b); return raise_node(b,ci,e,bb); }
    case E_DO: { BT last=BT_S; for(int i=0;i<e->nkids;i++) last=pbt_expr(b,ci,e->kids[i]); return raise_node(b,ci,e,last); }
    case E_WHILE: {
        BT cc=pbt_expr(b,ci,e->a); BT bb=pbt_expr(b,ci,e->b);
        if(cc==BT_D){ PAsg ac={b,ci}; pcollect_assigned(e->b,pforce_dyn,&ac); return raise_node(b,ci,e,BT_D); }
        return raise_node(b,ci,e,bb);
    }
    case E_SET: { BT v=pbt_expr(b,ci,e->a); raise_var(b,ci,e->name,v); return raise_node(b,ci,e,pjoin(v,pvm_get(&c->vars,e->name))); }
    case E_ANEW: { BT l=pbt_expr(b,ci,e->a), v=pbt_expr(b,ci,e->b); raise_var(b,ci,e->name,pjoin(l,v)); return raise_node(b,ci,e,BT_S); }
    case E_AREF: { BT idx=pbt_expr(b,ci,e->a); return raise_node(b,ci,e,pjoin(idx,pvm_get(&c->vars,e->name))); }
    case E_ASET: { BT idx=pbt_expr(b,ci,e->a), v=pbt_expr(b,ci,e->b); raise_var(b,ci,e->name,pjoin(idx,v)); return raise_node(b,ci,e,pjoin(pjoin(idx,v),pvm_get(&c->vars,e->name))); }
    case E_PRINT: { BT v=pbt_expr(b,ci,e->a); (void)v; return raise_node(b,ci,e,BT_D); }
    case E_ADDR: return raise_node(b,ci,e,BT_S);                         /* loc-id static */
    case E_DEREF: { BT p=pbt_expr(b,ci,e->a); return raise_node(b,ci,e,pjoin(p,BT_D)); }
    case E_SETP: { BT p=pbt_expr(b,ci,e->a), v=pbt_expr(b,ci,e->b); return raise_node(b,ci,e,pjoin(pjoin(p,v),BT_D)); }
    /* STRUCTS: static field literal (no index child). Sound + total; never on the self-app path. */
    case E_SNEW: { BT v=pbt_expr(b,ci,e->a); raise_var(b,ci,e->name,v); return raise_node(b,ci,e,BT_S); }
    case E_SGET: return raise_node(b,ci,e,pvm_get(&c->vars,e->name));
    case E_SSET: { BT v=pbt_expr(b,ci,e->a); raise_var(b,ci,e->name,v); return raise_node(b,ci,e,pjoin(v,pvm_get(&c->vars,e->name))); }
    /* HEAP: k=0 summary => every heap access is BT_D (contents always dynamic). */
    case E_CONS: { BT a=pbt_expr(b,ci,e->a), d=pbt_expr(b,ci,e->b); (void)a;(void)d; return raise_node(b,ci,e,BT_D); }
    case E_CAR: case E_CDR: { BT p=pbt_expr(b,ci,e->a); (void)p; return raise_node(b,ci,e,BT_D); }
    case E_SETCAR: case E_SETCDR: { BT p=pbt_expr(b,ci,e->a), v=pbt_expr(b,ci,e->b); (void)p;(void)v; return raise_node(b,ci,e,BT_D); }
    case E_CALL: {
        int cf=pfunc_index(b->p,e->name);
        if(cf<0) pdie("call of unknown function");
        Func *cfn=b->p->funcs[cf];
        if(cfn->nparams!=e->nkids) pdie("call arity");
        if(cfn->nparams>63) pdie("too many params for pattern bitmask");
        /* arg BTs under THIS context => callee pattern */
        uint64_t pat=0; BT argbt[64];
        for(int i=0;i<e->nkids;i++){ BT ab=pbt_expr(b,ci,e->kids[i]); argbt[i]=ab; if(ab==BT_D) pat|=(uint64_t)1<<i; }
        bool isnew=false;
        int cc=ctx_intern(b,cf,pat,&isnew);
        if(isnew){ b->changed=true;
            /* seed callee params from the pattern */
            for(int i=0;i<cfn->nparams;i++) raise_var(b,cc,cfn->params[i], (pat>>i)&1?BT_D:BT_S);
        }
        /* result BT = callee body BT in that context (optimistic S until analyzed) */
        BT rb=pnm_get(&b->ctx[cc].nodes, cfn->body);
        return raise_node(b,ci,e,rb);
    }
    }
    pdie("bad expr kind");
}

/* seed a context's params into its var map from its pattern. */
static void seed_ctx(BTAP *b, int ci){
    PCtx *c=&b->ctx[ci]; Func *f=b->p->funcs[c->fi];
    for(int pi=0;pi<f->nparams;pi++) raise_var(b,ci,f->params[pi], (c->pattern>>pi)&1?BT_D:BT_S);
}

BTAP *btap_run(Program *p, const BTDivision *div){
    BTAP *b=xp(sizeof *b); memset(b,0,sizeof *b);
    b->p=p;
    int mi=pfunc_index(p,"main");
    if(mi<0) pdie("no main");
    Func *mf=p->funcs[mi];
    if(mf->nparams>63) pdie("too many main params");
    uint64_t mpat=0;
    for(int j=0;j<mf->nparams;j++){
        bool is_static=false;
        for(int k=0;k<div->nstatic;k++) if(strcmp(div->static_params[k],mf->params[j])==0){ is_static=true; break; }
        if(!is_static) mpat|=(uint64_t)1<<j;
    }
    ctx_intern(b,mi,mpat,NULL);   /* context 0 = (main, entry pattern) */

    /* monotone fixpoint over ALL discovered contexts; the call transfer interns
     * new contexts as it goes (setting changed), so the loop reruns until the
     * context set AND every per-context division are stable. */
    int guard=0;
    do{
        b->changed=false;
        int n=b->nctx;     /* snapshot: new contexts get visited next round */
        for(int ci=0; ci<n; ci++){
            seed_ctx(b,ci);
            pbt_expr(b,ci,b->p->funcs[b->ctx[ci].fi]->body);
        }
        if(++guard>1000000) pdie("poly-BTA did not converge (bug)");
    }while(b->changed);
    return b;
}

int btap_ncontexts(const BTAP *b){ return b->nctx; }
int btap_npatterns(const BTAP *b, const char *fname){
    int fi=pfunc_index(b->p,fname); int n=0;
    for(int i=0;i<b->nctx;i++) if(b->ctx[i].fi==fi) n++;
    return n;
}
BT btap_of_expr_ctx(const BTAP *b, int ctx, const Expr *e){ return pnm_get(&b->ctx[ctx].nodes,e); }
BT btap_of_var_ctx(const BTAP *b, int ctx, const char *fname, const char *var){
    (void)fname; return pvm_get(&b->ctx[ctx].vars,var);
}
static int unique_ctx(const BTAP *b, const char *fname){
    int fi=pfunc_index(b->p,fname); int found=-1;
    for(int i=0;i<b->nctx;i++) if(b->ctx[i].fi==fi){ if(found>=0) return -2; found=i; }
    return found;
}
BT btap_of_var(const BTAP *b, const char *fname, const char *var){
    int ci=unique_ctx(b,fname);
    if(ci==-2) pdie("btap_of_var on a multi-pattern function (use _ctx)");
    if(ci<0) return BT_S;   /* unreached function */
    return pvm_get(&b->ctx[ci].vars,var);
}
BT btap_of_param(const BTAP *b, const char *fname, int i){
    int ci=unique_ctx(b,fname);
    if(ci==-2) pdie("btap_of_param on a multi-pattern function (use _ctx)");
    if(ci<0) return BT_S;
    return (b->ctx[ci].pattern>>i)&1?BT_D:BT_S;
}

/* per-context congruence check (re-derive + assert, same invariants as mono). */
static bool pfail(const char *what,int*n){ (*n)++; if(*n<=8) fprintf(stderr,"  [poly-BTA non-congruent] %s\n",what); return false; }
static void pcheck(const BTAP *b, int ci, Expr *e, int *nbad){
    PCtx *c=&b->ctx[ci];
    BT here=pnm_get(&c->nodes,e);
    switch(e->kind){
    case E_INT: if(here!=BT_S) pfail("INT tagged D",nbad); break;
    case E_VAR: if(here!=pvm_get(&c->vars,e->name)) pfail("VAR BT != var division",nbad); break;
    case E_BINOP: { BT a=pnm_get(&c->nodes,e->a), d=pnm_get(&c->nodes,e->b);
        if(here!=pjoin(a,d)) pfail("BINOP BT != join",nbad);
        if(here==BT_S&&(a==BT_D||d==BT_D)) pfail("S BINOP with D operand",nbad); break; }
    case E_IF: { BT cc=pnm_get(&c->nodes,e->a), tb=pnm_get(&c->nodes,e->b), eb=pnm_get(&c->nodes,e->c);
        BT want=(cc==BT_D)?BT_D:pjoin(tb,eb);
        if(here!=want) pfail("IF BT inconsistent",nbad);
        if(here==BT_S&&cc==BT_D) pfail("S IF with D cond",nbad); break; }
    case E_LET: { BT iv=pnm_get(&c->nodes,e->a);
        if(pvm_get(&c->vars,e->name)<iv) pfail("LET var BT < init",nbad);
        if(here!=pnm_get(&c->nodes,e->b)) pfail("LET BT != body",nbad); break; }
    case E_SET: { BT v=pnm_get(&c->nodes,e->a);
        if(pvm_get(&c->vars,e->name)<v) pfail("SET var BT < value",nbad); break; }
    case E_WHILE: { BT cc=pnm_get(&c->nodes,e->a); if(cc==BT_D&&here!=BT_D) pfail("D-cond WHILE not D",nbad); break; }
    case E_PRINT: if(here!=BT_D) pfail("PRINT not D",nbad); break;
    case E_AREF: { BT idx=pnm_get(&c->nodes,e->a);
        if(here==BT_S&&idx==BT_D) pfail("S AREF D index",nbad);
        if(here==BT_S&&pvm_get(&c->vars,e->name)==BT_D) pfail("S AREF D array",nbad); break; }
    default: break;
    }
    if(e->a) pcheck(b,ci,e->a,nbad);
    if(e->b) pcheck(b,ci,e->b,nbad);
    if(e->c) pcheck(b,ci,e->c,nbad);
    for(int i=0;i<e->nkids;i++) pcheck(b,ci,e->kids[i],nbad);
}
bool btap_check_congruent(const BTAP *b, Program *p){
    int nbad=0;
    for(int ci=0;ci<b->nctx;ci++) pcheck(b,ci,p->funcs[b->ctx[ci].fi]->body,&nbad);
    if(nbad) fprintf(stderr,"  [poly-BTA] %d congruence violation(s)\n",nbad);
    return nbad==0;
}

void btap_free(BTAP *b){
    if(!b) return;
    for(int i=0;i<b->nctx;i++){ free(b->ctx[i].nodes.s); pvm_free(&b->ctx[i].vars); }
    free(b->ctx); free(b);
}
