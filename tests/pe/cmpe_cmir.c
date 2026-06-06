/* cmpe_cmir.c — residual (CMsub AST) -> CMIR lowering. See cmpe_cmir.h.
 *
 * Strategy: alloca-per-variable, store/load on every use (the textbook "trivial
 * SSA" front-end shape). cm's mem2reg/SROA at -O0+ promotes these to registers,
 * so the lowering stays simple while the backend still sees real SSA.
 *
 * Every CMsub expression lowers to exactly one i64 value (the eval() result in
 * the oracle). Control flow that yields a value (if, the value of a while is
 * always 0, do is the last kid) routes its result through a fresh i64 alloca
 * "result slot" written on each arm and reloaded at the join.
 *
 * Arrays: each `anew nm len init` allocates a runtime-length i64 array
 * (cm_build_alloca with a count operand) plus a scalar length slot. aref/aset
 * bounds-check against the length exactly like the oracle (OOB read -> 0,
 * OOB write -> no-op), via a small diamond.
 */
#include "cmpe_cmir.h"

#include "cm_ir.h"
#include "cm_irbuilder.h"
#include "cm_arena.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- lowering context --------------------------------------------------- */
typedef struct {
    const char     *name;       /* variable name (borrowed from AST)          */
    const cm_value *slot;       /* i64* alloca holding the scalar OR array ptr */
    bool            is_array;
    const cm_value *len_slot;   /* i64* alloca holding array length (arrays)  */
} VarBind;

typedef struct {
    cm_module  *m;
    cm_func    *f;
    cm_builder *b;
    cm_block   *entry;          /* where allocas live                         */
    const cm_type *i64;
    const cm_type *i32;
    const cm_type *ptr;
    Program    *prog;           /* for resolving CALL targets                 */
    /* scope stack */
    VarBind    *binds;
    int         nbinds, capbinds;
    long        ninsts;         /* rough instruction count                    */
    /* shared external decls */
    cm_func    *putchar_f;
    const cm_type *putchar_fnty;
    cm_func    *print_i64_f;    /* helper: print "<v>\n" given i64            */
    const cm_type *print_i64_fnty;
    cm_func    *malloc_f;       /* void *malloc(i64) — array/buffer storage   */
    const cm_type *malloc_fnty;
    bool        failed;
    const char *failmsg;
} LC;

static void fail(LC *lc, const char *msg) {
    if (!lc->failed) { lc->failed = true; lc->failmsg = msg; }
}

static const cm_value *kconst(LC *lc, int64_t v) {
    return cm_const_int_u64(lc->m, lc->i64, (uint64_t)v);
}

/* A callee value referencing a function `f`: a CM_VAL_GLOBAL pointer carrying a
 * cm_global stub named after the function (mirrors cm_lower.c's cm_func_ref). */
static const cm_value *func_ref(LC *lc, cm_func *f) {
    cm_global *stub = cm_arena_alloc((cm_arena *)lc->m->arena, sizeof *stub,
                                     _Alignof(cm_global));
    memset(stub, 0, sizeof *stub);
    stub->module = lc->m;
    stub->name = f->name;
    stub->type = f->type;
    stub->linkage = f->linkage;
    return cm_global_ref(lc->m, stub);
}

/* push/pop scope */
static int scope_mark(LC *lc) { return lc->nbinds; }
static void scope_pop(LC *lc, int mark) { lc->nbinds = mark; }

static VarBind *bind_find(LC *lc, const char *name) {
    for (int i = lc->nbinds - 1; i >= 0; i--)
        if (strcmp(lc->binds[i].name, name) == 0) return &lc->binds[i];
    return NULL;
}

static VarBind *bind_push(LC *lc, const char *name) {
    if (lc->nbinds == lc->capbinds) {
        lc->capbinds = lc->capbinds ? lc->capbinds * 2 : 16;
        lc->binds = realloc(lc->binds, sizeof(VarBind) * (size_t)lc->capbinds);
        if (!lc->binds) { fprintf(stderr, "oom\n"); exit(9); }
    }
    VarBind *bd = &lc->binds[lc->nbinds++];
    memset(bd, 0, sizeof *bd);
    bd->name = name;
    return bd;
}

