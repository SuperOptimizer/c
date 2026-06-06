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
    A64_V0_ID = 32,   // v0 (FP/SIMD register 0)
};

#define SCRATCH_A R_X9
#define SCRATCH_B R_X10
#define SCRATCH_C R_X11

// FP scratch v-registers (caller-saved v16..v18; physreg ids 32 + n).
#define FSCRATCH_A 48u   /* v16 */
#define FSCRATCH_B 49u   /* v17 */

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
    int32_t  *val_objslot;  // [nvals] -g: ALLOCA result id -> object frame slot, -1
    uint32_t  nvals;
    cm_mir_block **blk_map; // [nblocks] CMIR block -> MIR block, by CMIR block id
    uint32_t       max_bid; // highest CMIR block id (blk_map is sized max_bid+1)
    bool      failed;
    bool      hard_unsupported;  // a form we MUST NOT emit wrong code for (dyn alloca)

    // AAPCS incoming-aggregate-param register assignment, computed once.
    // For each function parameter index: the first integer arg reg it occupies
    // and how many it spans (composites <=16B span 1 or 2 x-regs); by_ref means
    // the param was passed as a pointer in a single x-reg (large structs >16B).
    uint8_t  *parm_ireg;    // [nparams] first int arg reg index assigned
    uint8_t  *parm_nreg;    // [nparams] # int arg regs consumed (>=1)
    bool     *parm_byref;   // [nparams] true: pointer-to-copy in one x-reg
    bool     *parm_isagg;   // [nparams] true: aggregate (struct/array) formal
    uint32_t  nparm;

    uint32_t  sret_slot;    // frame slot holding incoming x8 (large agg return)
    bool      has_sret;     // function returns a large aggregate via x8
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

static bool ty_is_agg(const cm_type *ty) {
    return ty->kind == CM_TY_STRUCT || ty->kind == CM_TY_ARRAY;
}

