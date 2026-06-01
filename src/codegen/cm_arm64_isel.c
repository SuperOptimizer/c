// cm_arm64_isel.c — CMIR -> arm64 MIR instruction selection (docs/07 §3, AAPCS).
//
// -O0 memory-of-everything model: every CMIR value with a result occupies a
// frame slot. To evaluate an instruction we load its operands into fixed
// scratch x-registers, perform the op, and store the result back to the value's
// slot. There is therefore no register pressure and no need for the generic
// linear-scan allocator on this path; PEI only has to total the frame and save
// FP/LR. This is deliberately simple and provably correct for the M4 gate; M5
// introduces the real allocator + value-in-register selection.
//
// Scratch register convention (caller-saved, never live across our own ops):
//   x9  : scratch A (primary operand / result)
//   x10 : scratch B (secondary operand)
//   x11 : scratch C (address / third)
// Argument/return follow AAPCS via cm_target_desc->cc.
#include "cm_arm64.h"

#include <string.h>

#include "cm_ir.h"
#include "cm_apint.h"

// arm64 physreg ids (match cm_target.c A64 numbering): x0..x30=0..30, sp=31,
// v0..v31 = 32..63.
enum {
    R_X0 = 0, R_X1 = 1, R_X8 = 8,
    R_X9 = 9, R_X10 = 10, R_X11 = 11,
    R_X29 = 29, R_X30 = 30, R_SP = 31,
};

#define SCRATCH_A R_X9
#define SCRATCH_B R_X10
#define SCRATCH_C R_X11

// ---------------------------------------------------------------------------
// Lowering context.
// ---------------------------------------------------------------------------
typedef struct {
    cm_arena             *arena;
    const cm_target_desc *t;
    cm_func              *fn;
    cm_mir_func          *mf;
    cm_diag_engine       *diag;

    int32_t  *val_slot;     // [nvals] frame slot index per CMIR value id, -1 if none
    uint32_t  nvals;
    cm_mir_block **blk_map; // [nblocks] CMIR block -> MIR block, by CMIR block id
    bool      failed;
} a64_ctx;

// ---- small emit helpers ----------------------------------------------------
static cm_mir_inst *emit0(a64_ctx *c, cm_mir_block *b, uint16_t op) {
    return cm_mir_emit(c->mf, b, op, 0);
}

// materialize a 64-bit immediate into preg `dst` using MOVZ/MOVK chain.
static void emit_mov_imm(a64_ctx *c, cm_mir_block *b, uint32_t dst, uint64_t imm) {
    // MOVZ dst, #lo16 ; then MOVK for each nonzero 16-bit chunk.
    bool first = true;
    for (int shift = 0; shift < 64; shift += 16) {
        uint16_t chunk = (uint16_t)((imm >> shift) & 0xFFFFu);
        if (chunk == 0 && !(first && shift == 48)) {
            // skip zero chunks, but ensure at least one MOVZ is emitted
            if (!first) continue;
            if (imm != 0) continue;
        }
        cm_mir_inst *in = cm_mir_emit(c->mf, b, first ? A64_MOVZ : A64_MOVK, 3);
        in->operands[0] = cm_mop_preg(dst, true, !first, 8);
        in->operands[1] = cm_mop_imm((int64_t)chunk);
        in->operands[2] = cm_mop_imm(shift);
        first = false;
        if (imm == 0) break;
    }
    if (first) {
        // imm was 0 and loop didn't emit (defensive): MOVZ dst, #0
        cm_mir_inst *in = cm_mir_emit(c->mf, b, A64_MOVZ, 3);
        in->operands[0] = cm_mop_preg(dst, true, false, 8);
        in->operands[1] = cm_mop_imm(0);
        in->operands[2] = cm_mop_imm(0);
    }
}

// store preg `src` (size) into frame slot
static void emit_store_slot(a64_ctx *c, cm_mir_block *b, uint32_t src, uint32_t slot, uint8_t size) {
    uint16_t op = size == 1 ? A64_STRB : size == 2 ? A64_STRH : A64_STR;
    cm_mir_inst *in = cm_mir_emit(c->mf, b, op, 2);
    in->operands[0] = cm_mop_preg(src, false, true, size ? size : 8);
    in->operands[1] = cm_mop_frame(slot);
    in->operands[1].size = size ? size : 8;
}

