/* cmpe_bta.c — the offline congruent binding-time analysis (PE2).
 *
 * ALGORITHM (monotone fixpoint over the 2-point lattice S < D):
 *
 *   unknowns:
 *     - param_bt[f][i]   : binding time of function f's param i (monovariant:
 *                          S iff EVERY call passes an S arg for slot i)
 *     - var_bt[f][name]  : binding time of a let/anew/param variable in f
 *     - node_bt[e]       : binding time of expression node e
 *
 *   transfer (the CONGRUENCE constraints), all monotone (only raise S->D):
 *     INT            -> S
 *     VAR x          -> var_bt(x)
 *     BINOP a b      -> join(bt a, bt b)            (S iff both S)
 *     IF c t e       -> if bt(c)=D then D else join(bt t, bt e)
 *     LET (x=i) b    -> node = bt(b); var_bt(x) >= bt(i)   (and see assigns)
 *     SET x v        -> var_bt(x) >= bt(v); node = bt(v)
 *     ASET A i v     -> var_bt(A) >= join(bt i, bt v); node = that
 *     AREF A i       -> join(var_bt A, bt i)
 *     ANEW A l v     -> var_bt(A) >= join(bt l, bt v); node = S
 *     WHILE c b      -> if bt(c)=D: node=D and EVERY var the body assigns
 *                       becomes D (loop-carried across an unknown trip count);
 *                       else node = bt(b)
 *     DO ...         -> bt(last)
 *     PRINT v        -> D  (observable effect: always residualized)  ; >= bt v
 *     CALL f args    -> var-divisions of f's params get join'd with arg BTs;
 *                       node = bt(return-of-f under its division), but a call
 *                       whose body is dynamic (or args force params D) is D.
 *
 *   CONGRUENCE: a var depending on a dynamic value is dynamic — captured by the
 *   ">=" raises above (var_bt(x) >= bt(its init / every assigned value)). A node
 *   depending on a dynamic value is dynamic — captured by the join's. Monotone
 *   (values only go S->D) over a finite lattice => converges.
 *
 * PRINT is forced D so the residual preserves the observable trace at run time
 * (matching the reference interpreter + the online mix, which also residualizes
 * print). The static value, if any, is still emitted under the print.
 */
#include "cmpe_bta.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static _Noreturn void bta_die(const char *m){ fprintf(stderr,"cmpe: bta error: %s\n",m); exit(6); }
static void *xb(size_t n){ void *p=malloc(n?n:1); if(!p) bta_die("oom"); return p; }
static char *bdup(const char *s){ size_t n=strlen(s)+1; char *r=xb(n); memcpy(r,s,n); return r; }

static BT join(BT a, BT b){ return (a==BT_D||b==BT_D)?BT_D:BT_S; }

/* ---- node-BT map: open-addressed hash keyed by Expr* identity ----------- */
typedef struct { const Expr *key; BT bt; } NodeSlot;
typedef struct { NodeSlot *s; size_t cap, n; } NodeMap;

static void nm_init(NodeMap *m){ m->cap=1024; m->n=0; m->s=xb(sizeof(NodeSlot)*m->cap); memset(m->s,0,sizeof(NodeSlot)*m->cap); }
static size_t nm_hash(const Expr *e){ uintptr_t x=(uintptr_t)e; x^=x>>16; x*=0x9e3779b97f4a7c15ULL; return (size_t)(x>>17); }
static void nm_grow(NodeMap *m);
static BT *nm_slot(NodeMap *m, const Expr *e){
    if ((m->n+1)*4 >= m->cap*3) nm_grow(m);
    size_t i=nm_hash(e)&(m->cap-1);
    for(;;){
        if(m->s[i].key==e) return &m->s[i].bt;
        if(m->s[i].key==NULL){ m->s[i].key=e; m->s[i].bt=BT_S; m->n++; return &m->s[i].bt; }
        i=(i+1)&(m->cap-1);
    }
}
static void nm_grow(NodeMap *m){
    NodeSlot *old=m->s; size_t oc=m->cap;
    m->cap*=2; m->n=0; m->s=xb(sizeof(NodeSlot)*m->cap); memset(m->s,0,sizeof(NodeSlot)*m->cap);
    for(size_t i=0;i<oc;i++) if(old[i].key){ BT *p=nm_slot(m,old[i].key); *p=old[i].bt; }
    free(old);
}
static BT nm_get(const NodeMap *m, const Expr *e){
    size_t i=nm_hash(e)&(m->cap-1);
    for(;;){
        if(m->s[i].key==e) return m->s[i].bt;
        if(m->s[i].key==NULL) return BT_S;   /* unseen => optimistic S */
        i=(i+1)&(m->cap-1);
    }
}

