/* cmpe_mix_offline.c — the OFFLINE two-level specializer (PE2).
 *
 * Unlike the online mix (cmpe_mix.c), this specializer makes NO binding-time
 * decisions of its own. It READS the BTA annotation and obeys it BLINDLY:
 *
 *     bta_of_expr(e) == S  =>  REDUCE now (evaluate to a static value)
 *     bta_of_expr(e) == D  =>  RESIDUALIZE (emit a residual node)
 *
 * Why this matters (the PE2 thesis): online classification copies the reduction
 * procedure per operator occurrence, so a self-applied compiler grows
 * EXPONENTIALLY in interpreter-expression nesting. Offline reads a PRECOMPUTED
 * division and acts blindly => no copying, predictable, self-applicable. The
 * specializer is also much SIMPLER: every "is this static?" test is replaced by
 * a table lookup the congruent BTA already proved sound.
 *
 * CORRECTNESS: the BTA is CONGRUENT (a D value never feeds an S node), so
 * "reduce S / residualize D" computes the same function as the reference. When
 * the BTA was unsure it annotated D (sound, less specialization). The same
 * polyvariant (program-point, static-store) memoization as online is kept so
 * recursion terminates.
 *
 * THE TRICK (env split: static names / dynamic values): the specialization
 * environment already separates a static name-list (the SCell name + which cell
 * holds a static int vs a residual variable) from dynamic values (the residual
 * Expr a D cell carries). Lookups (E_VAR) dispatch over the bounded static set
 * of names — never over a dynamic name — so specializing an interpreter does
 * not embed the interpreter. See spec_off() E_VAR / the SCell layout. Arity
 * raising: a structured (array) value is split into a static-name handle + a
 * dynamic residual array; only the values are dynamic. See lift / E_ANEW.
 */
#include "cmpe_bta.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int64_t cmpe_apply_binop(BinOp op, int64_t a, int64_t b);

static _Noreturn void of_die(const char *m){ fprintf(stderr,"cmpe: offline mix error: %s\n",m); exit(7); }
static void *xo(size_t n){ void *p=malloc(n?n:1); if(!p) of_die("oom"); return p; }
static char *odup(const char *s){ size_t n=strlen(s)+1; char *r=xo(n); memcpy(r,s,n); return r; }

static Expr *mk(ExprKind k){ Expr *e=xo(sizeof *e); memset(e,0,sizeof *e); e->kind=k; return e; }
static Expr *mk_int(int64_t v){ Expr *e=mk(E_INT); e->ival=v; return e; }
static Expr *mk_var(const char *n){ Expr *e=mk(E_VAR); e->name=odup(n); return e; }
static Expr *mk_binop(BinOp op,Expr *a,Expr *b){ Expr *e=mk(E_BINOP); e->bop=op; e->a=a; e->b=b; return e; }

static Expr *copy_expr(Expr *e){
    if(!e) return NULL;
    Expr *r=mk(e->kind); r->bop=e->bop; r->ival=e->ival;
    if(e->name) r->name=odup(e->name);
    r->a=copy_expr(e->a); r->b=copy_expr(e->b); r->c=copy_expr(e->c);
    r->nkids=e->nkids;
    if(e->nkids){ r->kids=xo(sizeof(Expr*)*(size_t)e->nkids); for(int i=0;i<e->nkids;i++) r->kids[i]=copy_expr(e->kids[i]); }
    return r;
}
static void free_expr_local(Expr *e){
    if(!e) return;
    free_expr_local(e->a); free_expr_local(e->b); free_expr_local(e->c);
    for(int i=0;i<e->nkids;i++) free_expr_local(e->kids[i]);
    free(e->kids); free(e->name); free(e);
}

/* ---- specialization value (same shape as online) ------------------------ */
typedef struct { bool is_static; int64_t sval; Expr *dexp; } SVal;
static SVal stat(int64_t v){ SVal s; s.is_static=true; s.sval=v; s.dexp=NULL; return s; }
static SVal dyn(Expr *e){ SVal s; s.is_static=false; s.sval=0; s.dexp=e; return s; }
static Expr *to_exp(SVal v){ return v.is_static? mk_int(v.sval) : copy_expr(v.dexp); }