/* an entry-block alloca (so mem2reg can promote). We append to entry's end but
 * BEFORE its terminator — entry has no terminator until the very end, so during
 * lowering appending at entry end is fine only while the builder is on entry.
 * To keep it simple we keep all allocas issued while the insert point is on a
 * fresh dedicated alloca block reachable from entry. Simpler still: emit the
 * alloca at the CURRENT insert point; cm allows allocas anywhere and mem2reg
 * still promotes fixed-size ones. Dynamic-count allocas are kept too. */
static const cm_value *new_slot(LC *lc, const cm_value *count) {
    lc->ninsts++;
    return cm_build_alloca(lc->b, lc->i64, count, 8);
}

/* ---- forward decls ------------------------------------------------------ */
static const cm_value *lower_expr(LC *lc, Expr *e);
static void emit_tag(LC *lc, char tag);
static void emit_print_i64(LC *lc, const cm_value *v);

/* ---- binop ------------------------------------------------------------- */
static const cm_value *lower_binop(LC *lc, BinOp op,
                                   const cm_value *a, const cm_value *b) {
    cm_builder *bd = lc->b;
    lc->ninsts++;
    switch (op) {
    case OP_ADD: return cm_build_add(bd, a, b, 0);
    case OP_SUB: return cm_build_sub(bd, a, b, 0);
    case OP_MUL: return cm_build_mul(bd, a, b, 0);
    case OP_AND: return cm_build_and(bd, a, b);
    case OP_OR:  return cm_build_or (bd, a, b);
    case OP_DIV: case OP_MOD: {
        /* oracle: b==0 -> 0 ; INT64_MIN/-1 -> (DIV: INT64_MIN, MOD: 0).
         * Implement with a guard diamond so we never execute a trapping idiv.
         * result = (b==0) ? 0
         *        : (a==MIN && b==-1) ? (DIV? MIN : 0)
         *        : a op b
         * We compute the "safe" path in its own block. */
        cm_block *safe = cm_block_create(lc->f, "div.safe");
        cm_block *join = cm_block_create(lc->f, "div.join");
        const cm_value *rslot = new_slot(lc, NULL);
        /* zero-divisor or overflow-corner => special-case constant */
        const cm_value *z   = kconst(lc, 0);
        const cm_value *bz  = cm_build_icmp(bd, CM_ICMP_EQ, b, z);
        const cm_value *amin= cm_build_icmp(bd, CM_ICMP_EQ, a, kconst(lc, INT64_MIN));
        const cm_value *bm1 = cm_build_icmp(bd, CM_ICMP_EQ, b, kconst(lc, -1));
        const cm_value *ovf = cm_build_and(bd, amin, bm1);
        const cm_value *special = cm_build_or(bd, bz, ovf);
        /* special value: DIV -> select(ovf, MIN, 0); MOD -> 0 */
        const cm_value *specval;
        if (op == OP_DIV)
            specval = cm_build_select(bd, ovf, kconst(lc, INT64_MIN), z);
        else
            specval = z;
        cm_block *spec = cm_block_create(lc->f, "div.spec");
        cm_build_condbr(bd, special, spec, safe);
        /* spec block */
        cm_builder_set_insert(bd, spec);
        cm_build_store(bd, specval, rslot, 8, 0);
        cm_build_br(bd, join);
        /* safe block: real division */
        cm_builder_set_insert(bd, safe);
        const cm_value *q = (op == OP_DIV) ? cm_build_sdiv(bd, a, b, 0)
                                           : cm_build_srem(bd, a, b);
        cm_build_store(bd, q, rslot, 8, 0);
        cm_build_br(bd, join);
        /* join */
        cm_builder_set_insert(bd, join);
        lc->ninsts += 8;
        return cm_build_load(bd, lc->i64, rslot, 8, 0);
    }
    case OP_LT: case OP_LE: case OP_GT: case OP_GE: case OP_EQ: case OP_NE: {
        cm_icmp_pred p;
        switch (op) {
        case OP_LT: p = CM_ICMP_SLT; break;
        case OP_LE: p = CM_ICMP_SLE; break;
        case OP_GT: p = CM_ICMP_SGT; break;
        case OP_GE: p = CM_ICMP_SGE; break;
        case OP_EQ: p = CM_ICMP_EQ;  break;
        default:    p = CM_ICMP_NE;  break;
        }
        const cm_value *c = cm_build_icmp(bd, p, a, b);
        /* widen i1 -> i64 (0/1) */
        lc->ninsts++;
        return cm_build_cast(bd, CM_OP_ZEXT, c, lc->i64);
    }
    }
    fail(lc, "bad binop");
    return kconst(lc, 0);
}