/* ---- per-function variable BT map (keyed by name, scoped lexically) ------
 * For the monovariant fixpoint we keep ONE BT per (function, variable name).
 * Shadowing: CMsub lets can shadow; we conservatively merge by name within a
 * function (over-approximation => only ever raises to D => sound). Distinct
 * functions have distinct maps so same-named vars don't alias across funcs. */
typedef struct { char *name; BT bt; } VarEnt;
typedef struct { VarEnt *v; int n, cap; } VarMap;

static BT *vm_slot(VarMap *m, const char *name){
    for(int i=0;i<m->n;i++) if(strcmp(m->v[i].name,name)==0) return &m->v[i].bt;
    if(m->n==m->cap){ m->cap=m->cap?m->cap*2:8; m->v=realloc(m->v,sizeof(VarEnt)*(size_t)m->cap); if(!m->v) bta_die("oom"); }
    m->v[m->n].name=bdup(name); m->v[m->n].bt=BT_S; return &m->v[m->n++].bt;
}
static BT vm_get(const VarMap *m, const char *name){
    for(int i=0;i<m->n;i++) if(strcmp(m->v[i].name,name)==0) return m->v[i].bt;
    return BT_S;
}
static void vm_free(VarMap *m){ for(int i=0;i<m->n;i++) free(m->v[i].name); free(m->v); }

/* ---- the BTA state ------------------------------------------------------ */
struct BTA {
    Program *p;
    NodeMap  nodes;            /* node_bt                                     */
    VarMap  *vars;             /* per-function var_bt (vars[fi])              */
    BT     **param_bt;         /* param_bt[fi][pi]                            */
    int      nfuncs;
    bool     changed;          /* set when any raise S->D happens this pass   */
};

static int func_index(Program *p, const char *name){
    for(int i=0;i<p->nfuncs;i++) if(strcmp(p->funcs[i]->name,name)==0) return i;
    return -1;
}

/* raise a node's BT to `bt`; record change. returns the (possibly raised) BT. */
static BT raise_node(BTA *b, const Expr *e, BT bt){
    BT *p=nm_slot(&b->nodes,e);
    BT nw=join(*p,bt);
    if(nw!=*p){ *p=nw; b->changed=true; }
    return *p;
}
static void raise_var(BTA *b, int fi, const char *name, BT bt){
    BT *p=vm_slot(&b->vars[fi],name);
    BT nw=join(*p,bt);
    if(nw!=*p){ *p=nw; b->changed=true; }
}
static void raise_param(BTA *b, int fi, int pi, BT bt){
    BT nw=join(b->param_bt[fi][pi],bt);
    if(nw!=b->param_bt[fi][pi]){ b->param_bt[fi][pi]=nw; b->changed=true; }
}

/* collect every variable assigned (set/aset) inside `e` (over-approx; we do not
 * stop at shadows — making more vars D is always sound). */
static void collect_assigned(Expr *e, void (*cb)(void*,const char*), void *ctx){
    if(!e) return;
    if(e->kind==E_SET||e->kind==E_ASET||e->kind==E_SSET) cb(ctx,e->name);
    collect_assigned(e->a,cb,ctx); collect_assigned(e->b,cb,ctx); collect_assigned(e->c,cb,ctx);
    for(int i=0;i<e->nkids;i++) collect_assigned(e->kids[i],cb,ctx);
}
typedef struct { BTA *b; int fi; } AsgCtx;
static void force_dyn_cb(void *vctx, const char *name){
    AsgCtx *a=vctx; raise_var(a->b, a->fi, name, BT_D);
}

/* ---- the transfer function: compute & store node BT, propagate to vars/params.
 * Returns the BT of node `e`. Monotone (only raises). `dyn_ctx` true means we
 * are under a dynamic control context (a residualized loop body): any var
 * ASSIGNED here is loop-carried over an unknown trip count and must be D. */