/* ---- env: THE TRICK split — static name handle + (static int | dynamic value) */
typedef struct {
    char    *name;        /* STATIC: the source name (bounded static set)     */
    bool     is_array;
    /* scalar */
    SVal     sv;          /* static int, OR a residual var ref (D value)      */
    bool     is_dyn;      /* this cell is a residual (dynamic) variable        */
    /* static array (values static) */
    bool     arr_static;
    int64_t *acontent; int64_t alen;
    /* dynamic array: residual var name (static handle) holding dynamic values */
    char    *rname;
    /* STRUCTS: per-field binding times (partially-static). */
    bool     is_struct;
    bool    *fld_static;
    bool     sdeclared;
} Cell;
typedef struct { Cell *c; int n,cap; } Env;
static void env_init(Env *e){ e->c=NULL; e->n=0; e->cap=0; }
static int env_find(Env *e,const char *n){ for(int i=e->n-1;i>=0;i--) if(strcmp(e->c[i].name,n)==0) return i; return -1; }
static int env_push(Env *e){ if(e->n==e->cap){ e->cap=e->cap?e->cap*2:8; e->c=realloc(e->c,sizeof(Cell)*(size_t)e->cap); if(!e->c) of_die("oom"); } Cell *c=&e->c[e->n]; memset(c,0,sizeof *c); return e->n++; }
static void cell_free(Cell *c){ free(c->name); free(c->acontent); free(c->rname); free(c->fld_static); }
static void env_pop(Env *e,int mark){ while(e->n>mark) cell_free(&e->c[--e->n]); }

/* ---- residual statement block ------------------------------------------- */
typedef struct { Expr **s; int n,cap; } Block;
static void blk_init(Block *b){ b->s=NULL; b->n=0; b->cap=0; }
static void blk_add(Block *b,Expr *s){ if(!s) return; if(b->n==b->cap){ b->cap=b->cap?b->cap*2:8; b->s=realloc(b->s,sizeof(Expr*)*(size_t)b->cap); if(!b->s) of_die("oom"); } b->s[b->n++]=s; }
static Expr *blk_finish(Block *b,Expr *fin){ if(b->n==0){ free(b->s); return fin; } Expr *e=mk(E_DO); e->nkids=b->n+1; e->kids=xo(sizeof(Expr*)*(size_t)e->nkids); for(int i=0;i<b->n;i++) e->kids[i]=b->s[i]; e->kids[b->n]=fin; free(b->s); return e; }

static int g_gen=0;
static char *gensym(const char *p){ char b[64]; snprintf(b,sizeof b,"%s_%d",p,g_gen++); return odup(b); }

/* ---- memo (polyvariant) ------------------------------------------------- */
typedef struct {
    char *origname;
    int64_t *statkey; bool *statmask; int nparams;
    bool *argdyn; char *resname; Func *resfunc;
} Memo;

typedef struct {
    Program *src; const BTA *bta;
    Func **out; int nout,outcap;
    Memo *memo; int nmemo,memocap;
    int unfold_budget;
    Block *preamble;
} Ctx;

typedef struct { Ctx *cx; Block *blk; const char *fname; } ST;

static Func *src_func(Program *p,const char *n){ for(int i=0;i<p->nfuncs;i++) if(strcmp(p->funcs[i]->name,n)==0) return p->funcs[i]; return NULL; }

static void lift_array(ST *st, Env *env, int ci){
    Cell *c=&env->c[ci];
    if(!c->is_array||!c->arr_static) return;
    char *rn=gensym("arr");
    Block *pre=st->cx->preamble?st->cx->preamble:st->blk;
    Expr *an=mk(E_ANEW); an->name=odup(rn); an->a=mk_int(c->alen); an->b=mk_int(0); blk_add(pre,an);
    for(int64_t i=0;i<c->alen;i++){ if(c->acontent[i]==0) continue; Expr *as=mk(E_ASET); as->name=odup(rn); as->a=mk_int(i); as->b=mk_int(c->acontent[i]); blk_add(pre,as); }
    c->arr_static=false; free(c->acontent); c->acontent=NULL; c->alen=0; c->rname=rn;
}

/* STRUCTS: lazily emit the residual struct decl (snew rname NF 0) once. */
static void ensure_struct_decl_off(ST *st, Cell *c){
    if(c->sdeclared) return;
    if(!c->rname) c->rname=gensym("st");
    Block *pre=st->cx->preamble?st->cx->preamble:st->blk;
    Expr *sn=mk(E_SNEW); sn->name=odup(c->rname); sn->ival=c->alen; sn->a=mk_int(0);
    blk_add(pre,sn);
    c->sdeclared=true;
}

static Memo *get_variant(ST *st,const char *fname,const SVal *av,int n,int depth);

/* ---- the offline transfer: OBEY the BTA tag, do not decide ---------------
 * For an S node we reduce to a static SVal. For a D node we residualize. The
 * congruent BTA guarantees an S node's children are all S (so reduction is
 * always possible), so we can ASSERT static-ness where the tag says S. */
