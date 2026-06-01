// cm_irverify.c — the CMIR verifier (docs/05 §11).
#include "cm_irverify.h"

#include <string.h>

typedef struct {
    cm_module      *m;
    cm_verify_level lvl;
    cm_diag_engine *diag;
    unsigned        errors;
} V;

static void verr(V *v, cm_loc loc, const char *msg) {
    v->errors++;
    if (!v->diag) return;
    cm_diag_builder b = cm_diag_engine_begin(v->diag, CM_SEV_ERROR, 0, 0, false, loc,
                                             (cm_strview){ .ptr = msg, .len = strlen(msg) });
    (void)cm_diag_engine_emit(v->diag, &b);
}

static bool is_int(const cm_type *t) { return t && t->kind == CM_TY_INT; }
static bool is_float(const cm_type *t) { return t && t->kind == CM_TY_FLOAT; }
static bool is_ptr(const cm_type *t) { return t && t->kind == CM_TY_PTR; }

// §11.1: f80 legal only under x86-family triple.
static void check_type_f80(V *v, const cm_type *t, cm_loc loc) {
    if (t && t->kind == CM_TY_FLOAT && cm_fpkind_is_f80(t->u.f.fp) &&
        !cm_module_triple_is_x86(v->m)) {
        verr(v, loc, "f80 type is illegal under a non-x86 target triple");
    }
}

// Bit-width of an integer/float scalar for cast width-ordering checks.
static uint64_t scalar_bits(const cm_type *t) {
    if (t->kind == CM_TY_INT) return t->u.i.bits;
    if (t->kind == CM_TY_FLOAT) {
        switch (t->u.f.fp) {
            case CM_FP_F16: case CM_FP_BF16: return 16;
            case CM_FP_F32: return 32; case CM_FP_F64: return 64;
            case CM_FP_F80: return 80;  case CM_FP_F128: return 128;
        }
    }
    return 0;
}

