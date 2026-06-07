/* cmpe_mix.c — the ONLINE specializer  mix(p, static_bindings) -> p_s.
 *
 * Online: static/dynamic is decided during specialization.
 *   - all-static subexpression  -> evaluate NOW to a constant (fold)
 *   - any-dynamic subexpression  -> RESIDUALIZE (emit residual node)
 *   - static `if` cond -> keep only the taken branch
 *   - static `while`   -> unroll (bounded); dynamic -> residualize loop
 *   - `call` -> POLYVARIANT specialization w/ memoization on (fn, static-args);
 *               small/static calls UNFOLD (inline)
 *
 * SOUNDNESS RULE: when unsure whether something is safely static, treat it as
 * DYNAMIC (residualize). Residualizing is always correct; folding only when we
 * are certain. Output language == input language (CMsub) so p_s is re-emittable.
 *
 * TERMINATION: the specialization of a call is bounded two ways:
 *   (1) a memo table keyed by (function-name, static-argument-tuple) — a
 *       recursive call with the SAME static config reuses the already-emitted
 *       specialized variant (a residual `call`) instead of re-specializing;
 *   (2) an unfold/depth budget on inlining so even ever-changing static configs
 *       cannot recurse forever — past the budget we RESIDUALIZE the call
 *       against the original function with all args dynamic (always sound).
 */
#include "cmpe.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int64_t cmpe_apply_binop(BinOp op, int64_t a, int64_t b);

static _Noreturn void mx_die(const char *msg) {
    fprintf(stderr, "cmpe: mix error: %s\n", msg);
    exit(4);
}
static void *xm(size_t n) { void *p = malloc(n ? n : 1); if (!p) mx_die("oom"); return p; }
static char *sdup(const char *s) { size_t n = strlen(s)+1; char *r = xm(n); memcpy(r,s,n); return r; }

/* ---- residual AST builders (fresh, owned by output program) ------------- */
static Expr *mk(ExprKind k) { Expr *e = xm(sizeof *e); memset(e,0,sizeof *e); e->kind=k; return e; }
static Expr *mk_int(int64_t v) { Expr *e = mk(E_INT); e->ival = v; return e; }
static Expr *mk_var(const char *n) { Expr *e = mk(E_VAR); e->name = sdup(n); return e; }
static Expr *mk_binop(BinOp op, Expr *a, Expr *b) {
    Expr *e = mk(E_BINOP); e->bop = op; e->a = a; e->b = b; return e;
}

/* deep-copy an AST subtree (used when unfolding original bodies into residual) */
static Expr *copy_expr(Expr *e) {
    if (!e) return NULL;
    Expr *r = mk(e->kind);
    r->bop = e->bop; r->ival = e->ival;
    if (e->name) r->name = sdup(e->name);
    r->a = copy_expr(e->a); r->b = copy_expr(e->b); r->c = copy_expr(e->c);
    r->nkids = e->nkids;
    if (e->nkids) {
        r->kids = xm(sizeof(Expr*) * (size_t)e->nkids);
        for (int i=0;i<e->nkids;i++) r->kids[i] = copy_expr(e->kids[i]);
    }
    return r;
}

static void free_expr_local(Expr *e) {
    if (!e) return;
    free_expr_local(e->a); free_expr_local(e->b); free_expr_local(e->c);
    for (int i=0;i<e->nkids;i++) free_expr_local(e->kids[i]);
    free(e->kids); free(e->name); free(e);
}

/* Syntactic scan: does subtree `e` contain a (set NAME ...) targeting `name`,
 * not shadowed by an inner let/anew of the same name? Used to force a param
 * dynamic when it is mutable (sound: a mutable param can receive a dynamic
 * value, and params cannot be re-declared by the residual otherwise). */
/* alias map: a let-bound pointer variable -> the name it (statically) points to,
 * built only from initializers that are literally (addr n) or a copy of another
 * such alias. Lets us resolve (setp p e) when p is a let-bound &n (singleton). */
typedef struct { const char *var; const char *tgt; Expr *initexpr; } PAlias;
typedef struct { PAlias a[64]; int n; } PAMap;
/* the static points-to target NAME of pointer-expr p under alias map m, or NULL
 * if not a statically-known singleton (addr n) / alias-copy. */
static const char *ptr_target(Expr *p, PAMap *m){
    if(!p) return NULL;
    if(p->kind==E_ADDR) return p->name;
    if(p->kind==E_VAR){ for(int i=m->n-1;i>=0;i--) if(!strcmp(m->a[i].var,p->name)) return m->a[i].tgt; }
    return NULL;
}
/* RUNG 3: does pointer-expr p have a STATIC points-to SET (every leaf an
 * (addr name), internal nodes (if c .. ..) — possibly through let-aliases)?
 * If so, *known=true and `name` ∈ set is decided precisely. Otherwise (a
 * computed/dynamic pointer) *known=false (caller must be conservative). This
 * keeps a multi-target setp from spuriously claiming it assigns UNRELATED
 * vars (e.g. the static param), which would over-residualize. */
static bool ptr_set_targets(Expr *p, PAMap *m, const char *name, bool *known){
    if(!p){ *known=false; return false; }
    if(p->kind==E_ADDR){ *known=true; return strcmp(p->name,name)==0; }
    if(p->kind==E_VAR){
        for(int i=m->n-1;i>=0;i--) if(!strcmp(m->a[i].var,p->name)){
            if(m->a[i].initexpr) return ptr_set_targets(m->a[i].initexpr,m,name,known);
            *known=true; return strcmp(m->a[i].tgt,name)==0;
        }
        *known=false; return false;
    }
    if(p->kind==E_IF){
        bool k1=false,k2=false;
        bool t=ptr_set_targets(p->b,m,name,&k1);
        bool e=ptr_set_targets(p->c,m,name,&k2);
        *known = k1 && k2;            /* the WHOLE set is static only if both arms are */
        return t || e;
    }
    *known=false; return false;
}
static bool assigns_var_m(Expr *e, const char *name, PAMap *m);
static bool assigns_var(Expr *e, const char *name){ PAMap m={.n=0}; return assigns_var_m(e,name,&m); }
static bool assigns_var_m(Expr *e, const char *name, PAMap *m) {
    if (!e) return false;
    switch (e->kind) {
    case E_SET:
        if (strcmp(e->name, name)==0) return true;
        return assigns_var_m(e->a, name, m);
    case E_LET: {
        if (assigns_var_m(e->a, name, m)) return true;
        if (strcmp(e->name, name)==0) return false;   /* inner let shadows */
        /* track a pointer-alias binding so a later (setp p e) resolves precisely.
         * RUNG 3: also bind a MULTI-TARGET (if-of-addr) init by its expr so the
         * static points-to SET is recoverable through the var. */
        const char *tgt = ptr_target(e->a, m);
        int saved=m->n;
        if (m->n < (int)(sizeof m->a/sizeof m->a[0])){
            bool kk=false; (void)ptr_set_targets(e->a, m, "", &kk);
            if (tgt){ m->a[m->n].var=e->name; m->a[m->n].tgt=tgt; m->a[m->n].initexpr=NULL; m->n++; }
            else if (kk){ m->a[m->n].var=e->name; m->a[m->n].tgt=NULL; m->a[m->n].initexpr=e->a; m->n++; }
        }
        bool r = assigns_var_m(e->b, name, m);
        m->n=saved;
        return r;
    }
    case E_ANEW:
        if (assigns_var_m(e->a, name, m) || assigns_var_m(e->b, name, m)) return true;
        if (strcmp(e->name, name)==0) return false;   /* shadowed */
        return false;
    case E_SETP: {
        /* (setp p e) assigns whatever p points to. Resolve p's singleton target
         * (a syntactic (addr n) or a let-bound alias of one) — precise. If the
         * target is not statically known, conservatively report it as assigning
         * `name` (aliasing soundness). The value subtree may also assign. */
        const char *tgt = ptr_target(e->a, m);
        if (tgt)
            return (strcmp(tgt,name)==0) || assigns_var_m(e->b, name, m);
        /* RUNG 3: a multi-target (if c (addr x)(addr y)) has a STATIC points-to
         * set — decide membership precisely so a weak update does not claim it
         * assigns unrelated vars. */
        { bool known=false; bool inset=ptr_set_targets(e->a, m, name, &known);
          if (known) return inset || assigns_var_m(e->b, name, m); }
        return true;
    }
    default: break;
    }
    if (assigns_var_m(e->a, name, m) || assigns_var_m(e->b, name, m) || assigns_var_m(e->c, name, m))
        return true;
    for (int i=0;i<e->nkids;i++) if (assigns_var_m(e->kids[i], name, m)) return true;
    return false;
}

/* a small owned-string set of names that must be bound DYNAMIC from the start
 * (discovered by the went-dynamic fixpoint). */
