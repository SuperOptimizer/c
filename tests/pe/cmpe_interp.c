/* cmpe_interp.c — the reference tree-walking interpreter [[p]](args).
 *
 * Reference semantics for CMsub (see docs/pe/CMsub.md). Totality choices:
 *   - x/0 == 0, x%0 == 0
 *   - array OOB read -> 0, OOB write -> no-op; arrays carry length
 *   - +,-,* wrap on int64 via unsigned arithmetic (no C UB)
 *   - strict left-to-right evaluation; print trace deterministic
 *
 * A variable binding is either a SCALAR int or an ARRAY (int64* + len). The
 * environment is a flat stack of frames with lexical scoping for let/anew.
 */
#include "cmpe.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static _Noreturn void rt_die(const char *msg) {
    fprintf(stderr, "cmpe: runtime error: %s\n", msg);
    exit(3);
}

/* ---- values: a cell is scalar or array --------------------------------- */
typedef struct {
    char    *name;     /* not owned (points into AST) for params; let/anew dup? */
    bool     is_array;
    int64_t  scalar;
    int64_t *arr;      /* owned if is_array */
    int64_t  alen;
} Cell;

typedef struct {
    Cell  *cells;
    int    n, cap;
} Env;

static void env_init(Env *e) { e->cells = NULL; e->n = 0; e->cap = 0; }

static int env_find(Env *e, const char *name) {
    for (int i = e->n - 1; i >= 0; i--)        /* innermost wins */
        if (strcmp(e->cells[i].name, name) == 0) return i;
    return -1;
}

static int env_push_scalar(Env *e, const char *name, int64_t v) {
    if (e->n == e->cap) {
        e->cap = e->cap ? e->cap * 2 : 8;
        e->cells = realloc(e->cells, sizeof(Cell) * (size_t)e->cap);
        if (!e->cells) rt_die("oom");
    }
    Cell *c = &e->cells[e->n];
    c->name = (char *)name;
    c->is_array = false;
    c->scalar = v;
    c->arr = NULL;
    c->alen = 0;
    return e->n++;
}

static int env_push_array(Env *e, const char *name, int64_t len, int64_t init) {
    int idx = env_push_scalar(e, name, 0);
    Cell *c = &e->cells[idx];
    c->is_array = true;
    if (len < 0) len = 0;
    c->alen = len;
    c->arr = calloc((size_t)(len ? len : 1), sizeof(int64_t));
    if (!c->arr) rt_die("oom");
    for (int64_t i = 0; i < len; i++) c->arr[i] = init;
    return idx;
}

/* pop frame back to mark, freeing arrays created above the mark. */
static void env_pop_to(Env *e, int mark) {
    while (e->n > mark) {
        Cell *c = &e->cells[--e->n];
        if (c->is_array) free(c->arr);
    }
}

static void trace_push(Trace *t, int64_t v) {
    if (t->n == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 16;
        t->vals = realloc(t->vals, sizeof(int64_t) * (size_t)t->cap);
        if (!t->vals) rt_die("oom");
    }
    t->vals[t->n++] = v;
}

/* ---- wrapping arithmetic ------------------------------------------------ */
static int64_t wadd(int64_t a, int64_t b) { return (int64_t)((uint64_t)a + (uint64_t)b); }
static int64_t wsub(int64_t a, int64_t b) { return (int64_t)((uint64_t)a - (uint64_t)b); }
static int64_t wmul(int64_t a, int64_t b) { return (int64_t)((uint64_t)a * (uint64_t)b); }

int64_t cmpe_apply_binop(BinOp op, int64_t a, int64_t b);  /* shared w/ mix */
int64_t cmpe_apply_binop(BinOp op, int64_t a, int64_t b) {
    switch (op) {
    case OP_ADD: return wadd(a, b);
    case OP_SUB: return wsub(a, b);
    case OP_MUL: return wmul(a, b);
    case OP_DIV: return b == 0 ? 0 : (a == INT64_MIN && b == -1 ? INT64_MIN
                                                                : a / b);
    case OP_MOD: return b == 0 ? 0 : (a == INT64_MIN && b == -1 ? 0 : a % b);
    case OP_LT:  return a <  b;
    case OP_LE:  return a <= b;
    case OP_GT:  return a >  b;
    case OP_GE:  return a >= b;
    case OP_EQ:  return a == b;
    case OP_NE:  return a != b;
    case OP_AND: return a & b;
    case OP_OR:  return a | b;
    }
    rt_die("bad binop");
}