static SVal spec_off(ST *st, Env *env, Expr *e, int depth){
    Ctx *cx=st->cx;
    BT bt = bta_of_expr(cx->bta, e);

    switch(e->kind){
    case E_INT: return stat(e->ival);

    case E_VAR: {
        /* THE TRICK in action: dispatch over the STATIC name set. */
        int i=env_find(env,e->name);
        if(i<0) of_die("offline: unbound var");
        if(env->c[i].is_array) of_die("offline: array as scalar");
        return env->c[i].sv;          /* static int OR residual var ref       */
    }

    /* ---- POINTERS (rung 1): loc-id = static absolute env index; *p folds to
     * the pointee SVal (static -> const, dynamic -> (var x)). Never exercised on
     * the self-application path (mix_p.cm uses no addr/deref), kept for totality. */
    case E_ADDR: {
        int i=env_find(env,e->name);
        if(i<0) of_die("offline: addr of unbound var");
        if(env->c[i].is_array) of_die("offline: addr of array");
        return stat((int64_t)i);
    }
    case E_DEREF: {
        SVal p=spec_off(st,env,e->a,depth);
        if(p.is_static){ int i=(int)p.sval;
            if(i<0||i>=env->n) return stat(0);
            if(env->c[i].is_array) of_die("offline: deref of array");
            return env->c[i].sv; }
        { Expr *d=mk(E_DEREF); d->a=to_exp(p); return dyn(d); }
    }
    case E_SETP: {
        /* (setp p e) == *p = e. p static loc-id (singleton points-to) -> strong
         * update of the pointee cell at that absolute env index (the cell IS the
         * pointee variable, so a later read of the variable sees it). Static value
         * -> fold; dynamic value -> residualize (set <pointee> v) + mark the cell
         * (== the variable) dynamic. Mirrors E_SET keyed by loc-id, not by name.
         * Never exercised on the self-application path (mix_p uses no setp). */
        SVal p=spec_off(st,env,e->a,depth);
        SVal v=spec_off(st,env,e->b,depth);
        if(p.is_static){ int i=(int)p.sval;
            if(i<0||i>=env->n) return v;                /* OOB store -> no-op */
            if(env->c[i].is_array) of_die("offline: setp through array");
            if(!env->c[i].is_dyn && v.is_static){
                env->c[i].sv=v; return v;               /* strong update -> static */
            }
            /* strong update -> dynamic: residualize (set pointee v); mark dyn. */
            Expr *se=mk(E_SET); se->name=odup(env->c[i].name); se->a=to_exp(v);
            blk_add(st->blk,se);
            env->c[i].is_dyn=true;
            env->c[i].sv=dyn(mk_var(env->c[i].name));
            return v;
        }
        /* dynamic pointer (out of subset): residualize (setp <p> <v>). */
        { Expr *d=mk(E_SETP); d->a=to_exp(p); d->b=to_exp(v); return dyn(d); }
    }

    case E_BINOP: {
        SVal a=spec_off(st,env,e->a,depth), b=spec_off(st,env,e->b,depth);
        if(bt==BT_S){
            /* congruent => both operands static */
            if(!a.is_static||!b.is_static) of_die("offline: S binop with D operand (BTA bug)");
            return stat(cmpe_apply_binop(e->bop,a.sval,b.sval));
        }
        return dyn(mk_binop(e->bop,to_exp(a),to_exp(b)));
    }

    case E_IF: {
        SVal c=spec_off(st,env,e->a,depth);
        if(bta_of_expr(cx->bta,e->a)==BT_S){
            if(!c.is_static) of_die("offline: S-if cond not static (BTA bug)");
            return spec_off(st,env,c.sval?e->b:e->c,depth);   /* prune */
        }
        /* dynamic cond: residualize both branches */
        Expr *ce=to_exp(c);
        Block tb,eb; blk_init(&tb); blk_init(&eb);
        ST stt={cx,&tb,st->fname}; SVal tv=spec_off(&stt,env,e->b,depth);
        ST ste={cx,&eb,st->fname}; SVal ev=spec_off(&ste,env,e->c,depth);
        Expr *te=blk_finish(&tb,to_exp(tv)), *ee=blk_finish(&eb,to_exp(ev));
        Expr *r=mk(E_IF); r->a=ce; r->b=te; r->c=ee;
        return dyn(r);
    }

    case E_LET: {
        SVal v0=spec_off(st,env,e->a,depth);
        /* The BTA's VAR division (not the init's node BT) decides if the let var
         * is residual: a var is D if it ever depends on a dynamic value — a D
         * init, a D-valued set, or assignment under a D-trip loop. Reading the
         * congruent var division is exactly what makes the offline specializer
         * obey the BTA blindly (the online mix discovered this via a fixpoint). */
        BT vbt = bta_of_var(cx->bta, st->fname, e->name);
        int mark=env->n;
        int ci=env_push(env);
        env->c[ci].name=odup(e->name);
        SVal init_v=v0;
        bool dyn_binding = (vbt==BT_D) || !v0.is_static;
        if(dyn_binding){
            if(v0.is_static){ /* declare residual let seeded with static value */
                env->c[ci].sv=dyn(mk_var(e->name)); env->c[ci].is_dyn=true;
                init_v=v0;
            } else {
                env->c[ci].sv=dyn(mk_var(e->name)); env->c[ci].is_dyn=true;
            }
        } else {
            env->c[ci].sv=v0;
        }
        Block bb; blk_init(&bb);
        ST bst={cx,&bb,st->fname};
        SVal r=spec_off(&bst,env,e->b,depth);
        if(!dyn_binding && bb.n==0){ env_pop(env,mark); return r; }
        Expr *body_e=blk_finish(&bb,to_exp(r));
        Expr *le=mk(E_LET); le->name=odup(e->name); le->a=to_exp(init_v); le->b=body_e;
        env_pop(env,mark);
        return dyn(le);
    }

    case E_DO: {
        SVal last=stat(0);
        for(int i=0;i<e->nkids;i++){
            SVal v=spec_off(st,env,e->kids[i],depth);
            if(i<e->nkids-1){ if(!v.is_static) blk_add(st->blk,v.dexp); }
            else last=v;
        }
        return last;
    }

    case E_WHILE: {
        BT cbt=bta_of_expr(cx->bta,e->a);
        if(cbt==BT_S){
            /* static loop: unroll (the BTA proved the cond + carried vars S) */
            long bound=cx->unfold_budget, iters=0;
            for(;;){
                SVal c=spec_off(st,env,e->a,depth);
                if(!c.is_static) of_die("offline: S-while cond went dynamic (BTA bug)");
                if(!c.sval) return stat(0);
                if(iters++>=bound) of_die("offline: static loop exceeded unroll budget");
                SVal bv=spec_off(st,env,e->b,depth);
                if(!bv.is_static) blk_add(st->blk,bv.dexp);
            }
        }
        /* dynamic loop: residualize. The BTA already forced every body-assigned
         * var to D, so the env cells for those vars are residual variables and
         * re-specializing the body emits a correct residual loop. */
        Block cb; blk_init(&cb);
        ST stc={cx,&cb,st->fname}; SVal cc=spec_off(&stc,env,e->a,depth);
        Expr *cond_e=blk_finish(&cb,to_exp(cc));
        Block bb; blk_init(&bb);
        ST stb={cx,&bb,st->fname}; SVal bv=spec_off(&stb,env,e->b,depth);
        Expr *body_e=blk_finish(&bb,to_exp(bv));
        Expr *w=mk(E_WHILE); w->a=cond_e; w->b=body_e;
        blk_add(st->blk,w);
        return stat(0);
    }

    case E_SET: {
        int i=env_find(env,e->name);
        if(i<0) of_die("offline: set unbound");
        if(env->c[i].is_array) of_die("offline: set of array");
        SVal v=spec_off(st,env,e->a,depth);   /* (set NAME value): value is e->a */
        if(!env->c[i].is_dyn && v.is_static){
            env->c[i].sv=v; return v;          /* pure static update */
        }
        /* residual variable: emit (set name v) */
        Expr *se=mk(E_SET); se->name=odup(e->name); se->a=to_exp(v);
        blk_add(st->blk,se);
        env->c[i].is_dyn=true;
        env->c[i].sv=dyn(mk_var(e->name));
        return dyn(mk_var(e->name));
    }

    case E_ANEW: {
        SVal len=spec_off(st,env,e->a,depth), ini=spec_off(st,env,e->b,depth);
        BT vbt=bta_of_var(cx->bta, st->fname, e->name);   /* the array-var division */
        int ci=env_push(env);
        Cell *c=&env->c[ci];
        c->name=odup(e->name); c->is_array=true;
        /* The array starts STATIC iff its BTA var division is S (no D index/value,
         * no D-trip loop ever touches it) and len+init are static here. If a
         * dynamic ACCESS appears the array is lifted on demand below (arity
         * raising: a static-name handle holding now-dynamic values). */
        bool keep_static = vbt==BT_S && len.is_static && ini.is_static && len.sval>=0 && len.sval<100000;
        if(keep_static){
            c->arr_static=true; c->alen=len.sval;
            c->acontent=xo(sizeof(int64_t)*(size_t)(len.sval?len.sval:1));
            for(int64_t k=0;k<len.sval;k++) c->acontent[k]=ini.sval;
            return stat(0);
        }
        c->arr_static=false; c->rname=odup(e->name);
        Expr *an=mk(E_ANEW); an->name=odup(e->name); an->a=to_exp(len); an->b=to_exp(ini);
        blk_add(st->blk,an);
        return stat(0);
    }

    case E_AREF: {
        int i=env_find(env,e->name);
        if(i<0||!env->c[i].is_array) of_die("offline: aref non-array");
        SVal idx=spec_off(st,env,e->a,depth);
        if(env->c[i].arr_static && idx.is_static){
            int64_t k=idx.sval;
            if(k<0||k>=env->c[i].alen) return stat(0);
            return stat(env->c[i].acontent[k]);
        }
        if(env->c[i].arr_static) lift_array(st,env,i);   /* arity raise */
        Expr *ar=mk(E_AREF); ar->name=odup(env->c[i].rname); ar->a=to_exp(idx);
        return dyn(ar);
    }

    case E_ASET: {
        int i=env_find(env,e->name);
        if(i<0||!env->c[i].is_array) of_die("offline: aset non-array");
        SVal idx=spec_off(st,env,e->a,depth), val=spec_off(st,env,e->b,depth);
        if(env->c[i].arr_static && idx.is_static && val.is_static){
            int64_t k=idx.sval;
            if(k>=0&&k<env->c[i].alen) env->c[i].acontent[k]=val.sval;
            return val;
        }
        if(env->c[i].arr_static) lift_array(st,env,i);
        Expr *as=mk(E_ASET); as->name=odup(env->c[i].rname); as->a=to_exp(idx); as->b=to_exp(val);
        blk_add(st->blk,as);
        return dyn(copy_expr(as->b));
    }

    /* ---- STRUCTS (per-field binding times) ---- never exercised on the self-
     * application path (mix_st.cm walks struct tags via arrays); kept total. */
    case E_SNEW: {
        SVal ini=spec_off(st,env,e->a,depth);
        BT vbt=bta_of_var(cx->bta, st->fname, e->name);
        int64_t nf=e->ival<0?0:e->ival;
        int ci=env_push(env);
        Cell *c=&env->c[ci];
        c->name=odup(e->name); c->is_array=true; c->is_struct=true; c->alen=nf;
        c->acontent=xo(sizeof(int64_t)*(size_t)(nf?nf:1));
        c->fld_static=xo(sizeof(bool)*(size_t)(nf?nf:1));
        bool keep_static = vbt==BT_S && ini.is_static;
        for(int64_t k=0;k<nf;k++){ c->acontent[k]=ini.is_static?ini.sval:0; c->fld_static[k]=keep_static; }
        if(!keep_static){
            ensure_struct_decl_off(st,c);
            for(int64_t k=0;k<nf;k++){ Expr *ss=mk(E_SSET); ss->name=odup(c->rname); ss->ival=k; ss->a=to_exp(ini); blk_add(st->blk,ss); }
        }
        return stat(0);
    }
    case E_SGET: {
        int i=env_find(env,e->name);
        if(i<0||!env->c[i].is_struct) of_die("offline: sget non-struct");
        int64_t f=e->ival; Cell *c=&env->c[i];
        if(f<0||f>=c->alen) return stat(0);
        if(c->fld_static[f]) return stat(c->acontent[f]);
        ensure_struct_decl_off(st,c);
        Expr *sg=mk(E_SGET); sg->name=odup(c->rname); sg->ival=f; return dyn(sg);
    }
    case E_SSET: {
        int i=env_find(env,e->name);
        if(i<0||!env->c[i].is_struct) of_die("offline: sset non-struct");
        int64_t f=e->ival; SVal val=spec_off(st,env,e->a,depth); Cell *c=&env->c[i];
        if(f<0||f>=c->alen) return val;
        if(val.is_static){ c->acontent[f]=val.sval; c->fld_static[f]=true; return val; }
        c->fld_static[f]=false;
        ensure_struct_decl_off(st,c);
        Expr *ss=mk(E_SSET); ss->name=odup(c->rname); ss->ival=f; ss->a=to_exp(val);
        blk_add(st->blk,ss);
        return dyn(copy_expr(ss->a));
    }

    case E_PRINT: {
        SVal v=spec_off(st,env,e->a,depth);
        Expr *pr=mk(E_PRINT); pr->a=to_exp(v); blk_add(st->blk,pr);
        return v;
    }

    /* ---- HEAP (the wall): k=0 allocation-site summary. The BTA tagged every
     * heap node D, so we OBEY the tag: residualize cons/car/cdr (summary read),
     * and emit a residual weak-update for setcar/setcdr. No heap value ever
     * reduces to a static SVal — the sound base model. */
    case E_CONS: {
        SVal a=spec_off(st,env,e->a,depth), d=spec_off(st,env,e->b,depth);
        Expr *c=mk(E_CONS); c->a=to_exp(a); c->b=to_exp(d); return dyn(c);
    }
    case E_CAR: {
        SVal p=spec_off(st,env,e->a,depth);
        Expr *c=mk(E_CAR); c->a=to_exp(p); return dyn(c);
    }
    case E_CDR: {
        SVal p=spec_off(st,env,e->a,depth);
        Expr *c=mk(E_CDR); c->a=to_exp(p); return dyn(c);
    }
    case E_SETCAR: {
        SVal p=spec_off(st,env,e->a,depth), v=spec_off(st,env,e->b,depth);
        Expr *c=mk(E_SETCAR); c->a=to_exp(p); c->b=to_exp(v); blk_add(st->blk,c);
        return v;
    }
    case E_SETCDR: {
        SVal p=spec_off(st,env,e->a,depth), v=spec_off(st,env,e->b,depth);
        Expr *c=mk(E_SETCDR); c->a=to_exp(p); c->b=to_exp(v); blk_add(st->blk,c);
        return v;
    }

    case E_CALL: {
        int n=e->nkids;
        SVal *av=xo(sizeof(SVal)*(size_t)(n?n:1));
        for(int i=0;i<n;i++) av[i]=spec_off(st,env,e->kids[i],depth);
        Func *sf=src_func(cx->src,e->name);
        if(!sf) of_die("offline: call unknown");
        if(sf->nparams!=n) of_die("offline: call arity");

        /* STATIC CALL (BTA-tagged S): the whole call reduces to a static value.
         * Congruence guarantees every arg is static and the body is static, so
         * we UNFOLD: bind params to static values, specialize the body into a
         * throw-away block, and return the resulting static value. (The block
         * must come out empty — a static call has no residual side effects.) */
        if(bt==BT_S){
            for(int i=0;i<n;i++) if(!av[i].is_static) of_die("offline: S call with D arg (BTA bug)");
            Env ce2; env_init(&ce2);
            for(int i=0;i<n;i++){ int c2=env_push(&ce2); ce2.c[c2].name=odup(sf->params[i]); ce2.c[c2].sv=stat(av[i].sval); }
            Block tmp; blk_init(&tmp);
            ST cst={cx,&tmp,sf->name};
            SVal rv=spec_off(&cst,&ce2,sf->body,depth+1);
            if(!rv.is_static||tmp.n!=0) of_die("offline: S call did not reduce to a static value (BTA bug)");
            free(tmp.s); env_pop(&ce2,0); free(ce2.c); free(av);
            return rv;
        }

        Memo *variant=get_variant(st,e->name,av,n,depth);
        if(!variant){
            SVal *dv=xo(sizeof(SVal)*(size_t)(n?n:1));
            for(int i=0;i<n;i++) dv[i]=dyn(to_exp(av[i]));
            variant=get_variant(st,e->name,dv,n,0);
            free(dv);
            if(!variant) of_die("offline: cannot specialize call");
        }
        Expr *ce=mk(E_CALL); ce->name=odup(variant->resfunc->name);
        int ndyn=0; for(int i=0;i<n;i++) if(variant->argdyn[i]) ndyn++;
        ce->nkids=ndyn; ce->kids=ndyn?xo(sizeof(Expr*)*(size_t)ndyn):NULL;
        int kk=0; for(int i=0;i<n;i++) if(variant->argdyn[i]) ce->kids[kk++]=to_exp(av[i]);
        free(av);
        return dyn(ce);
    }
    }
    of_die("offline: bad kind");
}