typedef struct { char **v; int n, cap; } NameSet;
static bool ns_has(NameSet *s, const char *n){ for(int i=0;i<s->n;i++) if(strcmp(s->v[i],n)==0) return true; return false; }
static bool ns_add(NameSet *s, const char *n){
    if (ns_has(s,n)) return false;
    if (s->n==s->cap){ s->cap=s->cap?s->cap*2:8; s->v=realloc(s->v,sizeof(char*)*(size_t)s->cap); if(!s->v){fprintf(stderr,"oom\n");exit(4);} }
    s->v[s->n++]=sdup(n); return true;
}
static void ns_free(NameSet *s){ for(int i=0;i<s->n;i++) free(s->v[i]); free(s->v); s->v=NULL; s->n=s->cap=0; }

/* collect every variable assigned by `set`/`aset` within `e` (conservative:
 * we do not stop at inner shadows — over-approximating loop-carried state only
 * makes more things dynamic, which is always sound). */
static void collect_assigned(Expr *e, NameSet *out) {
    if (!e) return;
    if (e->kind == E_SET || e->kind == E_ASET || e->kind == E_SSET) ns_add(out, e->name);
    /* a literal (setp (addr n) v) assigns exactly n — record it precisely. */
    if (e->kind == E_SETP && e->a && e->a->kind == E_ADDR) ns_add(out, e->a->name);
    collect_assigned(e->a, out); collect_assigned(e->b, out); collect_assigned(e->c, out);
    for (int i=0;i<e->nkids;i++) collect_assigned(e->kids[i], out);
}

/* does the subtree contain a store through a NON-literal pointer? Such a store
 * may mutate any live local (the points-to target is value-resolved), so when one
 * appears in a loop body EVERY live scalar must be forced dynamic (aliasing
 * soundness). A literal (setp (addr n) ...) is handled precisely by
 * collect_assigned above, so it does NOT trip this conservative path. */
static bool has_setp(Expr *e) {
    if (!e) return false;
    if (e->kind == E_SETP && !(e->a && e->a->kind == E_ADDR)) return true;
    if (has_setp(e->a) || has_setp(e->b) || has_setp(e->c)) return true;
    for (int i=0;i<e->nkids;i++) if (has_setp(e->kids[i])) return true;
    return false;
}

/* HEAP k>=1 precise/summary trigger: does `e` contain a (setcar/setcdr (var
 * name) ..) anywhere INSIDE a while loop? A precise fresh cell may be strong-
 * updated only in straight-line code; a heap mutation under an unknown trip
 * count is a SUMMARY (the proven k=0 weak-update path). This is a STATIC
 * program-structure property (it scans the AST shape, never a runtime value),
 * so the precise-vs-summary classification stays static. `in_loop` becomes true
 * once we descend into a while body. */
static bool cons_mut_in_loop_x(Expr *e, const char *name, bool in_loop) {
    if (!e) return false;
    if (in_loop && (e->kind == E_SETCAR || e->kind == E_SETCDR)
        && e->a && e->a->kind == E_VAR && strcmp(e->a->name, name)==0)
        return true;
    bool il = in_loop || e->kind == E_WHILE;
    if (cons_mut_in_loop_x(e->a, name, il) ||
        cons_mut_in_loop_x(e->b, name, il) ||
        cons_mut_in_loop_x(e->c, name, il)) return true;
    for (int i=0;i<e->nkids;i++) if (cons_mut_in_loop_x(e->kids[i], name, il)) return true;
    return false;
}

/* ---- specialization value: STATIC int, or DYNAMIC residual expr --------- */
/* For arrays we also carry a static-array body inside the env cell. */
typedef struct {
    bool  is_static;
    int64_t sval;     /* if static */
    Expr *dexp;       /* if dynamic: residual expression (owned) */
    /* ---- RUNG 3: MULTI-TARGET POINTERS (weak update) -------------------
     * is_ptr distinguishes a pointer VALUE from a plain int. A SINGLETON
     * pointer is is_static=true,is_ptr=true,sval=loc-id (rung 1/2 fast path,
     * unchanged). A MULTI-TARGET pointer (p=(if dyn-cond (addr x) (addr y)))
     * is is_static=false,is_ptr=true with dexp = a residual SELECT TREE whose
     * leaves are (addr name) nodes — the points-to SET is the static set of
     * leaf names (compile-time program structure); the SELECTION (which leaf)
     * is dynamic and residualizes. deref/setp DISTRIBUTE over the leaves:
     *   (deref p)  -> select-tree with each (addr n) leaf -> n's residual read
     *   (setp p e) -> WEAK UPDATE: every leaf name forced dynamic + a residual
     *                 select-tree of per-leaf (set n e). NO loc-id ever leaks. */
    bool  is_ptr;     /* this SVal is a pointer (singleton or multi-target)  */
} SVal;

static SVal stat(int64_t v) { SVal s; s.is_static=true; s.sval=v; s.dexp=NULL; s.is_ptr=false; return s; }
static SVal dyn(Expr *e)    { SVal s; s.is_static=false; s.sval=0; s.dexp=e;   s.is_ptr=false; return s; }
static SVal stat_ptr(int64_t lid){ SVal s=stat(lid); s.is_ptr=true; return s; }  /* singleton */
static SVal dyn_ptr(Expr *sel)   { SVal s=dyn(sel);  s.is_ptr=true; return s; }   /* multi-target */

/* coerce an SVal to a residual expression (used when residualizing).
 * Deep-COPY so every Expr node in the residual tree has exactly one owner — a
 * dynamic SVal (e.g. a variable placeholder) may be coerced at many use sites,
 * and the final residual must be a tree, not a DAG (single-owner => clean free,
 * and re-emittable CMsub). The SVal's own dexp is the master copy. */
static Expr *copy_expr(Expr *e);   /* fwd */
static Expr *to_exp(SVal v) { return v.is_static ? mk_int(v.sval) : copy_expr(v.dexp); }

/* ---- specialization environment ----------------------------------------
 * Each cell binds a CMsub name. Scalars: SVal. Arrays: either a STATIC array
 * (known length + element SVals, all static) or a DYNAMIC array (lifted: it
 * lives under a residual variable name `rname` emitted into the residual). */
typedef struct {
    char    *name;       /* source name (owned)                       */
    bool     is_array;
    bool     went_dynamic; /* a static scalar got a dynamic `set`      */
    /* scalar */
    SVal     sv;
    /* static array */
    bool     arr_static; /* true: static array with known contents    */
    int64_t *acontent;   /* element values (static array)             */
    int64_t  alen;
    /* dynamic array */
    char    *rname;      /* residual variable name for a lifted array */
    /* ---- STRUCTS (per-field binding times) ----------------------------
     * A struct is NF cells with INDEPENDENT static/dynamic status (the
     * partially-static property: one field going dynamic must NOT force the
     * others). is_struct distinguishes from a plain array. A field that is
     * static folds (value in acontent); a field that goes dynamic flows
     * through a residual struct declared lazily under `rname` (snew/sget/sset
     * in the residual), per-field. */
    bool     is_struct;  /* true: this cell is a fixed-shape struct      */
    bool    *fld_static; /* per-field: 1 if field value is static (foldable) */
    bool     sdeclared;  /* true once the residual (snew rname NF 0) is emitted */
    /* ---- HEAP k>=1: PRECISE (fresh, non-summarized) CONS CELL ----------
     * A let-local `(cons a b)` that does NOT escape into a loop/cdr-chain is a
     * PRECISE cell: a 2-field struct with a STATIC shape. Its two fields carry
     * INDEPENDENT binding-time SVals (car_v/cdr_v) so (car p)/(cdr p) FOLD when
     * that field is static — exactly like sget on a partially-static struct.
     * The cell still has IDENTITY (one residual allocation under `name`), so a
     * dynamic field flows through the residual (cons <car> <cdr>); a static
     * field never touches it. (setcar p v)/(setcdr p v) STRONG-update the field.
     * is_cell is a STATIC classification (a let-local fresh cons, not forced
     * dynamic) — precisely the precise-vs-summary trigger. When the let-var is
     * force-dynamic (assigned in a loop / escapes), is_cell stays false and the
     * proven k=0 SUMMARY path (every access residualizes) applies unchanged. */
    bool     is_cell;    /* true: precise fresh cons cell (2-field, foldable) */
    SVal     car_v;      /* car field's binding-time value */
    SVal     cdr_v;      /* cdr field's binding-time value */
} SCell;

typedef struct {
    SCell *cells;
    int    n, cap;
} SEnv;

static void senv_init(SEnv *e){ e->cells=NULL; e->n=0; e->cap=0; }
static int senv_find(SEnv *e, const char *n) {
    for (int i=e->n-1;i>=0;i--) if (strcmp(e->cells[i].name,n)==0) return i;
    return -1;
}
static int senv_push(SEnv *e) {
    if (e->n==e->cap){ e->cap=e->cap?e->cap*2:8; e->cells=realloc(e->cells,sizeof(SCell)*(size_t)e->cap); if(!e->cells) mx_die("oom"); }
    SCell *c=&e->cells[e->n]; memset(c,0,sizeof *c); return e->n++;
}
static void scell_free_payload(SCell *c){ free(c->name); free(c->acontent); free(c->rname); free(c->fld_static); }
static void senv_pop_to(SEnv *e,int mark){ while(e->n>mark){ scell_free_payload(&e->cells[--e->n]); } }