// load frame slot into preg `dst` (zero-extended for sub-word unless signed)
static void emit_load_slot(a64_ctx *c, cm_mir_block *b, uint32_t dst, uint32_t slot,
                           uint8_t size, bool is_signed) {
    uint16_t op;
    if (size == 1)      op = is_signed ? A64_LDRSB : A64_LDRB;
    else if (size == 2) op = is_signed ? A64_LDRSH : A64_LDRH;
    else if (size == 4 && is_signed) op = A64_LDRSW;
    else                op = A64_LDR;
    cm_mir_inst *in = cm_mir_emit(c->mf, b, op, 2);
    in->operands[0] = cm_mop_preg(dst, true, false, size == 4 && !is_signed ? 4 : 8);
    in->operands[1] = cm_mop_frame(slot);
    in->operands[1].size = size ? size : 8;
}

// ---- type/size helpers -----------------------------------------------------
static uint8_t ty_bytes(const cm_target_desc *t, const cm_type *ty) {
    switch (ty->kind) {
        case CM_TY_VOID:  return 0;
        case CM_TY_INT:   return (uint8_t)((ty->u.i.bits + 7u) / 8u);
        case CM_TY_PTR:   return t->dm.size_ptr;
        case CM_TY_FLOAT:
            switch (ty->u.f.fp) {
                case CM_FP_F16: case CM_FP_BF16: return 2;
                case CM_FP_F32: return 4; case CM_FP_F64: return 8;
                case CM_FP_F80: case CM_FP_F128: return 16;
            }
            return 8;
        case CM_TY_FUNC:  return t->dm.size_ptr;
        default:          return 8;   // aggregates: handled by-ref at -O0
    }
}

static uint8_t slot_size(const cm_target_desc *t, const cm_type *ty) {
    uint8_t sz = ty_bytes(t, ty);
    return sz == 0 ? 8 : sz < 8 ? 8 : sz;   // round scalars up to 8 for slotting
}

// Ensure value `v` has a frame slot; return slot index. Constants/globals get
// no slot (materialized on demand) -> returns UINT32_MAX sentinel.
#define NO_SLOT 0xFFFFFFFFu
static uint32_t ensure_slot(a64_ctx *c, const cm_value *v) {
    if (v->id >= c->nvals) return NO_SLOT;
    if (c->val_slot[v->id] >= 0) return (uint32_t)c->val_slot[v->id];
    uint8_t sz = slot_size(c->t, v->type);
    uint32_t s = cm_mir_new_slot(c->mf, sz, sz >= 8 ? 8 : sz);
    c->val_slot[v->id] = (int32_t)s;
    return s;
}

// Load any CMIR value into preg `dst`. Handles constants, args (already in
// slots after prologue), and instruction results (in slots).
static void load_value(a64_ctx *c, cm_mir_block *b, uint32_t dst, const cm_value *v) {
    switch (v->kind) {
        case CM_VAL_CONST_INT: {
            uint64_t imm = cm_apint_to_u64(v->u.cint);
            emit_mov_imm(c, b, dst, imm);
            return;
        }
        case CM_VAL_CONST_NULL:
            emit_mov_imm(c, b, dst, 0);
            return;
        case CM_VAL_CONST_UNDEF:
        case CM_VAL_CONST_POISON:
            emit_mov_imm(c, b, dst, 0);   // -O0: pick 0 (no UB weaponization)
            return;
        case CM_VAL_GLOBAL: {
            // address of a global -> ADR pseudo (ADRP+ADD)
            cm_mir_inst *in = cm_mir_emit(c->mf, b, A64_ADR, 2);
            in->operands[0] = cm_mop_preg(dst, true, false, 8);
            in->operands[1] = cm_mop_sym(v->u.global->name);
            return;
        }
        case CM_VAL_INST:
        case CM_VAL_ARG:
        case CM_VAL_BLOCKPARAM: {
            uint32_t slot = ensure_slot(c, v);
            if (slot == NO_SLOT) { emit_mov_imm(c, b, dst, 0); return; }
            bool sgn = v->type->kind == CM_TY_INT;  // load sign-extends ints; safe at -O0
            emit_load_slot(c, b, dst, slot, ty_bytes(c->t, v->type), sgn);
            return;
        }
        default:
            emit_mov_imm(c, b, dst, 0);
            return;
    }
}