/* assigns_var: does subtree assign NAME (used to pass mutated static params as
 * residual vars)? same conservative scan as online. */
static bool assigns_var(Expr *e,const char *name){
    if(!e) return false;
    if((e->kind==E_SET||e->kind==E_ASET)&&strcmp(e->name,name)==0) return true;
    if(e->kind==E_SETP){               /* (setp p v): precise if p==(addr n), else conservative */
        if(e->a&&e->a->kind==E_ADDR) return (strcmp(e->a->name,name)==0)||assigns_var(e->b,name);
        return true;
    }
    if(e->kind==E_LET&&strcmp(e->name,name)==0){ return assigns_var(e->a,name); }
    if(assigns_var(e->a,name)||assigns_var(e->b,name)||assigns_var(e->c,name)) return true;
    for(int i=0;i<e->nkids;i++) if(assigns_var(e->kids[i],name)) return true;
    return false;
}

static Memo *memo_lookup(Ctx *cx,const char *f,const SVal *av,int n){
    for(int i=0;i<cx->nmemo;i++){
        Memo *m=&cx->memo[i];
        if(strcmp(m->origname,f)!=0||m->nparams!=n) continue;
        bool ok=true;
        for(int j=0;j<n;j++){ bool s=av[j].is_static; if(s!=m->statmask[j]){ok=false;break;} if(s&&av[j].sval!=m->statkey[j]){ok=false;break;} }
        if(ok) return m;
    }
    return NULL;
}