/* truth test: produce i1 from an i64 value (nonzero == true), matching C. */
static const cm_value *truth(LC *lc, const cm_value *v) {
    lc->ninsts++;
    return cm_build_icmp(lc->b, CM_ICMP_NE, v, kconst(lc, 0));
}

/* ---- array helpers ------------------------------------------------------ */
/* compute element pointer arr_base + idx (i64 GEP). */
static const cm_value *arr_elt_ptr(LC *lc, const cm_value *base,
                                   const cm_value *idx) {
    const cm_value *idxs[1] = { idx };
    lc->ninsts++;
    return cm_build_gep(lc->b, lc->i64, base, idxs, 1, 0);
}

/* malloc(nbytes) -> i64* for array/scratch-buffer storage. (Constant-count
 * allocas are now correct in the backend — fixed in 2f5e388 — but residual
 * array lengths here are RUNTIME cm_values (a select-clamped len), not
 * isel-foldable constants, and dynamic-count alloca is deliberately a hard
 * error; so malloc remains the correct general choice for runtime-length
 * buffers. A deliberate design choice, not the old under-allocation workaround. */
static const cm_value *call_malloc(LC *lc, const cm_value *nbytes) {
    const cm_value *a[1] = { nbytes };
    lc->ninsts++;
    return cm_build_call(lc->b, lc->malloc_fnty, func_ref(lc, lc->malloc_f),
                         a, 1, NULL);
}

/* load an array's buffer base pointer from its slot. */
static const cm_value *arr_base(LC *lc, const VarBind *v) {
    lc->ninsts++;
    return cm_build_load(lc->b, lc->ptr, v->slot, 8, 0);
}

/* in-bounds test: 0 <= idx < len  -> i1 */
static const cm_value *in_bounds(LC *lc, const cm_value *idx,
                                 const cm_value *len) {
    cm_builder *bd = lc->b;
    const cm_value *ge0 = cm_build_icmp(bd, CM_ICMP_SGE, idx, kconst(lc, 0));
    const cm_value *ltl = cm_build_icmp(bd, CM_ICMP_SLT, idx, len);
    lc->ninsts += 3;
    return cm_build_and(bd, ge0, ltl);
}