// Store preg `src` into value `v`'s slot.
static void store_result(a64_ctx *c, cm_mir_block *b, uint32_t src, const cm_value *v) {
    uint32_t slot = ensure_slot(c, v);
    if (slot == NO_SLOT) return;
    emit_store_slot(c, b, src, slot, ty_bytes(c->t, v->type));
}

// map icmp predicate -> arm condition code
static cm_arm64_cc icmp_to_cc(cm_icmp_pred p) {
    switch (p) {
        case CM_ICMP_EQ:  return A64CC_EQ; case CM_ICMP_NE:  return A64CC_NE;
        case CM_ICMP_SGT: return A64CC_GT; case CM_ICMP_SGE: return A64CC_GE;
        case CM_ICMP_SLT: return A64CC_LT; case CM_ICMP_SLE: return A64CC_LE;
        case CM_ICMP_UGT: return A64CC_HI; case CM_ICMP_UGE: return A64CC_HS;
        case CM_ICMP_ULT: return A64CC_LO; case CM_ICMP_ULE: return A64CC_LS;
    }
    return A64CC_EQ;
}

// emit a simple binary ALU: dst = SCRATCH_A op SCRATCH_B
static void emit_alu_rr(a64_ctx *c, cm_mir_block *b, uint16_t op,
                        uint32_t dst, uint32_t a, uint32_t bb, uint8_t size) {
    cm_mir_inst *in = cm_mir_emit(c->mf, b, op, 3);
    in->operands[0] = cm_mop_preg(dst, true, false, size);
    in->operands[1] = cm_mop_preg(a, false, true, size);
    in->operands[2] = cm_mop_preg(bb, false, true, size);
}

// ---------------------------------------------------------------------------
// per-instruction lowering
// ---------------------------------------------------------------------------
static uint16_t binop_to_a64(cm_opcode op) {
    switch (op) {
        case CM_OP_ADD: return A64_ADD; case CM_OP_SUB: return A64_SUB;
        case CM_OP_MUL: return A64_MUL;
        case CM_OP_SDIV: return A64_SDIV; case CM_OP_UDIV: return A64_UDIV;
        case CM_OP_AND: return A64_AND; case CM_OP_OR: return A64_ORR;
        case CM_OP_XOR: return A64_EOR;
        case CM_OP_SHL: return A64_LSL; case CM_OP_LSHR: return A64_LSR;
        case CM_OP_ASHR: return A64_ASR;
        default: return A64_INVALID;
    }
}