/* ---- fresh residual names ----------------------------------------------- */
static int g_gensym = 0;
static char *gensym(const char *prefix) {
    char buf[64]; snprintf(buf,sizeof buf,"%s_%d",prefix,g_gensym++);
    return sdup(buf);
}

/* ---- the residual function table (memoized polyvariants) ---------------- */
struct Memo {
    char    *origname;     /* source function name        */
    int64_t *statkey;      /* static-arg values, in param order; sentinel via mask */
    bool    *statmask;     /* which params were static    */
    int      nparams;
    bool    *argdyn;       /* which args are PASSED at runtime to the variant
                            * (= dynamic param, or a static-but-mutated param);
                            * the residual call supplies exactly these.        */
    char    *resname;      /* emitted residual function name */
    Func    *resfunc;      /* the emitted Func (may be NULL while in-progress) */
};
typedef struct Memo Memo;
typedef struct Block Block;

typedef struct {
    Program *src;          /* original program            */
    Func   **out;          /* residual funcs collected     */
    int      nout, outcap;
    Memo    *memo;
    int      nmemo, memocap;
    int      unfold_budget;
    /* per-function-body specialization fixpoint state: */
    NameSet *forced;       /* names to bind DYNAMIC from scope entry  */
    NameSet *flipped;      /* names discovered to flip static->dynamic */
    Block   *preamble;     /* hoist target for lifted-array declarations:
                            * a lifted array's `anew`+static inits go here so
                            * the array is in scope for the WHOLE function body
                            * (matching the source array's scope). */
} MixCtx;

static Func *src_func(Program *p, const char *n) {
    for (int i=0;i<p->nfuncs;i++) if (strcmp(p->funcs[i]->name,n)==0) return p->funcs[i];
    return NULL;
}

/* ---- residual sequencing helper: collect side-effecting residual stmts -- */
/* We thread emitted residual statements through a "block" the specializer is
 * building. To keep this simple and correct, spec() returns an SVal and may
 * APPEND residual statements to a current block via the env's block pointer. */
struct Block {
    Expr **stmts;
    int    n, cap;
};

static void blk_init(Block *b){ b->stmts=NULL; b->n=0; b->cap=0; }
static void blk_add(Block *b, Expr *s){
    if (!s) return;
    if (b->n==b->cap){ b->cap=b->cap?b->cap*2:8; b->stmts=realloc(b->stmts,sizeof(Expr*)*(size_t)b->cap); if(!b->stmts) mx_die("oom"); }
    b->stmts[b->n++]=s;
}
/* turn a block + final expr into a single residual expr (do ...) */
static Expr *blk_finish(Block *b, Expr *final) {
    if (b->n==0) { free(b->stmts); return final; }
    Expr *e = mk(E_DO);
    e->nkids = b->n + 1;
    e->kids = xm(sizeof(Expr*)*(size_t)e->nkids);
    for (int i=0;i<b->n;i++) e->kids[i]=b->stmts[i];
    e->kids[b->n] = final;
    free(b->stmts);
    return e;
}

/* The "current block" lives in the MixCtx-like thread; we pass it explicitly. */
typedef struct {
    MixCtx *cx;
    Block  *blk;     /* current residual statement sink */
} ST;

/* ---- lifting a static array to a dynamic (residual) array --------------- */
/* Emits:  (anew RNAME len init) followed by (aset RNAME i v) for each element
 * (we just set every cell to its current static value; init can be 0). */
static void lift_array(ST *st, SEnv *env, int ci) {
    SCell *c = &env->cells[ci];
    if (!c->is_array || !c->arr_static) return;   /* already dynamic or scalar */
    char *rn = gensym("arr");
    /* The declaration + static element inits are HOISTED to the function-level
     * preamble so the residual array is in scope for the whole function body
     * (a lift can fire deep inside a let/loop, but the source array's scope is
     * the enclosing block — hoisting to the preamble conservatively covers it).
     * Inits captured here are the array's static contents AT THE LIFT POINT. */
    Block *pre = st->cx->preamble ? st->cx->preamble : st->blk;
    Expr *an = mk(E_ANEW); an->name = sdup(rn);
    an->a = mk_int(c->alen); an->b = mk_int(0);
    blk_add(pre, an);
    for (int64_t i=0;i<c->alen;i++) {
        if (c->acontent[i]==0) continue;          /* already 0 from init */
        Expr *as = mk(E_ASET); as->name = sdup(rn);
        as->a = mk_int(i); as->b = mk_int(c->acontent[i]);
        blk_add(pre, as);
    }
    c->arr_static = false;
    free(c->acontent); c->acontent=NULL; c->alen=0;
    c->rname = rn;
}

/* ---- STRUCTS: ensure the residual struct (snew rname NF 0) exists --------- */
/* Lazily emits the residual struct declaration the FIRST time any field needs to
 * be dynamic. Static fields never reference it; only dynamic-field sset/sget do.
 * Hoisted to the preamble so the struct is in scope for the whole function body. */
static void ensure_struct_decl(ST *st, SCell *c) {
    if (c->sdeclared) return;
    if (!c->rname) c->rname = gensym("st");
    Block *pre = st->cx->preamble ? st->cx->preamble : st->blk;
    Expr *sn = mk(E_SNEW); sn->name = sdup(c->rname); sn->ival = c->alen;
    sn->a = mk_int(0);
    blk_add(pre, sn);
    c->sdeclared = true;
}

/* Before residualizing a loop with an unknown trip count, every variable the
 * body assigns must be DYNAMIC for the whole loop. Mark each such var: a static
 * scalar is recorded as a flip (the per-body fixpoint then re-binds it dynamic
 * from its declaration) and marked dynamic in the live env; a static array is
 * lifted to a residual array. Returns true if any NEW flip was introduced. */
static bool force_loop_vars_dynamic(MixCtx *cx, SEnv *env, Expr *body) {
    NameSet asg; memset(&asg,0,sizeof asg);
    collect_assigned(body, &asg);
    bool any=false;
    /* a store-through-pointer in the body may hit any live scalar -> force them
     * all dynamic (conservative aliasing soundness; pointer target is dynamic). */
    if (has_setp(body)) {
        for (int i=0;i<env->n;i++) {
            SCell *c=&env->cells[i];
            if (c->is_array || c->went_dynamic || !c->sv.is_static) continue;
            c->went_dynamic = true;
            c->sv = dyn(mk_var(c->name));
            if (cx->flipped && ns_add(cx->flipped, c->name)) any=true;
        }
    }
    for (int k=0;k<asg.n;k++) {
        int i = senv_find(env, asg.v[k]);
        if (i < 0) continue;
        SCell *c = &env->cells[i];
        if (c->is_struct) {
            /* a struct field mutated under a dynamic-trip loop must be dynamic for
             * the whole loop: if ANY field is still static, record a flip so the
             * fixpoint re-specializes with this name forced -> E_SNEW makes every
             * field dynamic from the start (consults `forced`). */
            bool any_static=false;
            for (int64_t f=0; f<c->alen; f++) if (c->fld_static[f]) { any_static=true; break; }
            if (any_static && cx->flipped && ns_add(cx->flipped, asg.v[k])) any=true;
            continue;
        }
        if (c->is_array) {
            if (c->arr_static) {
                /* must be dynamic from its `anew`: record flip so the fixpoint
                 * re-specializes with this name forced -> E_ANEW emits a dynamic
                 * array (consults `forced`). */
                if (cx->flipped && ns_add(cx->flipped, asg.v[k])) any=true;
            }
            continue;
        }
        if (c->sv.is_static && !c->went_dynamic) {
            c->went_dynamic = true;
            c->sv = dyn(mk_var(c->name));
            if (cx->flipped && ns_add(cx->flipped, asg.v[k])) any=true;
        }
    }
    ns_free(&asg);
    return any;
}

/* ---- RUNG 3 multi-target pointer helpers --------------------------------
 * A pointer SVal's "address selector" is an Expr tree whose leaves are
 * (addr name) and whose internal nodes are (if cond t e). For a SINGLETON
 * static pointer (stat_ptr lid) the selector is a single (addr <name(lid)>).
 * For a multi-target pointer (dyn_ptr sel) the selector IS sel (already such
 * a tree). The leaf NAMES are the static points-to SET; the (if cond ...)
 * structure carries the dynamic SELECTION. */
static Expr *ptr_selector(SEnv *env, SVal p){
    if (p.is_static){                       /* singleton: (addr name(lid)) */
        int i=(int)p.sval; Expr *a=mk(E_ADDR);
        a->name = (i>=0 && i<env->n) ? sdup(env->cells[i].name) : sdup("_oob");
        return a;
    }
    return copy_expr(p.dexp);               /* multi-target: the select tree */
}
/* distribute (deref .) over an address-selector tree: each (addr n) leaf
 * becomes n's residual READ (env cell's current SVal coerced to an Expr),
 * each (if c t e) stays an (if c <deref t> <deref e>). NO loc-id leaks: the
 * residual references the pointee VARIABLES by name. */