/* ---- main expression lowering ------------------------------------------ */
static const cm_value *lower_expr(LC *lc, Expr *e) {
    if (lc->failed) return kconst(lc, 0);
    cm_builder *bd = lc->b;
    switch (e->kind) {
    case E_INT:
        return kconst(lc, e->ival);
    case E_VAR: {
        VarBind *v = bind_find(lc, e->name);
        if (!v) { fail(lc, "unbound variable"); return kconst(lc, 0); }
        if (v->is_array) { fail(lc, "array used as scalar"); return kconst(lc, 0); }
        lc->ninsts++;
        return cm_build_load(bd, lc->i64, v->slot, 8, 0);
    }
    case E_BINOP: {
        const cm_value *a = lower_expr(lc, e->a);
        const cm_value *b = lower_expr(lc, e->b);
        return lower_binop(lc, e->bop, a, b);
    }
    case E_IF: {
        const cm_value *c = truth(lc, lower_expr(lc, e->a));
        cm_block *bt = cm_block_create(lc->f, "if.then");
        cm_block *bf = cm_block_create(lc->f, "if.else");
        cm_block *bj = cm_block_create(lc->f, "if.end");
        const cm_value *rslot = new_slot(lc, NULL);
        cm_build_condbr(bd, c, bt, bf);
        /* then */
        cm_builder_set_insert(bd, bt);
        const cm_value *tv = lower_expr(lc, e->b);
        cm_build_store(bd, tv, rslot, 8, 0);
        cm_build_br(bd, bj);
        /* else */
        cm_builder_set_insert(bd, bf);
        const cm_value *fv = lower_expr(lc, e->c);
        cm_build_store(bd, fv, rslot, 8, 0);
        cm_build_br(bd, bj);
        /* join */
        cm_builder_set_insert(bd, bj);
        lc->ninsts += 4;
        return cm_build_load(bd, lc->i64, rslot, 8, 0);
    }
    case E_LET: {
        const cm_value *iv = lower_expr(lc, e->a);
        int mark = scope_mark(lc);
        const cm_value *slot = new_slot(lc, NULL);
        cm_build_store(bd, iv, slot, 8, 0);
        VarBind *bnd = bind_push(lc, e->name);
        bnd->slot = slot;
        const cm_value *r = lower_expr(lc, e->b);
        scope_pop(lc, mark);
        lc->ninsts++;
        return r;
    }
    case E_DO: {
        const cm_value *r = kconst(lc, 0);
        for (int i = 0; i < e->nkids; i++) r = lower_expr(lc, e->kids[i]);
        return r;
    }
    case E_WHILE: {
        cm_block *bc = cm_block_create(lc->f, "wh.cond");
        cm_block *bb = cm_block_create(lc->f, "wh.body");
        cm_block *be = cm_block_create(lc->f, "wh.end");
        cm_build_br(bd, bc);
        cm_builder_set_insert(bd, bc);
        const cm_value *c = truth(lc, lower_expr(lc, e->a));
        cm_build_condbr(bd, c, bb, be);
        cm_builder_set_insert(bd, bb);
        (void)lower_expr(lc, e->b);
        cm_build_br(bd, bc);
        cm_builder_set_insert(bd, be);
        lc->ninsts += 3;
        return kconst(lc, 0);   /* while yields 0 (oracle) */
    }
    case E_SET: {
        VarBind *v = bind_find(lc, e->name);
        if (!v) { fail(lc, "set of unbound variable"); return kconst(lc, 0); }
        if (v->is_array) { fail(lc, "set of array name"); return kconst(lc, 0); }
        const cm_value *nv = lower_expr(lc, e->a);
        cm_build_store(bd, nv, v->slot, 8, 0);
        lc->ninsts++;
        return nv;
    }
    case E_ANEW: {
        /* allocate runtime-length i64 array + length slot. Pushes a NEW binding
         * (scoped exactly like the oracle's env_push_array within its frame). */
        const cm_value *len = lower_expr(lc, e->a);
        const cm_value *init= lower_expr(lc, e->b);
        /* oracle clamps negative len to 0 for the alloc/zero loop; OOB rules
         * then make a negative-length array simply always-OOB. We clamp the
         * alloca count to max(len,0) and store the ORIGINAL len for bounds (a
         * negative len makes idx<len false for all idx>=0 -> all reads 0). */
        const cm_value *neg = cm_build_icmp(bd, CM_ICMP_SLT, len, kconst(lc, 0));
        const cm_value *cnt = cm_build_select(bd, neg, kconst(lc, 0), len);
        /* malloc(cnt*8) for the i64 buffer; store the base pointer in a slot. */
        const cm_value *nbytes = cm_build_mul(bd, cnt, kconst(lc, 8), 0);
        const cm_value *base = call_malloc(lc, nbytes);
        const cm_value *baseslot = new_slot(lc, NULL);   /* holds the i64* */
        cm_build_store(bd, base, baseslot, 8, 0);
        const cm_value *lenslot = new_slot(lc, NULL);
        cm_build_store(bd, len, lenslot, 8, 0);
        /* init loop: for (i=0;i<cnt;i++) base[i]=init; */
        const cm_value *islot = new_slot(lc, NULL);
        cm_build_store(bd, kconst(lc, 0), islot, 8, 0);
        cm_block *ic = cm_block_create(lc->f, "anew.cond");
        cm_block *ib = cm_block_create(lc->f, "anew.body");
        cm_block *ie = cm_block_create(lc->f, "anew.end");
        cm_build_br(bd, ic);
        cm_builder_set_insert(bd, ic);
        const cm_value *iv = cm_build_load(bd, lc->i64, islot, 8, 0);
        const cm_value *go = cm_build_icmp(bd, CM_ICMP_SLT, iv, cnt);
        cm_build_condbr(bd, go, ib, ie);
        cm_builder_set_insert(bd, ib);
        const cm_value *iv2 = cm_build_load(bd, lc->i64, islot, 8, 0);
        const cm_value *ep = arr_elt_ptr(lc, base, iv2);
        cm_build_store(bd, init, ep, 8, 0);
        const cm_value *inc = cm_build_add(bd, iv2, kconst(lc, 1), 0);
        cm_build_store(bd, inc, islot, 8, 0);
        cm_build_br(bd, ic);
        cm_builder_set_insert(bd, ie);
        /* register the array binding in the CURRENT scope. We do NOT pop it
         * here — anew lives for the rest of the enclosing frame, matching the
         * oracle (scoped to the function/let frame, freed on frame exit). */
        VarBind *bnd = bind_push(lc, e->name);
        bnd->is_array = true;
        bnd->slot = baseslot;      /* i64* alloca holding the buffer pointer */
        bnd->len_slot = lenslot;
        lc->ninsts += 12;
        return kconst(lc, 0);
    }
    case E_AREF: {
        VarBind *v = bind_find(lc, e->name);
        if (!v || !v->is_array) { fail(lc, "aref of non-array"); return kconst(lc, 0); }
        const cm_value *idx = lower_expr(lc, e->a);
        const cm_value *len = cm_build_load(bd, lc->i64, v->len_slot, 8, 0);
        const cm_value *ib = in_bounds(lc, idx, len);
        cm_block *rd = cm_block_create(lc->f, "aref.in");
        cm_block *jn = cm_block_create(lc->f, "aref.join");
        const cm_value *rslot = new_slot(lc, NULL);
        cm_build_store(bd, kconst(lc, 0), rslot, 8, 0);   /* OOB read -> 0 */
        cm_build_condbr(bd, ib, rd, jn);
        cm_builder_set_insert(bd, rd);
        const cm_value *ep = arr_elt_ptr(lc, arr_base(lc, v), idx);
        const cm_value *val = cm_build_load(bd, lc->i64, ep, 8, 0);
        cm_build_store(bd, val, rslot, 8, 0);
        cm_build_br(bd, jn);
        cm_builder_set_insert(bd, jn);
        lc->ninsts += 5;
        return cm_build_load(bd, lc->i64, rslot, 8, 0);
    }
    case E_ASET: {
        VarBind *v = bind_find(lc, e->name);
        if (!v || !v->is_array) { fail(lc, "aset of non-array"); return kconst(lc, 0); }
        const cm_value *idx = lower_expr(lc, e->a);
        const cm_value *val = lower_expr(lc, e->b);
        const cm_value *len = cm_build_load(bd, lc->i64, v->len_slot, 8, 0);
        const cm_value *ib = in_bounds(lc, idx, len);
        cm_block *wr = cm_block_create(lc->f, "aset.in");
        cm_block *jn = cm_block_create(lc->f, "aset.join");
        cm_build_condbr(bd, ib, wr, jn);
        cm_builder_set_insert(bd, wr);
        const cm_value *ep = arr_elt_ptr(lc, arr_base(lc, v), idx);
        cm_build_store(bd, val, ep, 8, 0);
        cm_build_br(bd, jn);
        cm_builder_set_insert(bd, jn);
        lc->ninsts += 3;
        return val;   /* aset yields the value (oracle) */
    }
    case E_PRINT: {
        const cm_value *v = lower_expr(lc, e->a);
        emit_tag(lc, 'P');
        emit_print_i64(lc, v);
        lc->ninsts++;
        return v;   /* print yields its value (oracle) */
    }
    case E_CALL: {
        /* residual CALL targets a variant_k function (by name). Find it. */
        cm_func *callee = NULL;
        for (cm_func *fn = lc->m->funcs; fn; fn = fn->next)
            if (strcmp(fn->name, e->name) == 0) { callee = fn; break; }
        if (!callee) { fail(lc, "call of unknown function"); return kconst(lc, 0); }
        const cm_value **args = malloc(sizeof(cm_value *) * (size_t)(e->nkids ? e->nkids : 1));
        for (int i = 0; i < e->nkids; i++) args[i] = lower_expr(lc, e->kids[i]);
        const cm_value *r = cm_build_call(bd, callee->type,
                                          func_ref(lc, callee),
                                          args, (uint32_t)e->nkids, NULL);
        free(args);
        lc->ninsts++;
        return r;
    }
    /* Path C lowers the SCALAR/ARRAY residual subset to CMIR. Pointer/struct/
     * heap residual nodes are not lowered here (the heap rung's residual is
     * exercised through the tree-walking interp in the mirage check, not the
     * native backend). Listed explicitly so the switch stays -Wswitch-clean. */
    case E_ADDR: case E_DEREF: case E_SETP:
    case E_SNEW: case E_SGET: case E_SSET:
    case E_CONS: case E_CAR: case E_CDR: case E_SETCAR: case E_SETCDR:
        fail(lc, "unsupported residual node in Path C lowering");
        return kconst(lc, 0);
    }
    fail(lc, "bad expr kind");
    return kconst(lc, 0);
}

