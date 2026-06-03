// cm_irbuilder.c — IRBuilder-style construction (docs/05 §13).
#include "cm_irbuilder.h"

#include <string.h>

struct cm_builder {
    cm_func  *func;
    cm_block *insert;
    cm_loc    loc;
};

cm_builder *cm_builder_new(cm_func *f) {
    cm_builder *b = CM_ARENA_NEW(f->module->arena, cm_builder);
    *b = (cm_builder){ .func = f, .insert = nullptr, .loc = CM_LOC_NONE };
    return b;
}
void cm_builder_set_insert(cm_builder *b, cm_block *bb) { b->insert = bb; }
cm_block *cm_builder_block(const cm_builder *b) { return b->insert; }
void cm_builder_set_loc(cm_builder *b, cm_loc loc) { b->loc = loc; }

static cm_arena *cm__a(const cm_builder *b) { return b->func->module->arena; }

// Allocate an instruction, append at end of the insert block, set result value.
static cm_inst *cm__emit(cm_builder *b, cm_opcode op, const cm_type *rty,
                         const cm_value *const *ops, uint32_t nops, uint32_t flags) {
    cm_arena *a = cm__a(b);
    cm_inst *i = CM_ARENA_NEW(a, cm_inst);
    *i = (cm_inst){ .op = op, .flags = flags, .parent = b->insert, .loc = b->loc };
    if (nops) {
        i->operands = CM_ARENA_NEW_N(a, const cm_value *, nops);
        memcpy(i->operands, ops, nops * sizeof *ops);
        i->num_operands = nops;
    }
    if (rty && rty->kind != CM_TY_VOID) {
        cm_value *r = CM_ARENA_NEW(a, cm_value);
        *r = (cm_value){ .kind = CM_VAL_INST, .type = rty, .loc = b->loc };
        r->u.inst = i;
        r->id = b->func->next_value_id++;
        i->result = r;
    }
    // append
    cm_block *bb = b->insert;
    i->prev = bb->last;
    if (bb->last) bb->last->next = i; else bb->first = i;
    bb->last = i;
    return i;
}

// ---- binary helpers -------------------------------------------------------
static cm_value *cm__bin(cm_builder *b, cm_opcode op, const cm_value *x,
                         const cm_value *y, uint32_t flags) {
    const cm_value *ops[2] = { x, y };
    return cm__emit(b, op, x->type, ops, 2, flags)->result;
}

cm_value *cm_build_add (cm_builder *b, const cm_value *x, const cm_value *y, uint32_t f) { return cm__bin(b, CM_OP_ADD,  x, y, f); }
cm_value *cm_build_sub (cm_builder *b, const cm_value *x, const cm_value *y, uint32_t f) { return cm__bin(b, CM_OP_SUB,  x, y, f); }
cm_value *cm_build_mul (cm_builder *b, const cm_value *x, const cm_value *y, uint32_t f) { return cm__bin(b, CM_OP_MUL,  x, y, f); }
cm_value *cm_build_udiv(cm_builder *b, const cm_value *x, const cm_value *y, uint32_t f) { return cm__bin(b, CM_OP_UDIV, x, y, f); }
cm_value *cm_build_sdiv(cm_builder *b, const cm_value *x, const cm_value *y, uint32_t f) { return cm__bin(b, CM_OP_SDIV, x, y, f); }
cm_value *cm_build_urem(cm_builder *b, const cm_value *x, const cm_value *y) { return cm__bin(b, CM_OP_UREM, x, y, 0); }
cm_value *cm_build_srem(cm_builder *b, const cm_value *x, const cm_value *y) { return cm__bin(b, CM_OP_SREM, x, y, 0); }
cm_value *cm_build_and (cm_builder *b, const cm_value *x, const cm_value *y) { return cm__bin(b, CM_OP_AND,  x, y, 0); }
cm_value *cm_build_or  (cm_builder *b, const cm_value *x, const cm_value *y) { return cm__bin(b, CM_OP_OR,   x, y, 0); }
cm_value *cm_build_xor (cm_builder *b, const cm_value *x, const cm_value *y) { return cm__bin(b, CM_OP_XOR,  x, y, 0); }
cm_value *cm_build_shl (cm_builder *b, const cm_value *x, const cm_value *y, uint32_t f) { return cm__bin(b, CM_OP_SHL,  x, y, f); }
cm_value *cm_build_lshr(cm_builder *b, const cm_value *x, const cm_value *y, uint32_t f) { return cm__bin(b, CM_OP_LSHR, x, y, f); }
cm_value *cm_build_ashr(cm_builder *b, const cm_value *x, const cm_value *y, uint32_t f) { return cm__bin(b, CM_OP_ASHR, x, y, f); }