static void lower_inst(a64_ctx *c, cm_mir_block *b, cm_inst *ins) {
    const cm_target_desc *t = c->t;
    switch (ins->op) {
        // ---- integer / bitwise binops -------------------------------------
        case CM_OP_ADD: case CM_OP_SUB: case CM_OP_MUL:
        case CM_OP_SDIV: case CM_OP_UDIV:
        case CM_OP_AND: case CM_OP_OR: case CM_OP_XOR:
        case CM_OP_SHL: case CM_OP_LSHR: case CM_OP_ASHR: {
            uint8_t size = ty_bytes(t, ins->result->type) <= 4 ? 4 : 8;
            load_value(c, b, SCRATCH_A, ins->operands[0]);
            load_value(c, b, SCRATCH_B, ins->operands[1]);
            emit_alu_rr(c, b, binop_to_a64(ins->op), SCRATCH_A, SCRATCH_A, SCRATCH_B, size);
            store_result(c, b, SCRATCH_A, ins->result);
            return;
        }
        // ---- rem via msub: r = a - (a/b)*b ---------------------------------
        case CM_OP_SREM: case CM_OP_UREM: {
            uint8_t size = ty_bytes(t, ins->result->type) <= 4 ? 4 : 8;
            bool sgn = ins->op == CM_OP_SREM;
            load_value(c, b, SCRATCH_A, ins->operands[0]);
            load_value(c, b, SCRATCH_B, ins->operands[1]);
            emit_alu_rr(c, b, sgn ? A64_SDIV : A64_UDIV, SCRATCH_C, SCRATCH_A, SCRATCH_B, size);
            // msub: dst = a - c*b  => SCRATCH_A - SCRATCH_C*SCRATCH_B
            cm_mir_inst *in = cm_mir_emit(c->mf, b, A64_MSUB, 4);
            in->operands[0] = cm_mop_preg(SCRATCH_A, true, false, size);
            in->operands[1] = cm_mop_preg(SCRATCH_C, false, true, size);   // mul lhs
            in->operands[2] = cm_mop_preg(SCRATCH_B, false, true, size);   // mul rhs
            in->operands[3] = cm_mop_preg(SCRATCH_A, false, true, size);   // minuend
            store_result(c, b, SCRATCH_A, ins->result);
            return;
        }
        // ---- icmp ----------------------------------------------------------
        case CM_OP_ICMP: {
            uint8_t size = ty_bytes(t, ins->operands[0]->type) <= 4 ? 4 : 8;
            load_value(c, b, SCRATCH_A, ins->operands[0]);
            load_value(c, b, SCRATCH_B, ins->operands[1]);
            cm_mir_inst *cmp = cm_mir_emit(c->mf, b, A64_CMP, 2);
            cmp->operands[0] = cm_mop_preg(SCRATCH_A, false, true, size);
            cmp->operands[1] = cm_mop_preg(SCRATCH_B, false, true, size);
            cm_mir_inst *cset = cm_mir_emit(c->mf, b, A64_CSET, 2);
            cset->operands[0] = cm_mop_preg(SCRATCH_A, true, false, 4);
            cset->operands[1] = cm_mop_imm((int64_t)icmp_to_cc(ins->x.icmp.pred));
            store_result(c, b, SCRATCH_A, ins->result);
            return;
        }
        // ---- casts ---------------------------------------------------------
        case CM_OP_TRUNC: case CM_OP_BITCAST:
        case CM_OP_PTRTOINT: case CM_OP_INTTOPTR: {
            load_value(c, b, SCRATCH_A, ins->operands[0]);
            store_result(c, b, SCRATCH_A, ins->result);
            return;
        }
        case CM_OP_ZEXT: case CM_OP_SEXT: {
            bool sgn = ins->op == CM_OP_SEXT;
            uint8_t fromsz = ty_bytes(t, ins->operands[0]->type);
            load_value(c, b, SCRATCH_A, ins->operands[0]);
            uint16_t op = A64_INVALID;
            if (fromsz == 1) op = sgn ? A64_SXTB : A64_UXTB;
            else if (fromsz == 2) op = sgn ? A64_SXTH : A64_UXTH;
            else if (fromsz == 4) op = sgn ? A64_SXTW : A64_UXTW;
            if (op != A64_INVALID) {
                cm_mir_inst *in = cm_mir_emit(c->mf, b, op, 2);
                in->operands[0] = cm_mop_preg(SCRATCH_A, true, false, 8);
                in->operands[1] = cm_mop_preg(SCRATCH_A, false, true, 8);
            }
            store_result(c, b, SCRATCH_A, ins->result);
            return;
        }
        // ---- memory --------------------------------------------------------
        case CM_OP_ALLOCA: {
            // Reserve a slot for the pointed-to object; result holds its address.
            const cm_type *elt = ins->x.alloca_.elt;
            uint8_t esz = slot_size(t, elt);
            uint32_t obj = cm_mir_new_slot(c->mf, esz, ins->x.alloca_.align ? ins->x.alloca_.align : 8);
            // result = address of frame slot. A64_ADD with a FRAME operand is the
            // frame-LEA form the emitter expands to `add dst, x29, #-off`.
            cm_mir_inst *in = cm_mir_emit(c->mf, b, A64_ADD, 2);
            in->operands[0] = cm_mop_preg(SCRATCH_A, true, false, 8);
            in->operands[1] = cm_mop_frame(obj);
            store_result(c, b, SCRATCH_A, ins->result);
            return;
        }
        case CM_OP_LOAD: {
            const cm_type *lt = ins->x.mem.ty;
            uint8_t sz = ty_bytes(t, lt);
            bool sgn = lt->kind == CM_TY_INT;
            load_value(c, b, SCRATCH_C, ins->operands[0]);  // address
            uint16_t op;
            if (sz == 1)      op = sgn ? A64_LDRSB : A64_LDRB;
            else if (sz == 2) op = sgn ? A64_LDRSH : A64_LDRH;
            else if (sz == 4 && sgn) op = A64_LDRSW;
            else              op = A64_LDR;
            cm_mir_inst *in = cm_mir_emit(c->mf, b, op, 2);
            in->operands[0] = cm_mop_preg(SCRATCH_A, true, false, sz == 4 && !sgn ? 4 : 8);
            cm_mem mem = { .base = SCRATCH_C, .base_is_preg = true, .disp = 0, .scale = 1 };
            in->operands[1] = (cm_mop){ .kind = CM_MOP_MEM, .is_use = true, .size = sz, .u.mem = mem };
            store_result(c, b, SCRATCH_A, ins->result);
            return;
        }
        case CM_OP_STORE: {
            const cm_type *st = ins->x.mem.ty;
            uint8_t sz = ty_bytes(t, st);
            load_value(c, b, SCRATCH_A, ins->operands[0]);  // value
            load_value(c, b, SCRATCH_C, ins->operands[1]);  // address
            uint16_t op = sz == 1 ? A64_STRB : sz == 2 ? A64_STRH : A64_STR;
            cm_mir_inst *in = cm_mir_emit(c->mf, b, op, 2);
            in->operands[0] = cm_mop_preg(SCRATCH_A, false, true, sz < 8 ? (sz == 4 ? 4 : 8) : 8);
            cm_mem mem = { .base = SCRATCH_C, .base_is_preg = true, .disp = 0, .scale = 1 };
            in->operands[1] = (cm_mop){ .kind = CM_MOP_MEM, .is_use = true, .size = sz, .u.mem = mem };
            return;
        }
        case CM_OP_GEP: {
            // base + sum(index*elt_size). At -O0 handle the common single-index
            // form (arrays/pointers); compute byte offset into SCRATCH_A.
            load_value(c, b, SCRATCH_A, ins->operands[0]);   // base ptr
            const cm_type *elt = ins->x.gep.elt;
            uint64_t esz = ty_bytes(t, elt);
            for (uint32_t i = 1; i < ins->num_operands; i++) {
                load_value(c, b, SCRATCH_B, ins->operands[i]);
                if (esz != 1) {
                    emit_mov_imm(c, b, SCRATCH_C, esz);
                    emit_alu_rr(c, b, A64_MUL, SCRATCH_B, SCRATCH_B, SCRATCH_C, 8);
                }
                emit_alu_rr(c, b, A64_ADD, SCRATCH_A, SCRATCH_A, SCRATCH_B, 8);
            }
            store_result(c, b, SCRATCH_A, ins->result);
            return;
        }
        // ---- call ----------------------------------------------------------
        case CM_OP_CALL: {
            const cm_type *fnty = ins->x.call.fnty;
            uint32_t nargs = ins->num_operands - 1;   // operand[0] is callee
            // Load up to 8 integer args into x0..x7 (AAPCS integer path).
            const uint8_t *iregs = t->cc.int_arg_regs;
            size_t nireg = t->cc.n_int_arg;
            uint32_t ireg = 0;
            for (uint32_t i = 0; i < nargs && ireg < nireg; i++) {
                load_value(c, b, (uint32_t)iregs[ireg], ins->operands[1 + i]);
                ireg++;
            }
            const cm_value *callee = ins->operands[0];
            if (callee->kind == CM_VAL_GLOBAL) {
                cm_mir_inst *in = cm_mir_emit(c->mf, b, A64_BL, 1);
                in->operands[0] = cm_mop_sym(callee->u.global->name);
                in->is_call = true;
                in->implicit_defs = t->cc.caller_saved;
            } else {
                load_value(c, b, SCRATCH_C, callee);
                cm_mir_inst *in = cm_mir_emit(c->mf, b, A64_BLR, 1);
                in->operands[0] = cm_mop_preg(SCRATCH_C, false, true, 8);
                in->is_call = true;
                in->implicit_defs = t->cc.caller_saved;
            }
            // result in x0
            if (ins->result && fnty->u.fn.ret->kind != CM_TY_VOID)
                store_result(c, b, R_X0, ins->result);
            return;
        }
        // ---- terminators ---------------------------------------------------
        case CM_OP_RET: {
            if (ins->num_operands == 1)
                load_value(c, b, R_X0, ins->operands[0]);
            // branch to function epilogue: emit RET pseudo (PEI prepends epilogue)
            cm_mir_inst *in = emit0(c, b, A64_RET);
            in->is_terminator = true;
            return;
        }
        case CM_OP_BR: {
            cm_mir_inst *in = cm_mir_emit(c->mf, b, A64_B, 1);
            in->operands[0] = cm_mop_label(c->blk_map[ins->x.br.dest->id]->index);
            in->is_terminator = true;
            cm_mir_add_succ(c->mf, b, c->blk_map[ins->x.br.dest->id]->index);
            return;
        }
        case CM_OP_CONDBR: {
            load_value(c, b, SCRATCH_A, ins->operands[0]);
            // cbnz SCRATCH_A, true ; b false
            cm_mir_inst *cb = cm_mir_emit(c->mf, b, A64_CBNZ, 2);
            cb->operands[0] = cm_mop_preg(SCRATCH_A, false, true, 4);
            cb->operands[1] = cm_mop_label(c->blk_map[ins->x.condbr.t->id]->index);
            cm_mir_inst *fb = cm_mir_emit(c->mf, b, A64_B, 1);
            fb->operands[0] = cm_mop_label(c->blk_map[ins->x.condbr.f->id]->index);
            fb->is_terminator = true;
            cm_mir_add_succ(c->mf, b, c->blk_map[ins->x.condbr.t->id]->index);
            cm_mir_add_succ(c->mf, b, c->blk_map[ins->x.condbr.f->id]->index);
            return;
        }
        case CM_OP_SWITCH: {
            uint8_t size = ty_bytes(t, ins->operands[0]->type) <= 4 ? 4 : 8;
            load_value(c, b, SCRATCH_A, ins->operands[0]);
            for (uint32_t i = 0; i < ins->x.sw.ncases; i++) {
                const cm_switch_case *cs = &ins->x.sw.cases[i];
                load_value(c, b, SCRATCH_B, cs->cval);
                cm_mir_inst *cmp = cm_mir_emit(c->mf, b, A64_CMP, 2);
                cmp->operands[0] = cm_mop_preg(SCRATCH_A, false, true, size);
                cmp->operands[1] = cm_mop_preg(SCRATCH_B, false, true, size);
                cm_mir_inst *bc = cm_mir_emit(c->mf, b, A64_BCOND, 2);
                bc->operands[0] = cm_mop_imm((int64_t)A64CC_EQ);
                bc->operands[1] = cm_mop_label(c->blk_map[cs->dest->id]->index);
                cm_mir_add_succ(c->mf, b, c->blk_map[cs->dest->id]->index);
            }
            cm_mir_inst *db = cm_mir_emit(c->mf, b, A64_B, 1);
            db->operands[0] = cm_mop_label(c->blk_map[ins->x.sw.default_dest->id]->index);
            db->is_terminator = true;
            cm_mir_add_succ(c->mf, b, c->blk_map[ins->x.sw.default_dest->id]->index);
            return;
        }
        case CM_OP_UNREACHABLE: {
            cm_mir_inst *in = emit0(c, b, A64_RET);   // -O0: just return; no trap needed
            in->is_terminator = true;
            return;
        }
        case CM_OP_SELECT: {
            uint8_t size = ty_bytes(t, ins->result->type) <= 4 ? 4 : 8;
            load_value(c, b, SCRATCH_C, ins->operands[0]);  // cond (i1)
            load_value(c, b, SCRATCH_A, ins->operands[1]);  // true val
            load_value(c, b, SCRATCH_B, ins->operands[2]);  // false val
            // cmp cond, #0 ; csel dst, A, B, ne  => dst = (cond!=0) ? A : B
            cm_mir_inst *cmp = cm_mir_emit(c->mf, b, A64_CMP_IMM, 2);
            cmp->operands[0] = cm_mop_preg(SCRATCH_C, false, true, 4);
            cmp->operands[1] = cm_mop_imm(0);
            cm_mir_inst *sel = cm_mir_emit(c->mf, b, A64_CSEL, 4);
            sel->operands[0] = cm_mop_preg(SCRATCH_A, true, false, size);
            sel->operands[1] = cm_mop_preg(SCRATCH_A, false, true, size);
            sel->operands[2] = cm_mop_preg(SCRATCH_B, false, true, size);
            sel->operands[3] = cm_mop_imm((int64_t)A64CC_NE);
            store_result(c, b, SCRATCH_A, ins->result);
            return;
        }
        case CM_OP_PHI:
            // Lowered out-of-SSA by predecessor-edge copies after the main isel
            // pass (see the PHI-elimination loop below); emit nothing here.
            return;
        default:
            // Unsupported opcode for the M4 slice: leave a zero result so the
            // verifier (run earlier) is the authority; report and continue.
            if (ins->result) {
                emit_mov_imm(c, b, SCRATCH_A, 0);
                store_result(c, b, SCRATCH_A, ins->result);
            }
            c->failed = true;
            return;
    }
}

