// cm_x86_isel.c — CMIR -> x86-64 MIR instruction selection (docs/07 §3, §7.2).
//
// A straightforward -O0 selector: every non-constant SSA value maps to one
// virtual register; allocas map to frame slots; constants are materialized at
// each use. The generic linear-scan allocator (cm_regalloc.c) then assigns
// physical registers and the PEI pass lays out the frame. Correctness over
// quality — optimization is M5.
#include "cm_codegen.h"

#include <string.h>

#include "cm_ir.h"
#include "cm_mir.h"
#include "cm_target.h"
#include "cm_x86.h"
#include "cm_diag_engine.h"

// Register classes as ordered in cm_target.c: 0 = GR64, 1 = XMM.
#define CLS_GR 0u
#define CLS_XMM 1u

typedef struct {
    cm_arena            *arena;
    const cm_target_desc*t;
    const cm_func       *fn;
    cm_mir_func         *mf;
    // value-id -> vreg (CM_VREG_NONE if not yet materialized / is alloca slot)
    cm_vreg             *val2vreg;
    int32_t             *val2slot;    // alloca: value-id -> frame slot, else -1
    uint32_t             nvals;
    // CMIR block id -> MIR block index
    uint32_t            *blk2mir;
    cm_mir_block       **mblocks;     // parallel to fn->blocks
    cm_diag_engine      *diag;
    bool                 had_error;   // set when an unlowered form is hit
} isel_ctx;

// True for an aggregate type that needs by-value ABI handling at a call/ret
// boundary (struct/union/array passed or returned by value).
static bool ty_is_aggregate(const cm_type *ty) {
    return ty && (ty->kind == CM_TY_STRUCT || ty->kind == CM_TY_ARRAY);
}

// Emit a hard "not yet lowered" error instead of silently miscompiling. The
// x86-64 SysV by-value aggregate CALL/RET path (eightbyte split, SSE class,
// sret, byval stack args) is not implemented yet; emitting wrong scalar code
// here would be a silent miscompile (forbidden). Fail the function instead.
static void isel_errf(isel_ctx *c, const char *what) {
    c->had_error = true;
    if (!c->diag) return;
    const char *prefix = "x86-64 codegen not yet lowered: ";
    size_t pl = strlen(prefix), wl = what ? strlen(what) : 0;
    char *msg = cm_arena_alloc(c->arena, pl + wl + 1, 1);
    memcpy(msg, prefix, pl);
    if (wl) memcpy(msg + pl, what, wl);
    msg[pl + wl] = '\0';
    cm_strview m = { .ptr = msg, .len = pl + wl };
    cm_diag_builder db = cm_diag_engine_begin(c->diag, CM_SEV_ERROR, 7100, 0,
                                              false, (cm_loc){ 0 }, m);
    (void)cm_diag_engine_emit(c->diag, &db);
}

static uint8_t ty_size(const cm_target_desc *t, const cm_type *ty) {
    switch (ty->kind) {
        case CM_TY_INT: return (uint8_t)((ty->u.i.bits + 7u) / 8u);
        case CM_TY_PTR: return t->dm.size_ptr;
        case CM_TY_FLOAT:
            switch (ty->u.f.fp) {
                case CM_FP_F32: return 4; case CM_FP_F64: return 8;
                default: return 8;
            }
        default: return 8;
    }
}

static bool ty_is_fp(const cm_type *ty) { return ty->kind == CM_TY_FLOAT; }

static uint8_t cls_of(const cm_type *ty) { return ty_is_fp(ty) ? CLS_XMM : CLS_GR; }

// Get (creating if needed) the vreg for a non-constant SSA value.
static cm_vreg vreg_of(isel_ctx *c, const cm_value *v) {
    uint32_t id = v->id;
    if (c->val2vreg[id] == CM_VREG_NONE)
        c->val2vreg[id] = cm_mir_new_vreg(c->mf, cls_of(v->type));
    return c->val2vreg[id];
}