static Expr *deref_selector(SEnv *env, Expr *sel){
    if (sel->kind==E_ADDR){
        int i=senv_find(env,sel->name);
        if (i<0 || env->cells[i].is_array) { Expr *d=mk(E_DEREF); d->a=copy_expr(sel); return d; }
        return to_exp(env->cells[i].sv);    /* (var n) since weak-update forced it dynamic, or its const */
    }
    if (sel->kind==E_IF){
        Expr *r=mk(E_IF); r->a=copy_expr(sel->a);
        r->b=deref_selector(env,sel->b); r->c=deref_selector(env,sel->c); return r;
    }
    Expr *d=mk(E_DEREF); d->a=copy_expr(sel); return d;   /* unknown: residualize raw */
}
/* force a named env cell DYNAMIC (weak-update side effect): its static value
 * is now unknown, so a later (var n) read residualizes. Idempotent. */
static void force_cell_dynamic(MixCtx *cx, SEnv *env, const char *name){
    int i=senv_find(env,name);
    if (i<0 || env->cells[i].is_array) return;
    if (env->cells[i].sv.is_static && !env->cells[i].went_dynamic){
        env->cells[i].went_dynamic = true;
        env->cells[i].sv = dyn(mk_var(name));
        if (cx->flipped) ns_add(cx->flipped, name);
    } else if (!env->cells[i].went_dynamic){
        env->cells[i].went_dynamic = true;
        env->cells[i].sv = dyn(mk_var(name));
    }
}
/* distribute (setp . v) over an address-selector tree as a WEAK UPDATE: every
 * leaf (addr n) becomes (set n v) and n is forced dynamic; (if c t e) stays
 * (if c <store t> <store e>). The residual reflects the store; reading any
 * target afterwards residualizes (its cell is now dynamic). */
static Expr *setp_selector(MixCtx *cx, SEnv *env, Expr *sel, Expr *vexp){
    if (sel->kind==E_ADDR){
        int i=senv_find(env,sel->name);
        if (i>=0 && !env->cells[i].is_array){
            Expr *se=mk(E_SET); se->name=sdup(sel->name); se->a=copy_expr(vexp);
            force_cell_dynamic(cx,env,sel->name);
            return se;
        }
        Expr *d=mk(E_SETP); d->a=copy_expr(sel); d->b=copy_expr(vexp); return d;
    }
    if (sel->kind==E_IF){
        Expr *r=mk(E_IF); r->a=copy_expr(sel->a);
        r->b=setp_selector(cx,env,sel->b,vexp); r->c=setp_selector(cx,env,sel->c,vexp); return r;
    }
    Expr *d=mk(E_SETP); d->a=copy_expr(sel); d->b=copy_expr(vexp); return d;
}

/* ---- spec dispatch ------------------------------------------------------ */
static Memo *get_polyvariant(ST *st, const char *fname,
                             const SVal *argvals, int nargs, int depth);