/* ---- concrete heap for cons cells (the heap rung oracle) ----------------- *
 * A cons cell is a real 2-field heap record with a real address. A pointer
 * VALUE is HEAP_BASE + cell-index (tagged away from env loc-ids so a cons
 * pointer can never be mistaken for an (addr x) env index). car/cdr/setcar/
 * setcdr operate CONCRETELY on the live cell. Summary-ness (one abstract cell
 * per cons SITE, k=0) is a spec-time property, NOT a runtime one — exactly as
 * multi-target-ness was concrete-at-runtime in rung 3. Fixed capacity (a
 * statically-bounded heap): cons past capacity returns the null pointer 0
 * (totality); car/cdr of a bad pointer -> 0; setcar/setcdr of a bad pointer ->
 * no-op (mirrors the array/pointer OOB rules). The null pointer is 0. */
#define HEAP_BASE   1000000          /* pointer = HEAP_BASE + cell index      */
#define HEAP_CAP    1000000          /* max concrete cons cells per run       */
typedef struct { int64_t car, cdr; } HeapCell;

/* ---- interpreter core --------------------------------------------------- */
typedef struct {
    Program *prog;
    Trace   *trace;
    long     budget;     /* step budget; <0 means exhausted */
    long     steps;      /* eval() invocations (run-cost proxy)     */
    bool     timed_out;
    HeapCell *heap;      /* concrete cons heap (owned)              */
    int       hn;        /* live cell count                        */
} Ctx;

/* map a pointer value to a heap cell index, or -1 if not a valid heap ptr. */
static int heap_idx(Ctx *cx, int64_t p) {
    if (p < HEAP_BASE) return -1;
    int64_t i = p - HEAP_BASE;
    if (i < 0 || i >= cx->hn) return -1;
    return (int)i;
}

static Func *find_func(Program *p, const char *name) {
    for (int i = 0; i < p->nfuncs; i++)
        if (strcmp(p->funcs[i]->name, name) == 0) return p->funcs[i];
    return NULL;
}

static int64_t eval(Ctx *cx, Env *env, Expr *e);

static int64_t call_func(Ctx *cx, Func *f, const int64_t *args, int nargs) {
    if (nargs != f->nparams) rt_die("arity mismatch in call");
    Env env;
    env_init(&env);
    for (int i = 0; i < f->nparams; i++)
        env_push_scalar(&env, f->params[i], args[i]);
    int64_t r = eval(cx, &env, f->body);
    env_pop_to(&env, 0);
    free(env.cells);
    return r;
}