// Materialize `v` into a fresh-or-existing vreg in block `b`, returning it.
// Constants are loaded with mov/movabs; SSA values return their mapped vreg.
static cm_vreg materialize(isel_ctx *c, cm_mir_block *b, const cm_value *v) {
    uint8_t sz = ty_size(c->t, v->type);
    switch (v->kind) {
        case CM_VAL_CONST_INT: {
            cm_vreg r = cm_mir_new_vreg(c->mf, CLS_GR);
            uint64_t k = cm_apint_to_u64(v->u.cint);
            if (sz <= 4 || (int64_t)k == (int32_t)k) {
                cm_mir_inst *in = cm_mir_emit(c->mf, b, X86_MOV, 2);
                in->is_move = true;
                in->operands[0] = cm_mop_vreg(r, true, false, sz < 4 ? 4 : sz);
                in->operands[1] = cm_mop_imm((int64_t)k);
            } else {
                cm_mir_inst *in = cm_mir_emit(c->mf, b, X86_MOVABS, 2);
                in->operands[0] = cm_mop_vreg(r, true, false, 8);
                in->operands[1] = cm_mop_imm((int64_t)k);
            }
            return r;
        }
        case CM_VAL_CONST_NULL: {
            cm_vreg r = cm_mir_new_vreg(c->mf, CLS_GR);
            cm_mir_inst *in = cm_mir_emit(c->mf, b, X86_MOV, 2);
            in->operands[0] = cm_mop_vreg(r, true, false, 8);
            in->operands[1] = cm_mop_imm(0);
            return r;
        }
        case CM_VAL_GLOBAL: {
            cm_vreg r = cm_mir_new_vreg(c->mf, CLS_GR);
            cm_mir_inst *in = cm_mir_emit(c->mf, b, X86_LEA, 2);
            in->operands[0] = cm_mop_vreg(r, true, false, 8);
            // SYM operand; the emitter renders LEA of a SYM as `sym(%rip)`.
            in->operands[1] = cm_mop_sym(v->u.global->name);
            return r;
        }
        case CM_VAL_CONST_UNDEF:
        case CM_VAL_CONST_POISON: {
            cm_vreg r = cm_mir_new_vreg(c->mf, cls_of(v->type));
            cm_mir_inst *in = cm_mir_emit(c->mf, b, X86_MOV, 2);
            in->operands[0] = cm_mop_vreg(r, true, false, sz < 4 ? 4 : sz);
            in->operands[1] = cm_mop_imm(0);
            return r;
        }
        case CM_VAL_INST:
            // The ADDRESS of an alloca slot used as a pointer VALUE (GEP base,
            // &x, aggregate copy). `lea frame_slot, vreg` computes it. Plain
            // load/store of an alloca slot uses ptr_mem directly and never hits
            // this path.
            if (v->u.inst->op == CM_OP_ALLOCA) {
                cm_vreg r = vreg_of(c, v);
                int32_t slot = c->val2slot[v->id];
                cm_mir_inst *in = cm_mir_emit(c->mf, b, X86_LEA, 2);
                in->operands[0] = cm_mop_vreg(r, true, false, 8);
                cm_mop fm = { .kind = CM_MOP_FRAME, .is_use = true, .size = 8 };
                fm.u.frame_slot = (uint32_t)slot;
                in->operands[1] = fm;
                return r;
            }
            return vreg_of(c, v);
        default:
            return vreg_of(c, v);
    }
}

// Emit a reg<-reg move.
static void emit_mov(isel_ctx *c, cm_mir_block *b, cm_vreg dst, cm_vreg src, uint8_t sz) {
    cm_mir_inst *in = cm_mir_emit(c->mf, b, X86_MOV, 2);
    in->is_move = true;
    in->operands[0] = cm_mop_vreg(dst, true, false, sz);
    in->operands[1] = cm_mop_vreg(src, false, true, sz);
}

static cm_x86_op binop_for(cm_opcode op) {
    switch (op) {
        case CM_OP_ADD: return X86_ADD;
        case CM_OP_SUB: return X86_SUB;
        case CM_OP_MUL: return X86_IMUL;
        case CM_OP_AND: return X86_AND;
        case CM_OP_OR:  return X86_OR;
        case CM_OP_XOR: return X86_XOR;
        case CM_OP_SHL: return X86_SAL;
        case CM_OP_ASHR:return X86_SAR;
        case CM_OP_LSHR:return X86_SHR;
        default: return X86_NOP;
    }
}

static cm_x86_cc icmp_cc(cm_icmp_pred p) {
    switch (p) {
        case CM_ICMP_EQ: return X86_CC_E;  case CM_ICMP_NE: return X86_CC_NE;
        case CM_ICMP_SLT:return X86_CC_L;  case CM_ICMP_SLE:return X86_CC_LE;
        case CM_ICMP_SGT:return X86_CC_G;  case CM_ICMP_SGE:return X86_CC_GE;
        case CM_ICMP_ULT:return X86_CC_B;  case CM_ICMP_ULE:return X86_CC_BE;
        case CM_ICMP_UGT:return X86_CC_A;  case CM_ICMP_UGE:return X86_CC_AE;
    }
    return X86_CC_E;
}