static SVal spec_st(ST *st, SEnv *env, Expr *e, int depth) {
    MixCtx *cx = st->cx;
    switch (e->kind) {
    case E_INT: return stat(e->ival);
    case E_VAR: {
        int i = senv_find(env, e->name);
        if (i < 0) mx_die("mix: unbound variable");
        if (env->cells[i].is_array) mx_die("mix: array used as scalar");
        return env->cells[i].sv;
    }
    /* ---- POINTERS (rung 1): the loc-id of x is a STATIC name; *p folds to
     * the pointee's SVal (static -> constant; dynamic -> a (var x) read). The
     * loc-id is carried as a static int == the absolute SEnv index of x's cell
     * (a stable static handle, exactly like an array id), so (deref (addr x))
     * resolves to x's binding. Singleton points-to: addr names one local. */
    case E_ADDR: {
        int i = senv_find(env, e->name);
        if (i < 0) mx_die("mix: addr of unbound variable");
        if (env->cells[i].is_array) mx_die("mix: addr of array name");
        return stat_ptr((int64_t)i);              /* static singleton loc-id */
    }
    case E_DEREF: {
        SVal p = spec_st(st, env, e->a, depth);
        if (p.is_static) {
            int i = (int)p.sval;
            if (i < 0 || i >= env->n) return stat(0);     /* OOB -> 0 */
            if (env->cells[i].is_array) mx_die("mix: deref of array cell");
            return env->cells[i].sv;                       /* fold OR (var x) */
        }
        /* RUNG 3: MULTI-TARGET pointer (dynamic selection over a static set) ->
         * RESIDUALIZE by distributing the deref over the address-selector tree:
         * (if c (var x) (var y)). Can't fold (selection dynamic). */
        if (p.is_ptr){
            Expr *r = deref_selector(env, p.dexp);
            return dyn(r);
        }
        { Expr *d = mk(E_DEREF); d->a = to_exp(p);   /* dynamic ptr: residualize */
          return dyn(d); }
    }
    case E_SETP: {
        /* (setp p e) == *p = e. p a static loc-id (singleton points-to) -> strong
         * update of the pointee cell (which IS the pointee variable's cell, so a
         * later read of the VARIABLE sees the change). Static value -> fold;
         * dynamic value -> residualize (set <pointee> v) + flip the variable to
         * dynamic (its went_dynamic flag, so a later (var x) read residualizes —
         * aliasing-to-the-variable soundness). Mirrors E_SET keyed by loc-id. */
        SVal p = spec_st(st, env, e->a, depth);
        if (p.is_static) {
            int i = (int)p.sval;
            if (i < 0 || i >= env->n) {
                SVal v = spec_st(st, env, e->b, depth);  /* OOB store -> no-op */
                return v;
            }
            if (env->cells[i].is_array) mx_die("mix: setp through array cell");
            bool was_static = env->cells[i].sv.is_static;
            SVal v = spec_st(st, env, e->b, depth);
            if (v.is_static && !env->cells[i].went_dynamic) {
                env->cells[i].sv = v;                 /* strong update -> static */
                return v;
            }
            if (was_static && !env->cells[i].went_dynamic) {
                env->cells[i].went_dynamic = true;
                if (st->cx->flipped) ns_add(st->cx->flipped, env->cells[i].name);
            }
            Expr *se = mk(E_SET); se->name = sdup(env->cells[i].name); se->a = to_exp(v);
            blk_add(st->blk, se);
            env->cells[i].sv = dyn(mk_var(env->cells[i].name));
            return v;
        }
        /* RUNG 3: MULTI-TARGET pointer -> WEAK UPDATE. The static points-to
         * SET is the selector's leaf names; the runtime selection picks ONE,
         * but we don't know which, so CONSERVATIVELY mark EVERY target dynamic
         * and residualize a per-leaf store distributed over the selection:
         * (if c (set x v) (set y v)). Reading any target afterward residualizes
         * (its cell is now dynamic). This is the soundness core. */
        if (p.is_ptr){
            SVal v = spec_st(st, env, e->b, depth);
            Expr *vexp = to_exp(v);
            Expr *store = setp_selector(cx, env, p.dexp, vexp);
            blk_add(st->blk, store);
            free_expr_local(vexp);
            return v;
        }
        { SVal v = spec_st(st, env, e->b, depth);    /* dynamic ptr: residualize */
          Expr *d = mk(E_SETP); d->a = to_exp(p); d->b = to_exp(v); return dyn(d); }
    }
    /* ---- HEAP / RECURSIVE DATA (the wall): k=0 allocation-site summary -----
     * A cons SITE is a STATIC program point; every concrete cell allocated there
     * shares ONE abstract summary location. The contents of a summary node are
     * DYNAMIC (we never know which concrete cell we hold / its value), so:
     *   (cons a b)   -> residualize (cons <a> <b>): a DYNAMIC pointer value. The
     *                   allocation SITE (the program point) stays a static piece
     *                   of program structure — it is the residual node's identity,
     *                   not a runtime value. cnode never sees a heap VALUE.
     *   (car p)/(cdr p) -> RESIDUALIZE the read (summary contents = don't-know),
     *                   exactly like rung-3 multi-target deref. Returns dynamic.
     *   (setcar p v)/(setcdr p v) -> WEAK update the summary cell: residualize
     *                   the store; the cell's contents were already dynamic.
     * Following a cdr that points back to the same site stays at the same static
     * abstract location (a self-loop in the static shape graph) — finite.
     * This is the SOUND base model: summary node => every access residualizes.
     * The static SHAPE (which cons sites, how their cdrs link) is recovered as
     * program structure in the residual; the CONTENTS flow dynamically. */
    case E_CONS: {
        SVal a = spec_st(st, env, e->a, depth);
        SVal b = spec_st(st, env, e->b, depth);
        Expr *d = mk(E_CONS); d->a = to_exp(a); d->b = to_exp(b);
        return dyn(d);                         /* summary pointer: dynamic */
    }
    case E_CAR: {
        /* k>=1: (car p) on a PRECISE fresh cell FOLDS the car field if static
         * (like sget). On a dynamic field, residualize (car p) but the cell
         * keeps identity (its residual (cons ..) is needed -> mark sdeclared).
         * On a summary (non-precise) value, the proven k=0 read residualizes. */
        if (e->a->kind == E_VAR) {
            int i = senv_find(env, e->a->name);
            if (i >= 0 && env->cells[i].is_cell) {
                SVal f = env->cells[i].car_v;
                if (f.is_static) return f;            /* FOLD */
                env->cells[i].sdeclared = true;       /* cell must be allocated */
                Expr *d = mk(E_CAR); d->a = mk_var(e->a->name); return dyn(d);
            }
        }
        SVal p = spec_st(st, env, e->a, depth);
        Expr *d = mk(E_CAR); d->a = to_exp(p); /* summary read residualizes */
        return dyn(d);
    }
    case E_CDR: {
        if (e->a->kind == E_VAR) {
            int i = senv_find(env, e->a->name);
            if (i >= 0 && env->cells[i].is_cell) {
                SVal f = env->cells[i].cdr_v;
                if (f.is_static) return f;            /* FOLD */
                env->cells[i].sdeclared = true;
                Expr *d = mk(E_CDR); d->a = mk_var(e->a->name); return dyn(d);
            }
        }
        SVal p = spec_st(st, env, e->a, depth);
        Expr *d = mk(E_CDR); d->a = to_exp(p); /* summary read residualizes */
        return dyn(d);
    }
    case E_SETCAR: {
        /* k>=1: (setcar p v) on a PRECISE cell STRONG-updates the car field
         * (fold a static v, no residual store) — like sset. On a summary, the
         * proven k=0 WEAK update residualizes the store. */
        if (e->a->kind == E_VAR) {
            int i = senv_find(env, e->a->name);
            if (i >= 0 && env->cells[i].is_cell) {
                SVal v = spec_st(st, env, e->b, depth);
                if (v.is_static) { env->cells[i].car_v = v; return v; } /* strong, fold */
                /* dynamic value: the field goes dynamic; the cell must be
                 * allocated, and the store residualizes into the body block. */
                env->cells[i].car_v = dyn(mk_var("_dummy"));  /* mark dynamic */
                env->cells[i].sdeclared = true;
                Expr *d = mk(E_SETCAR); d->a = mk_var(e->a->name); d->b = to_exp(v);
                blk_add(st->blk, d);
                return v;
            }
        }
        SVal p = spec_st(st, env, e->a, depth);
        SVal v = spec_st(st, env, e->b, depth);
        Expr *d = mk(E_SETCAR); d->a = to_exp(p); d->b = to_exp(v);
        blk_add(st->blk, d);                   /* weak update: residual store */
        return v;
    }
    case E_SETCDR: {
        if (e->a->kind == E_VAR) {
            int i = senv_find(env, e->a->name);
            if (i >= 0 && env->cells[i].is_cell) {
                SVal v = spec_st(st, env, e->b, depth);
                if (v.is_static) { env->cells[i].cdr_v = v; return v; }
                env->cells[i].cdr_v = dyn(mk_var("_dummy"));
                env->cells[i].sdeclared = true;
                Expr *d = mk(E_SETCDR); d->a = mk_var(e->a->name); d->b = to_exp(v);
                blk_add(st->blk, d);
                return v;
            }
        }
        SVal p = spec_st(st, env, e->a, depth);
        SVal v = spec_st(st, env, e->b, depth);
        Expr *d = mk(E_SETCDR); d->a = to_exp(p); d->b = to_exp(v);
        blk_add(st->blk, d);                   /* weak update: residual store */
        return v;
    }
    case E_BINOP: {
        SVal a = spec_st(st, env, e->a, depth);
        SVal b = spec_st(st, env, e->b, depth);
        if (a.is_static && b.is_static)
            return stat(cmpe_apply_binop(e->bop, a.sval, b.sval));
        return dyn(mk_binop(e->bop, to_exp(a), to_exp(b)));
    }
    case E_IF: {
        SVal c = spec_st(st, env, e->a, depth);
        if (c.is_static)                          /* prune untaken branch */
            return spec_st(st, env, c.sval ? e->b : e->c, depth);
        /* dynamic cond: residualize both branches into their own sub-blocks.
         * Each branch may have side effects/array lifts; build nested do's. */
        Expr *ce = to_exp(c);
        Block tb, eb; blk_init(&tb); blk_init(&eb);
        ST stt = { cx, &tb }; SVal tv = spec_st(&stt, env, e->b, depth);
        ST ste = { cx, &eb }; SVal ev = spec_st(&ste, env, e->c, depth);
        /* RUNG 3: if BOTH branches are POINTERS, the if's value is a MULTI-
         * TARGET pointer. Build the address-selector (if cond <addr-tree-t>
         * <addr-tree-e>) — the points-to SET (leaf names) is static, the
         * selection dynamic. We do NOT residualize the int loc-ids (unsound);
         * the deref/setp distribute over this tree by NAME. Only valid when
         * neither branch emitted residual statements (a pure address pick). */
        if (tv.is_ptr && ev.is_ptr && tb.n==0 && eb.n==0){
            Expr *r = mk(E_IF); r->a = ce;
            r->b = ptr_selector(env, tv); r->c = ptr_selector(env, ev);
            free(tb.stmts); free(eb.stmts);
            return dyn_ptr(r);
        }
        Expr *te = blk_finish(&tb, to_exp(tv));
        Expr *ee = blk_finish(&eb, to_exp(ev));
        Expr *r = mk(E_IF); r->a = ce; r->b = te; r->c = ee;
        return dyn(r);
    }
    case E_LET: {
        /* ---- HEAP k>=1: PRECISE FRESH CONS CELL --------------------------
         * A let-local whose init is a (cons a b) and whose name is NOT
         * force-dynamic (not assigned/escaped in a loop) is a PRECISE cell:
         * its two fields fold independently (car_v/cdr_v), like a 2-field
         * struct. The cell keeps IDENTITY (one residual (let p (cons ..) ..))
         * so a dynamic field round-trips correctly; a static field FOLDS at
         * (car p)/(cdr p). The precise-vs-summary decision is STATIC (init is
         * a cons AND name not forced) — the trigger. A forced name (loop/
         * escape) skips this and takes the proven k=0 SUMMARY path below. */
        bool name_forced = st->cx->forced && ns_has(st->cx->forced, e->name);
        if (e->a->kind == E_CONS && !name_forced
            && !cons_mut_in_loop_x(e->b, e->name, false)) {
            SVal av = spec_st(st, env, e->a->a, depth);
            SVal bv = spec_st(st, env, e->a->b, depth);
            int mark_c = env->n;
            int ci_c = senv_push(env);
            env->cells[ci_c].name = sdup(e->name);
            env->cells[ci_c].is_cell = true;
            env->cells[ci_c].car_v = av;
            env->cells[ci_c].cdr_v = bv;
            /* the cell's own scalar SVal is the residual pointer (var name): a
             * (var p) use that is NOT a car/cdr/setcar/setcdr operand (e.g.
             * passed to a call, or stored) makes the cell ESCAPE — it is then
             * a summary from that use on (handled by to_exp + the read).      */
            env->cells[ci_c].sv = dyn(mk_var(e->name));
            Block cb; blk_init(&cb);
            ST cst = { st->cx, &cb };
            SVal cr = spec_st(&cst, env, e->b, depth);
            /* sdeclared is set iff a dynamic-field read/store needed the residual
             * cell. If not, and the body emitted no statements, the cell never
             * materialized — every access folded — so drop the let entirely. */
            bool cell_used = env->cells[ci_c].sdeclared;
            if (!cell_used && cb.n==0) {
                senv_pop_to(env, mark_c);
                return cr;
            }
            Expr *cbody = blk_finish(&cb, to_exp(cr));
            /* The residual cons init uses the ORIGINAL cons-time field exprs
             * (av/bv) — NOT the final car_v/cdr_v — because dynamic field
             * mutations are reflected by residual (setcar/setcdr p ..) stores in
             * the body; the cell's field at allocation time IS the init value.  */
            Expr *cons_e = mk(E_CONS); cons_e->a = to_exp(av); cons_e->b = to_exp(bv);
            Expr *cle = mk(E_LET); cle->name = sdup(e->name);
            cle->a = cons_e; cle->b = cbody;
            senv_pop_to(env, mark_c);
            return dyn(cle);
        }
        SVal v0 = spec_st(st, env, e->a, depth);
        /* Decide binding-time of the let var. It is bound DYNAMIC if its init is
         * dynamic, OR it is in the forced set (a prior fixpoint pass found it
         * flips static->dynamic, so it must be declared as a residual let). */
        bool force_dyn = st->cx->forced && ns_has(st->cx->forced, e->name);
        int mark = env->n;
        int ci = senv_push(env);
        env->cells[ci].name = sdup(e->name);
        SVal init_v = v0;
        if (force_dyn && v0.is_static) {
            /* declare residual let initialized to the static init value */
            env->cells[ci].sv = dyn(mk_var(e->name));
            env->cells[ci].went_dynamic = true;
        } else if (!v0.is_static) {
            /* DYNAMIC init -> the cell must reference the DECLARED let variable,
             * NOT the init expression itself. Otherwise each (var name) use
             * deep-COPIES the init, which is unsound for a value with IDENTITY or
             * side effects — e.g. a (cons ...) heap cell: duplicating it would
             * make distinct cells, so a (setcar p v) and a later (car p) would
             * touch DIFFERENT cells. Binding to (var name) keeps ONE allocation
             * shared across all uses (the heap-rung aliasing fix). */
            env->cells[ci].sv = dyn(mk_var(e->name));
        } else {
            env->cells[ci].sv = v0;
        }
        bool dyn_binding = !env->cells[ci].sv.is_static;
        /* specialize body into its OWN block so emitted (set name ...) etc. are
         * scoped under this let in the residual. */
        Block bb; blk_init(&bb);
        ST bst = { st->cx, &bb };
        SVal r = spec_st(&bst, env, e->b, depth);
        if (!dyn_binding && env->cells[ci].sv.is_static && bb.n==0) {
            /* fully static let with no residual body statements -> just value */
            senv_pop_to(env, mark);
            return r;   /* (bb empty; r is the static/residual value)         */
        }
        Expr *body_e = blk_finish(&bb, to_exp(r));
        Expr *le = mk(E_LET); le->name = sdup(e->name);
        le->a = to_exp(init_v);
        le->b = body_e;
        senv_pop_to(env, mark);
        /* the let is itself a statement-bearing residual expression; its value
         * is the let. Emit nothing to outer block here — caller decides. */
        return dyn(le);
    }
    case E_DO: {
        /* sequence: side-effecting statements get appended to current block;
         * value is last. Statics with no effect vanish. */
        SVal last = stat(0);
        for (int i=0;i<e->nkids;i++) {
            SVal v = spec_st(st, env, e->kids[i], depth);
            if (i < e->nkids-1) {
                /* non-final: keep only if residual (has potential side effect) */
                if (!v.is_static) blk_add(st->blk, v.dexp);
            } else last = v;
        }
        return last;
    }
    case E_WHILE: {
        /* STATIC UNROLLING vs RESIDUALIZATION.
         * We attempt to run the loop NOW (unroll): if the condition is static
         * each iteration we execute the body inline. If the condition is or
         * becomes DYNAMIC, the loop has an unknown trip count, so every variable
         * the body mutates must be DYNAMIC for the whole loop (a static value
         * carried across an unknown number of iterations is unsound). We force
         * those loop-carried vars dynamic (recorded as flips); if that produced
         * NEW flips, the per-body fixpoint will re-specialize from scratch with
         * them dynamic and the residual built on THIS pass is discarded — so we
         * may emit a (correct-once-stable) residual loop unconditionally. */
        long bound = cx->unfold_budget;
        long iters = 0;
        for (;;) {
            SVal c = spec_st(st, env, e->a, depth);
            bool residualize = !c.is_static;
            if (c.is_static && !c.sval) return stat(0);   /* static false: done */
            if (c.is_static && iters++ >= bound) {
                /* A statically-true loop exceeded the unroll budget. Partially
                 * unrolling then residualizing the remainder would need to seed
                 * the residual loop with the mid-unroll state — instead of risk-
                 * ing an unsound seed we REFUSE (soundness over optimization).
                 * Raise unfold_budget to unroll further. */
                mx_die("mix: static loop exceeded unroll budget (raise it)");
            }
            if (residualize) {
                /* force loop-carried (body-assigned) vars dynamic for the loop */
                force_loop_vars_dynamic(cx, env, e->b);
                /* (re)specialize cond + body as a residual while. When all loop
                 * vars are already dynamic (stable fixpoint) this is correct;
                 * otherwise it is discarded by the fixpoint. */
                Block cb; blk_init(&cb);
                ST stc = { cx, &cb };
                SVal cc = spec_st(&stc, env, e->a, depth);
                Expr *cond_e = blk_finish(&cb, to_exp(cc));
                Block bb; blk_init(&bb);
                ST stb = { cx, &bb };
                SVal bv = spec_st(&stb, env, e->b, depth);
                Expr *body_e = blk_finish(&bb, to_exp(bv));
                Expr *w = mk(E_WHILE); w->a = cond_e; w->b = body_e;
                blk_add(st->blk, w);
                return stat(0);
            }
            /* static true: execute one iteration inline (unroll). The body's
             * residual value (e.g. a dynamic `let` wrapping side effects) must
             * be emitted into the current block, not discarded. */
            SVal bvu = spec_st(st, env, e->b, depth);
            if (!bvu.is_static) blk_add(st->blk, bvu.dexp);
        }
    }
    case E_SET: {
        int i = senv_find(env, e->name);
        if (i < 0) mx_die("mix: set of unbound variable");
        if (env->cells[i].is_array) mx_die("mix: set of array");
        bool was_static = env->cells[i].sv.is_static;
        SVal v = spec_st(st, env, e->a, depth);
        if (v.is_static && !env->cells[i].went_dynamic) {
            env->cells[i].sv = v;                 /* pure static update, no emit */
            return v;
        }
        /* dynamic value (or var already lifted dynamic): emit (set name v).
         * The variable MUST be declared in the residual. If it was static at
         * binding time, record the flip; the per-body fixpoint re-specializes
         * with this name forced-dynamic (declared via a residual let/param). */
        if (was_static && !env->cells[i].went_dynamic) {
            env->cells[i].went_dynamic = true;
            if (st->cx->flipped) ns_add(st->cx->flipped, e->name);
        }
        Expr *se = mk(E_SET); se->name = sdup(e->name); se->a = to_exp(v);
        blk_add(st->blk, se);
        env->cells[i].sv = dyn(mk_var(e->name)); /* subsequent reads -> var ref */
        return dyn(mk_var(e->name));
    }
    case E_ANEW: {
        SVal len = spec_st(st, env, e->a, depth);
        SVal ini = spec_st(st, env, e->b, depth);
        /* anew introduces a new binding in the current frame (a fresh cell;
         * an existing same-name binding is simply shadowed). */
        int ci = senv_push(env);
        SCell *c = &env->cells[ci];
        c->name = sdup(e->name);
        c->is_array = true;
        bool force_dyn = st->cx->forced && ns_has(st->cx->forced, e->name);
        if (!force_dyn &&
            len.is_static && ini.is_static && len.sval >= 0 && len.sval < 100000) {
            c->arr_static = true;
            c->alen = len.sval;
            c->acontent = xm(sizeof(int64_t)*(size_t)(len.sval?len.sval:1));
            for (int64_t k=0;k<len.sval;k++) c->acontent[k]=ini.sval;
            return stat(0);
        }
        /* dynamic array */
        c->arr_static = false;
        c->rname = sdup(e->name);
        Expr *an = mk(E_ANEW); an->name = sdup(e->name);
        an->a = to_exp(len); an->b = to_exp(ini);
        blk_add(st->blk, an);
        return stat(0);
    }
    case E_AREF: {
        int i = senv_find(env, e->name);
        if (i<0 || !env->cells[i].is_array) mx_die("mix: aref non-array");
        SVal idx = spec_st(st, env, e->a, depth);
        if (env->cells[i].arr_static && idx.is_static) {
            int64_t k = idx.sval;
            if (k<0 || k>=env->cells[i].alen) return stat(0);  /* OOB -> 0 */
            return stat(env->cells[i].acontent[k]);
        }
        /* dynamic access: lift static array to residual first */
        if (env->cells[i].arr_static) lift_array(st, env, i);
        Expr *ar = mk(E_AREF); ar->name = sdup(env->cells[i].rname);
        ar->a = to_exp(idx);
        return dyn(ar);
    }
    case E_ASET: {
        int i = senv_find(env, e->name);
        if (i<0 || !env->cells[i].is_array) mx_die("mix: aset non-array");
        SVal idx = spec_st(st, env, e->a, depth);
        SVal val = spec_st(st, env, e->b, depth);
        if (env->cells[i].arr_static && idx.is_static && val.is_static) {
            int64_t k = idx.sval;
            if (k>=0 && k<env->cells[i].alen) env->cells[i].acontent[k]=val.sval;
            return val;                            /* OOB -> no-op, returns val */
        }
        if (env->cells[i].arr_static) lift_array(st, env, i);
        Expr *as = mk(E_ASET); as->name = sdup(env->cells[i].rname);
        as->a = to_exp(idx); as->b = to_exp(val);
        blk_add(st->blk, as);
        return dyn(as->b ? copy_expr(as->b) : mk_int(0));
    }
    /* ---- STRUCTS (per-field binding times — the partially-static prize) ----
     * A struct is NF cells with INDEPENDENT binding times. A static field folds
     * to a constant; a dynamic field flows through a residual struct (snew/sget/
     * sset), declared lazily. Marking one field dynamic NEVER touches the others. */
    case E_SNEW: {
        SVal ini = spec_st(st, env, e->a, depth);
        int64_t nf = e->ival;                       /* STATIC field count */
        int ci = senv_push(env);
        SCell *c = &env->cells[ci];
        c->name = sdup(e->name);
        c->is_array = true; c->is_struct = true;
        c->alen = nf < 0 ? 0 : nf;
        c->acontent = xm(sizeof(int64_t)*(size_t)(c->alen?c->alen:1));
        c->fld_static = xm(sizeof(bool)*(size_t)(c->alen?c->alen:1));
        bool force_dyn = st->cx->forced && ns_has(st->cx->forced, e->name);
        for (int64_t k=0;k<c->alen;k++) {
            c->acontent[k] = ini.is_static ? ini.sval : 0;
            c->fld_static[k] = ini.is_static && !force_dyn;
        }
        c->arr_static = false;   /* structs use per-field fld_static, not arr_static */
        if (force_dyn || !ini.is_static) {
            /* a dynamic init makes every field dynamic from the start: declare the
             * residual struct and store the dynamic init into each field. */
            ensure_struct_decl(st, c);
            for (int64_t k=0;k<c->alen;k++) {
                Expr *ss = mk(E_SSET); ss->name = sdup(c->rname); ss->ival = k;
                ss->a = to_exp(ini);
                blk_add(st->blk, ss);
            }
        }
        return stat(0);
    }
    case E_SGET: {
        int i = senv_find(env, e->name);
        if (i<0 || !env->cells[i].is_struct) mx_die("mix: sget non-struct");
        int64_t f = e->ival;                        /* STATIC field literal */
        SCell *c = &env->cells[i];
        if (f<0 || f>=c->alen) return stat(0);      /* OOB field -> 0 */
        if (c->fld_static[f]) return stat(c->acontent[f]);   /* static field FOLDS */
        /* dynamic field -> residualize a (sget rname f) read. */
        ensure_struct_decl(st, c);
        Expr *sg = mk(E_SGET); sg->name = sdup(c->rname); sg->ival = f;
        return dyn(sg);
    }
    case E_SSET: {
        int i = senv_find(env, e->name);
        if (i<0 || !env->cells[i].is_struct) mx_die("mix: sset non-struct");
        int64_t f = e->ival;                        /* STATIC field literal */
        SVal val = spec_st(st, env, e->a, depth);
        SCell *c = &env->cells[i];
        if (f<0 || f>=c->alen) return val;          /* OOB field -> no-op */
        if (val.is_static) {
            /* STRONG UPDATE: this field becomes static with the new value. The
             * field can flip back to static even if it was dynamic — singleton. */
            c->acontent[f] = val.sval;
            c->fld_static[f] = true;
            return val;
        }
        /* dynamic value -> mark ONLY THIS FIELD dynamic; residualize (sset s f rv).
         * The other fields keep their binding times (per-field precision). */
        c->fld_static[f] = false;
        ensure_struct_decl(st, c);
        Expr *ss = mk(E_SSET); ss->name = sdup(c->rname); ss->ival = f;
        ss->a = to_exp(val);
        blk_add(st->blk, ss);
        return dyn(ss->a ? copy_expr(ss->a) : mk_int(0));
    }
    case E_PRINT: {
        SVal v = spec_st(st, env, e->a, depth);
        /* print is an observable effect: ALWAYS residualize so the trace is
         * preserved at runtime. (Even a static value must be printed at run
         * time to match the reference trace.) */
        Expr *pr = mk(E_PRINT); pr->a = to_exp(v);
        blk_add(st->blk, pr);
        return v;
    }
    case E_CALL: {
        /* Evaluate argument SVals. */
        int n = e->nkids;
        SVal *av = xm(sizeof(SVal)*(size_t)(n?n:1));
        for (int i=0;i<n;i++) av[i]=spec_st(st, env, e->kids[i], depth);

        Func *sf = src_func(cx->src, e->name);
        if (!sf) mx_die("mix: call of unknown function");
        if (sf->nparams != n) mx_die("mix: call arity");

        /* POLYVARIANT specialization w/ memoization on (fn, static-arg-tuple).
         * get_polyvariant returns a residual function whose params are the
         * DYNAMIC args; static args are baked in. Memoization makes a recursive
         * call with the same static config reuse the variant (termination). If
         * the depth budget is exceeded, we fall back to an ALL-DYNAMIC variant
         * (every arg residualized) which is finite (memoized once per fn) and
         * always sound. */
        Memo *variant = get_polyvariant(st, e->name, av, n, depth);
        if (!variant) {
            /* depth budget exceeded: fall back to an ALL-DYNAMIC variant (every
             * arg residualized). All-dynamic is one fixed static config, hence
             * memoized at most once per function -> recursion terminates. */
            SVal *dv = xm(sizeof(SVal)*(size_t)(n?n:1));
            for (int i=0;i<n;i++) dv[i] = dyn(to_exp(av[i]));
            variant = get_polyvariant(st, e->name, dv, n, 0);
            free(dv);
            if (!variant) mx_die("mix: cannot specialize (recursive all-dynamic?)");
            /* av is unchanged; argdyn of the all-dynamic variant is all-true. */
        }
        /* emit a residual call passing exactly the args the variant takes at
         * runtime (per its argdyn mask). A static-but-mutated param is passed
         * as its static-constant initial value. */
        Expr *ce = mk(E_CALL); ce->name = sdup(variant->resfunc->name);
        int ndyn=0; for (int i=0;i<n;i++) if (variant->argdyn[i]) ndyn++;
        ce->nkids = ndyn;
        ce->kids = ndyn? xm(sizeof(Expr*)*(size_t)ndyn) : NULL;
        int kk=0;
        for (int i=0;i<n;i++) if (variant->argdyn[i]) ce->kids[kk++]=to_exp(av[i]);
        free(av);
        return dyn(ce);
    }
    }
    mx_die("mix: bad expr kind");
}