static Memo *get_variant(ST *st,const char *fname,const SVal *av,int n,int depth){
    Ctx *cx=st->cx;
    Memo *hit=memo_lookup(cx,fname,av,n);
    if(hit) return hit;
    if(depth>cx->unfold_budget) return NULL;
    Func *sf=src_func(cx->src,fname);

    /* a param is passed at runtime if dynamic OR a static param the body mutates.
     * Offline: the BTA's param division tells us dynamic params directly; we OR
     * in the per-call static-but-mutated case (same as online). */
    int ci=-1; for(int i=0;i<cx->src->nfuncs;i++) if(cx->src->funcs[i]==sf){ ci=i; break; }
    (void)ci;
    bool *argdyn=xo(sizeof(bool)*(size_t)(n?n:1));
    for(int i=0;i<n;i++) argdyn[i]= !av[i].is_static || assigns_var(sf->body,sf->params[i]);

    Func *rf=xo(sizeof *rf); memset(rf,0,sizeof *rf);
    int ndyn=0; for(int i=0;i<n;i++) if(argdyn[i]) ndyn++;
    rf->nparams=ndyn; rf->params=ndyn?xo(sizeof(char*)*(size_t)ndyn):NULL;
    { int k=0; for(int i=0;i<n;i++) if(argdyn[i]) rf->params[k++]=odup(sf->params[i]); }

    if(cx->nmemo==cx->memocap){ cx->memocap=cx->memocap?cx->memocap*2:8; cx->memo=realloc(cx->memo,sizeof(Memo)*(size_t)cx->memocap); if(!cx->memo) of_die("oom"); }
    Memo *m=&cx->memo[cx->nmemo++]; memset(m,0,sizeof *m);
    m->origname=odup(fname); m->nparams=n; m->argdyn=argdyn;
    m->statmask=xo(sizeof(bool)*(size_t)(n?n:1)); m->statkey=xo(sizeof(int64_t)*(size_t)(n?n:1));
    for(int i=0;i<n;i++){ m->statmask[i]=av[i].is_static; m->statkey[i]=av[i].is_static?av[i].sval:0; }
    m->resname=gensym(fname); rf->name=odup(m->resname); m->resfunc=rf;
    if(cx->nout==cx->outcap){ cx->outcap=cx->outcap?cx->outcap*2:8; cx->out=realloc(cx->out,sizeof(Func*)*(size_t)cx->outcap); if(!cx->out) of_die("oom"); }
    cx->out[cx->nout++]=rf;

    Block *save_pre=cx->preamble;
    Block pre; blk_init(&pre); cx->preamble=&pre;
    Env env; env_init(&env);
    for(int i=0;i<n;i++){
        int c2=env_push(&env);
        env.c[c2].name=odup(sf->params[i]);
        if(argdyn[i]){ env.c[c2].sv=dyn(mk_var(sf->params[i])); env.c[c2].is_dyn=true; }
        else env.c[c2].sv=stat(av[i].sval);
    }
    Block body; blk_init(&body);
    ST bst={cx,&body,sf->name};
    SVal rv=spec_off(&bst,&env,sf->body,depth+1);
    Expr *core=blk_finish(&body,to_exp(rv));
    Expr *be;
    if(pre.n){ blk_add(&pre,core); Expr *seq=mk(E_DO); seq->nkids=pre.n; seq->kids=xo(sizeof(Expr*)*(size_t)pre.n); for(int i=0;i<pre.n;i++) seq->kids[i]=pre.s[i]; be=seq; }
    else be=core;
    free(pre.s);
    env_pop(&env,0); free(env.c);
    cx->preamble=save_pre;
    rf->body=be;
    return m;
}