/* ---- lower one residual Func into an existing cm_func ------------------- */
static void lower_func_body(LC *lc, Func *src, cm_func *dst) {
    lc->f = dst;
    cm_block *entry = cm_block_create(dst, "entry");
    lc->entry = entry;
    cm_builder_set_insert(lc->b, entry);
    int mark = scope_mark(lc);
    /* bind each param to a fresh alloca initialized from the SSA arg value. */
    for (int i = 0; i < src->nparams; i++) {
        const cm_value *slot = new_slot(lc, NULL);
        cm_build_store(lc->b, dst->params[(uint32_t)i], slot, 8, 0);
        VarBind *bnd = bind_push(lc, src->params[i]);
        bnd->slot = slot;
    }
    const cm_value *r = lower_expr(lc, src->body);
    cm_build_ret(lc->b, r);
    scope_pop(lc, mark);
}

/* ---- the driver main() -------------------------------------------------- */
/* For each baked arg-vector, call pe_main, and print the oracle transcript.
 * pe_main's PRINT calls already emit "<v>\n" lines (the trace, in order) before
 * pe_main returns; main then prints the return as a final "<ret>\n" line, but
 * tagged so trace vs ret are distinguishable. We use:
 *     each PRINT  -> "P" <v> "\n"
 *     each return -> "R" <ret> "\n"
 * via a shared helper print_i64 that prints "<v>\n", preceded by a single
 * putchar of the tag. */