static BT bt_expr(BTA *b, int fi, Expr *e){
    switch(e->kind){
    case E_INT: return raise_node(b,e,BT_S);
    case E_VAR: return raise_node(b,e, vm_get(&b->vars[fi], e->name));
    case E_BINOP: {
        BT a=bt_expr(b,fi,e->a), c=bt_expr(b,fi,e->b);
        return raise_node(b,e, join(a,c));
    }
    case E_IF: {
        BT cc=bt_expr(b,fi,e->a);
        BT tb=bt_expr(b,fi,e->b), eb=bt_expr(b,fi,e->c);
        /* D cond => the whole if is residualized => D. Else join of branches. */
        BT r = (cc==BT_D)? BT_D : join(tb,eb);
        if(cc==BT_D){
            /* SOUNDNESS (congruence): with a dynamic cond, the residual executes
             * exactly ONE branch at run time but the specializer cannot know
             * which. So any var ASSIGNED in either branch is not statically known
             * after the if and must be D — exactly as for a dynamic-trip WHILE.
             * Without this, mix_offline keeps the pre-if static value of a var the
             * residual mutates conditionally and miscompiles (verified). Only
             * raises S->D => still monotone/sound. */
            AsgCtx ac={b,fi};
            collect_assigned(e->b, force_dyn_cb, &ac);
            collect_assigned(e->c, force_dyn_cb, &ac);
        }
        return raise_node(b,e,r);
    }
    case E_LET: {
        BT iv=bt_expr(b,fi,e->a);
        raise_var(b,fi,e->name,iv);                 /* var_bt(x) >= bt(init)  */
        BT bb=bt_expr(b,fi,e->b);
        return raise_node(b,e,bb);
    }
    case E_DO: {
        BT last=BT_S;
        for(int i=0;i<e->nkids;i++) last=bt_expr(b,fi,e->kids[i]);
        return raise_node(b,e,last);
    }
    case E_WHILE: {
        BT cc=bt_expr(b,fi,e->a);
        BT bb=bt_expr(b,fi,e->b);
        if(cc==BT_D){
            /* dynamic trip count: residualize the loop and force every body-
             * assigned var D (loop-carried across unknown iterations). */
            AsgCtx ac={b,fi}; collect_assigned(e->b, force_dyn_cb, &ac);
            return raise_node(b,e,BT_D);
        }
        return raise_node(b,e,bb);
    }
    case E_SET: {
        BT v=bt_expr(b,fi,e->a);
        raise_var(b,fi,e->name,v);                  /* var_bt(x) >= bt(value) */
        /* node BT = the (possibly now-D) var BT: a set to a D var residualizes */
        return raise_node(b,e, join(v, vm_get(&b->vars[fi],e->name)));
    }
    case E_ANEW: {
        BT l=bt_expr(b,fi,e->a), v=bt_expr(b,fi,e->b);
        raise_var(b,fi,e->name, join(l,v));         /* array elems static iff both S */
        return raise_node(b,e,BT_S);                /* anew itself is a (static) decl */
    }
    case E_AREF: {
        BT idx=bt_expr(b,fi,e->a);
        return raise_node(b,e, join(idx, vm_get(&b->vars[fi],e->name)));
    }
    case E_ASET: {
        BT idx=bt_expr(b,fi,e->a), v=bt_expr(b,fi,e->b);
        raise_var(b,fi,e->name, join(idx,v));       /* a D index/value makes the array D */
        return raise_node(b,e, join(join(idx,v), vm_get(&b->vars[fi],e->name)));
    }
    case E_PRINT: {
        BT v=bt_expr(b,fi,e->a);
        (void)v;
        return raise_node(b,e,BT_D);                /* observable: always residual */
    }
    /* ---- POINTERS (rung 1) ---- (addr x): the loc-id is a STATIC compile-time
     * name -> S. (deref p): conservatively join the pointer BT with D (the
     * pointee may be dynamic; this monovariant name-only BTA does not track the
     * points-to target). NOTE: mix_p.cm itself uses NO addr/deref (the subject's
     * pointers live in the encoded `prog`), so these arms are never exercised on
     * the self-application path — kept sound + total for completeness. */
    case E_ADDR: return raise_node(b,e,BT_S);
    case E_DEREF: {
        BT p=bt_expr(b,fi,e->a);
        return raise_node(b,e, join(p, BT_D));
    }
    case E_SETP: {
        /* (setp p e): a store through a pointer. Conservatively dynamic (the
         * pointee contents become a runtime value). Walk both children. Never
         * exercised on the self-application path (mix_p uses no setp). */
        BT p=bt_expr(b,fi,e->a);
        BT v=bt_expr(b,fi,e->b);
        return raise_node(b,e, join(join(p,v), BT_D));
    }
    /* ---- STRUCTS ---- a struct field uses an ALWAYS-STATIC field literal, so
     * there is no index child to analyze (unlike arrays). Sound + total; never
     * exercised on the self-application path (mix_st.cm walks struct tags via
     * arrays — its OWN source has no snew/sget/sset). */
    case E_SNEW: {
        BT v=bt_expr(b,fi,e->a);
        raise_var(b,fi,e->name, v);                 /* fields static iff init S */
        return raise_node(b,e,BT_S);                /* snew itself is a (static) decl */
    }
    case E_SGET:
        return raise_node(b,e, vm_get(&b->vars[fi],e->name));
    case E_SSET: {
        BT v=bt_expr(b,fi,e->a);
        raise_var(b,fi,e->name, v);                 /* a D value makes that field D */
        return raise_node(b,e, join(v, vm_get(&b->vars[fi],e->name)));
    }
    /* ---- HEAP (the wall): k=0 allocation-site summary. A summary node's
     * contents are always DYNAMIC, so every heap access is BT_D: cons makes a
     * summary pointer (D), car/cdr read summary contents (D), setcar/setcdr
     * weak-update (D). We still visit the children so their own vars get the
     * right BT. This keeps the heap OUT of the static division entirely — the
     * sound base model: no heap value ever flows static. */
    case E_CONS: {
        BT a=bt_expr(b,fi,e->a), d=bt_expr(b,fi,e->b);
        (void)a; (void)d;
        return raise_node(b,e,BT_D);
    }
    case E_CAR: case E_CDR: {
        BT p=bt_expr(b,fi,e->a); (void)p;
        return raise_node(b,e,BT_D);
    }
    case E_SETCAR: case E_SETCDR: {
        BT p=bt_expr(b,fi,e->a), v=bt_expr(b,fi,e->b);
        (void)p; (void)v;
        return raise_node(b,e,BT_D);
    }
    case E_CALL: {
        int ci=func_index(b->p,e->name);
        if(ci<0) bta_die("call of unknown function");
        Func *cf=b->p->funcs[ci];
        if(cf->nparams!=e->nkids) bta_die("call arity");
        /* propagate each arg's BT into the callee's param division (monovariant
         * join: param S iff EVERY call passes S). */
        for(int i=0;i<e->nkids;i++){
            BT ab=bt_expr(b,fi,e->kids[i]);
            raise_param(b,ci,i,ab);
        }
        /* the call's result BT = the callee body's BT under its current division.
         * We read it from the callee's body node BT (computed when we visit cf).
         * Optimistically S until the callee is analyzed; the global fixpoint
         * re-runs every function until stable, so this converges. */
        BT rb=nm_get(&b->nodes, cf->body);
        return raise_node(b,e,rb);
    }
    }
    bta_die("bad expr kind");
}