/* ---- residual clean-up (same sound simplifier as online) ----------------- */
static bool uses_var(Expr *e,const char *name){
    if(!e) return false;
    if(e->kind==E_VAR&&strcmp(e->name,name)==0) return true;
    if((e->kind==E_SET||e->kind==E_ASET||e->kind==E_AREF||e->kind==E_ANEW
        ||e->kind==E_SNEW||e->kind==E_SGET||e->kind==E_SSET)&&e->name&&strcmp(e->name,name)==0) return true;
    if(uses_var(e->a,name)||uses_var(e->b,name)||uses_var(e->c,name)) return true;
    for(int i=0;i<e->nkids;i++) if(uses_var(e->kids[i],name)) return true;
    return false;
}
static bool pure(Expr *e){
    if(!e) return true;
    switch(e->kind){ case E_PRINT: case E_SET: case E_ASET: case E_ANEW: case E_CALL: case E_SETP: case E_SNEW: case E_SSET: case E_CONS: case E_SETCAR: case E_SETCDR: return false; default: break; }
    if(!pure(e->a)||!pure(e->b)||!pure(e->c)) return false;
    for(int i=0;i<e->nkids;i++) if(!pure(e->kids[i])) return false;
    return true;
}
static Expr *simplify(Expr *e){
    if(!e) return NULL;
    e->a=simplify(e->a); e->b=simplify(e->b); e->c=simplify(e->c);
    for(int i=0;i<e->nkids;i++) e->kids[i]=simplify(e->kids[i]);
    if(e->kind==E_LET){ if(pure(e->a)&&!uses_var(e->b,e->name)){ Expr *body=e->b; e->b=NULL; free_expr_local(e); return body; } return e; }
    if(e->kind==E_DO){
        int cap=e->nkids+4,nn=0; Expr **ns=xo(sizeof(Expr*)*(size_t)cap);
        for(int i=0;i<e->nkids;i++){
            Expr *k=e->kids[i]; bool last=(i==e->nkids-1);
            if(!last&&k->kind==E_DO){
                for(int j=0;j<k->nkids;j++){ Expr *kk=k->kids[j];
                    if(pure(kk)){ free_expr_local(kk); continue; }
                    if(nn==cap){cap*=2; ns=realloc(ns,sizeof(Expr*)*(size_t)cap); if(!ns) of_die("oom");} ns[nn++]=kk; }
                free(k->kids); k->kids=NULL; k->nkids=0; free_expr_local(k); continue;
            }
            if(!last&&pure(k)){ free_expr_local(k); continue; }
            if(nn==cap){cap*=2; ns=realloc(ns,sizeof(Expr*)*(size_t)cap); if(!ns) of_die("oom");} ns[nn++]=k;
        }
        if(nn==1){ Expr *only=ns[0]; free(ns); free(e->kids); e->kids=NULL; e->nkids=0; free_expr_local(e); return only; }
        free(e->kids); e->kids=ns; e->nkids=nn; return e;
    }
    return e;
}