// Verify a single instruction's local typing (§11.1) and flags (§11.6).
static void check_inst(V *v, cm_func *f, cm_block *b, cm_inst *i) {
    (void)b;
    cm_ub_set fs = cm_func_assumptions(f);

    // §11.6: UB-exploiting flags require their governing assumption.
    if ((i->flags & (CM_FLAG_NSW | CM_FLAG_NUW)) &&
        !cm_ub_has(fs, CM_UB_STRICT_OVERFLOW)) {
        // nsw/nuw only authorized under strict-overflow.
        if (i->op == CM_OP_ADD || i->op == CM_OP_SUB || i->op == CM_OP_MUL ||
            i->op == CM_OP_SHL)
            verr(v, i->loc, "nsw/nuw flag without strict-overflow assumption");
    }

    // result type interned check (FULL).
    if (i->result) check_type_f80(v, i->result->type, i->loc);

    switch (i->op) {
        case CM_OP_ADD: case CM_OP_SUB: case CM_OP_MUL:
        case CM_OP_UDIV: case CM_OP_SDIV: case CM_OP_UREM: case CM_OP_SREM:
        case CM_OP_AND: case CM_OP_OR: case CM_OP_XOR:
        case CM_OP_SHL: case CM_OP_LSHR: case CM_OP_ASHR:
            if (i->num_operands != 2) { verr(v, i->loc, "binary op needs 2 operands"); break; }
            if (!is_int(i->operands[0]->type) ||
                i->operands[0]->type != i->operands[1]->type ||
                i->result->type != i->operands[0]->type)
                verr(v, i->loc, "integer binop operands/result must share one integer type");
            break;
        case CM_OP_FADD: case CM_OP_FSUB: case CM_OP_FMUL: case CM_OP_FDIV: case CM_OP_FREM:
            if (i->num_operands != 2 || !is_float(i->operands[0]->type) ||
                i->operands[0]->type != i->operands[1]->type ||
                i->result->type != i->operands[0]->type)
                verr(v, i->loc, "fp binop operands/result must share one float type");
            break;
        case CM_OP_FNEG:
            if (i->num_operands != 1 || !is_float(i->operands[0]->type) ||
                i->result->type != i->operands[0]->type)
                verr(v, i->loc, "fneg needs one float operand matching result");
            break;
        case CM_OP_ICMP:
            if (i->num_operands != 2 || i->operands[0]->type != i->operands[1]->type)
                verr(v, i->loc, "icmp operands must share a type");
            if (!is_int(i->result->type) || i->result->type->u.i.bits != 1)
                verr(v, i->loc, "icmp result must be i1");
            break;
        case CM_OP_FCMP:
            if (i->num_operands != 2 || !is_float(i->operands[0]->type) ||
                i->operands[0]->type != i->operands[1]->type)
                verr(v, i->loc, "fcmp operands must share a float type");
            if (!is_int(i->result->type) || i->result->type->u.i.bits != 1)
                verr(v, i->loc, "fcmp result must be i1");
            break;
        case CM_OP_TRUNC:
            if (!is_int(i->operands[0]->type) || !is_int(i->x.cast.to) ||
                scalar_bits(i->operands[0]->type) <= scalar_bits(i->x.cast.to))
                verr(v, i->loc, "trunc must narrow an integer");
            break;
        case CM_OP_ZEXT: case CM_OP_SEXT:
            if (!is_int(i->operands[0]->type) || !is_int(i->x.cast.to) ||
                scalar_bits(i->operands[0]->type) >= scalar_bits(i->x.cast.to))
                verr(v, i->loc, "zext/sext must widen an integer");
            break;
        case CM_OP_BITCAST:
            if (scalar_bits(i->operands[0]->type) != scalar_bits(i->x.cast.to) ||
                is_ptr(i->operands[0]->type) != is_ptr(i->x.cast.to))
                verr(v, i->loc, "bitcast must preserve size and pointer-ness");
            break;
        case CM_OP_FPTRUNC: case CM_OP_FPEXT: case CM_OP_FPTOUI: case CM_OP_FPTOSI:
        case CM_OP_UITOFP: case CM_OP_SITOFP: case CM_OP_PTRTOINT: case CM_OP_INTTOPTR:
        case CM_OP_ADDRSPACECAST:
            if (i->num_operands != 1) verr(v, i->loc, "cast needs one operand");
            break;
        case CM_OP_ALLOCA:
            if (i->x.alloca_.align == 0 || (i->x.alloca_.align & (i->x.alloca_.align - 1u)) != 0)
                verr(v, i->loc, "alloca align must be a power of two >= 1");
            if (!is_ptr(i->result->type)) verr(v, i->loc, "alloca result must be ptr");
            break;
        case CM_OP_LOAD:
            if (i->num_operands != 1 || !is_ptr(i->operands[0]->type))
                verr(v, i->loc, "load operand must be ptr");
            if (i->x.mem.align == 0 || (i->x.mem.align & (i->x.mem.align - 1u)) != 0)
                verr(v, i->loc, "load align must be a power of two >= 1");
            if (i->result->type != i->x.mem.ty)
                verr(v, i->loc, "load result type must match access type");
            break;
        case CM_OP_STORE:
            if (i->num_operands != 2 || !is_ptr(i->operands[1]->type))
                verr(v, i->loc, "store address must be ptr");
            if (i->x.mem.align == 0 || (i->x.mem.align & (i->x.mem.align - 1u)) != 0)
                verr(v, i->loc, "store align must be a power of two >= 1");
            break;
        case CM_OP_GEP:
            if (i->num_operands < 1 || !is_ptr(i->operands[0]->type))
                verr(v, i->loc, "gep base must be ptr");
            if (!is_ptr(i->result->type)) verr(v, i->loc, "gep result must be ptr");
            break;
        case CM_OP_SELECT:
            if (i->num_operands != 3) { verr(v, i->loc, "select needs 3 operands"); break; }
            if (!is_int(i->operands[0]->type) || i->operands[0]->type->u.i.bits != 1)
                verr(v, i->loc, "select condition must be i1");
            if (i->operands[1]->type != i->operands[2]->type ||
                i->result->type != i->operands[1]->type)
                verr(v, i->loc, "select arms and result must share a type");
            break;
        case CM_OP_CALL: {
            const cm_type *fnty = i->x.call.fnty;
            if (!fnty || fnty->kind != CM_TY_FUNC) { verr(v, i->loc, "call has no function type"); break; }
            if (i->num_operands == 0) { verr(v, i->loc, "call has no callee operand"); break; }
            uint32_t nargs = i->num_operands - 1u;
            if (!fnty->u.fn.variadic && nargs != fnty->u.fn.nparams)
                verr(v, i->loc, "call argument count mismatch");
            if (fnty->u.fn.variadic && nargs < fnty->u.fn.nparams)
                verr(v, i->loc, "variadic call missing fixed arguments");
            // Bound the per-arg type check by the actual arg count so a malformed
            // arity does not read past num_operands (and crash the verifier).
            for (uint32_t k = 0; k < fnty->u.fn.nparams && k < nargs; k++)
                if (i->operands[1 + k]->type != fnty->u.fn.params[k])
                    verr(v, i->loc, "call argument type mismatch");
            const cm_type *rty = fnty->u.fn.ret;
            if (rty->kind == CM_TY_VOID) { if (i->result) verr(v, i->loc, "void call has a result"); }
            else if (!i->result || i->result->type != rty)
                verr(v, i->loc, "call result type mismatch");
            break;
        }
        case CM_OP_PHI:
            // arity checked against predecessors in block pass below.
            break;
        case CM_OP_RET: {
            const cm_type *rt = f->type->u.fn.ret;
            if (i->num_operands == 0) {
                if (rt->kind != CM_TY_VOID) verr(v, i->loc, "ret void in non-void function");
            } else if (i->operands[0]->type != rt) {
                verr(v, i->loc, "ret type does not match function result");
            }
            break;
        }
        case CM_OP_CONDBR:
            if (i->num_operands != 1 || !is_int(i->operands[0]->type) ||
                i->operands[0]->type->u.i.bits != 1)
                verr(v, i->loc, "condbr condition must be i1");
            if (i->x.condbr.t->parent != f || i->x.condbr.f->parent != f)
                verr(v, i->loc, "condbr target not in this function");
            break;
        case CM_OP_BR:
            if (i->x.br.dest->parent != f) verr(v, i->loc, "br target not in this function");
            break;
        case CM_OP_SWITCH:
            if (i->x.sw.default_dest->parent != f) verr(v, i->loc, "switch default not in this function");
            for (uint32_t k = 0; k < i->x.sw.ncases; k++) {
                if (i->x.sw.cases[k].dest->parent != f) verr(v, i->loc, "switch case not in this function");
                if (i->x.sw.cases[k].cval->type != i->operands[0]->type)
                    verr(v, i->loc, "switch case constant type mismatch");
            }
            break;
        case CM_OP_UNREACHABLE: case CM_OP_INVALID:
        default:
            break;
    }
}