static void build_print_helper(LC *lc) {
    /* void print_i64(i64 v): prints decimal v then '\n', using putchar(i32). */
    cm_func *f = lc->print_i64_f;
    lc->f = f;
    cm_block *entry = cm_block_create(f, "entry");
    cm_builder *bd = lc->b;
    cm_builder_set_insert(bd, entry);
    const cm_value *v = f->params[0];
    /* handle negative: if v<0 putchar('-'), v=0-v (unsigned negate handles MIN) */
    const cm_value *isneg = cm_build_icmp(bd, CM_ICMP_SLT, v, kconst(lc, 0));
    cm_block *negb = cm_block_create(f, "neg");
    cm_block *cont = cm_block_create(f, "cont");
    const cm_value *vslot = new_slot(lc, NULL);
    cm_build_store(bd, v, vslot, 8, 0);
    cm_build_condbr(bd, isneg, negb, cont);
    cm_builder_set_insert(bd, negb);
    {
        const cm_value *minus[1] = { cm_const_int_u64(lc->m, lc->i32, (uint64_t)'-') };
        (void)cm_build_call(bd, lc->putchar_fnty,
                            func_ref(lc, lc->putchar_f), minus, 1, NULL);
        const cm_value *nv = cm_build_sub(bd, kconst(lc, 0), v, 0);
        cm_build_store(bd, nv, vslot, 8, 0);
        cm_build_br(bd, cont);
    }
    cm_builder_set_insert(bd, cont);
    /* Now v in vslot is >= 0. Emit digits into a 24-byte buffer (reverse), then
     * putchar them forward. buf is an i64 array of 24 slots (one digit each). */
    const cm_value *buf = call_malloc(lc, kconst(lc, 24 * 8));
    const cm_value *nslot = new_slot(lc, NULL);
    cm_build_store(bd, kconst(lc, 0), nslot, 8, 0);
    /* do { digit = v%10; buf[n++]=digit; v/=10; } while (v!=0); */
    cm_block *dloop = cm_block_create(f, "dloop");
    cm_block *dcond = cm_block_create(f, "dcond");
    cm_build_br(bd, dloop);
    cm_builder_set_insert(bd, dloop);
    {
        const cm_value *cv = cm_build_load(bd, lc->i64, vslot, 8, 0);
        const cm_value *digit = cm_build_srem(bd, cv, kconst(lc, 10));
        const cm_value *n = cm_build_load(bd, lc->i64, nslot, 8, 0);
        const cm_value *ep = arr_elt_ptr(lc, buf, n);
        cm_build_store(bd, digit, ep, 8, 0);
        cm_build_store(bd, cm_build_add(bd, n, kconst(lc, 1), 0), nslot, 8, 0);
        cm_build_store(bd, cm_build_sdiv(bd, cv, kconst(lc, 10), 0), vslot, 8, 0);
        const cm_value *cv2 = cm_build_load(bd, lc->i64, vslot, 8, 0);
        const cm_value *more = cm_build_icmp(bd, CM_ICMP_NE, cv2, kconst(lc, 0));
        cm_build_condbr(bd, more, dloop, dcond);
    }
    cm_builder_set_insert(bd, dcond);
    /* for (i=n-1; i>=0; i--) putchar('0'+buf[i]); */
    const cm_value *islot = new_slot(lc, NULL);
    cm_build_store(bd, cm_build_sub(bd, cm_build_load(bd, lc->i64, nslot, 8, 0),
                                    kconst(lc, 1), 0), islot, 8, 0);
    cm_block *pc = cm_block_create(f, "pcond");
    cm_block *pb = cm_block_create(f, "pbody");
    cm_block *pe = cm_block_create(f, "pend");
    cm_build_br(bd, pc);
    cm_builder_set_insert(bd, pc);
    {
        const cm_value *i = cm_build_load(bd, lc->i64, islot, 8, 0);
        const cm_value *go = cm_build_icmp(bd, CM_ICMP_SGE, i, kconst(lc, 0));
        cm_build_condbr(bd, go, pb, pe);
    }
    cm_builder_set_insert(bd, pb);
    {
        const cm_value *i = cm_build_load(bd, lc->i64, islot, 8, 0);
        const cm_value *ep = arr_elt_ptr(lc, buf, i);
        const cm_value *d = cm_build_load(bd, lc->i64, ep, 8, 0);
        const cm_value *ch = cm_build_add(bd, d, kconst(lc, '0'), 0);
        const cm_value *ch32 = cm_build_cast(bd, CM_OP_TRUNC, ch, lc->i32);
        const cm_value *a1[1] = { ch32 };
        (void)cm_build_call(bd, lc->putchar_fnty,
                            func_ref(lc, lc->putchar_f), a1, 1, NULL);
        cm_build_store(bd, cm_build_sub(bd, i, kconst(lc, 1), 0), islot, 8, 0);
        cm_build_br(bd, pc);
    }
    cm_builder_set_insert(bd, pe);
    /* trailing newline */
    {
        const cm_value *nl[1] = { cm_const_int_u64(lc->m, lc->i32, (uint64_t)'\n') };
        (void)cm_build_call(bd, lc->putchar_fnty,
                            func_ref(lc, lc->putchar_f), nl, 1, NULL);
    }
    cm_build_ret(lc->b, NULL);
}