/* ---- top-level offline mix ---------------------------------------------- *
 * Inputs: the program, its precomputed BTA, and the SAME entry division
 * (which main params are static, with their VALUES). The BTA division must
 * match the static-value set (a param given a value here must be S in the BTA).
 */
Program *mix_offline(Program *p, const BTA *bta,
                     const Binding *binds, int nbinds, int unfold_budget){
    g_gen=0;
    Ctx cx; memset(&cx,0,sizeof cx);
    cx.src=p; cx.bta=bta;
    cx.unfold_budget=unfold_budget>0?unfold_budget:100000;
    Func *main=src_func(p,"main");
    if(!main) of_die("offline: no main");

    SVal *av=xo(sizeof(SVal)*(size_t)(main->nparams?main->nparams:1));
    for(int i=0;i<main->nparams;i++){
        const char *pn=main->params[i];
        bool found=false;
        for(int j=0;j<nbinds;j++) if(strcmp(binds[j].name,pn)==0){ av[i]=stat(binds[j].val); found=true; break; }
        if(!found) av[i]=dyn(mk_var(pn));
        /* sanity: the entry division in the BTA must agree with the value set */
        BT pb=bta_of_param(bta,"main",i);
        if(found && pb!=BT_S) of_die("offline: static value for a param the BTA marked D");
        if(!found && pb!=BT_D) of_die("offline: dynamic param the BTA marked S (division mismatch)");
    }
    Block dummy; blk_init(&dummy);
    ST st={&cx,&dummy,"main"};
    Memo *mmain=get_variant(&st,"main",av,main->nparams,0);
    free(dummy.s); free(av);
    if(!mmain) of_die("offline: failed to specialize main");
    Func *rmain=mmain->resfunc;
    free(rmain->name); rmain->name=odup("main");

    Program *out=xo(sizeof *out); memset(out,0,sizeof *out);
    out->funcs=xo(sizeof(Func*)*(size_t)(cx.nout?cx.nout:1));
    int idx=0; out->funcs[idx++]=rmain;
    for(int i=0;i<cx.nout;i++) if(cx.out[i]!=rmain) out->funcs[idx++]=cx.out[i];
    out->nfuncs=idx;

    for(int i=0;i<out->nfuncs;i++)
        for(int pass=0;pass<3;pass++)
            out->funcs[i]->body=simplify(out->funcs[i]->body);

    for(int i=0;i<cx.nmemo;i++){ free(cx.memo[i].origname); free(cx.memo[i].statmask); free(cx.memo[i].statkey); free(cx.memo[i].resname); free(cx.memo[i].argdyn); }
    free(cx.memo); free(cx.out);
    return out;
}