/* ---- polyvariant memoized function specialization ----------------------- */
/* keyed by (origname, static mask + static values). Builds a residual Func
 * whose params are the DYNAMIC params of the original, specializes the body
 * with static params bound to constants and dynamic params bound to var refs. */
static Memo *memo_lookup(MixCtx *cx, const char *fname, const SVal *av, int n) {
    for (int i=0;i<cx->nmemo;i++) {
        Memo *m=&cx->memo[i];
        if (strcmp(m->origname,fname)!=0 || m->nparams!=n) continue;
        bool ok=true;
        for (int j=0;j<n;j++) {
            bool s = av[j].is_static;
            if (s != m->statmask[j]) { ok=false; break; }
            if (s && av[j].sval != m->statkey[j]) { ok=false; break; }
        }
        if (ok) return m;
    }
    return NULL;
}

static Memo *get_polyvariant(ST *st, const char *fname,
                             const SVal *av, int n, int depth) {
    MixCtx *cx = st->cx;
    Memo *hit = memo_lookup(cx, fname, av, n);
    if (hit) return hit;            /* reuse variant (in-progress or done) */
    if (depth > cx->unfold_budget) return NULL;  /* signal: use dyn fallback */

    Func *sf = src_func(cx->src, fname);

    /* A param is PASSED at runtime (argdyn) if it is dynamic, OR it is a static
     * param that the body mutates via `set` (it must become a residual variable
     * seeded with its static value). Compute that mask first. */
    bool *argdyn = xm(sizeof(bool)*(size_t)(n?n:1));
    for (int i=0;i<n;i++)
        argdyn[i] = !av[i].is_static || assigns_var(sf->body, sf->params[i]);

    /* residual function shell: one param per argdyn slot, original names. */
    Func *rf = xm(sizeof *rf); memset(rf,0,sizeof *rf);
    int ndyn=0; for (int i=0;i<n;i++) if(argdyn[i]) ndyn++;
    rf->nparams=ndyn;
    rf->params = ndyn? xm(sizeof(char*)*(size_t)ndyn):NULL;
    { int k=0; for (int i=0;i<n;i++) if(argdyn[i]) rf->params[k++]=sdup(sf->params[i]); }

    /* register memo + output entry BEFORE specializing (recursive self-calls
     * with the same static config reuse this variant -> termination). */
    if (cx->nmemo==cx->memocap){ cx->memocap=cx->memocap?cx->memocap*2:8;
        cx->memo=realloc(cx->memo,sizeof(Memo)*(size_t)cx->memocap); if(!cx->memo) mx_die("oom"); }
    Memo *m=&cx->memo[cx->nmemo++];
    memset(m,0,sizeof *m);
    m->origname=sdup(fname);
    m->nparams=n;
    m->argdyn=argdyn;
    m->statmask=xm(sizeof(bool)*(size_t)(n?n:1));
    m->statkey=xm(sizeof(int64_t)*(size_t)(n?n:1));
    for (int i=0;i<n;i++){ m->statmask[i]=av[i].is_static; m->statkey[i]=av[i].is_static?av[i].sval:0; }
    m->resname=gensym(fname);
    rf->name = sdup(m->resname);
    m->resfunc=rf;
    if (cx->nout==cx->outcap){ cx->outcap=cx->outcap?cx->outcap*2:8;
        cx->out=realloc(cx->out,sizeof(Func*)*(size_t)cx->outcap); if(!cx->out) mx_die("oom"); }
    cx->out[cx->nout++]=rf;

    /* Specialize the body with a went-dynamic FIXPOINT: a local let-var that
     * starts static but receives a dynamic `set` must be declared in the
     * residual (forced dynamic). We discover such vars, add them to `forced`,
     * and re-specialize until no new flips. Bounded by #vars (each name flips
     * at most once). Mutated PARAMS are already handled via argdyn above. */
    NameSet forced; memset(&forced,0,sizeof forced);
    Expr *be = NULL;
    for (;;) {
        NameSet flipped; memset(&flipped,0,sizeof flipped);
        NameSet *save_f = cx->forced, *save_fl = cx->flipped;
        Block   *save_pre = cx->preamble;
        Block pre; blk_init(&pre);
        cx->forced = &forced; cx->flipped = &flipped; cx->preamble = &pre;

        SEnv env; senv_init(&env);
        for (int i=0;i<n;i++){
            int ci=senv_push(&env);
            env.cells[ci].name=sdup(sf->params[i]);
            env.cells[ci].sv = argdyn[i] ? dyn(mk_var(sf->params[i]))
                                         : stat(av[i].sval);
            if (argdyn[i] && av[i].is_static) env.cells[ci].went_dynamic=true;
        }
        Block body; blk_init(&body);
        ST bst = { cx, &body };
        SVal rv = spec_st(&bst, &env, sf->body, depth+1);
        Expr *core = blk_finish(&body, to_exp(rv));
        /* prepend hoisted lifted-array declarations (the preamble) so they
         * dominate the whole body. */
        if (pre.n) {
            blk_add(&pre, core);
            Expr *seq = mk(E_DO);
            seq->nkids = pre.n;
            seq->kids = xm(sizeof(Expr*)*(size_t)pre.n);
            for (int i=0;i<pre.n;i++) seq->kids[i]=pre.stmts[i];
            be = seq;
        } else {
            be = core;
        }
        free(pre.stmts);
        senv_pop_to(&env,0); free(env.cells);

        cx->forced = save_f; cx->flipped = save_fl; cx->preamble = save_pre;

        bool added=false;
        for (int i=0;i<flipped.n;i++) if (ns_add(&forced, flipped.v[i])) added=true;
        ns_free(&flipped);
        if (!added) break;
        free_expr_local(be); be=NULL;   /* discard aborted pass's residual */
    }
    ns_free(&forced);
    rf->body = be;
    return m;
}