/* seed each function's params into its var map from the param division */
static void seed_vars(BTA *b){
    for(int fi=0;fi<b->nfuncs;fi++){
        Func *f=b->p->funcs[fi];
        for(int pi=0;pi<f->nparams;pi++)
            raise_var(b,fi,f->params[pi], b->param_bt[fi][pi]);
    }
}

BTA *bta_run(Program *p, const BTDivision *div){
    BTA *b=xb(sizeof *b);
    memset(b,0,sizeof *b);
    b->p=p; b->nfuncs=p->nfuncs;
    nm_init(&b->nodes);
    b->vars=xb(sizeof(VarMap)*(size_t)p->nfuncs);
    memset(b->vars,0,sizeof(VarMap)*(size_t)p->nfuncs);
    b->param_bt=xb(sizeof(BT*)*(size_t)p->nfuncs);
    for(int i=0;i<p->nfuncs;i++){
        Func *f=p->funcs[i];
        b->param_bt[i]=xb(sizeof(BT)*(size_t)(f->nparams?f->nparams:1));
        for(int j=0;j<f->nparams;j++) b->param_bt[i][j]=BT_S;  /* optimistic */
    }

    /* apply the entry division: main's listed params S, the rest D. */
    int mi=func_index(p,"main");
    if(mi<0) bta_die("no main");
    Func *mf=p->funcs[mi];
    for(int j=0;j<mf->nparams;j++){
        bool is_static=false;
        for(int k=0;k<div->nstatic;k++)
            if(strcmp(div->static_params[k], mf->params[j])==0){ is_static=true; break; }
        b->param_bt[mi][j]= is_static? BT_S : BT_D;
    }

    /* monotone fixpoint: iterate transfer over every function body, re-seeding
     * params into var maps each pass, until no node/var/param raises. main's
     * param division is PINNED (we re-apply the D's each pass so a call to main,
     * if any, cannot relax it — though main is the entry and normally uncalled).*/
    int guard=0;
    do{
        b->changed=false;
        seed_vars(b);
        /* re-pin main's dynamic params (seed_vars only raises, so this is a
         * no-op unless something tried to lower — it can't — but kept explicit).*/
        for(int j=0;j<mf->nparams;j++)
            if(b->param_bt[mi][j]==BT_D) raise_var(b,mi,mf->params[j],BT_D);
        for(int fi=0;fi<b->nfuncs;fi++)
            bt_expr(b,fi,b->p->funcs[fi]->body);
        if(++guard>100000) bta_die("BTA did not converge (bug: non-monotone)");
    }while(b->changed);

    return b;
}