// padded byte size of an aggregate (or scalar) type
static uint64_t agg_size(const cm_target_desc *t, const cm_type *ty) {
    uint64_t sz; uint32_t al; cm_target_type_size_align(t, ty, &sz, &al);
    return sz;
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

// Try to evaluate an ALLOCA element-count operand to a compile-time constant.
// Folds through SEXT/ZEXT/TRUNC of a constant (alloca(64) lowers via `sext i32
// 64 to i64` at -O0). Returns true and writes *out for a constant count.
static bool a64_alloca_count_const(const cm_value *v, uint64_t *out) {
    for (int hops = 0; v && hops < 8; hops++) {
        if (v->kind == CM_VAL_CONST_INT) { *out = cm_apint_to_u64(v->u.cint); return true; }
        if (v->kind != CM_VAL_INST || !v->u.inst) return false;
        const cm_inst *in = v->u.inst;
        if ((in->op == CM_OP_SEXT || in->op == CM_OP_ZEXT || in->op == CM_OP_TRUNC)
            && in->num_operands == 1)
            v = in->operands[0];
        else
            return false;
    }
    return false;
}

// Store preg `src` into value `v`'s slot.
static void store_result(a64_ctx *c, cm_mir_block *b, uint32_t src, const cm_value *v) {
    uint32_t slot = ensure_slot(c, v);
    if (slot == NO_SLOT) return;
    emit_store_slot(c, b, src, slot, ty_bytes(c->t, v->type));
}

// store preg `src` (size) into [base_preg + disp]
static void emit_str_mem(a64_ctx *c, cm_mir_block *b, uint32_t src,
                         uint32_t base, int32_t disp, uint8_t size) {
    uint16_t op = size == 1 ? A64_STRB : size == 2 ? A64_STRH : A64_STR;
    cm_mir_inst *in = cm_mir_emit(c->mf, b, op, 2);
    in->operands[0] = cm_mop_preg(src, false, true, size < 8 ? (size == 4 ? 4 : 8) : 8);
    cm_mem mem = { .base = base, .base_is_preg = true, .disp = disp, .scale = 1 };
    in->operands[1] = (cm_mop){ .kind = CM_MOP_MEM, .is_use = true, .size = size, .u.mem = mem };
}

// load [base_preg + disp] (size) into preg `dst` (zero-extend sub-word)
static void emit_ldr_mem(a64_ctx *c, cm_mir_block *b, uint32_t dst,
                         uint32_t base, int32_t disp, uint8_t size) {
    uint16_t op = size == 1 ? A64_LDRB : size == 2 ? A64_LDRH : A64_LDR;
    cm_mir_inst *in = cm_mir_emit(c->mf, b, op, 2);
    in->operands[0] = cm_mop_preg(dst, true, false, size == 4 ? 4 : 8);
    cm_mem mem = { .base = base, .base_is_preg = true, .disp = disp, .scale = 1 };
    in->operands[1] = (cm_mop){ .kind = CM_MOP_MEM, .is_use = true, .size = size, .u.mem = mem };
}

// ---- floating-point helpers ------------------------------------------------
// Load an FP value `v` into FP scratch reg `fdst`. Constants are materialized
// by loading the bit pattern into SCRATCH_A then fmov into the v-reg.
static void load_fvalue(a64_ctx *c, cm_mir_block *b, uint32_t fdst, const cm_value *v) {
    uint8_t sz = ty_bytes(c->t, v->type);
    if (v->kind == CM_VAL_CONST_FP) {
        uint64_t bits = v->u.cfp.bits64;
        if (sz == 4) { double d; memcpy(&d, &bits, 8); float f = (float)d;
                       uint32_t u; memcpy(&u, &f, 4); bits = u; }
        emit_mov_imm(c, b, SCRATCH_A, bits);
        cm_mir_inst *in = cm_mir_emit(c->mf, b, A64_FMOV_I2F, 2);
        in->operands[0] = cm_mop_preg(fdst, true, false, sz);
        in->operands[1] = cm_mop_preg(SCRATCH_A, false, true, sz);
        return;
    }
    if (v->kind == CM_VAL_INST || v->kind == CM_VAL_ARG || v->kind == CM_VAL_BLOCKPARAM) {
        uint32_t slot = ensure_slot(c, v);
        if (slot != NO_SLOT) {
            cm_mir_inst *in = cm_mir_emit(c->mf, b, A64_LDRF, 2);
            in->operands[0] = cm_mop_preg(fdst, true, false, sz);
            in->operands[1] = cm_mop_frame(slot);
            in->operands[1].size = sz;
            return;
        }
    }
    // Fallback: zero.
    emit_mov_imm(c, b, SCRATCH_A, 0);
    cm_mir_inst *in = cm_mir_emit(c->mf, b, A64_FMOV_I2F, 2);
    in->operands[0] = cm_mop_preg(fdst, true, false, sz);
    in->operands[1] = cm_mop_preg(SCRATCH_A, false, true, sz);
}

// Store FP scratch `fsrc` into value `v`'s frame slot.
static void store_fresult(a64_ctx *c, cm_mir_block *b, uint32_t fsrc, const cm_value *v) {
    uint32_t slot = ensure_slot(c, v);
    if (slot == NO_SLOT) return;
    uint8_t sz = ty_bytes(c->t, v->type);
    cm_mir_inst *in = cm_mir_emit(c->mf, b, A64_STRF, 2);
    in->operands[0] = cm_mop_preg(fsrc, false, true, sz);
    in->operands[1] = cm_mop_frame(slot);
    in->operands[1].size = sz;
}

// byte-faithful copy of `nbytes` from [src_preg] to [dst_preg] using 8/4/2/1
// chunks through SCRATCH_A. src/dst pregs are not modified.
static void emit_block_copy(a64_ctx *c, cm_mir_block *b, uint32_t dst, uint32_t src,
                            uint32_t nbytes) {
    uint32_t off = 0;
    while (off < nbytes) {
        uint32_t step = (nbytes - off) >= 8 ? 8 : (nbytes - off) >= 4 ? 4
                       : (nbytes - off) >= 2 ? 2 : 1;
        emit_ldr_mem(c, b, SCRATCH_A, src, (int32_t)off, (uint8_t)step);
        emit_str_mem(c, b, SCRATCH_A, dst, (int32_t)off, (uint8_t)step);
        off += step;
    }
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

// GNU extended inline asm (arm64). The arm64 selector is scratch-register based
// (no per-value regalloc), so we pin each constrained operand to a fixed GPR,
// load inputs into their pinned reg, emit the opaque A64_INLINEASM block, and
// store register outputs back through their destination pointers. Clobbers are
// recorded as implicit defs; asm-goto targets become block successors.
static void isel_a64_inline_asm(a64_ctx *c, cm_mir_block *b, const cm_inst *in) {
    const cm_ir_asm *ia = in->x.asm_;
    if (!ia) return;
    uint32_t ncon = ia->nconstraints, nout = ia->noutputs;
    cm_mir_asm *ma = cm_arena_alloc(c->mf->arena, sizeof *ma, alignof(cm_mir_asm));
    *ma = (cm_mir_asm){ .templ = ia->templ };
    ma->ops = ncon ? cm_arena_alloc(c->mf->arena, (size_t)ncon * sizeof(cm_asm_mop),
                                    alignof(cm_asm_mop)) : nullptr;
    ma->nops = ncon;

    // Deterministic GPR pool for "r" operands (caller-saved x9..x15, then x0..x7).
    static const uint32_t POOL[] = { 9,10,11,12,13,14,15, 0,1,2,3,4,5,6,7 };
    uint64_t used = 0, implicit = 0;
    uint32_t out_preg[32]; const cm_value *out_addr[32];
    if (nout > 32) nout = 32;

    // Assign pregs (outputs first, then inputs). Tied inputs share the output reg.
    for (uint32_t k = 0; k < ncon; k++) {
        const cm_asm_constraint *con = &ia->constraints[k];
        const char *cs = con->str ? con->str : "";
        uint8_t sz = con->type ? ty_bytes(c->t, con->type) : 8;
        if (sz == 0) sz = 8;
        cm_asm_mop *mo = &ma->ops[k];
        *mo = (cm_asm_mop){ .vreg = CM_VREG_NONE, .size = sz, .symname = con->symname };
        if (!con->is_output && con->tied_to >= 0 && (uint32_t)con->tied_to < nout) {
            mo->preg = out_preg[con->tied_to]; mo->size = ma->ops[con->tied_to].size;
            continue;
        }
        if (!con->is_output && con->tied_to < 0 &&
            (strchr(cs,'i') || strchr(cs,'n')) && !strchr(cs,'r')) {
            const cm_value *v = in->operands[k];
            if (v && v->kind == CM_VAL_CONST_INT) {
                mo->is_imm = true; mo->imm = (int64_t)cm_apint_to_u64(v->u.cint);
                continue;
            }
        }
        uint32_t pr = 9;
        for (uint32_t i = 0; i < sizeof(POOL)/sizeof(POOL[0]); i++)
            if (!(used & (1ull << POOL[i]))) { pr = POOL[i]; break; }
        used |= (1ull << pr); implicit |= (1ull << pr);
        mo->preg = pr;
        if (con->is_output && k < nout) { out_preg[k] = pr; out_addr[k] = in->operands[k]; }
    }

    // Load inputs into their pinned registers.
    for (uint32_t k = nout; k < ncon; k++) {
        cm_asm_mop *mo = &ma->ops[k];
        if (mo->is_imm) continue;
        load_value(c, b, mo->preg, in->operands[k]);
    }

    // Clobbers: x0..x30 by name; "memory"/"cc" carry no preg.
    for (uint32_t i = 0; i < ia->nclobbers; i++) {
        const char *cl = ia->clobbers[i];
        if (!cl || !strcmp(cl, "memory") || !strcmp(cl, "cc")) continue;
        if ((cl[0]=='x'||cl[0]=='w') && cl[1]>='0'&&cl[1]<='9') {
            uint32_t r = (uint32_t)(cl[1]-'0');
            if (cl[2]>='0'&&cl[2]<='9') r = r*10 + (uint32_t)(cl[2]-'0');
            if (r < 31) implicit |= (1ull << r);
        }
    }

    // asm-goto labels -> MIR block indices (+ deterministic .L<fn>_<idx> names).
    if (ia->nlabels) {
        ma->labels = cm_arena_alloc(c->mf->arena, (size_t)ia->nlabels*sizeof(uint32_t),
                                    alignof(uint32_t));
        ma->labelnames = cm_arena_alloc(c->mf->arena,
            (size_t)ia->nlabels*sizeof(const char*), alignof(const char*));
        ma->nlabels = ia->nlabels;
        for (uint32_t i = 0; i < ia->nlabels; i++) {
            // Defensive: a label target block should always be mapped (the
            // optimizer keeps asm-goto edges live), but never deref a null
            // mapping — fall back to this block's index so we degrade to a
            // self-edge instead of crashing the backend.
            cm_mir_block *tgt = (ia->labels[i] && ia->labels[i]->id <= c->max_bid)
                                    ? c->blk_map[ia->labels[i]->id] : nullptr;
            uint32_t bi = tgt ? tgt->index : b->index;
            ma->labels[i] = bi;
            ma->labelnames[i] = ia->labelnames ? ia->labelnames[i] : nullptr;
            cm_mir_add_succ(c->mf, b, bi);
        }
    }
    ma->has_labels = ia->nlabels > 0;

    // The opaque asm block. Pinned pregs are recorded as def/use for the model.
    uint32_t nrops = 0;
    for (uint32_t k = 0; k < ncon; k++) if (!ma->ops[k].is_imm) nrops++;
    cm_mir_inst *ai = cm_mir_emit(c->mf, b, A64_INLINEASM, (uint16_t)nrops);
    uint32_t oi = 0;
    for (uint32_t k = 0; k < ncon; k++) {
        cm_asm_mop *mo = &ma->ops[k];
        if (mo->is_imm) continue;
        bool isout = ia->constraints[k].is_output;
        ai->operands[oi++] = cm_mop_preg(mo->preg, isout, !isout, mo->size);
    }
    ai->aux = ma;
    ai->implicit_defs = implicit;

    // Store register outputs back to their destination lvalues. Use x16 (IP0,
    // caller-saved, outside the operand pool) to hold the destination address so
    // computing it never clobbers a pinned output register.
    for (uint32_t k = 0; k < nout; k++) {
        cm_asm_mop *mo = &ma->ops[k];
        if (mo->is_imm) continue;
        load_value(c, b, 16u, out_addr[k]);   // dest address in x16
        emit_str_mem(c, b, mo->preg, 16u, 0, mo->size);
    }
}

static void lower_inst(a64_ctx *c, cm_mir_block *b, cm_inst *ins) {
    const cm_target_desc *t = c->t;
    c->mf->cur_loc = ins->loc;   // -g: stamp all emitted machine insts with this loc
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
            // Aggregates (struct/array) need their full padded size, not the
            // scalar-rounded slot_size which caps at 8.
            const cm_type *elt = ins->x.alloca_.elt;
            uint64_t osz; uint32_t oal;
            cm_target_type_size_align(t, elt, &osz, &oal);
            uint32_t al = ins->x.alloca_.align ? ins->x.alloca_.align
                                               : (oal ? oal : 8);
            // Honor alloca_.count: the slot holds `count` elements. A CONSTANT
            // count widens the static frame slot to padded_elt_size*count. A
            // DYNAMIC (runtime) count needs a true variable stack allocation,
            // not yet implemented here: fail the function rather than silently
            // under-allocate (a stack smash).
            const cm_value *cnt = ins->x.alloca_.count;
            if (cnt) {
                uint64_t k;
                if (!a64_alloca_count_const(cnt, &k)) { c->hard_unsupported = true; return; }
                if (k == 0) k = 1;
                uint64_t am = al ? (uint64_t)al - 1u : 0u;
                uint64_t pad = (osz + am) & ~am;
                if (pad == 0) pad = osz ? osz : 1;
                if (k > (0x7fffffffull / pad)) { c->hard_unsupported = true; return; }
                osz = pad * k;
            }
            if (osz < 8) osz = 8;            // min frame slot
            uint32_t obj = cm_mir_new_slot(c->mf, (uint32_t)osz, al);
            if (ins->result && ins->result->id < c->nvals)
                c->val_objslot[ins->result->id] = (int32_t)obj;  // -g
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
            if (lt->kind == CM_TY_FLOAT) {
                load_value(c, b, SCRATCH_C, ins->operands[0]);  // address
                cm_mir_inst *in = cm_mir_emit(c->mf, b, A64_LDRF, 2);
                in->operands[0] = cm_mop_preg(FSCRATCH_A, true, false, sz);
                cm_mem mem = { .base = SCRATCH_C, .base_is_preg = true, .disp = 0, .scale = 1 };
                in->operands[1] = (cm_mop){ .kind = CM_MOP_MEM, .is_use = true, .size = sz, .u.mem = mem };
                store_fresult(c, b, FSCRATCH_A, ins->result);
                return;
            }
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
            // Aggregate store: the only producer is the param-prologue copy of an
            // incoming struct argument (CM_VAL_ARG) into its alloca slot. The
            // source object lives in the AAPCS argument registers (or, for a
            // large by-ref struct, behind a pointer in one x-reg); reconstruct it
            // at [address]. This runs in the entry block before any clobber.
            if (ty_is_agg(st)) {
                const cm_value *sv = ins->operands[0];
                load_value(c, b, SCRATCH_C, ins->operands[1]);  // dest address
                if (sv->kind == CM_VAL_ARG && sv->u.arg.index < c->nparm) {
                    uint32_t pi = sv->u.arg.index;
                    const uint8_t *iregs = t->cc.int_arg_regs;
                    uint64_t osz = agg_size(t, st);
                    if (c->parm_byref[pi]) {
                        // arg reg holds a pointer to the caller's copy; deep-copy.
                        emit_block_copy(c, b, SCRATCH_C,
                                        (uint32_t)iregs[c->parm_ireg[pi]], (uint32_t)osz);
                    } else {
                        for (uint8_t p = 0; p < c->parm_nreg[pi]; p++) {
                            uint64_t rem = osz - (uint64_t)p * 8u;
                            uint8_t step = rem >= 8 ? 8 : (uint8_t)rem;
                            emit_str_mem(c, b, (uint32_t)iregs[c->parm_ireg[pi] + p],
                                         SCRATCH_C, (int32_t)(p * 8), step);
                        }
                    }
                } else {
                    // General aggregate store (struct copy): source value is the
                    // object ADDRESS; block-copy it. src in SCRATCH_B (block_copy
                    // uses SCRATCH_A as its temp).
                    load_value(c, b, SCRATCH_B, sv);   // &src
                    emit_block_copy(c, b, SCRATCH_C, SCRATCH_B, (uint32_t)agg_size(t, st));
                }
                return;
            }
            uint8_t sz = ty_bytes(t, st);
            if (st->kind == CM_TY_FLOAT) {
                load_fvalue(c, b, FSCRATCH_A, ins->operands[0]);  // value
                load_value(c, b, SCRATCH_C, ins->operands[1]);    // address
                cm_mir_inst *in = cm_mir_emit(c->mf, b, A64_STRF, 2);
                in->operands[0] = cm_mop_preg(FSCRATCH_A, false, true, sz);
                cm_mem mem = { .base = SCRATCH_C, .base_is_preg = true, .disp = 0, .scale = 1 };
                in->operands[1] = (cm_mop){ .kind = CM_MOP_MEM, .is_use = true, .size = sz, .u.mem = mem };
                return;
            }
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
            if (elt->kind == CM_TY_STRUCT || elt->kind == CM_TY_ARRAY) {
                uint32_t a2; cm_target_type_size_align(t, elt, &esz, &a2);
            }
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
        // ---- floating-point arithmetic / compares / conversions ------------
        case CM_OP_FADD: case CM_OP_FSUB: case CM_OP_FMUL: case CM_OP_FDIV: {
            uint8_t sz = ty_bytes(t, ins->result->type);
            load_fvalue(c, b, FSCRATCH_A, ins->operands[0]);
            load_fvalue(c, b, FSCRATCH_B, ins->operands[1]);
            uint16_t op = ins->op == CM_OP_FADD ? A64_FADD : ins->op == CM_OP_FSUB ? A64_FSUB
                        : ins->op == CM_OP_FMUL ? A64_FMUL : A64_FDIV;
            cm_mir_inst *in = cm_mir_emit(c->mf, b, op, 3);
            in->operands[0] = cm_mop_preg(FSCRATCH_A, true, false, sz);
            in->operands[1] = cm_mop_preg(FSCRATCH_A, false, true, sz);
            in->operands[2] = cm_mop_preg(FSCRATCH_B, false, true, sz);
            store_fresult(c, b, FSCRATCH_A, ins->result);
            return;
        }
        case CM_OP_FNEG: {
            uint8_t sz = ty_bytes(t, ins->result->type);
            load_fvalue(c, b, FSCRATCH_A, ins->operands[0]);
            cm_mir_inst *in = cm_mir_emit(c->mf, b, A64_FNEG, 2);
            in->operands[0] = cm_mop_preg(FSCRATCH_A, true, false, sz);
            in->operands[1] = cm_mop_preg(FSCRATCH_A, false, true, sz);
            store_fresult(c, b, FSCRATCH_A, ins->result);
            return;
        }
        case CM_OP_FCMP: {
            uint8_t sz = ty_bytes(t, ins->operands[0]->type);
            load_fvalue(c, b, FSCRATCH_A, ins->operands[0]);
            load_fvalue(c, b, FSCRATCH_B, ins->operands[1]);
            cm_mir_inst *cmp = cm_mir_emit(c->mf, b, A64_FCMP, 2);
            cmp->operands[0] = cm_mop_preg(FSCRATCH_A, false, true, sz);
            cmp->operands[1] = cm_mop_preg(FSCRATCH_B, false, true, sz);
            // Map the predicate to an arm condition code for CSET.
            cm_arm64_cc cc;
            switch (ins->x.fcmp.pred) {
                case CM_FCMP_OEQ: case CM_FCMP_UEQ: cc = A64CC_EQ; break;
                case CM_FCMP_ONE: case CM_FCMP_UNE: cc = A64CC_NE; break;
                case CM_FCMP_OLT: case CM_FCMP_ULT: cc = A64CC_LO; break;
                case CM_FCMP_OLE: case CM_FCMP_ULE: cc = A64CC_LS; break;
                case CM_FCMP_OGT: case CM_FCMP_UGT: cc = A64CC_GT; break;
                case CM_FCMP_OGE: case CM_FCMP_UGE: cc = A64CC_GE; break;
                default: cc = A64CC_NE; break;
            }
            cm_mir_inst *cs = cm_mir_emit(c->mf, b, A64_CSET, 2);
            cs->operands[0] = cm_mop_preg(SCRATCH_A, true, false, 4);
            cs->operands[1] = cm_mop_imm((int64_t)cc);
            store_result(c, b, SCRATCH_A, ins->result);
            return;
        }
        case CM_OP_SITOFP: case CM_OP_UITOFP: {
            uint8_t dsz = ty_bytes(t, ins->result->type);       // fp size
            uint8_t ssz = ty_bytes(t, ins->operands[0]->type);  // int size
            load_value(c, b, SCRATCH_A, ins->operands[0]);
            uint8_t isz = ssz <= 4 ? 4 : 8;
            cm_mir_inst *in = cm_mir_emit(c->mf, b,
                ins->op == CM_OP_SITOFP ? A64_SCVTF : A64_UCVTF, 2);
            in->operands[0] = cm_mop_preg(FSCRATCH_A, true, false, dsz);
            in->operands[1] = cm_mop_preg(SCRATCH_A, false, true, isz);
            store_fresult(c, b, FSCRATCH_A, ins->result);
            return;
        }
        case CM_OP_FPTOSI: case CM_OP_FPTOUI: {
            uint8_t dsz = ty_bytes(t, ins->result->type);       // int size
            uint8_t ssz = ty_bytes(t, ins->operands[0]->type);  // fp size
            load_fvalue(c, b, FSCRATCH_A, ins->operands[0]);
            uint8_t isz = dsz <= 4 ? 4 : 8;
            cm_mir_inst *in = cm_mir_emit(c->mf, b,
                ins->op == CM_OP_FPTOSI ? A64_FCVTZS : A64_FCVTZU, 2);
            in->operands[0] = cm_mop_preg(SCRATCH_A, true, false, isz);
            in->operands[1] = cm_mop_preg(FSCRATCH_A, false, true, ssz);
            store_result(c, b, SCRATCH_A, ins->result);
            return;
        }
        case CM_OP_FPEXT: case CM_OP_FPTRUNC: {
            uint8_t dsz = ty_bytes(t, ins->result->type);
            uint8_t ssz = ty_bytes(t, ins->operands[0]->type);
            load_fvalue(c, b, FSCRATCH_A, ins->operands[0]);
            cm_mir_inst *in = cm_mir_emit(c->mf, b, A64_FCVT, 2);
            in->operands[0] = cm_mop_preg(FSCRATCH_A, true, false, dsz);
            in->operands[1] = cm_mop_preg(FSCRATCH_A, false, true, ssz);
            store_fresult(c, b, FSCRATCH_A, ins->result);
            return;
        }
        // ---- call ----------------------------------------------------------
        case CM_OP_CALL: {
            const cm_type *fnty = ins->x.call.fnty;
            uint32_t nargs = ins->num_operands - 1;   // operand[0] is callee
            const uint8_t *iregs = t->cc.int_arg_regs;
            size_t nireg = t->cc.n_int_arg;
            uint32_t ireg = 0;
            const uint8_t *fregs = t->cc.fp_arg_regs;
            size_t nfreg = t->cc.n_fp_arg;
            uint32_t freg = 0;
            const cm_type *ret = fnty->u.fn.ret;

            // sret: a large (>16B / by_ref) aggregate return uses x8 to carry the
            // caller's destination pointer; the callee writes the object there.
            const cm_value *sret = ins->x.call.sret;
            bool ret_byref = false;
            if (sret && ty_is_agg(ret)) {
                cm_arg_class rc; t->classify_return(t, ret, &rc);
                ret_byref = rc.by_ref;
                if (ret_byref) {
                    load_value(c, b, R_X8, sret);   // x8 = &dest
                }
            }

            // Lower each argument per its AAPCS class (integer path + by-ref).
            for (uint32_t i = 0; i < nargs; i++) {
                const cm_value *av = ins->operands[1 + i];
                const cm_type *formal = (i < fnty->u.fn.nparams)
                    ? fnty->u.fn.params[i] : av->type;   // variadic tail: by value
                if (formal && ty_is_agg(formal)) {
                    // av is a POINTER to the source object (aggregate rvalue ==
                    // address). Classify the formal; either load eightbytes into
                    // consecutive x-regs or pass a pointer to a fresh stack copy.
                    cm_arg_class ac; t->classify_arg(t, formal, &ac);
                    load_value(c, b, SCRATCH_C, av);     // SCRATCH_C = &object
                    uint64_t osz = agg_size(t, formal);
                    if (ac.by_ref) {
                        // Caller copies the object to a fresh slot, passes its addr.
                        // block_copy uses SCRATCH_A as its temp, so the dest base
                        // must be a different reg: use SCRATCH_B for &copy.
                        uint32_t cp = cm_mir_new_slot(c->mf, (uint32_t)(osz < 8 ? 8 : osz), 8);
                        cm_mir_inst *lea = cm_mir_emit(c->mf, b, A64_ADD, 2);
                        lea->operands[0] = cm_mop_preg(SCRATCH_B, true, false, 8);
                        lea->operands[1] = cm_mop_frame(cp);
                        emit_block_copy(c, b, SCRATCH_B, SCRATCH_C, (uint32_t)osz);
                        // pass &copy into the arg reg
                        if (ireg < nireg) {
                            cm_mir_inst *l2 = cm_mir_emit(c->mf, b, A64_ADD, 2);
                            l2->operands[0] = cm_mop_preg((uint32_t)iregs[ireg], true, false, 8);
                            l2->operands[1] = cm_mop_frame(cp);
                            ireg++;
                        }
                    } else {
                        // Load each eightbyte into a consecutive integer arg reg.
                        for (uint8_t p = 0; p < ac.n_parts && ireg < nireg; p++) {
                            uint64_t rem = osz - (uint64_t)p * 8u;
                            uint8_t step = rem >= 8 ? 8 : (uint8_t)rem;
                            emit_ldr_mem(c, b, (uint32_t)iregs[ireg], SCRATCH_C,
                                         (int32_t)(p * 8), step);
                            ireg++;
                        }
                    }
                } else if (formal && formal->kind == CM_TY_FLOAT) {
                    if (freg < nfreg) {
                        load_fvalue(c, b, (uint32_t)fregs[freg], av);
                        freg++;
                    }
                } else {
                    if (ireg < nireg) {
                        load_value(c, b, (uint32_t)iregs[ireg], av);
                        ireg++;
                    }
                }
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

            if (sret && ty_is_agg(ret)) {
                if (!ret_byref) {
                    // Small aggregate returned in x0:x1 — store into the dest.
                    cm_arg_class rc; t->classify_return(t, ret, &rc);
                    uint64_t osz = agg_size(t, ret);
                    load_value(c, b, SCRATCH_C, sret);   // &dest
                    for (uint8_t p = 0; p < rc.n_parts; p++) {
                        uint64_t rem = osz - (uint64_t)p * 8u;
                        uint8_t step = rem >= 8 ? 8 : (uint8_t)rem;
                        uint32_t rr = p == 0 ? R_X0 : R_X1;
                        emit_str_mem(c, b, rr, SCRATCH_C, (int32_t)(p * 8), step);
                    }
                }
                // by_ref: callee already wrote [x8]; nothing to do.
            } else if (ins->result && ret->kind == CM_TY_FLOAT) {
                store_fresult(c, b, A64_V0_ID, ins->result);   // FP result in v0
            } else if (ins->result && ret->kind != CM_TY_VOID) {
                store_result(c, b, R_X0, ins->result);   // scalar result in x0
            }
            return;
        }
        // ---- terminators ---------------------------------------------------
        case CM_OP_RET: {
            const cm_type *frt = c->fn->type->u.fn.ret;
            if (ins->num_operands == 1) {
                if (ty_is_agg(frt)) {
                    // operand is the ADDRESS of the returned object.
                    cm_arg_class rc; t->classify_return(t, frt, &rc);
                    load_value(c, b, SCRATCH_C, ins->operands[0]);  // &obj
                    uint64_t osz = agg_size(t, frt);
                    if (rc.by_ref) {
                        // Large: copy the object to [x8] (the incoming sret ptr,
                        // saved into a slot in the prologue and reloaded here).
                        // dest base in SCRATCH_B (block_copy uses SCRATCH_A temp).
                        emit_load_slot(c, b, SCRATCH_B, c->sret_slot, 8, false);
                        emit_block_copy(c, b, SCRATCH_B, SCRATCH_C, (uint32_t)osz);
                    } else {
                        // Small: load eightbytes into x0:x1.
                        for (uint8_t p = 0; p < rc.n_parts; p++) {
                            uint64_t rem = osz - (uint64_t)p * 8u;
                            uint8_t step = rem >= 8 ? 8 : (uint8_t)rem;
                            uint32_t rr = p == 0 ? R_X0 : R_X1;
                            emit_ldr_mem(c, b, rr, SCRATCH_C, (int32_t)(p * 8), step);
                        }
                    }
                } else if (frt->kind == CM_TY_FLOAT) {
                    load_fvalue(c, b, A64_V0_ID, ins->operands[0]);   // FP ret in v0
                } else {
                    load_value(c, b, R_X0, ins->operands[0]);
                }
            }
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
        case CM_OP_INLINE_ASM:
            isel_a64_inline_asm(c, b, ins);
            return;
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
        .nvals = fn->next_value_id, .failed = false, .hard_unsupported = false,
    };
    c.val_slot = CM_ARENA_NEW_N(a, int32_t, c.nvals ? c.nvals : 1);
    c.val_objslot = CM_ARENA_NEW_N(a, int32_t, c.nvals ? c.nvals : 1);
    for (uint32_t i = 0; i < c.nvals; i++) { c.val_slot[i] = -1; c.val_objslot[i] = -1; }

    // Map CMIR blocks -> MIR blocks (by CMIR block id, which is dense).
    uint32_t max_bid = 0;
    for (uint32_t i = 0; i < fn->nblocks; i++)
        if (fn->blocks[i]->id > max_bid) max_bid = fn->blocks[i]->id;
    c.max_bid = max_bid;
    c.blk_map = CM_ARENA_NEW_N(a, cm_mir_block *, max_bid + 1);
    memset(c.blk_map, 0, (max_bid + 1) * sizeof(cm_mir_block *));
    for (uint32_t i = 0; i < fn->nblocks; i++) {
        cm_block *bb = fn->blocks[i];
        const char *lbl = bb->name;   // may be null; emitter synthesizes .Lbb_N
        cm_mir_block *mb = cm_mir_block_new(mf, lbl);
        c.blk_map[bb->id] = mb;
    }

    // ---- AAPCS incoming-argument register assignment -----------------------
    // Walk the formal parameters in order, classifying each, and record which
    // integer arg registers each consumes. Aggregates: HFA path is not modeled
    // (FP regs are out of this -O0 integer slice — see header); composites <=16B
    // take 1-2 x-regs, larger take one x-reg holding a pointer (by_ref).
    c.nparm = fn->nparams;
    c.parm_ireg  = CM_ARENA_NEW_N(a, uint8_t, c.nparm ? c.nparm : 1);
    c.parm_nreg  = CM_ARENA_NEW_N(a, uint8_t, c.nparm ? c.nparm : 1);
    c.parm_byref = CM_ARENA_NEW_N(a, bool,    c.nparm ? c.nparm : 1);
    c.parm_isagg = CM_ARENA_NEW_N(a, bool,    c.nparm ? c.nparm : 1);

    const cm_type *fnty = fn->type;
    const uint8_t *iregs = t->cc.int_arg_regs;
    uint32_t ireg = 0;

    // Large aggregate return reserves x8 (sret pointer): save it for RET.
    const cm_type *frt = fnty->u.fn.ret;
    c.has_sret = false;
    if (ty_is_agg(frt)) {
        cm_arg_class rc; t->classify_return(t, frt, &rc);
        c.has_sret = rc.by_ref;
    }

    cm_mir_block *entry = c.blk_map[fn->blocks[0]->id];

    if (c.has_sret) {
        c.sret_slot = cm_mir_new_slot(mf, 8, 8);
        emit_store_slot(&c, entry, R_X8, c.sret_slot, 8);
    }

    // Track per-param FP-reg index; FP scalars consume an FP arg reg (v0..v7),
    // not an integer one. parm_freg[i] is valid when parm_isfp[i].
    uint8_t *parm_freg  = CM_ARENA_NEW_N(a, uint8_t, c.nparm ? c.nparm : 1);
    bool    *parm_isfp  = CM_ARENA_NEW_N(a, bool,    c.nparm ? c.nparm : 1);
    uint32_t freg = 0;
    for (uint32_t i = 0; i < fn->nparams; i++) {
        cm_value *p = fn->params[i];
        const cm_type *pty = (i < fnty->u.fn.nparams) ? fnty->u.fn.params[i] : p->type;
        c.parm_isagg[i] = ty_is_agg(pty);
        c.parm_ireg[i] = (uint8_t)ireg;
        parm_isfp[i] = (pty->kind == CM_TY_FLOAT);
        parm_freg[i] = (uint8_t)freg;
        if (ty_is_agg(pty)) {
            cm_arg_class ac; t->classify_arg(t, pty, &ac);
            if (ac.by_ref) { c.parm_byref[i] = true; c.parm_nreg[i] = 1; }
            else           { c.parm_byref[i] = false; c.parm_nreg[i] = ac.n_parts; }
            ireg += c.parm_nreg[i];
        } else if (parm_isfp[i]) {
            c.parm_byref[i] = false; c.parm_nreg[i] = 0;
            freg += 1;
        } else {
            c.parm_byref[i] = false; c.parm_nreg[i] = 1;
            ireg += 1;
        }
    }

    // Prologue: store incoming scalar argument registers into their value slots
    // so the body's first STORE (param -> alloca) can load them. Aggregate params
    // are reconstructed by the STORE handler directly from their argument regs.
    const uint8_t *fregs = t->cc.fp_arg_regs;
    for (uint32_t i = 0; i < fn->nparams; i++) {
        cm_value *p = fn->params[i];
        if (c.parm_isagg[i]) continue;
        uint32_t slot = ensure_slot(&c, p);
        if (slot == NO_SLOT) continue;
        if (parm_isfp[i]) {
            cm_mir_inst *in = cm_mir_emit(c.mf, entry, A64_STRF, 2);
            in->operands[0] = cm_mop_preg((uint32_t)fregs[parm_freg[i]], false, true, ty_bytes(t, p->type));
            in->operands[1] = cm_mop_frame(slot);
            in->operands[1].size = ty_bytes(t, p->type);
        } else {
            emit_store_slot(&c, entry, (uint32_t)iregs[c.parm_ireg[i]], slot, ty_bytes(t, p->type));
        }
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
            // The copies appended AFTER the terminator(s). Detach the chain.
            if (!term || !term->next) continue;
            cm_mir_inst *first_copy = term->next;
            term->next = nullptr; pmb->last = term; first_copy->prev = nullptr;

            // Place the copies on the correct PHYSICAL edge. A CONDBR/SWITCH
            // predecessor ends in one or more conditional branches (A64_CBNZ /
            // A64_BCOND, label in operand[1]) followed by a final unconditional
            // A64_B (the fall-through edge, label in operand[0]). Splicing before
            // the LAST instruction (the B) is only correct when bb IS the B's
            // target; for a conditional (taken) edge the copies would be skipped
            // when the branch is taken, corrupting the phi. So for a conditional
            // edge we SPLIT the critical edge: redirect the conditional branch to
            // a fresh block holding the copies + a B to the original target.
            uint32_t bbidx = c.blk_map[bb->id]->index;
            cm_mir_inst *cbr = nullptr;
            for (cm_mir_inst *it = pmb->first; it; it = it->next) {
                if ((it->op == A64_CBNZ || it->op == A64_BCOND) &&
                    it->noperands >= 2 &&
                    it->operands[1].kind == CM_MOP_LABEL &&
                    it->operands[1].u.label == bbidx) { cbr = it; break; }
            }
            if (cbr) {
                cm_mir_block *split = cm_mir_block_new(mf, nullptr);
                cbr->operands[1].u.label = split->index;   // cond branch -> split
                for (cm_mir_inst *it = first_copy; it; ) {
                    cm_mir_inst *nx = it->next;
                    it->prev = nullptr; it->next = nullptr;
                    if (split->last) { split->last->next = it; it->prev = split->last; }
                    else split->first = it;
                    split->last = it;
                    it = nx;
                }
                cm_mir_inst *b = cm_mir_inst_alloc(mf, A64_B, 1);
                b->is_terminator = true;
                b->operands[0] = cm_mop_label(bbidx);
                if (split->last) { split->last->next = b; b->prev = split->last; }
                else split->first = b;
                split->last = b;
            } else {
                for (cm_mir_inst *it = first_copy; it; ) {
                    cm_mir_inst *nx = it->next;
                    it->prev = nullptr; it->next = nullptr;
                    cm_mir_insert_before(pmb, term, it);
                    it = nx;
                }
            }
        }
    }

    // -g: resolve the CMIR debug side table into MIR debug locals.
    if (fn->n_dbg_locals) {
        mf->dbg_locals = CM_ARENA_NEW_N(a, cm_mir_dbg_local, fn->n_dbg_locals);
        mf->n_dbg_locals = 0;
        for (uint32_t i = 0; i < fn->n_dbg_locals; i++) {
            const cm_dbg_local *dl = &fn->dbg_locals[i];
            if (!dl->alloca || dl->alloca->kind != CM_VAL_INST) continue;
            uint32_t vid = dl->alloca->id;
            if (vid >= c.nvals || c.val_objslot[vid] < 0) continue;
            mf->dbg_locals[mf->n_dbg_locals++] = (cm_mir_dbg_local){
                .name = dl->name, .type = dl->alloca->u.inst->x.alloca_.elt,
                .slot = c.val_objslot[vid], .is_param = dl->is_param };
        }
    }

    if (c.hard_unsupported) return nullptr;  // e.g. dynamic alloca: no silent miscompile

    cm_arm64_run_pei(mf);
    return mf;
}