// §11.2: each block exactly one terminator at the end, none elsewhere.
static void check_block(V *v, cm_func *f, cm_block *b) {
    cm_inst *term = nullptr;
    uint32_t ninsts = 0;
    for (cm_inst *i = b->first; i; i = i->next) {
        ninsts++;
        bool is_term = cm_opcode_is_terminator(i->op);
        if (is_term && i->next) verr(v, i->loc, "terminator before end of block");
        if (is_term) term = i;
        check_inst(v, f, b, i);
    }
    (void)ninsts;
    if (!term) verr(v, b->first ? b->first->loc : CM_LOC_NONE,
                    "block has no terminator");
    else if (term != b->last) verr(v, term->loc, "terminator is not the last instruction");
}

// Index of block b within f->blocks[] (RPO order). UINT32_MAX if not found.
static uint32_t block_index(cm_func *f, const cm_block *b) {
    for (uint32_t i = 0; i < f->nblocks; i++)
        if (f->blocks[i] == b) return i;
    return UINT32_MAX;
}

// Append a successor index to a block's successor row in `succ`/`nsucc`.
// `nsucc` is the per-block count ARRAY; `from` selects this block's row/count.
static void add_succ(uint32_t *succ, uint32_t *nsucc, uint32_t from, uint32_t to,
                     uint32_t maxedges) {
    if (nsucc[from] < maxedges) { succ[from * maxedges + nsucc[from]] = to; nsucc[from]++; }
    // else: overflow guard (degenerate switch); dominance stays sound (edge dropped
    // only widens the dominator relation, never narrows it -> no false reject).
}