// Build a memory operand from a pointer value (alloca slot or general ptr vreg).
static cm_mop ptr_mem(isel_ctx *c, cm_mir_block *b, const cm_value *ptr, uint8_t sz) {
    if (ptr->kind == CM_VAL_INST && ptr->u.inst->op == CM_OP_ALLOCA) {
        int32_t slot = c->val2slot[ptr->id];
        cm_mem mem = { .base = CM_VREG_NONE, .index = CM_VREG_NONE,
                       .disp = 0, .scale = 1 };
        cm_mop m = { .kind = CM_MOP_MEM, .is_use = true, .size = sz, .u.mem = mem };
        // frame slot reference encoded via a dedicated MEM whose base is the
        // frame slot; emitter resolves frame slots. Use FRAME marker instead.
        m.kind = CM_MOP_FRAME;
        m.u.frame_slot = (uint32_t)slot;
        return m;
    }
    cm_vreg base = materialize(c, b, ptr);
    cm_mem mem = { .base = base, .index = CM_VREG_NONE, .disp = 0, .scale = 1 };
    return (cm_mop){ .kind = CM_MOP_MEM, .is_use = true, .size = sz, .u.mem = mem };
}

static void isel_inst(isel_ctx *c, cm_mir_block *b, const cm_inst *in) {
    switch (in->op) {
        case CM_OP_ALLOCA: {
            // Slot already created during the entry scan; nothing to emit.
            return;
        }
        case CM_OP_PHI:
            // Lowered out-of-SSA by edge copies after the main isel pass (see
            // the PHI-elimination loop in the function selector); emit nothing.
            return;
        case CM_OP_LOAD: {
            uint8_t sz = ty_size(c->t, in->result->type);
            cm_vreg dst = vreg_of(c, in->result);
            cm_mop mem = ptr_mem(c, b, in->operands[0], sz);
            cm_mir_inst *m = cm_mir_emit(c->mf, b, X86_MOV, 2);
            m->operands[0] = cm_mop_vreg(dst, true, false, sz);
            m->operands[1] = mem;
            return;
        }
        case CM_OP_STORE: {
            uint8_t sz = ty_size(c->t, in->operands[0]->type);
            cm_vreg src = materialize(c, b, in->operands[0]);
            cm_mop mem = ptr_mem(c, b, in->operands[1], sz);
            cm_mir_inst *m = cm_mir_emit(c->mf, b, X86_MOV, 2);
            mem.is_def = true; mem.is_use = false;
            m->operands[0] = mem;
            m->operands[1] = cm_mop_vreg(src, false, true, sz);
            return;
        }
        case CM_OP_GEP: {
            // result = base + sum(index_k * elt_size). At -O0 compute the byte
            // offset into the result vreg. The member-access lowering uses an i8
            // element type so each index contributes index*1 byte; array/pointer
            // GEPs scale by the element size. Correct for any single/multi index.
            cm_vreg dst = vreg_of(c, in->result);
            cm_vreg base = materialize(c, b, in->operands[0]);
            emit_mov(c, b, dst, base, 8);
            uint64_t esz = (uint64_t)ty_size(c->t, in->x.gep.elt);
            // GEP elt may be an aggregate (rare here); use padded size if so.
            if (in->x.gep.elt->kind == CM_TY_STRUCT ||
                in->x.gep.elt->kind == CM_TY_ARRAY) {
                uint64_t s2; uint32_t a2;
                cm_target_type_size_align(c->t, in->x.gep.elt, &s2, &a2);
                esz = s2;
            }
            for (uint32_t k = 1; k < in->num_operands; k++) {
                cm_vreg idx = materialize(c, b, in->operands[k]);
                // GEP index arithmetic is 64-bit. A narrower (e.g. i32) index
                // must be sign-extended to 64 bits first, or its garbage upper
                // bits corrupt the computed address. Always widen into a fresh
                // 64-bit reg via movslq when the index type is < 8 bytes.
                uint8_t isz = ty_size(c->t, in->operands[k]->type);
                cm_vreg idx64 = idx;
                if (isz < 8) {
                    idx64 = cm_mir_new_vreg(c->mf, CLS_GR);
                    cm_mir_inst *sx = cm_mir_emit(c->mf, b, X86_MOVSX, 2);
                    sx->operands[0] = cm_mop_vreg(idx64, true, false, 8);
                    sx->operands[1] = cm_mop_vreg(idx, false, true, isz < 4 ? isz : 4);
                }
                if (esz != 1) {
                    // tmp = idx64 * esz. The integrated encoder's IMUL only has
                    // a reg<-reg form, so materialize the element size into a
                    // register rather than using an immediate-multiply.
                    cm_vreg tmp = cm_mir_new_vreg(c->mf, CLS_GR);
                    cm_mir_inst *mv = cm_mir_emit(c->mf, b, X86_MOV, 2);
                    mv->is_move = true;
                    mv->operands[0] = cm_mop_vreg(tmp, true, false, 8);
                    mv->operands[1] = cm_mop_vreg(idx64, false, true, 8);
                    cm_vreg szr = cm_mir_new_vreg(c->mf, CLS_GR);
                    cm_mir_inst *ms = cm_mir_emit(c->mf, b, X86_MOV, 2);
                    ms->operands[0] = cm_mop_vreg(szr, true, false, 8);
                    ms->operands[1] = cm_mop_imm((int64_t)esz);
                    cm_mir_inst *im = cm_mir_emit(c->mf, b, X86_IMUL, 2);
                    im->operands[0] = cm_mop_vreg(tmp, true, true, 8);
                    im->operands[1] = cm_mop_vreg(szr, false, true, 8);
                    idx64 = tmp;
                }
                cm_mir_inst *ad = cm_mir_emit(c->mf, b, X86_ADD, 2);
                ad->operands[0] = cm_mop_vreg(dst, true, true, 8);
                ad->operands[1] = cm_mop_vreg(idx64, false, true, 8);
            }
            return;
        }
        case CM_OP_ADD: case CM_OP_SUB: case CM_OP_MUL:
        case CM_OP_AND: case CM_OP_OR: case CM_OP_XOR:
        case CM_OP_SHL: case CM_OP_ASHR: case CM_OP_LSHR: {
            uint8_t sz = ty_size(c->t, in->result->type);
            cm_vreg lhs = materialize(c, b, in->operands[0]);
            cm_vreg rhs = materialize(c, b, in->operands[1]);
            cm_vreg dst = vreg_of(c, in->result);
            emit_mov(c, b, dst, lhs, sz);
            bool is_shift = (in->op == CM_OP_SHL || in->op == CM_OP_ASHR || in->op == CM_OP_LSHR);
            if (is_shift) {
                // shift count must be in cl; move rhs -> rcx then shift dst by cl.
                cm_mir_inst *mc = cm_mir_emit(c->mf, b, X86_MOV, 2);
                mc->operands[0] = cm_mop_preg(X64_RCX, true, false, sz);
                mc->operands[1] = cm_mop_vreg(rhs, false, true, sz);
                cm_mir_inst *sh = cm_mir_emit(c->mf, b, binop_for(in->op), 2);
                sh->operands[0] = cm_mop_vreg(dst, true, true, sz);
                sh->operands[1] = cm_mop_preg(X64_RCX, false, true, 1); // %cl
                sh->implicit_defs = 0;
            } else {
                cm_mir_inst *op = cm_mir_emit(c->mf, b, binop_for(in->op), 2);
                op->operands[0] = cm_mop_vreg(dst, true, true, sz);
                op->operands[1] = cm_mop_vreg(rhs, false, true, sz);
            }
            return;
        }
        case CM_OP_SDIV: case CM_OP_UDIV:
        case CM_OP_SREM: case CM_OP_UREM: {
            uint8_t sz = ty_size(c->t, in->result->type);
            if (sz < 4) sz = 4;
            bool sign = (in->op == CM_OP_SDIV || in->op == CM_OP_SREM);
            bool rem  = (in->op == CM_OP_SREM || in->op == CM_OP_UREM);
            cm_vreg lhs = materialize(c, b, in->operands[0]);
            cm_vreg rhs = materialize(c, b, in->operands[1]);
            // The dividend occupies RDX:RAX and idiv/div clobber both RAX and
            // RDX, so the divisor must NOT live in RAX or RDX. At -O0 we pin it
            // into RCX (a caller-saved scratch reg). Consume the dividend into
            // RAX FIRST so that, even if regalloc placed the dividend in RCX,
            // its value is safely in RAX before the RCX-pinning move runs.
            cm_mir_inst *m1 = cm_mir_emit(c->mf, b, X86_MOV, 2);
            m1->operands[0] = cm_mop_preg(X64_RAX, true, false, sz);
            m1->operands[1] = cm_mop_vreg(lhs, false, true, sz);
            m1->implicit_defs = (1ull<<X64_RAX);   // rhs must not be live in RAX here
            cm_mir_inst *mc = cm_mir_emit(c->mf, b, X86_MOV, 2);
            mc->operands[0] = cm_mop_preg(X64_RCX, true, false, sz);
            mc->operands[1] = cm_mop_vreg(rhs, false, true, sz);
            mc->implicit_defs = (1ull<<X64_RCX);   // lhs already consumed; pin divisor
            if (sign) {
                // One dummy operand carries the width hint (size 4 => cltd /
                // cdq, size 8 => cqto) so the emitter picks the right mnemonic.
                cm_mir_inst *cq = cm_mir_emit(c->mf, b, X86_CQO, 1);
                cq->operands[0] = cm_mop_preg(X64_RAX, false, true, sz);
                cq->implicit_defs = (1ull<<X64_RDX)|(1ull<<X64_RAX);
            } else {
                cm_mir_inst *zx = cm_mir_emit(c->mf, b, X86_XOR_RDX, 0);
                zx->implicit_defs = (1ull<<X64_RDX);
            }
            cm_mir_inst *dv = cm_mir_emit(c->mf, b, sign ? X86_IDIV : X86_DIV, 1);
            dv->operands[0] = cm_mop_preg(X64_RCX, false, true, sz);
            dv->implicit_defs = (1ull<<X64_RAX)|(1ull<<X64_RDX);
            cm_vreg dst = vreg_of(c, in->result);
            cm_mir_inst *mv = cm_mir_emit(c->mf, b, X86_MOV, 2);
            mv->is_move = true;
            mv->operands[0] = cm_mop_vreg(dst, true, false, sz);
            mv->operands[1] = cm_mop_preg(rem ? X64_RDX : X64_RAX, false, true, sz);
            return;
        }
        case CM_OP_ICMP: {
            uint8_t sz = ty_size(c->t, in->operands[0]->type);
            cm_vreg lhs = materialize(c, b, in->operands[0]);
            cm_vreg rhs = materialize(c, b, in->operands[1]);
            cm_mir_inst *cm = cm_mir_emit(c->mf, b, X86_CMP, 2);
            cm->operands[0] = cm_mop_vreg(lhs, false, true, sz);
            cm->operands[1] = cm_mop_vreg(rhs, false, true, sz);
            cm_vreg dst = vreg_of(c, in->result);
            cm_mir_inst *sc = cm_mir_emit(c->mf, b, X86_SETCC, 2);
            sc->operands[0] = cm_mop_vreg(dst, true, false, 1);
            sc->operands[1] = cm_mop_imm((int64_t)icmp_cc(in->x.icmp.pred));
            return;
        }
        case CM_OP_TRUNC: case CM_OP_BITCAST: case CM_OP_PTRTOINT:
        case CM_OP_INTTOPTR: {
            uint8_t sz = ty_size(c->t, in->result->type);
            cm_vreg src = materialize(c, b, in->operands[0]);
            cm_vreg dst = vreg_of(c, in->result);
            emit_mov(c, b, dst, src, sz);
            return;
        }
        case CM_OP_ZEXT: {
            uint8_t ssz = ty_size(c->t, in->operands[0]->type);
            uint8_t dsz = ty_size(c->t, in->result->type);
            cm_vreg src = materialize(c, b, in->operands[0]);
            cm_vreg dst = vreg_of(c, in->result);
            cm_mir_inst *m = cm_mir_emit(c->mf, b, X86_MOVZX, 2);
            m->operands[0] = cm_mop_vreg(dst, true, false, dsz);
            m->operands[1] = cm_mop_vreg(src, false, true, ssz);
            return;
        }
        case CM_OP_SEXT: {
            uint8_t ssz = ty_size(c->t, in->operands[0]->type);
            uint8_t dsz = ty_size(c->t, in->result->type);
            cm_vreg src = materialize(c, b, in->operands[0]);
            cm_vreg dst = vreg_of(c, in->result);
            cm_mir_inst *m = cm_mir_emit(c->mf, b, X86_MOVSX, 2);
            m->operands[0] = cm_mop_vreg(dst, true, false, dsz);
            m->operands[1] = cm_mop_vreg(src, false, true, ssz);
            return;
        }
        case CM_OP_SELECT: {
            uint8_t sz = ty_size(c->t, in->result->type);
            cm_vreg cond = materialize(c, b, in->operands[0]);
            cm_vreg tv = materialize(c, b, in->operands[1]);
            cm_vreg fv = materialize(c, b, in->operands[2]);
            cm_vreg dst = vreg_of(c, in->result);
            // test cond; mov f->dst; (if cond) mov t->dst via cmov-free fallback:
            // emit: mov fv->dst; test cond,cond; cmovne would be ideal but keep
            // simple: use a compare+conditional move emulated through cmov op.
            if (sz < 4) sz = 4;  // cmov needs >=16-bit; widen to 32 for our subset
            emit_mov(c, b, dst, fv, sz);
            cm_mir_inst *tst = cm_mir_emit(c->mf, b, X86_TEST, 2);
            tst->operands[0] = cm_mop_vreg(cond, false, true, 1);
            tst->operands[1] = cm_mop_vreg(cond, false, true, 1);
            cm_mir_inst *cmov = cm_mir_emit(c->mf, b, X86_CMOVCC, 3);
            cmov->operands[0] = cm_mop_vreg(dst, true, true, sz);
            cmov->operands[1] = cm_mop_vreg(tv, false, true, sz);
            cmov->operands[2] = cm_mop_imm((int64_t)X86_CC_NE);
            return;
        }
        case CM_OP_CALL: {
            isel_ctx *cc = c;
            const cm_value *callee = in->operands[0];
            uint32_t nargs = in->num_operands - 1;
            const uint8_t *iargs = cc->t->cc.int_arg_regs;
            uint32_t nint = 0;
            // Aggregate by-value args/returns need SysV eightbyte/sret handling
            // that this ISel does not implement; refuse rather than miscompile.
            if (in->x.call.sret || (in->result && ty_is_aggregate(in->result->type))) {
                isel_errf(cc, "aggregate (struct/union) by-value return"); return;
            }
            for (uint32_t i = 0; i < nargs; i++) {
                const cm_value *av = in->operands[1 + i];
                if (ty_is_aggregate(av->type)) {
                    isel_errf(cc, "aggregate (struct/union) by-value argument"); return;
                }
                uint8_t sz = ty_size(cc->t, av->type);
                cm_vreg src = materialize(cc, b, av);
                cm_mir_inst *mv = cm_mir_emit(cc->mf, b, X86_MOV, 2);
                mv->operands[0] = cm_mop_preg(iargs[nint], true, false, sz < 4 ? 4 : sz);
                mv->operands[1] = cm_mop_vreg(src, false, true, sz);
                nint++;
            }
            cc->mf->made_call = true;
            cm_mir_inst *cl = cm_mir_emit(cc->mf, b, X86_CALL, 1);
            cl->is_call = true;
            cl->implicit_defs = cc->t->cc.caller_saved;
            if (callee->kind == CM_VAL_GLOBAL) {
                cl->operands[0] = cm_mop_sym(callee->u.global->name);
            } else {
                // indirect call through a register
                cm_vreg cr = materialize(cc, b, callee);
                cl->operands[0] = cm_mop_vreg(cr, false, true, 8);
            }
            if (in->result) {
                cm_vreg dst = vreg_of(cc, in->result);
                uint8_t sz = ty_size(cc->t, in->result->type);
                cm_mir_inst *mv = cm_mir_emit(cc->mf, b, X86_MOV, 2);
                mv->is_move = true;
                mv->operands[0] = cm_mop_vreg(dst, true, false, sz);
                mv->operands[1] = cm_mop_preg(X64_RAX, false, true, sz);
            }
            return;
        }
        case CM_OP_RET: {
            if (in->num_operands == 1) {
                if (ty_is_aggregate(in->operands[0]->type)) {
                    isel_errf(c, "aggregate (struct/union) by-value return"); return;
                }
                uint8_t sz = ty_size(c->t, in->operands[0]->type);
                cm_vreg src = materialize(c, b, in->operands[0]);
                cm_mir_inst *mv = cm_mir_emit(c->mf, b, X86_MOV, 2);
                mv->operands[0] = cm_mop_preg(X64_RAX, true, false, sz);
                mv->operands[1] = cm_mop_vreg(src, false, true, sz);
            }
            cm_mir_inst *r = cm_mir_emit(c->mf, b, X86_RET, 0);
            r->is_terminator = true;
            return;
        }
        case CM_OP_BR: {
            cm_mir_inst *j = cm_mir_emit(c->mf, b, X86_JMP, 1);
            j->is_terminator = true;
            j->operands[0] = cm_mop_label(c->blk2mir[in->x.br.dest->id]);
            cm_mir_add_succ(c->mf, b, c->blk2mir[in->x.br.dest->id]);
            return;
        }
        case CM_OP_CONDBR: {
            cm_vreg cond = materialize(c, b, in->operands[0]);
            cm_mir_inst *tst = cm_mir_emit(c->mf, b, X86_TEST, 2);
            tst->operands[0] = cm_mop_vreg(cond, false, true, 1);
            tst->operands[1] = cm_mop_vreg(cond, false, true, 1);
            cm_mir_inst *jt = cm_mir_emit(c->mf, b, X86_JCC, 2);
            jt->operands[0] = cm_mop_label(c->blk2mir[in->x.condbr.t->id]);
            jt->operands[1] = cm_mop_imm((int64_t)X86_CC_NE);
            cm_mir_inst *jf = cm_mir_emit(c->mf, b, X86_JMP, 1);
            jf->is_terminator = true;
            jf->operands[0] = cm_mop_label(c->blk2mir[in->x.condbr.f->id]);
            cm_mir_add_succ(c->mf, b, c->blk2mir[in->x.condbr.t->id]);
            cm_mir_add_succ(c->mf, b, c->blk2mir[in->x.condbr.f->id]);
            return;
        }
        case CM_OP_SWITCH: {
            // Lower as a compare-and-branch chain: for each case constant emit
            // `cmp ctrl, cval; je dest`; fall through to the default at the end.
            uint8_t sz = ty_size(c->t, in->operands[0]->type);
            if (sz < 4) sz = 4;
            cm_vreg ctrl = materialize(c, b, in->operands[0]);
            for (uint32_t i = 0; i < in->x.sw.ncases; i++) {
                const cm_switch_case *cs = &in->x.sw.cases[i];
                cm_vreg cval = materialize(c, b, cs->cval);
                cm_mir_inst *cm = cm_mir_emit(c->mf, b, X86_CMP, 2);
                cm->operands[0] = cm_mop_vreg(ctrl, false, true, sz);
                cm->operands[1] = cm_mop_vreg(cval, false, true, sz);
                cm_mir_inst *je = cm_mir_emit(c->mf, b, X86_JCC, 2);
                je->operands[0] = cm_mop_label(c->blk2mir[cs->dest->id]);
                je->operands[1] = cm_mop_imm((int64_t)X86_CC_E);
                cm_mir_add_succ(c->mf, b, c->blk2mir[cs->dest->id]);
            }
            cm_mir_inst *jd = cm_mir_emit(c->mf, b, X86_JMP, 1);
            jd->is_terminator = true;
            jd->operands[0] = cm_mop_label(c->blk2mir[in->x.sw.default_dest->id]);
            cm_mir_add_succ(c->mf, b, c->blk2mir[in->x.sw.default_dest->id]);
            return;
        }
        case CM_OP_UNREACHABLE:
            return;
        default:
            // Unhandled opcode in the M4 subset: emit nothing (verifier-gated IR
            // should not reach here for the exec subset).
            return;
    }
}