/* emit a single putchar(tag) */
static void emit_tag(LC *lc, char tag) {
    const cm_value *t[1] = { cm_const_int_u64(lc->m, lc->i32, (uint64_t)tag) };
    (void)cm_build_call(lc->b, lc->putchar_fnty,
                        func_ref(lc, lc->putchar_f), t, 1, NULL);
}
/* emit a call to the shared decimal printer (prints "<v>\n"). */
static void emit_print_i64(LC *lc, const cm_value *v) {
    const cm_value *a[1] = { v };
    (void)cm_build_call(lc->b, lc->print_i64_fnty,
                        func_ref(lc, lc->print_i64_f), a, 1, NULL);
}

cm_module *lower_residual_to_cmir(Program *residual, cm_arena *arena,
                                  const PeDriverVecs *dv, long *out_pe_insts) {
    LC lc;
    memset(&lc, 0, sizeof lc);
    cm_ub_set ub = cm_ub_set_empty();
    lc.m = cm_module_new(arena, "x86_64-linux", NULL, ub);
    lc.i64 = cm_ty_int(lc.m, 64);
    lc.i32 = cm_ty_int(lc.m, 32);
    lc.ptr = cm_ty_ptr(lc.m, 0);
    lc.prog = residual;
    lc.b = NULL;

    /* locate residual main */
    Func *rmain = NULL;
    for (int i = 0; i < residual->nfuncs; i++)
        if (strcmp(residual->funcs[i]->name, "main") == 0) rmain = residual->funcs[i];
    if (!rmain) { fprintf(stderr, "residual has no main\n"); return NULL; }
    if (rmain->nparams != dv->ndyn) {
        fprintf(stderr, "driver ndyn %d != residual main params %d\n",
                dv->ndyn, rmain->nparams); return NULL;
    }

    /* --- external declarations: putchar, and the print helper --- */
    {
        const cm_type *pp[1] = { lc.i32 };
        lc.putchar_fnty = cm_ty_func(lc.m, lc.i32, pp, 1, false);
        lc.putchar_f = cm_func_create(lc.m, "putchar", lc.putchar_fnty,
                                      CM_LINK_EXTERNAL, false);
        const cm_type *vp[1] = { lc.i64 };
        lc.print_i64_fnty = cm_ty_func(lc.m, cm_ty_void(lc.m), vp, 1, false);
        lc.print_i64_f = cm_func_create(lc.m, "pe_print_i64", lc.print_i64_fnty,
                                        CM_LINK_INTERNAL, true);
        const cm_type *mp[1] = { lc.i64 };
        lc.malloc_fnty = cm_ty_func(lc.m, lc.ptr, mp, 1, false);
        lc.malloc_f = cm_func_create(lc.m, "malloc", lc.malloc_fnty,
                                     CM_LINK_EXTERNAL, false);
    }

    /* --- create the function shells first (so CALLs resolve by name) --- */
    /* variant_k functions */
    cm_func **dstv = calloc((size_t)(residual->nfuncs ? residual->nfuncs : 1),
                            sizeof(cm_func *));
    Func **srcv = calloc((size_t)(residual->nfuncs ? residual->nfuncs : 1),
                         sizeof(Func *));
    int nlf = 0;
    cm_func *pe_main_f = NULL;
    for (int i = 0; i < residual->nfuncs; i++) {
        Func *sf = residual->funcs[i];
        bool is_main = strcmp(sf->name, "main") == 0;
        const cm_type **pt = malloc(sizeof(cm_type *) * (size_t)(sf->nparams ? sf->nparams : 1));
        for (int j = 0; j < sf->nparams; j++) pt[j] = lc.i64;
        const cm_type *fnty = cm_ty_func(lc.m, lc.i64, pt, (uint32_t)sf->nparams, false);
        free(pt);
        const char *nm = is_main ? "pe_main" : sf->name;
        cm_func *df = cm_func_create(lc.m, nm, fnty,
                                     is_main ? CM_LINK_EXTERNAL : CM_LINK_INTERNAL, true);
        dstv[nlf] = df; srcv[nlf] = sf; nlf++;
        if (is_main) pe_main_f = df;
    }
    if (!pe_main_f) { free(dstv); free(srcv); return NULL; }

    /* --- the C entry main() shell --- */
    const cm_type *mainty = cm_ty_func(lc.m, lc.i32, NULL, 0, false);
    cm_func *cmain = cm_func_create(lc.m, "main", mainty, CM_LINK_EXTERNAL, true);

    lc.b = cm_builder_new(lc.print_i64_f);   /* a builder; we re-point per func */

    /* --- emit print helper body --- */
    build_print_helper(&lc);

    /* --- emit each residual function body --- */
    for (int i = 0; i < nlf; i++) {
        cm_builder *nb = cm_builder_new(dstv[i]);
        lc.b = nb;
        lower_func_body(&lc, srcv[i], dstv[i]);
        if (lc.failed) {
            fprintf(stderr, "lower failed in %s: %s\n", srcv[i]->name, lc.failmsg);
            free(dstv); free(srcv); free(lc.binds);
            return NULL;
        }
    }
    if (out_pe_insts) *out_pe_insts = lc.ninsts;

    /* --- emit driver main() --- */
    {
        cm_builder *nb = cm_builder_new(cmain);
        lc.b = nb;
        lc.f = cmain;
        cm_block *entry = cm_block_create(cmain, "entry");
        cm_builder_set_insert(nb, entry);
        for (int row = 0; row < dv->nvec; row++) {
            const int64_t *vec = &dv->vecs[(size_t)row * (size_t)dv->ndyn];
            const cm_value **args = malloc(sizeof(cm_value *) * (size_t)(dv->ndyn ? dv->ndyn : 1));
            for (int k = 0; k < dv->ndyn; k++) args[k] = kconst(&lc, vec[k]);
            /* pe_main emits its PRINT lines (each tagged 'P') as a side effect */
            const cm_value *ret = cm_build_call(nb, pe_main_f->type,
                                                func_ref(&lc, pe_main_f),
                                                args, (uint32_t)dv->ndyn, NULL);
            free(args);
            /* print the return tagged 'R' */
            emit_tag(&lc, 'R');
            emit_print_i64(&lc, ret);
        }
        cm_build_ret(nb, cm_const_int_u64(lc.m, lc.i32, 0));
    }

    free(dstv); free(srcv); free(lc.binds);
    return lc.m;
}