BT bta_of_expr(const BTA *b, const Expr *e){ return nm_get(&b->nodes,e); }
BT bta_of_param(const BTA *b, const char *fname, int i){
    int fi=func_index(b->p,fname);
    if(fi<0) bta_die("bta_of_param: unknown function");
    return b->param_bt[fi][i];
}
BT bta_of_var(const BTA *b, const char *fname, const char *var){
    int fi=func_index(b->p,fname);
    if(fi<0) bta_die("bta_of_var: unknown function");
    return vm_get(&b->vars[fi], var);
}

/* ---- CONGRUENCE CHECKER -------------------------------------------------
 * Re-derive each node's BT from its children's stored BTs and assert it equals
 * the stored BT (the fixpoint should make every constraint an equality). The
 * key congruence invariant: no S node has a D dependency. We check, per node:
 *   - S binop  => both operands S
 *   - S if     => cond S and (result join of branch BTs is consistent)
 *   - S var    => the var's BT is S
 *   - print    => D
 *   - the node BT equals the recomputed transfer value (modulo call's callee). */
static bool fail(const char *what, int *nbad){ (*nbad)++; if(*nbad<=8) fprintf(stderr,"  [BTA non-congruent] %s\n",what); return false; }

static void check_expr(const BTA *b, int fi, Expr *e, int *nbad){
    BT here=nm_get(&b->nodes,e);
    switch(e->kind){
    case E_INT:
        if(here!=BT_S) fail("INT tagged D",nbad);
        break;
    case E_VAR:
        if(here!=vm_get(&b->vars[fi],e->name)) fail("VAR BT != var division",nbad);
        break;
    case E_BINOP: {
        BT a=nm_get(&b->nodes,e->a), c=nm_get(&b->nodes,e->b);
        if(here!=join(a,c)) fail("BINOP BT != join(operands)",nbad);
        if(here==BT_S && (a==BT_D||c==BT_D)) fail("S BINOP with D operand (CONGRUENCE VIOLATION)",nbad);
        break;
    }
    case E_IF: {
        BT cc=nm_get(&b->nodes,e->a), tb=nm_get(&b->nodes,e->b), eb=nm_get(&b->nodes,e->c);
        BT want=(cc==BT_D)?BT_D:join(tb,eb);
        if(here!=want) fail("IF BT inconsistent",nbad);
        if(here==BT_S && cc==BT_D) fail("S IF with D cond (CONGRUENCE VIOLATION)",nbad);
        break;
    }
    case E_LET: {
        BT iv=nm_get(&b->nodes,e->a);
        if(vm_get(&b->vars[fi],e->name) < iv) fail("LET var BT < init BT (CONGRUENCE)",nbad);
        if(here!=nm_get(&b->nodes,e->b)) fail("LET BT != body BT",nbad);
        break;
    }
    case E_SET: {
        BT v=nm_get(&b->nodes,e->a);
        if(vm_get(&b->vars[fi],e->name) < v) fail("SET var BT < value BT (CONGRUENCE)",nbad);
        break;
    }
    case E_WHILE: {
        BT cc=nm_get(&b->nodes,e->a);
        if(cc==BT_D && here!=BT_D) fail("D-cond WHILE not D",nbad);
        break;
    }
    case E_PRINT:
        if(here!=BT_D) fail("PRINT not D",nbad);
        break;
    case E_AREF: {
        BT idx=nm_get(&b->nodes,e->a);
        if(here==BT_S && idx==BT_D) fail("S AREF with D index (CONGRUENCE)",nbad);
        if(here==BT_S && vm_get(&b->vars[fi],e->name)==BT_D) fail("S AREF of D array (CONGRUENCE)",nbad);
        break;
    }
    /* HEAP: a k=0 summary node is ALWAYS dynamic — every heap access must be D.
     * A static heap node would be a soundness bug (the summary value is unknown). */
    case E_CONS: case E_CAR: case E_CDR: case E_SETCAR: case E_SETCDR:
        if(here!=BT_D) fail("HEAP node tagged S (summary must be D)",nbad);
        break;
    default: break;
    }
    /* recurse */
    if(e->a) check_expr(b,fi,e->a,nbad);
    if(e->b) check_expr(b,fi,e->b,nbad);
    if(e->c) check_expr(b,fi,e->c,nbad);
    for(int i=0;i<e->nkids;i++) check_expr(b,fi,e->kids[i],nbad);
}