cm_value *cm_build_fadd(cm_builder *b, const cm_value *x, const cm_value *y, uint32_t f) { return cm__bin(b, CM_OP_FADD, x, y, f); }
cm_value *cm_build_fsub(cm_builder *b, const cm_value *x, const cm_value *y, uint32_t f) { return cm__bin(b, CM_OP_FSUB, x, y, f); }
cm_value *cm_build_fmul(cm_builder *b, const cm_value *x, const cm_value *y, uint32_t f) { return cm__bin(b, CM_OP_FMUL, x, y, f); }
cm_value *cm_build_fdiv(cm_builder *b, const cm_value *x, const cm_value *y, uint32_t f) { return cm__bin(b, CM_OP_FDIV, x, y, f); }
cm_value *cm_build_fneg(cm_builder *b, const cm_value *x, uint32_t f) {
    const cm_value *ops[1] = { x };
    return cm__emit(b, CM_OP_FNEG, x->type, ops, 1, f)->result;
}

cm_value *cm_build_icmp(cm_builder *b, cm_icmp_pred p, const cm_value *x, const cm_value *y) {
    const cm_value *ops[2] = { x, y };
    const cm_type *i1 = cm_ty_int(b->func->module, 1);
    cm_inst *i = cm__emit(b, CM_OP_ICMP, i1, ops, 2, 0);
    i->x.icmp.pred = p;
    return i->result;
}
cm_value *cm_build_fcmp(cm_builder *b, cm_fcmp_pred p, const cm_value *x, const cm_value *y) {
    const cm_value *ops[2] = { x, y };
    const cm_type *i1 = cm_ty_int(b->func->module, 1);
    cm_inst *i = cm__emit(b, CM_OP_FCMP, i1, ops, 2, 0);
    i->x.fcmp.pred = p;
    return i->result;
}

cm_value *cm_build_cast(cm_builder *b, cm_opcode op, const cm_value *x, const cm_type *to) {
    const cm_value *ops[1] = { x };
    cm_inst *i = cm__emit(b, op, to, ops, 1, 0);
    i->x.cast.to = to;
    return i->result;
}

cm_value *cm_build_alloca(cm_builder *b, const cm_type *elt, const cm_value *count, uint32_t align) {
    const cm_type *pt = cm_ty_ptr(b->func->module, 0);
    uint32_t n = count ? 1u : 0u;
    const cm_value *ops[1]; if (count) ops[0] = count;
    cm_inst *i = cm__emit(b, CM_OP_ALLOCA, pt, n ? ops : nullptr, n, 0);
    i->x.alloca_.elt = elt;
    i->x.alloca_.align = align;
    i->x.alloca_.count = count;
    return i->result;
}

cm_value *cm_build_load(cm_builder *b, const cm_type *t, const cm_value *p,
                        uint32_t align, uint32_t flags) {
    const cm_value *ops[1] = { p };
    cm_inst *i = cm__emit(b, CM_OP_LOAD, t, ops, 1, flags);
    i->x.mem.ty = t;
    i->x.mem.align = align;
    return i->result;
}
void cm_build_store(cm_builder *b, const cm_value *v, const cm_value *p,
                    uint32_t align, uint32_t flags) {
    const cm_value *ops[2] = { v, p };
    cm_inst *i = cm__emit(b, CM_OP_STORE, cm_ty_void(b->func->module), ops, 2, flags);
    i->x.mem.ty = v->type;
    i->x.mem.align = align;
}

cm_value *cm_build_gep(cm_builder *b, const cm_type *elt, const cm_value *base,
                       const cm_value *const *idx, uint32_t nidx, uint32_t flags) {
    cm_arena *a = cm__a(b);
    uint32_t nops = 1u + nidx;
    const cm_value **ops = CM_ARENA_NEW_N(a, const cm_value *, nops);
    ops[0] = base;
    for (uint32_t k = 0; k < nidx; k++) ops[1 + k] = idx[k];
    cm_inst *i = cm__emit(b, CM_OP_GEP, cm_ty_ptr(b->func->module, 0), ops, nops, flags);
    i->x.gep.elt = elt;
    return i->result;
}