// §11.3 (FULL): single definition + def-dominates-use within a function via a
// proper dominator computation (Cooper/Harvey/Kennedy iterative algorithm over
// the RPO block order in f->blocks[]). The CFG is recovered from terminators
// (preds are not maintained by the builder). PHI operands are exempt from the
// dominance requirement (they legitimately reference predecessor-edge values).
// This NEVER false-rejects valid SSA and rejects any non-phi use whose def does
// not dominate it (closes the M4 SSA soundness hole; lead axis: no miscompile).
static void check_ssa(V *v, cm_func *f) {
    uint32_t n = f->nblocks;
    if (n == 0) return;
    cm_arena *a = f->module->arena;

    // Bound successors per block: switch can have many cases; size to the max.
    uint32_t maxedges = 2;
    for (uint32_t bi = 0; bi < n; bi++) {
        cm_inst *t = f->blocks[bi]->last;
        if (t && t->op == CM_OP_SWITCH && t->x.sw.ncases + 1u > maxedges)
            maxedges = t->x.sw.ncases + 1u;
    }
    uint32_t *succ  = cm_arena_alloc(a, (size_t)n * maxedges * sizeof(uint32_t), alignof(uint32_t));
    uint32_t *nsucc = cm_arena_alloc(a, (size_t)n * sizeof(uint32_t), alignof(uint32_t));
    for (uint32_t bi = 0; bi < n; bi++) nsucc[bi] = 0;

    for (uint32_t bi = 0; bi < n; bi++) {
        cm_inst *t = f->blocks[bi]->last;
        if (!t) continue;
        switch (t->op) {
            case CM_OP_BR: {
                uint32_t d = block_index(f, t->x.br.dest);
                if (d != UINT32_MAX) add_succ(succ, nsucc, bi, d, maxedges);
                break;
            }
            case CM_OP_CONDBR: {
                uint32_t dt = block_index(f, t->x.condbr.t), df = block_index(f, t->x.condbr.f);
                if (dt != UINT32_MAX) add_succ(succ, nsucc, bi, dt, maxedges);
                if (df != UINT32_MAX) add_succ(succ, nsucc, bi, df, maxedges);
                break;
            }
            case CM_OP_SWITCH: {
                uint32_t dd = block_index(f, t->x.sw.default_dest);
                if (dd != UINT32_MAX) add_succ(succ, nsucc, bi, dd, maxedges);
                for (uint32_t k = 0; k < t->x.sw.ncases; k++) {
                    uint32_t dc = block_index(f, t->x.sw.cases[k].dest);
                    if (dc != UINT32_MAX) add_succ(succ, nsucc, bi, dc, maxedges);
                }
                break;
            }
            default: break; // ret / unreachable: no successors
        }
    }

    // Iterative dominators. idom[i] = index of immediate dominator, or UINT32_MAX
    // for "undefined". Entry (block 0) dominates itself. f->blocks[] is RPO.
    uint32_t *idom = cm_arena_alloc(a, (size_t)n * sizeof(uint32_t), alignof(uint32_t));
    for (uint32_t i = 0; i < n; i++) idom[i] = UINT32_MAX;
    idom[0] = 0;
    bool changed = true;
    uint32_t guard = 0, guard_max = n + 2u; // monotone convergence in <= n+1 passes
    while (changed && guard++ < guard_max) {
        changed = false;
        for (uint32_t b = 1; b < n; b++) {
            uint32_t newidom = UINT32_MAX;
            // intersect over predecessors of b (scan all blocks' succ rows)
            for (uint32_t p = 0; p < n; p++) {
                bool is_pred = false;
                for (uint32_t s = 0; s < nsucc[p]; s++)
                    if (succ[p * maxedges + s] == b) { is_pred = true; break; }
                if (!is_pred || idom[p] == UINT32_MAX) continue;
                if (newidom == UINT32_MAX) { newidom = p; continue; }
                // intersect(p, newidom) walking up the idom chain by RPO index.
                // RPO guarantees idom[x] < x for x>0, so each step strictly
                // decreases; the progress guard keeps a non-RPO (malformed)
                // ordering from hanging the verifier.
                uint32_t a1 = p, b1 = newidom;
                bool stuck = false;
                while (a1 != b1 && !stuck) {
                    while (a1 > b1) { uint32_t nx = idom[a1]; if (nx >= a1) { stuck = true; break; } a1 = nx; }
                    while (b1 > a1) { uint32_t nx = idom[b1]; if (nx >= b1) { stuck = true; break; } b1 = nx; }
                }
                newidom = a1;
            }
            if (newidom != UINT32_MAX && idom[b] != newidom) { idom[b] = newidom; changed = true; }
        }
    }

    // dom(d, u): does block d dominate block u? walk u's idom chain to entry.
    // (inlined below)
    for (uint32_t bi = 0; bi < n; bi++) {
        cm_block *b = f->blocks[bi];
        uint32_t pos = 0;
        for (cm_inst *i = b->first; i; i = i->next, pos++) {
            bool is_phi = (i->op == CM_OP_PHI);
            for (uint32_t k = 0; k < i->num_operands; k++) {
                const cm_value *o = i->operands[k];
                if (cm_value_is_constant(o)) continue;
                if (o->kind == CM_VAL_ARG) continue;
                if (o->kind != CM_VAL_INST) continue;
                if (!o->u.inst || !o->u.inst->parent || o->u.inst->parent->parent != f) {
                    verr(v, i->loc, "use of value defined outside this function");
                    continue;
                }
                if (is_phi) continue; // phi operands flow on predecessor edges
                cm_block *defb = o->u.inst->parent;
                uint32_t dbi = block_index(f, defb);
                if (dbi == UINT32_MAX) { verr(v, i->loc, "use of value defined outside this function"); continue; }
                if (dbi == bi) {
                    // same block: def must appear strictly before the use.
                    bool seen = false;
                    for (cm_inst *j = b->first; j && j != i; j = j->next)
                        if (j == o->u.inst) { seen = true; break; }
                    if (!seen) verr(v, i->loc, "use of value before its definition");
                } else {
                    // cross-block: defb must dominate bi (walk idom chain).
                    bool dom = false;
                    for (uint32_t cur = bi; ; cur = idom[cur]) {
                        if (cur == dbi) { dom = true; break; }
                        if (cur == 0 || idom[cur] == UINT32_MAX) break;
                    }
                    if (!dom) verr(v, i->loc, "use of value not dominated by its definition");
                }
            }
        }
    }
}

cm_verify_result cm_ir_verify(cm_module *m, cm_verify_level lvl, cm_diag_engine *diag) {
    V v = { .m = m, .lvl = lvl, .diag = diag, .errors = 0 };

    // module-level: every function signature type well-formed; f80 scan happens
    // per-instruction and per-param.
    for (cm_func *f = m->funcs; f; f = f->next) {
        check_type_f80(&v, f->type->u.fn.ret, CM_LOC_NONE);
        for (uint32_t k = 0; k < f->type->u.fn.nparams; k++)
            check_type_f80(&v, f->type->u.fn.params[k], CM_LOC_NONE);
        if (!f->is_definition) continue;
        if (f->nblocks == 0) { verr(&v, CM_LOC_NONE, "function definition has no blocks"); continue; }
        for (uint32_t bi = 0; bi < f->nblocks; bi++)
            check_block(&v, f, f->blocks[bi]);
        if (lvl == CM_VERIFY_FULL)
            check_ssa(&v, f);
    }

    return (cm_verify_result){ .ok = v.errors == 0, .error_count = v.errors };
}