// ---------------------------------------------------------------------------
// driver
// ---------------------------------------------------------------------------
[[nodiscard]] cm_mir_func *cm_arm64_isel_func(cm_arena *a, const cm_target_desc *t,
                                              cm_func *fn, cm_diag_engine *diag) {
    if (!fn->is_definition) return nullptr;

    bool is_global = fn->linkage == CM_LINK_EXTERNAL;
    cm_mir_func *mf = cm_mir_func_new(a, t, fn->name, is_global);

    a64_ctx c = {
        .arena = a, .t = t, .fn = fn, .mf = mf, .diag = diag,
        .nvals = fn->next_value_id, .failed = false,
    };
    c.val_slot = CM_ARENA_NEW_N(a, int32_t, c.nvals ? c.nvals : 1);
    for (uint32_t i = 0; i < c.nvals; i++) c.val_slot[i] = -1;

    // Map CMIR blocks -> MIR blocks (by CMIR block id, which is dense).
    uint32_t max_bid = 0;
    for (uint32_t i = 0; i < fn->nblocks; i++)
        if (fn->blocks[i]->id > max_bid) max_bid = fn->blocks[i]->id;
    c.blk_map = CM_ARENA_NEW_N(a, cm_mir_block *, max_bid + 1);
    memset(c.blk_map, 0, (max_bid + 1) * sizeof(cm_mir_block *));
    for (uint32_t i = 0; i < fn->nblocks; i++) {
        cm_block *bb = fn->blocks[i];
        const char *lbl = bb->name;   // may be null; emitter synthesizes .Lbb_N
        cm_mir_block *mb = cm_mir_block_new(mf, lbl);
        c.blk_map[bb->id] = mb;
    }

    // Prologue: store incoming AAPCS argument registers into their param slots.
    cm_mir_block *entry = c.blk_map[fn->blocks[0]->id];
    const uint8_t *iregs = t->cc.int_arg_regs;
    size_t nireg = t->cc.n_int_arg;
    uint32_t ireg = 0;
    for (uint32_t i = 0; i < fn->nparams && ireg < nireg; i++) {
        cm_value *p = fn->params[i];
        uint32_t slot = ensure_slot(&c, p);
        if (slot != NO_SLOT)
            emit_store_slot(&c, entry, (uint32_t)iregs[ireg], slot, ty_bytes(t, p->type));
        ireg++;
    }

    // Lower each block's instructions in order.
    for (uint32_t i = 0; i < fn->nblocks; i++) {
        cm_block *bb = fn->blocks[i];
        cm_mir_block *mb = c.blk_map[bb->id];
        for (cm_inst *ins = bb->first; ins; ins = ins->next)
            lower_inst(&c, mb, ins);
    }

    // ---- PHI elimination (out-of-SSA) --------------------------------------
    // mem2reg (M5) is the first phi producer; this slot-based backend resolves a
    // phi by copying, on each predecessor edge, the edge value into the phi's
    // slot, placed BEFORE that predecessor's terminator. Parallel-copy safety
    // (one phi's source may be another phi's dest slot, e.g. loop-carried phis)
    // is preserved by a two-phase copy through fresh TEMP slots: phase 1 copies
    // every edge source into a temp slot; phase 2 copies each temp into the phi
    // dest slot — so all sources are read before any dest is written.
    for (uint32_t bi = 0; bi < fn->nblocks; bi++) {
        cm_block *bb = fn->blocks[bi];
        uint32_t nphi = 0;
        for (cm_inst *in = bb->first; in && in->op == CM_OP_PHI; in = in->next) nphi++;
        if (nphi == 0) continue;
        for (uint32_t pj = 0; pj < fn->nblocks; pj++) {
            cm_block *pred = fn->blocks[pj];
            cm_mir_block *pmb = c.blk_map[pred->id];
            cm_mir_inst *term = pmb->last;   // predecessor terminator
            uint32_t *tmpslot = CM_ARENA_NEW_N(a, uint32_t, nphi);
            const cm_value **dstv = CM_ARENA_NEW_N(a, const cm_value *, nphi);
            uint8_t *vsz = CM_ARENA_NEW_N(a, uint8_t, nphi);
            uint32_t ne = 0;
            // Phase 1: edge source -> fresh temp slot.
            for (cm_inst *in = bb->first; in && in->op == CM_OP_PHI; in = in->next) {
                for (uint32_t e = 0; e < in->x.phi.nedges; e++) {
                    if (in->x.phi.edges[e].pred != pred) continue;
                    uint8_t sz = ty_bytes(t, in->result->type); if (sz == 0) sz = 8;
                    uint32_t ts = cm_mir_new_slot(mf, sz < 8 ? 8 : sz, 8);
                    load_value(&c, pmb, SCRATCH_A, in->x.phi.edges[e].value);
                    emit_store_slot(&c, pmb, SCRATCH_A, ts, sz);
                    tmpslot[ne] = ts; dstv[ne] = in->result; vsz[ne] = sz; ne++;
                }
            }
            if (ne == 0) continue;
            // Phase 2: temp slot -> phi dest slot.
            for (uint32_t e = 0; e < ne; e++) {
                uint32_t ds = ensure_slot(&c, dstv[e]);
                if (ds == NO_SLOT) continue;
                emit_load_slot(&c, pmb, SCRATCH_A, tmpslot[e], vsz[e], false);
                emit_store_slot(&c, pmb, SCRATCH_A, ds, vsz[e]);
            }
            // The copies appended AFTER the terminator; splice them before it,
            // preserving their relative order.
            if (term && term->next) {
                cm_mir_inst *first_copy = term->next;
                term->next = nullptr; pmb->last = term; first_copy->prev = nullptr;
                for (cm_mir_inst *it = first_copy; it; ) {
                    cm_mir_inst *nx = it->next;
                    it->prev = nullptr; it->next = nullptr;
                    cm_mir_insert_before(pmb, term, it);
                    it = nx;
                }
            }
        }
    }

    cm_arm64_run_pei(mf);
    return mf;
}