/* ---- residual simplification (sound clean-up of the output) -------------
 * Removes the cosmetic debris specialization leaves behind: dead `let`s whose
 * variable is unused, and pure (side-effect-free) non-final statements in a
 * `do`. This NEVER changes the computed function/trace (only drops provably
 * dead, pure code) — so the differential gate still holds. */
static bool expr_uses_var(Expr *e, const char *name) {
    if (!e) return false;
    if (e->kind==E_VAR && strcmp(e->name,name)==0) return true;
    /* set/aset/aref/anew use their NAME operand as a variable reference too */
    if ((e->kind==E_SET||e->kind==E_ASET||e->kind==E_AREF||e->kind==E_ANEW
         ||e->kind==E_SNEW||e->kind==E_SGET||e->kind==E_SSET)
        && e->name && strcmp(e->name,name)==0) return true;
    if (e->kind==E_CALL) { /* call name is a function, not a var */ }
    if (expr_uses_var(e->a,name)||expr_uses_var(e->b,name)||expr_uses_var(e->c,name))
        return true;
    for (int i=0;i<e->nkids;i++) if (expr_uses_var(e->kids[i],name)) return true;
    return false;
}
static bool expr_pure(Expr *e) {   /* no observable side effects */
    if (!e) return true;
    switch (e->kind) {
    case E_PRINT: case E_SET: case E_ASET: case E_ANEW: case E_CALL: case E_SETP:
    case E_SNEW: case E_SSET:
    case E_CONS: case E_SETCAR: case E_SETCDR:
        return false;   /* alloc/mutation/print/call may have effects (car/cdr pure) */
    default: break;
    }
    if (!expr_pure(e->a)||!expr_pure(e->b)||!expr_pure(e->c)) return false;
    for (int i=0;i<e->nkids;i++) if (!expr_pure(e->kids[i])) return false;
    return true;
}
static Expr *simplify(Expr *e) {
    if (!e) return NULL;
    e->a=simplify(e->a); e->b=simplify(e->b); e->c=simplify(e->c);
    for (int i=0;i<e->nkids;i++) e->kids[i]=simplify(e->kids[i]);

    if (e->kind==E_LET) {
        /* dead let: var unused in body and init pure -> drop the binding. */
        if (expr_pure(e->a) && !expr_uses_var(e->b, e->name)) {
            Expr *body=e->b; e->b=NULL; free_expr_local(e); return body;
        }
        return e;
    }
    if (e->kind==E_DO) {
        /* flatten a non-final child `do` into this one, and drop pure non-final
         * statements. Flattening a non-final `do` is sound: its own non-final
         * statements run for effect, its final value is discarded just as the
         * child-do as a whole would be. */
        int cap=e->nkids+4, nn=0;
        Expr **ns = xm(sizeof(Expr*)*(size_t)cap);
        for (int i=0;i<e->nkids;i++) {
            Expr *k=e->kids[i];
            bool last = (i==e->nkids-1);
            if (!last && k->kind==E_DO) {
                for (int j=0;j<k->nkids;j++) {
                    Expr *kk=k->kids[j];
                    bool kl=(j==k->nkids-1);
                    if (kl && expr_pure(kk)) { free_expr_local(kk); continue; }
                    if (!kl && expr_pure(kk)) { free_expr_local(kk); continue; }
                    if (nn==cap){cap*=2; ns=realloc(ns,sizeof(Expr*)*(size_t)cap); if(!ns)mx_die("oom");}
                    ns[nn++]=kk;
                }
                free(k->kids); k->kids=NULL; k->nkids=0; free_expr_local(k);
                continue;
            }
            if (!last && expr_pure(k)) { free_expr_local(k); continue; }
            if (nn==cap){cap*=2; ns=realloc(ns,sizeof(Expr*)*(size_t)cap); if(!ns)mx_die("oom");}
            ns[nn++]=k;
        }
        if (nn==1) { Expr *only=ns[0]; free(ns); free(e->kids); e->kids=NULL; e->nkids=0; free_expr_local(e); return only; }
        free(e->kids); e->kids=ns; e->nkids=nn;
        return e;
    }
    return e;
}