cm_value *cm_build_select(cm_builder *b, const cm_value *cond,
                          const cm_value *t, const cm_value *f) {
    const cm_value *ops[3] = { cond, t, f };
    return cm__emit(b, CM_OP_SELECT, t->type, ops, 3, 0)->result;
}

cm_value *cm_build_call(cm_builder *b, const cm_type *fnty, const cm_value *callee,
                        const cm_value *const *args, uint32_t nargs, cm_block *unwind_to) {
    cm_arena *a = cm__a(b);
    uint32_t nops = 1u + nargs;
    const cm_value **ops = CM_ARENA_NEW_N(a, const cm_value *, nops);
    ops[0] = callee;
    for (uint32_t k = 0; k < nargs; k++) ops[1 + k] = args[k];
    const cm_type *rty = (fnty->kind == CM_TY_FUNC) ? fnty->u.fn.ret
                                                     : cm_ty_void(b->func->module);
    cm_inst *i = cm__emit(b, CM_OP_CALL, rty, ops, nops, 0);
    i->x.call.fnty = fnty;
    i->x.call.unwind_to = unwind_to;
    return i->result;   // null for void return
}

cm_value *cm_build_phi(cm_builder *b, const cm_type *t,
                       const cm_phi_edge *edges, uint32_t nedges) {
    cm_arena *a = cm__a(b);
    // operands carry the incoming values (so def-use chains see them).
    const cm_value **ops = nedges ? CM_ARENA_NEW_N(a, const cm_value *, nedges) : nullptr;
    cm_phi_edge *own = nedges ? CM_ARENA_NEW_N(a, cm_phi_edge, nedges) : nullptr;
    for (uint32_t k = 0; k < nedges; k++) { ops[k] = edges[k].value; own[k] = edges[k]; }
    cm_inst *i = cm__emit(b, CM_OP_PHI, t, ops, nedges, 0);
    i->x.phi.edges = own;
    i->x.phi.nedges = nedges;
    return i->result;
}

void cm_build_ret(cm_builder *b, const cm_value *v) {
    const cm_value *ops[1]; uint32_t n = 0;
    if (v) { ops[0] = v; n = 1; }
    (void)cm__emit(b, CM_OP_RET, cm_ty_void(b->func->module), n ? ops : nullptr, n, 0);
}
void cm_build_br(cm_builder *b, cm_block *dest) {
    cm_inst *i = cm__emit(b, CM_OP_BR, cm_ty_void(b->func->module), nullptr, 0, 0);
    i->x.br.dest = dest;
}
void cm_build_condbr(cm_builder *b, const cm_value *cond, cm_block *t, cm_block *f) {
    const cm_value *ops[1] = { cond };
    cm_inst *i = cm__emit(b, CM_OP_CONDBR, cm_ty_void(b->func->module), ops, 1, 0);
    i->x.condbr.t = t;
    i->x.condbr.f = f;
}
void cm_build_switch(cm_builder *b, const cm_value *v, cm_block *default_dest,
                     const cm_switch_case *cases, uint32_t ncases) {
    cm_arena *a = cm__a(b);
    const cm_value *ops[1] = { v };
    cm_inst *i = cm__emit(b, CM_OP_SWITCH, cm_ty_void(b->func->module), ops, 1, 0);
    cm_switch_case *own = ncases ? CM_ARENA_NEW_N(a, cm_switch_case, ncases) : nullptr;
    for (uint32_t k = 0; k < ncases; k++) own[k] = cases[k];
    i->x.sw.default_dest = default_dest;
    i->x.sw.cases = own;
    i->x.sw.ncases = ncases;
}
void cm_build_unreachable(cm_builder *b) {
    (void)cm__emit(b, CM_OP_UNREACHABLE, cm_ty_void(b->func->module), nullptr, 0, 0);
}
void cm_build_inline_asm(cm_builder *b, const cm_ir_asm *payload,
                         const cm_value *const *ops, uint32_t nops) {
    cm_inst *i = cm__emit(b, CM_OP_INLINE_ASM, cm_ty_void(b->func->module),
                          ops, nops, 0);
    i->x.asm_ = payload;
}