bool bta_check_congruent(const BTA *b, Program *p){
    int nbad=0;
    for(int fi=0;fi<p->nfuncs;fi++)
        check_expr(b,fi,p->funcs[fi]->body,&nbad);
    if(nbad) fprintf(stderr,"  [BTA] %d congruence violation(s)\n",nbad);
    return nbad==0;
}

/* ---- annotated printer (S/D per node) ----------------------------------- */
typedef struct { char *buf; size_t len,cap; } Ab;
static void ab_putc(Ab *s,char c){ if(s->len+1>=s->cap){ s->cap=s->cap?s->cap*2:256; s->buf=realloc(s->buf,s->cap); if(!s->buf) bta_die("oom"); } s->buf[s->len++]=c; s->buf[s->len]='\0'; }
static void ab_puts(Ab *s,const char *t){ for(;*t;t++) ab_putc(s,*t); }
static void ab_putl(Ab *s,int64_t v){ char t[32]; snprintf(t,sizeof t,"%lld",(long long)v); ab_puts(s,t); }
static const char *ops(BinOp op){ static const char *t[]={"+","-","*","/","%","<","<=",">",">=","==","!=","&","|"}; return t[op]; }

static void ann_expr(const BTA *b, Ab *s, Expr *e){
    char tag = nm_get(&b->nodes,e)==BT_D?'D':'S';
    ab_putc(s,'<'); ab_putc(s,tag); ab_putc(s,'>');
    switch(e->kind){
    case E_INT: ab_putl(s,e->ival); break;
    case E_VAR: ab_puts(s,e->name); break;
    case E_BINOP: ab_putc(s,'('); ab_puts(s,ops(e->bop)); ab_putc(s,' '); ann_expr(b,s,e->a); ab_putc(s,' '); ann_expr(b,s,e->b); ab_putc(s,')'); break;
    case E_IF: ab_puts(s,"(if "); ann_expr(b,s,e->a); ab_putc(s,' '); ann_expr(b,s,e->b); ab_putc(s,' '); ann_expr(b,s,e->c); ab_putc(s,')'); break;
    case E_LET: ab_puts(s,"(let ("); ab_puts(s,e->name); ab_putc(s,' '); ann_expr(b,s,e->a); ab_puts(s,") "); ann_expr(b,s,e->b); ab_putc(s,')'); break;
    case E_DO: ab_puts(s,"(do"); for(int i=0;i<e->nkids;i++){ ab_putc(s,' '); ann_expr(b,s,e->kids[i]); } ab_putc(s,')'); break;
    case E_WHILE: ab_puts(s,"(while "); ann_expr(b,s,e->a); ab_putc(s,' '); ann_expr(b,s,e->b); ab_putc(s,')'); break;
    case E_SET: ab_puts(s,"(set "); ab_puts(s,e->name); ab_putc(s,' '); ann_expr(b,s,e->a); ab_putc(s,')'); break;
    case E_ANEW: ab_puts(s,"(anew "); ab_puts(s,e->name); ab_putc(s,' '); ann_expr(b,s,e->a); ab_putc(s,' '); ann_expr(b,s,e->b); ab_putc(s,')'); break;
    case E_AREF: ab_puts(s,"(aref "); ab_puts(s,e->name); ab_putc(s,' '); ann_expr(b,s,e->a); ab_putc(s,')'); break;
    case E_ASET: ab_puts(s,"(aset "); ab_puts(s,e->name); ab_putc(s,' '); ann_expr(b,s,e->a); ab_putc(s,' '); ann_expr(b,s,e->b); ab_putc(s,')'); break;
    case E_PRINT: ab_puts(s,"(print "); ann_expr(b,s,e->a); ab_putc(s,')'); break;
    case E_ADDR: ab_puts(s,"(addr "); ab_puts(s,e->name); ab_putc(s,')'); break;
    case E_DEREF: ab_puts(s,"(deref "); ann_expr(b,s,e->a); ab_putc(s,')'); break;
    case E_SETP: ab_puts(s,"(setp "); ann_expr(b,s,e->a); ab_putc(s,' ');
                 ann_expr(b,s,e->b); ab_putc(s,')'); break;
    case E_SNEW: ab_puts(s,"(snew "); ab_puts(s,e->name); ab_putc(s,' '); ab_putl(s,e->ival); ab_putc(s,' '); ann_expr(b,s,e->a); ab_putc(s,')'); break;
    case E_SGET: ab_puts(s,"(sget "); ab_puts(s,e->name); ab_putc(s,' '); ab_putl(s,e->ival); ab_putc(s,')'); break;
    case E_SSET: ab_puts(s,"(sset "); ab_puts(s,e->name); ab_putc(s,' '); ab_putl(s,e->ival); ab_putc(s,' '); ann_expr(b,s,e->a); ab_putc(s,')'); break;
    case E_CONS: ab_puts(s,"(cons "); ann_expr(b,s,e->a); ab_putc(s,' '); ann_expr(b,s,e->b); ab_putc(s,')'); break;
    case E_CAR: ab_puts(s,"(car "); ann_expr(b,s,e->a); ab_putc(s,')'); break;
    case E_CDR: ab_puts(s,"(cdr "); ann_expr(b,s,e->a); ab_putc(s,')'); break;
    case E_SETCAR: ab_puts(s,"(setcar "); ann_expr(b,s,e->a); ab_putc(s,' '); ann_expr(b,s,e->b); ab_putc(s,')'); break;
    case E_SETCDR: ab_puts(s,"(setcdr "); ann_expr(b,s,e->a); ab_putc(s,' '); ann_expr(b,s,e->b); ab_putc(s,')'); break;
    case E_CALL: ab_puts(s,"(call "); ab_puts(s,e->name); for(int i=0;i<e->nkids;i++){ ab_putc(s,' '); ann_expr(b,s,e->kids[i]); } ab_putc(s,')'); break;
    }
}

char *bta_annotated_str(const BTA *b, Program *p){
    Ab s={0};
    for(int i=0;i<p->nfuncs;i++){
        Func *f=p->funcs[i];
        ab_puts(&s,"(def "); ab_puts(&s,f->name); ab_puts(&s," (");
        for(int j=0;j<f->nparams;j++){ if(j) ab_putc(&s,' '); ab_putc(&s, b->param_bt[i][j]==BT_D?'D':'S'); ab_putc(&s,':'); ab_puts(&s,f->params[j]); }
        ab_puts(&s,")\n  ");
        ann_expr(b,&s,f->body);
        ab_puts(&s,")\n");
    }
    return s.buf?s.buf:bdup("");
}

void bta_free(BTA *b){
    if(!b) return;
    free(b->nodes.s);
    for(int i=0;i<b->nfuncs;i++){ vm_free(&b->vars[i]); free(b->param_bt[i]); }
    free(b->vars); free(b->param_bt);
    free(b);
}