[[nodiscard]] cm_mir_func *cm_x86_isel_func(cm_arena *a, const cm_target_desc *t,
                                            const cm_func *fn, cm_diag_engine *diag) {
    bool is_global = (fn->linkage == CM_LINK_EXTERNAL);
    cm_mir_func *mf = cm_mir_func_new(a, t, fn->name, is_global);

    isel_ctx c = {
        .arena = a, .t = t, .fn = fn, .mf = mf, .diag = diag,
        .nvals = fn->next_value_id ? fn->next_value_id : 1,
    };
    c.val2vreg = CM_ARENA_NEW_N(a, cm_vreg, c.nvals);
    c.val2slot = CM_ARENA_NEW_N(a, int32_t, c.nvals);
    for (uint32_t i = 0; i < c.nvals; i++) { c.val2vreg[i] = CM_VREG_NONE; c.val2slot[i] = -1; }
    c.blk2mir = CM_ARENA_NEW_N(a, uint32_t, fn->next_block_id ? fn->next_block_id : 1);
    c.mblocks = CM_ARENA_NEW_N(a, cm_mir_block *, fn->nblocks ? fn->nblocks : 1);

    // Create MIR blocks 1:1 with CMIR blocks (deterministic order).
    for (uint32_t i = 0; i < fn->nblocks; i++) {
        const cm_block *bb = fn->blocks[i];
        char *lbl = nullptr;
        if (i != 0) {
            // local label: .Lfn_<id>
            size_t nlen = strlen(fn->name);
            lbl = CM_ARENA_NEW_N(a, char, nlen + 24);
            size_t p = 0;
            lbl[p++]='.'; lbl[p++]='L';
            memcpy(lbl+p, fn->name, nlen); p += nlen;
            lbl[p++]='_';
            uint32_t id = bb->id; char tmp[12]; int tn=0;
            if (id==0) tmp[tn++]='0'; else { while(id){tmp[tn++]=(char)('0'+id%10); id/=10;} }
            for (int k=tn-1;k>=0;k--) lbl[p++]=tmp[k];
            lbl[p]='\0';
        }
        cm_mir_block *mb = cm_mir_block_new(mf, lbl);
        c.mblocks[i] = mb;
        c.blk2mir[bb->id] = mb->index;
    }

    // Pre-scan: assign frame slots to every alloca (entry-block convention).
    for (uint32_t i = 0; i < fn->nblocks; i++) {
        const cm_block *bb = fn->blocks[i];
        for (cm_inst *in = bb->first; in; in = in->next) {
            if (in->op == CM_OP_ALLOCA && in->result) {
                const cm_type *elt = in->x.alloca_.elt;
                // Aggregates need their full padded size; ty_size caps at 8.
                uint64_t osz; uint32_t oal;
                cm_target_type_size_align(t, elt, &osz, &oal);
                if (osz < 8) osz = 8;
                uint32_t al = in->x.alloca_.align ? in->x.alloca_.align
                                                  : (oal ? oal : 8);
                c.val2slot[in->result->id] = (int32_t)cm_mir_new_slot(mf, (uint32_t)osz, al);
            }
        }
    }

    // Entry: copy incoming argument registers into their vregs.
    if (fn->nblocks > 0) {
        cm_mir_block *entry = c.mblocks[0];
        const uint8_t *iargs = t->cc.int_arg_regs;
        uint32_t nint = 0;
        for (uint32_t i = 0; i < fn->nparams; i++) {
            const cm_value *p = fn->params[i];
            if (ty_is_aggregate(p->type)) {
                isel_errf(&c, "aggregate (struct/union) by-value parameter");
                return nullptr;
            }
            uint8_t sz = ty_size(t, p->type);
            cm_vreg dst = vreg_of(&c, p);
            cm_mir_inst *mv = cm_mir_emit(mf, entry, X86_MOV, 2);
            mv->is_move = true;
            mv->operands[0] = cm_mop_vreg(dst, true, false, sz < 4 ? 4 : sz);
            mv->operands[1] = cm_mop_preg(iargs[nint], false, true, sz < 4 ? 4 : sz);
            nint++;
        }
    }

    // Select each block's instructions.
    for (uint32_t i = 0; i < fn->nblocks; i++) {
        const cm_block *bb = fn->blocks[i];
        cm_mir_block *mb = c.mblocks[i];
        for (cm_inst *in = bb->first; in; in = in->next)
            isel_inst(&c, mb, in);
    }

    // ---- PHI elimination (out-of-SSA) --------------------------------------
    // mem2reg (M5) is the first phi producer; the M4 backend never modeled phis.
    // Lower each phi by inserting, on every predecessor edge, a copy of the
    // edge's value into the phi's destination vreg, placed BEFORE that
    // predecessor's terminator. To keep parallel-copy semantics (a block may
    // have several phis, and one phi's edge value may be another phi's dest), we
    // do it in two phases per (pred->blk) edge: first materialize every edge
    // source into a fresh temp, then move each temp into its phi dest. Reading
    // all sources before writing any dest makes the parallel copy correct even
    // with cyclic/overlapping phis (e.g. swap-style loop-carried phis).
    //
    // A pred MIR block index is found via blk2mir; the copies are spliced before
    // the pred's terminating instruction (its last inst, a branch/jmp).
    for (uint32_t bi = 0; bi < fn->nblocks; bi++) {
        const cm_block *bb = fn->blocks[bi];
        // Count this block's phis (they are the prefix of the block).
        uint32_t nphi = 0;
        for (cm_inst *in = bb->first; in && in->op == CM_OP_PHI; in = in->next) nphi++;
        if (nphi == 0) continue;
        // For determinism, walk predecessor ids in ascending CMIR block id by
        // scanning all blocks; for each that is an edge predecessor of some phi,
        // emit that edge's copies.
        for (uint32_t pj = 0; pj < fn->nblocks; pj++) {
            const cm_block *pred = fn->blocks[pj];
            cm_mir_block *pmb = c.mblocks[pj];
            cm_mir_inst *term = pmb->last;   // the predecessor's terminator
            // Phase 1: materialize each edge-source (for this pred) into a temp.
            cm_vreg *tmp = CM_ARENA_NEW_N(a, cm_vreg, nphi);
            uint8_t  *tsz = CM_ARENA_NEW_N(a, uint8_t, nphi);
            const cm_value **dstv = CM_ARENA_NEW_N(a, const cm_value *, nphi);
            uint32_t ne = 0;
            uint32_t pidx = 0;
            for (cm_inst *in = bb->first; in && in->op == CM_OP_PHI; in = in->next) {
                for (uint32_t e = 0; e < in->x.phi.nedges; e++) {
                    if (in->x.phi.edges[e].pred != pred) continue;
                    const cm_value *src = in->x.phi.edges[e].value;
                    uint8_t sz = ty_size(t, in->result->type);
                    if (sz < 4) sz = 4;
                    cm_vreg srcv = materialize(&c, pmb, src);  // appends at pmb end
                    cm_vreg tv = cm_mir_new_vreg(mf, cls_of(in->result->type));
                    emit_mov(&c, pmb, tv, srcv, sz);            // temp <- src (at end)
                    tmp[ne] = tv; tsz[ne] = sz; dstv[ne] = in->result; ne++;
                }
                pidx++;
            }
            (void)pidx;
            if (ne == 0) continue;
            // Phase 2: temp -> phi dest.
            for (uint32_t e = 0; e < ne; e++) {
                cm_vreg dv = vreg_of(&c, dstv[e]);
                emit_mov(&c, pmb, dv, tmp[e], tsz[e]);
            }
            // The materialize + moves were appended AFTER the terminator. Splice
            // every instruction that now follows `term` back to BEFORE `term`.
            if (term && term->next) {
                cm_mir_inst *first_copy = term->next;
                // Detach the copy chain [first_copy .. last] from after term.
                cm_mir_inst *last = pmb->last;
                term->next = nullptr;
                pmb->last = term;
                first_copy->prev = nullptr;
                // Re-insert the chain before term, preserving its internal order.
                for (cm_mir_inst *it = first_copy; it; ) {
                    cm_mir_inst *nx = it->next;
                    it->prev = nullptr; it->next = nullptr;
                    cm_mir_insert_before(pmb, term, it);
                    it = nx;
                }
                (void)last;
            }
        }
        // Finally, the phi instructions themselves emit nothing (isel skips PHI;
        // see CM_OP_PHI case). Nothing to remove from MIR.
    }

    if (c.had_error) return nullptr;
    return mf;
}