static int64_t eval(Ctx *cx, Env *env, Expr *e) {
    if (cx->timed_out) return 0;
    cx->steps++;
    if (cx->budget >= 0 && --cx->budget < 0) { cx->timed_out = true; return 0; }

    switch (e->kind) {
    case E_INT: return e->ival;
    case E_VAR: {
        int i = env_find(env, e->name);
        if (i < 0) rt_die("unbound variable");
        if (env->cells[i].is_array) rt_die("array used as scalar");
        return env->cells[i].scalar;
    }
    case E_BINOP: {
        int64_t a = eval(cx, env, e->a);
        int64_t b = eval(cx, env, e->b);
        if (cx->timed_out) return 0;
        return cmpe_apply_binop(e->bop, a, b);
    }
    case E_IF: {
        int64_t c = eval(cx, env, e->a);
        if (cx->timed_out) return 0;
        return c ? eval(cx, env, e->b) : eval(cx, env, e->c);
    }
    case E_LET: {
        int64_t v = eval(cx, env, e->a);
        if (cx->timed_out) return 0;
        int mark = env->n;
        env_push_scalar(env, e->name, v);
        int64_t r = eval(cx, env, e->b);
        env_pop_to(env, mark);
        return r;
    }
    case E_DO: {
        int64_t r = 0;
        for (int i = 0; i < e->nkids; i++) {
            r = eval(cx, env, e->kids[i]);
            if (cx->timed_out) return 0;
        }
        return r;
    }
    case E_WHILE: {
        while (eval(cx, env, e->a)) {
            if (cx->timed_out) return 0;
            eval(cx, env, e->b);
            if (cx->timed_out) return 0;
        }
        return 0;
    }
    case E_SET: {
        int i = env_find(env, e->name);
        if (i < 0) rt_die("set of unbound variable");
        if (env->cells[i].is_array) rt_die("set of array name");
        int64_t v = eval(cx, env, e->a);
        if (cx->timed_out) return 0;
        env->cells[i].scalar = v;
        return v;
    }
    case E_ANEW: {
        int64_t len = eval(cx, env, e->a);
        int64_t init = eval(cx, env, e->b);
        if (cx->timed_out) return 0;
        env_push_array(env, e->name, len, init);  /* scoped: lives in frame */
        return 0;
    }
    case E_AREF: {
        int i = env_find(env, e->name);
        if (i < 0 || !env->cells[i].is_array) rt_die("aref of non-array");
        int64_t idx = eval(cx, env, e->a);
        if (cx->timed_out) return 0;
        if (idx < 0 || idx >= env->cells[i].alen) return 0;   /* OOB read -> 0 */
        return env->cells[i].arr[idx];
    }
    case E_ASET: {
        int i = env_find(env, e->name);
        if (i < 0 || !env->cells[i].is_array) rt_die("aset of non-array");
        int64_t idx = eval(cx, env, e->a);
        int64_t val = eval(cx, env, e->b);
        if (cx->timed_out) return 0;
        if (idx >= 0 && idx < env->cells[i].alen)              /* OOB -> no-op */
            env->cells[i].arr[idx] = val;
        return val;
    }
    case E_PRINT: {
        int64_t v = eval(cx, env, e->a);
        if (cx->timed_out) return 0;
        trace_push(cx->trace, v);
        return v;
    }
    /* ---- POINTERS (rung 1: &local-scalar + single-level *p read) -------- */
    /* A pointer VALUE is a loc-id: the absolute index of the pointee's cell in
     * the env stack. (addr x) yields that index (a stable name for x's cell);
     * (deref p) reads the scalar living at that cell. Singleton points-to: a
     * pointer names exactly one known local. Totality: an out-of-range loc-id
     * dereferences to 0 (mirrors the array OOB-read->0 rule). */
    case E_ADDR: {
        int i = env_find(env, e->name);
        if (i < 0) rt_die("addr of unbound variable");
        if (env->cells[i].is_array) rt_die("addr of array name");
        return (int64_t)i;                 /* loc-id == absolute env index */
    }
    case E_DEREF: {
        int64_t p = eval(cx, env, e->a);
        if (cx->timed_out) return 0;
        if (p < 0 || p >= env->n) return 0;            /* OOB deref -> 0 */
        if (env->cells[(int)p].is_array) rt_die("deref of array cell");
        return env->cells[(int)p].scalar;
    }
    case E_SETP: {
        /* (setp p e) == *p = e. p evaluates to a loc-id (an absolute env index);
         * write e into that cell's scalar. OOB loc-id -> no-op (totality, mirrors
         * the array OOB-write rule). Returns the stored value. Because the loc-id
         * IS the pointee variable's own cell, a later read of that VARIABLE (not
         * just via *p) sees the new value — pointer-aliasing-to-the-variable. */
        int64_t p = eval(cx, env, e->a);
        int64_t v = eval(cx, env, e->b);
        if (cx->timed_out) return 0;
        if (p >= 0 && p < env->n) {
            if (env->cells[(int)p].is_array) rt_die("setp through array cell");
            env->cells[(int)p].scalar = v;             /* mutate the cell (==var) */
        }
        return v;
    }
    /* ---- STRUCTS (fixed-shape, static field index) ---------------------- */
    /* A struct is a contiguous group of NF scalar cells — exactly an array of
     * length NF, but accessed by a STATIC field literal (e->ival), never a
     * computed index. Reuse the array cell machinery. OOB field -> 0 read /
     * no-op write (totality, mirrors the array rules). */
    case E_SNEW: {
        int64_t init = eval(cx, env, e->a);
        if (cx->timed_out) return 0;
        env_push_array(env, e->name, e->ival, init);  /* NF fixed-length cells */
        return 0;
    }
    case E_SGET: {
        int i = env_find(env, e->name);
        if (i < 0 || !env->cells[i].is_array) rt_die("sget of non-struct");
        int64_t f = e->ival;                            /* STATIC field index */
        if (f < 0 || f >= env->cells[i].alen) return 0; /* OOB field -> 0 */
        return env->cells[i].arr[f];
    }
    case E_SSET: {
        int i = env_find(env, e->name);
        if (i < 0 || !env->cells[i].is_array) rt_die("sset of non-struct");
        int64_t f = e->ival;                            /* STATIC field index */
        int64_t val = eval(cx, env, e->a);
        if (cx->timed_out) return 0;
        if (f >= 0 && f < env->cells[i].alen)           /* OOB field -> no-op */
            env->cells[i].arr[f] = val;
        return val;
    }
    /* ---- HEAP: concrete cons cells ------------------------------------- */
    case E_CONS: {
        int64_t a = eval(cx, env, e->a);            /* car */
        int64_t b = eval(cx, env, e->b);            /* cdr */
        if (cx->timed_out) return 0;
        if (cx->hn >= HEAP_CAP) return 0;           /* heap full -> null ptr */
        int idx = cx->hn++;
        cx->heap[idx].car = a;
        cx->heap[idx].cdr = b;
        return (int64_t)HEAP_BASE + idx;            /* a real heap address  */
    }
    case E_CAR: {
        int64_t p = eval(cx, env, e->a);
        if (cx->timed_out) return 0;
        int idx = heap_idx(cx, p);
        return idx < 0 ? 0 : cx->heap[idx].car;     /* bad ptr -> 0 */
    }
    case E_CDR: {
        int64_t p = eval(cx, env, e->a);
        if (cx->timed_out) return 0;
        int idx = heap_idx(cx, p);
        return idx < 0 ? 0 : cx->heap[idx].cdr;     /* bad ptr -> 0 */
    }
    case E_SETCAR: {
        int64_t p = eval(cx, env, e->a);
        int64_t v = eval(cx, env, e->b);
        if (cx->timed_out) return 0;
        int idx = heap_idx(cx, p);
        if (idx >= 0) cx->heap[idx].car = v;        /* bad ptr -> no-op */
        return v;
    }
    case E_SETCDR: {
        int64_t p = eval(cx, env, e->a);
        int64_t v = eval(cx, env, e->b);
        if (cx->timed_out) return 0;
        int idx = heap_idx(cx, p);
        if (idx >= 0) cx->heap[idx].cdr = v;        /* bad ptr -> no-op */
        return v;
    }
    case E_CALL: {
        Func *f = find_func(cx->prog, e->name);
        if (!f) rt_die("call of unknown function");
        if (e->nkids != f->nparams) rt_die("arity mismatch in call");
        int64_t *args = malloc(sizeof(int64_t) * (size_t)(e->nkids ? e->nkids : 1));
        if (!args) rt_die("oom");
        for (int i = 0; i < e->nkids; i++) {
            args[i] = eval(cx, env, e->kids[i]);
            if (cx->timed_out) { free(args); return 0; }
        }
        int64_t r = call_func(cx, f, args, e->nkids);
        free(args);
        return r;
    }
    }
    rt_die("bad expr kind");
}

RunResult interp_program(Program *p, const int64_t *args, int nargs,
                         long step_budget) {
    RunResult res;
    memset(&res, 0, sizeof res);
    Func *main = find_func(p, "main");
    if (!main) rt_die("no main function");
    if (nargs != main->nparams) rt_die("arity mismatch: main");

    Ctx cx;
    cx.prog = p;
    cx.trace = &res.trace;
    cx.budget = step_budget > 0 ? step_budget : 200000000L;
    cx.steps = 0;
    cx.timed_out = false;
    cx.heap = malloc(sizeof(HeapCell) * (size_t)HEAP_CAP);
    if (!cx.heap) rt_die("oom");
    cx.hn = 0;

    res.ret = call_func(&cx, main, args, nargs);
    res.timed_out = cx.timed_out;
    res.steps = cx.steps;
    free(cx.heap);
    return res;
}