/* ---- top-level mix ------------------------------------------------------ */
Program *mix(Program *p, const Binding *binds, int nbinds, int unfold_budget) {
    g_gensym = 0;
    MixCtx cx; memset(&cx,0,sizeof cx);
    cx.src = p;
    cx.unfold_budget = unfold_budget>0?unfold_budget:100000;

    Func *main = src_func(p, "main");
    if (!main) mx_die("mix: no main");

    /* Build argument SVals for main: bound params -> static; others dynamic. */
    SVal *av = xm(sizeof(SVal)*(size_t)(main->nparams?main->nparams:1));
    for (int i=0;i<main->nparams;i++) {
        const char *pn = main->params[i];
        bool found=false;
        for (int j=0;j<nbinds;j++) if (strcmp(binds[j].name,pn)==0){ av[i]=stat(binds[j].val); found=true; break; }
        if (!found) av[i]=dyn(mk_var(pn));
    }

    /* specialize main as a polyvariant; its residual func is the new entry. */
    Block dummy; blk_init(&dummy);
    ST st = { &cx, &dummy };
    Memo *mmain = get_polyvariant(&st, "main", av, main->nparams, 0);
    free(dummy.stmts);
    free(av);
    if (!mmain) mx_die("mix: failed to specialize main");
    Func *rmain = mmain->resfunc;

    /* rename rmain -> "main" so the residual program's entry is main; but other
     * variants may collide with name "main"? gensym keeps them unique. Just
     * rename the residual main's name. */
    free(rmain->name); rmain->name = sdup("main");

    /* assemble output program: main first, then the rest (excluding rmain dup) */
    Program *out = xm(sizeof *out); memset(out,0,sizeof *out);
    out->nfuncs = cx.nout;
    out->funcs = xm(sizeof(Func*)*(size_t)(cx.nout?cx.nout:1));
    int idx=0;
    out->funcs[idx++]=rmain;
    for (int i=0;i<cx.nout;i++) if (cx.out[i]!=rmain) out->funcs[idx++]=cx.out[i];
    out->nfuncs=idx;

    /* sound residual clean-up (dead-let / pure-dead-statement elimination /
     * do-flattening), run to a small fixpoint. */
    for (int i=0;i<out->nfuncs;i++)
        for (int pass=0; pass<3; pass++)
            out->funcs[i]->body = simplify(out->funcs[i]->body);

    /* free memo bookkeeping (not the funcs) */
    for (int i=0;i<cx.nmemo;i++){ free(cx.memo[i].origname); free(cx.memo[i].statmask);
        free(cx.memo[i].statkey); free(cx.memo[i].resname); free(cx.memo[i].argdyn); }
    free(cx.memo); free(cx.out);
    return out;
}
