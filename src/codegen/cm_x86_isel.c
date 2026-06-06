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
    // ---- SysV aggregate-by-value incoming-parameter assignment -------------
    // Computed once in the driver, parallel to fn->params. For each parameter:
    //   parm_isagg : aggregate (struct/array) formal passed by value
    //   parm_byref : MEMORY-class (>16B) — passed on the stack (byval copy)
    //   parm_ireg  : first INTEGER arg-reg index it occupies (rdi=0..r9=5)
    //   parm_sse   : first SSE arg-reg index it occupies (xmm0=0..7)
    //   parm_loc[2]: per-eightbyte class (CM_ARG_INTEGER / CM_ARG_SSE)
    //   parm_stkoff: rbp-relative offset of the incoming byval copy (>16B)
    uint8_t  *parm_ireg;
    uint8_t  *parm_sse;
    bool     *parm_isagg;
    bool     *parm_byref;
    bool     *parm_onstk;     // scalar param passed on the stack (reg overflow)
    int32_t  *parm_stkoff;
    int32_t  *parm_aggslot;   // frame slot holding the in-register aggregate
                              // param's bytes (the arg regs are caller-saved and
                              // die at the first call; we spill them at entry so
                              // a CM_VAL_ARG aggregate is addressable thereafter).
                              // -1 if not an in-register aggregate.
    cm_arg_loc *parm_loc;     // [nparm*2] per-eightbyte class, indexed [i*2+q]
    uint32_t  nparm;
    int32_t   incoming_stk;   // running rbp+ offset for the next byval stack param
    // Large-aggregate return: hidden sret pointer arrives in rdi; we save it to
    // a frame slot in the prologue and reload it at RET to write [sret].
    bool      has_sret;
    int32_t   sret_slot;
} isel_ctx;

// xmm physreg ids (match cm_target.c: xmm0 == 16).
#define X64_XMM0 16u

// True for an aggregate type that needs by-value ABI handling at a call/ret
// boundary (struct/union/array passed or returned by value).
static bool ty_is_aggregate(const cm_type *ty) {
    return ty && (ty->kind == CM_TY_STRUCT || ty->kind == CM_TY_ARRAY);
}

// Emit a hard "not yet lowered" error instead of silently miscompiling. The
// x86-64 SysV by-value aggregate CALL/RET path (eightbyte split, SSE class,
// sret, byval stack args) is not implemented yet; emitting wrong scalar code
// here would be a silent miscompile (forbidden). Fail the function instead.
[[maybe_unused]] static void isel_errf(isel_ctx *c, const char *what) {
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

// Try to evaluate an ALLOCA element-count operand to a compile-time constant.
// The count is a CM_VAL_CONST_INT directly, OR (common at -O0, before SCCP runs)
// a width-cast of a constant: `alloca(64)` lowers the i32 literal `64` through a
// `sext i32 64 to i64`. Fold through SEXT/ZEXT/TRUNC of a constant so a constant
// alloca stays a static frame slot instead of being misclassified as dynamic.
// Returns true and writes *out on success; false for a genuinely runtime count.
static bool alloca_count_const(const cm_value *v, uint64_t *out) {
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

// Resolve the frame slot of a CM_OP_ALLOCA pointer value. The pre-scan keys
// val2slot by the alloca instruction's RESULT value id; a use of that alloca may
// arrive through a distinct cm_value object with a different dense id (e.g. an
// asm output address captured separately), so look up by the canonical result id
// rather than the operand value's id. Returns -1 only if genuinely unscanned.
static int32_t alloca_slot(isel_ctx *c, const cm_value *ptr) {
    int32_t slot = (ptr->id < c->nvals) ? c->val2slot[ptr->id] : -1;
    if (slot < 0 && ptr->u.inst && ptr->u.inst->result) {
        uint32_t rid = ptr->u.inst->result->id;
        if (rid < c->nvals) slot = c->val2slot[rid];
    }
    return slot;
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
        case CM_VAL_CONST_FP: {
            // Materialize the IEEE bit pattern in a GP reg, then move it into an
            // XMM vreg via movq/movd. Avoids needing a .rodata constant pool. For
            // f32 only the low 32 bits are meaningful; movd transfers them.
            uint64_t bits = v->u.cfp.bits64;
            // For binary32, the stored bits64 holds the f64 image; convert by
            // rounding through float to obtain the 32-bit pattern.
            cm_vreg g = cm_mir_new_vreg(c->mf, CLS_GR);
            if (sz == 4) {
                double dv; memcpy(&dv, &bits, 8);
                float ff = (float)dv; uint32_t u32; memcpy(&u32, &ff, 4);
                cm_mir_inst *mi = cm_mir_emit(c->mf, b, X86_MOV, 2);
                mi->operands[0] = cm_mop_vreg(g, true, false, 4);
                mi->operands[1] = cm_mop_imm((int64_t)(int32_t)u32);
            } else {
                cm_mir_inst *mi = cm_mir_emit(c->mf, b, X86_MOVABS, 2);
                mi->operands[0] = cm_mop_vreg(g, true, false, 8);
                mi->operands[1] = cm_mop_imm((int64_t)bits);
            }
            cm_vreg r = cm_mir_new_vreg(c->mf, CLS_XMM);
            cm_mir_inst *mv = cm_mir_emit(c->mf, b, X86_MOVQ_TO_XMM, 2);
            mv->operands[0] = cm_mop_vreg(r, true, false, sz);
            mv->operands[1] = cm_mop_vreg(g, false, true, sz);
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
                int32_t slot = alloca_slot(c, v);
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

// Emit a reg<-reg move. XMM-class vregs use movaps/movapd (MOVF_RR) so an FP
// value is copied through an XMM register, not a GP mov.
static void emit_mov(isel_ctx *c, cm_mir_block *b, cm_vreg dst, cm_vreg src, uint8_t sz) {
    bool fp = c->mf->vreg_class[dst] == CLS_XMM;
    cm_mir_inst *in = cm_mir_emit(c->mf, b, fp ? X86_MOVF_RR : X86_MOV, 2);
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
        int32_t slot = alloca_slot(c, ptr);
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

// ---------------------------------------------------------------------------
// SysV aggregate-by-value support (eightbyte split / SSE / sret / byval).
// ---------------------------------------------------------------------------

// Padded byte size of an aggregate (or scalar) type.
static uint64_t agg_size(const cm_target_desc *t, const cm_type *ty) {
    uint64_t sz; uint32_t al; cm_target_type_size_align(t, ty, &sz, &al);
    return sz;
}

// [base_vreg + disp] memory operand of a given size.
static cm_mop mem_base_disp(cm_vreg base, int32_t disp, uint8_t sz) {
    cm_mem mem = { .base = base, .index = CM_VREG_NONE, .disp = disp, .scale = 1 };
    return (cm_mop){ .kind = CM_MOP_MEM, .is_use = true, .size = sz, .u.mem = mem };
}

// store integer preg `src` (size) into [base_vreg + disp].
// store integer preg `src` to [base_vreg + disp] (size). Currently unused after
// in-register aggregate params moved to a FRAME-destination spill, but kept as a
// symmetric counterpart to ld_int_mem for future store paths.
[[maybe_unused]] static void st_int_mem(isel_ctx *c, cm_mir_block *b, uint32_t src,
                       cm_vreg base, int32_t disp, uint8_t sz) {
    cm_mir_inst *m = cm_mir_emit(c->mf, b, X86_MOV, 2);
    cm_mop d = mem_base_disp(base, disp, sz); d.is_def = true; d.is_use = false;
    m->operands[0] = d;
    m->operands[1] = cm_mop_preg(src, false, true, sz);
}
// load [base_vreg + disp] (size) into integer preg `dst`.
static void ld_int_mem(isel_ctx *c, cm_mir_block *b, uint32_t dst,
                       cm_vreg base, int32_t disp, uint8_t sz) {
    cm_mir_inst *m = cm_mir_emit(c->mf, b, X86_MOV, 2);
    m->operands[0] = cm_mop_preg(dst, true, false, sz < 4 ? 4 : sz);
    m->operands[1] = mem_base_disp(base, disp, sz);
}
// movsd [base_vreg + disp] -> xmm preg (8 bytes).
static void ld_xmm_mem(isel_ctx *c, cm_mir_block *b, uint32_t xmm,
                       cm_vreg base, int32_t disp) {
    cm_mir_inst *m = cm_mir_emit(c->mf, b, X86_MOVSD_LOAD, 2);
    m->operands[0] = cm_mop_preg(xmm, true, false, 8);
    m->operands[1] = mem_base_disp(base, disp, 8);
}
// movsd xmm preg -> [base_vreg + disp] (8 bytes).
static void st_xmm_mem(isel_ctx *c, cm_mir_block *b, uint32_t xmm,
                       cm_vreg base, int32_t disp) {
    cm_mir_inst *m = cm_mir_emit(c->mf, b, X86_MOVSD_STORE, 2);
    cm_mop d = mem_base_disp(base, disp, 8); d.is_def = true; d.is_use = false;
    m->operands[0] = d;
    m->operands[1] = cm_mop_preg(xmm, false, true, 8);
}

// byte-faithful copy of `nbytes` from [src + soff] to [dst + doff] using
// 8/4/2/1 chunks through a scratch integer vreg. src/dst are vregs (addresses).
static void block_copy(isel_ctx *c, cm_mir_block *b, cm_vreg dst, int32_t doff,
                       cm_vreg src, int32_t soff, uint64_t nbytes) {
    uint64_t off = 0;
    while (off < nbytes) {
        uint8_t step = (nbytes - off) >= 8 ? 8 : (nbytes - off) >= 4 ? 4
                      : (nbytes - off) >= 2 ? 2 : 1;
        cm_vreg tmp = cm_mir_new_vreg(c->mf, CLS_GR);
        cm_mir_inst *ld = cm_mir_emit(c->mf, b, X86_MOV, 2);
        ld->operands[0] = cm_mop_vreg(tmp, true, false, step < 4 ? 4 : step);
        ld->operands[1] = mem_base_disp(src, soff + (int32_t)off, step);
        cm_mir_inst *st = cm_mir_emit(c->mf, b, X86_MOV, 2);
        cm_mop d = mem_base_disp(dst, doff + (int32_t)off, step);
        d.is_def = true; d.is_use = false;
        st->operands[0] = d;
        st->operands[1] = cm_mop_vreg(tmp, false, true, step < 4 ? 4 : step);
        off += step;
    }
}

// Address (into a fresh vreg) of value `ptr` (an alloca slot or general ptr).
static cm_vreg addr_of(isel_ctx *c, cm_mir_block *b, const cm_value *ptr) {
    if (ptr->kind == CM_VAL_INST && ptr->u.inst->op == CM_OP_ALLOCA) {
        cm_vreg r = cm_mir_new_vreg(c->mf, CLS_GR);
        int32_t slot = alloca_slot(c, ptr);
        cm_mir_inst *in = cm_mir_emit(c->mf, b, X86_LEA, 2);
        in->operands[0] = cm_mop_vreg(r, true, false, 8);
        cm_mop fm = { .kind = CM_MOP_FRAME, .is_use = true, .size = 8 };
        fm.u.frame_slot = (uint32_t)slot;
        in->operands[1] = fm;
        return r;
    }
    // An in-register AGGREGATE parameter spilled to its entry frame slot: its
    // address is the LEA of that slot (the arg regs holding it are long gone).
    if (ptr->kind == CM_VAL_ARG && ptr->u.arg.index < c->nparm &&
        c->parm_aggslot[ptr->u.arg.index] >= 0) {
        cm_vreg r = cm_mir_new_vreg(c->mf, CLS_GR);
        cm_mir_inst *in = cm_mir_emit(c->mf, b, X86_LEA, 2);
        in->operands[0] = cm_mop_vreg(r, true, false, 8);
        cm_mop fm = { .kind = CM_MOP_FRAME, .is_use = true, .size = 8 };
        fm.u.frame_slot = (uint32_t)c->parm_aggslot[ptr->u.arg.index];
        in->operands[1] = fm;
        return r;
    }
    return materialize(c, b, ptr);
}

// ---------------------------------------------------------------------------
// GNU extended inline asm (x86-64). For each constrained register operand we
// PIN a physical register (a specific one for letter constraints a/b/c/d/S/D,
// else a free caller-saved GPR for "r"), copying inputs into the pinned reg
// before the asm and copying register outputs back to their destinations after.
// The opaque X86_INLINEASM carries the template + the chosen-reg mapping in
// `aux`; the emitter substitutes %N/%[name]. Clobbers + all pinned regs are the
// instruction's implicit defs so the allocator keeps no live value in them.
// ---------------------------------------------------------------------------
// Letter constraint -> forced physreg (-1 if none / generic).
static int x86_letter_reg(const char *cs) {
    for (const char *q = cs; *q; q++) {
        switch (*q) {
            case 'a': return X64_RAX; case 'b': return X64_RBX;
            case 'c': return X64_RCX; case 'd': return X64_RDX;
            case 'S': return X64_RSI; case 'D': return X64_RDI;
            default: break;
        }
    }
    return -1;
}
static bool x86_constraint_is(const char *cs, char want) {
    for (const char *q = cs; *q; q++) if (*q == want) return true;
    return false;
}

static void isel_x86_inline_asm(isel_ctx *c, cm_mir_block *b, const cm_inst *in) {
    const cm_ir_asm *ia = in->x.asm_;
    if (!ia) return;
    uint32_t ncon = ia->nconstraints;
    uint32_t nout = ia->noutputs;
    cm_mir_asm *ma = cm_arena_alloc(c->mf->arena, sizeof *ma, alignof(cm_mir_asm));
    *ma = (cm_mir_asm){ .templ = ia->templ };
    ma->ops = ncon ? cm_arena_alloc(c->mf->arena, (size_t)ncon * sizeof(cm_asm_mop),
                                    alignof(cm_asm_mop)) : nullptr;
    ma->nops = ncon;

    // Per-operand bookkeeping. `outvreg[k]` is the vreg holding output k.
    cm_vreg outvreg[32];
    const cm_value *out_addr[32];
    int out_letter[32];               // forced preg for letter-constrained outputs
    if (nout > 32) nout = 32;
    uint64_t implicit = 0;

    // Source vregs that must survive across the asm (so the allocator keeps them
    // off any pinned/clobbered preg): we add them as extra `use` operands.
    cm_vreg spanv[64]; uint8_t spansz[64]; uint32_t nspan = 0;

    // ---- outputs ----------------------------------------------------------
    for (uint32_t k = 0; k < nout; k++) {
        const cm_asm_constraint *con = &ia->constraints[k];
        const char *cs = con->str ? con->str : "";
        uint8_t sz = con->type ? ty_size(c->t, con->type) : 8;
        if (sz == 0) sz = 8;
        cm_asm_mop *mo = &ma->ops[k];
        *mo = (cm_asm_mop){ .vreg = CM_VREG_NONE, .size = sz, .symname = con->symname };
        out_addr[k] = in->operands[k];
        int lr = x86_letter_reg(cs);
        out_letter[k] = lr;
        if (lr >= 0) {                 // forced register output (e.g. "=a")
            mo->vreg = CM_VREG_NONE; mo->preg = (uint32_t)lr;
            implicit |= (1ull << (uint32_t)lr);
            outvreg[k] = CM_VREG_NONE;
        } else {                       // generic "=r": a fresh def vreg
            cm_vreg v = cm_mir_new_vreg(c->mf, CLS_GR);
            mo->vreg = v; outvreg[k] = v;
        }
    }

    // ---- inputs -----------------------------------------------------------
    for (uint32_t k = nout; k < ncon; k++) {
        const cm_asm_constraint *con = &ia->constraints[k];
        const char *cs = con->str ? con->str : "";
        uint8_t sz = con->type ? ty_size(c->t, con->type) : 8;
        if (sz == 0) sz = 8;
        cm_asm_mop *mo = &ma->ops[k];
        *mo = (cm_asm_mop){ .vreg = CM_VREG_NONE, .size = sz, .symname = con->symname };
        const cm_value *v = in->operands[k];

        // Immediate ("i"/"n") with a constant value.
        if ((x86_constraint_is(cs, 'i') || x86_constraint_is(cs, 'n')) &&
            !x86_constraint_is(cs, 'r') && v && v->kind == CM_VAL_CONST_INT) {
            mo->is_imm = true; mo->imm = (int64_t)cm_apint_to_u64(v->u.cint);
            continue;
        }
        cm_vreg sv = materialize(c, b, v);
        if (nspan < 64) { spanv[nspan] = sv; spansz[nspan] = sz; nspan++; }

        // Tied input ("0".."9"): share the matching output's register.
        if (con->tied_to >= 0 && (uint32_t)con->tied_to < nout) {
            uint32_t t = (uint32_t)con->tied_to;
            if (out_letter[t] >= 0) {
                // Output is a forced reg: copy the input value into it.
                mo->vreg = CM_VREG_NONE; mo->preg = (uint32_t)out_letter[t];
                cm_mir_inst *mv = cm_mir_emit(c->mf, b, X86_MOV, 2);
                mv->is_move = true;
                mv->operands[0] = cm_mop_preg((uint32_t)out_letter[t], true, false, sz);
                mv->operands[1] = cm_mop_vreg(sv, false, true, sz);
            } else {
                // Generic tied: reuse the output vreg by copying the input in.
                mo->vreg = outvreg[t];
                emit_mov(c, b, outvreg[t], sv, sz);
            }
            continue;
        }

        int lr = x86_letter_reg(cs);
        if (lr >= 0) {                 // forced-register input (e.g. "a","D")
            mo->vreg = CM_VREG_NONE; mo->preg = (uint32_t)lr;
            implicit |= (1ull << (uint32_t)lr);
            cm_mir_inst *mv = cm_mir_emit(c->mf, b, X86_MOV, 2);
            mv->is_move = true;
            mv->operands[0] = cm_mop_preg((uint32_t)lr, true, false, sz);
            mv->operands[1] = cm_mop_vreg(sv, false, true, sz);
        } else {                       // generic "r": use the value vreg directly
            mo->vreg = sv;
        }
    }

    // ---- clobbers ---------------------------------------------------------
    for (uint32_t i = 0; i < ia->nclobbers; i++) {
        const char *cl = ia->clobbers[i];
        if (!cl) continue;
        if (strcmp(cl, "memory") == 0 || strcmp(cl, "cc") == 0) continue;
        static const char *NM[16] = { "ax","cx","dx","bx","sp","bp","si","di",
                                      "r8","r9","r10","r11","r12","r13","r14","r15" };
        for (int r = 0; r < 16; r++)
            if (strstr(cl, NM[r])) { implicit |= (1ull << (uint32_t)r); break; }
    }

    // ---- asm-goto labels --------------------------------------------------
    if (ia->nlabels) {
        ma->labels = cm_arena_alloc(c->mf->arena, (size_t)ia->nlabels * sizeof(uint32_t),
                                    alignof(uint32_t));
        ma->labelnames = cm_arena_alloc(c->mf->arena,
            (size_t)ia->nlabels * sizeof(const char *), alignof(const char *));
        ma->nlabels = ia->nlabels;
        for (uint32_t i = 0; i < ia->nlabels; i++) {
            uint32_t bi = c->blk2mir[ia->labels[i]->id];
            ma->labels[i] = bi;
            ma->labelnames[i] = ia->labelnames ? ia->labelnames[i] : nullptr;
            cm_mir_add_succ(c->mf, b, bi);
        }
    }
    ma->has_labels = ia->nlabels > 0;

    // ---- the opaque asm block --------------------------------------------
    // Operands: output regs (def), generic-"r"/tied input vregs (use), forced
    // pregs (def+use), and the span vregs (use) that must outlive the asm.
    uint32_t nrops = 0;
    for (uint32_t k = 0; k < ncon; k++) {
        cm_asm_mop *mo = &ma->ops[k];
        if (mo->is_imm) continue;
        if (mo->vreg != CM_VREG_NONE) nrops++;     // vreg operand
        else nrops++;                               // forced preg operand
    }
    nrops += nspan;
    cm_mir_inst *ai = cm_mir_emit(c->mf, b, X86_INLINEASM, (uint16_t)nrops);
    uint32_t oi = 0;
    for (uint32_t k = 0; k < ncon; k++) {
        cm_asm_mop *mo = &ma->ops[k];
        if (mo->is_imm) continue;
        bool isout = ia->constraints[k].is_output;
        if (mo->vreg != CM_VREG_NONE)
            ai->operands[oi++] = cm_mop_vreg(mo->vreg, isout, !isout, mo->size);
        else
            ai->operands[oi++] = cm_mop_preg(mo->preg, isout, !isout, mo->size);
    }
    for (uint32_t i = 0; i < nspan; i++)
        ai->operands[oi++] = cm_mop_vreg(spanv[i], false, true, spansz[i]);
    ai->aux = ma;
    ai->implicit_defs = implicit;
    ai->comment = ia->is_volatile ? "volatile" : nullptr;

    // ---- write register outputs back to destinations ----------------------
    for (uint32_t k = 0; k < nout; k++) {
        cm_asm_mop *mo = &ma->ops[k];
        if (mo->is_imm || mo->is_mem) continue;
        cm_mop dst = ptr_mem(c, b, out_addr[k], mo->size);
        dst.is_def = true; dst.is_use = false;
        cm_mir_inst *st = cm_mir_emit(c->mf, b, X86_MOV, 2);
        st->operands[0] = dst;
        if (mo->vreg != CM_VREG_NONE)
            st->operands[1] = cm_mop_vreg(mo->vreg, false, true, mo->size);
        else
            st->operands[1] = cm_mop_preg(mo->preg, false, true, mo->size);
    }
}

static void isel_inst(isel_ctx *c, cm_mir_block *b, const cm_inst *in) {
    c->mf->cur_loc = in->loc;   // -g: stamp all emitted machine insts with this loc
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
            bool fp = ty_is_fp(in->result->type);
            // A narrow (1/2-byte) INTEGER load via a plain `movb/movw` leaves the
            // upper bits of the destination register UNDEFINED. Any later use at a
            // wider width — a 32-bit switch/compare, or passing the value as a
            // sub-int argument the callee compares at 32 bits — then sees garbage
            // in those bits (a real miscompile: a u16 `cm_tokkind` arg failed every
            // `case` and fell through to the default). Zero-extend the loaded
            // value to a clean 4-byte register: load the narrow bytes, then MOVZX
            // the low ss bytes up to 32 bits (which also clears bits 32-63).
            if (!fp && (sz == 1 || sz == 2)) {
                cm_mir_inst *ld = cm_mir_emit(c->mf, b, X86_MOV, 2);
                ld->operands[0] = cm_mop_vreg(dst, true, false, sz);
                ld->operands[1] = mem;
                cm_mir_inst *zx = cm_mir_emit(c->mf, b, X86_MOVZX, 2);
                zx->operands[0] = cm_mop_vreg(dst, true, false, 4);
                zx->operands[1] = cm_mop_vreg(dst, false, true, sz);
                return;
            }
            cm_mir_inst *m = cm_mir_emit(c->mf, b, fp ? X86_MOVF_LOAD : X86_MOV, 2);
            m->operands[0] = cm_mop_vreg(dst, true, false, sz);
            m->operands[1] = mem;
            return;
        }
        case CM_OP_STORE: {
            const cm_value *sv = in->operands[0];
            // Aggregate store: either reconstruct an incoming struct PARAMETER
            // from its SysV argument registers (the param-prologue copy of a
            // CM_VAL_ARG), or a general struct-to-struct copy (rvalue == address).
            if (ty_is_aggregate(sv->type)) {
                const cm_value *dstp = in->operands[1];
                cm_vreg dst = addr_of(c, b, dstp);
                uint64_t osz = agg_size(c->t, sv->type);
                if (sv->kind == CM_VAL_ARG && sv->u.arg.index < c->nparm) {
                    uint32_t pi = sv->u.arg.index;
                    if (c->parm_byref[pi]) {
                        // MEMORY-class: arg arrived as a byval copy on the caller
                        // stack at [rbp + parm_stkoff]. Copy it into the dest.
                        cm_vreg srcb = cm_mir_new_vreg(c->mf, CLS_GR);
                        cm_mir_inst *lea = cm_mir_emit(c->mf, b, X86_LEA, 2);
                        lea->operands[0] = cm_mop_vreg(srcb, true, false, 8);
                        cm_mem sm = { .base = X64_RBP, .base_is_preg = true,
                                      .index = CM_VREG_NONE, .disp = c->parm_stkoff[pi],
                                      .scale = 1 };
                        lea->operands[1] = (cm_mop){ .kind = CM_MOP_MEM, .is_use = true,
                                                     .size = 8, .u.mem = sm };
                        block_copy(c, b, dst, 0, srcb, 0, osz);
                    } else {
                        // In-register aggregate param: its bytes were spilled to a
                        // dedicated entry frame slot (parm_aggslot) because the arg
                        // registers are caller-saved and die at the first call.
                        // Copy from that slot — NOT from the (possibly clobbered)
                        // arg registers — into the destination object.
                        cm_vreg srcb = cm_mir_new_vreg(c->mf, CLS_GR);
                        cm_mir_inst *lea = cm_mir_emit(c->mf, b, X86_LEA, 2);
                        lea->operands[0] = cm_mop_vreg(srcb, true, false, 8);
                        cm_mop fm = { .kind = CM_MOP_FRAME, .is_use = true, .size = 8 };
                        fm.u.frame_slot = (uint32_t)c->parm_aggslot[pi];
                        lea->operands[1] = fm;
                        block_copy(c, b, dst, 0, srcb, 0, osz);
                    }
                } else {
                    cm_vreg srcb = addr_of(c, b, sv);
                    block_copy(c, b, dst, 0, srcb, 0, osz);
                }
                return;
            }
            uint8_t sz = ty_size(c->t, in->operands[0]->type);
            cm_vreg src = materialize(c, b, in->operands[0]);
            cm_mop mem = ptr_mem(c, b, in->operands[1], sz);
            bool fp = ty_is_fp(in->operands[0]->type);
            cm_mir_inst *m = cm_mir_emit(c->mf, b, fp ? X86_MOVF_STORE : X86_MOV, 2);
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
                // Pin the count into RCX: mark RCX clobbered so regalloc keeps any
                // other value live across the shift OUT of RCX (else the move here
                // would silently overwrite it).
                mc->implicit_defs = (1ull<<X64_RCX);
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
            // SETCC writes ONLY the low byte of `dst`; bits 8-63 keep whatever
            // junk the register/spill-slot held. If this i1 result is later
            // spilled (stored as a qword) and reloaded/compared at a wider width
            // — e.g. a `bool` promoted to int for `!x`, or a 32-bit `cmp $0` —
            // the stale high bits make a false value read as true (a real
            // miscompile). Zero-extend the byte up to 32 bits (clearing 32-63)
            // so the result is a clean 0/1 at every later width.
            cm_mir_inst *zx = cm_mir_emit(c->mf, b, X86_MOVZX, 2);
            zx->operands[0] = cm_mop_vreg(dst, true, false, 4);
            zx->operands[1] = cm_mop_vreg(dst, false, true, 1);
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
        case CM_OP_FADD: case CM_OP_FSUB: case CM_OP_FMUL: case CM_OP_FDIV: {
            uint8_t sz = ty_size(c->t, in->result->type);
            cm_vreg lhs = materialize(c, b, in->operands[0]);
            cm_vreg rhs = materialize(c, b, in->operands[1]);
            cm_vreg dst = vreg_of(c, in->result);   // XMM class via cls_of
            emit_mov(c, b, dst, lhs, sz);           // movaps dst, lhs
            cm_x86_op fop = in->op == CM_OP_FADD ? X86_FADD
                          : in->op == CM_OP_FSUB ? X86_FSUB
                          : in->op == CM_OP_FMUL ? X86_FMUL : X86_FDIV;
            cm_mir_inst *op = cm_mir_emit(c->mf, b, fop, 2);
            op->operands[0] = cm_mop_vreg(dst, true, true, sz);
            op->operands[1] = cm_mop_vreg(rhs, false, true, sz);
            return;
        }
        case CM_OP_FNEG: {
            // Flip the sign bit with xorps/xorpd against a mask (1<<31 / 1<<63).
            uint8_t sz = ty_size(c->t, in->result->type);
            cm_vreg src = materialize(c, b, in->operands[0]);
            cm_vreg dst = vreg_of(c, in->result);
            uint64_t mask = sz == 4 ? 0x80000000ull : 0x8000000000000000ull;
            cm_vreg g = cm_mir_new_vreg(c->mf, CLS_GR);
            cm_mir_inst *mi = cm_mir_emit(c->mf, b, sz == 4 ? X86_MOV : X86_MOVABS, 2);
            mi->operands[0] = cm_mop_vreg(g, true, false, sz == 4 ? 4 : 8);
            mi->operands[1] = cm_mop_imm((int64_t)mask);
            cm_vreg mr = cm_mir_new_vreg(c->mf, CLS_XMM);
            cm_mir_inst *tx = cm_mir_emit(c->mf, b, X86_MOVQ_TO_XMM, 2);
            tx->operands[0] = cm_mop_vreg(mr, true, false, sz);
            tx->operands[1] = cm_mop_vreg(g, false, true, sz);
            emit_mov(c, b, dst, src, sz);
            cm_mir_inst *xr = cm_mir_emit(c->mf, b, X86_FXOR, 2);
            xr->operands[0] = cm_mop_vreg(dst, true, true, sz);
            xr->operands[1] = cm_mop_vreg(mr, false, true, sz);
            return;
        }
        case CM_OP_FCMP: {
            // ucomiss/ucomisd sets EFLAGS like an unsigned compare; map the
            // ordered/unordered predicate to a setcc. Handle the common ordered
            // predicates the front end emits (==,!=,<,<=,>,>=) plus ord/uno.
            uint8_t sz = ty_size(c->t, in->operands[0]->type);
            cm_vreg lhs = materialize(c, b, in->operands[0]);
            cm_vreg rhs = materialize(c, b, in->operands[1]);
            cm_vreg dst = vreg_of(c, in->result);
            cm_fcmp_pred p = in->x.fcmp.pred;
            // For >, >=, swap operands and use the </<= form so the simple
            // unsigned-style setcc covers it (ucomi sets CF/ZF for above/below).
            cm_vreg a = lhs, bb2 = rhs; cm_x86_cc cc2; bool swap = false;
            switch (p) {
                case CM_FCMP_OEQ: case CM_FCMP_UEQ: cc2 = X86_CC_E;  break;
                case CM_FCMP_ONE: case CM_FCMP_UNE: cc2 = X86_CC_NE; break;
                case CM_FCMP_OLT: case CM_FCMP_ULT: cc2 = X86_CC_A;  swap = true; break;
                case CM_FCMP_OLE: case CM_FCMP_ULE: cc2 = X86_CC_AE; swap = true; break;
                case CM_FCMP_OGT: case CM_FCMP_UGT: cc2 = X86_CC_A;  break;
                case CM_FCMP_OGE: case CM_FCMP_UGE: cc2 = X86_CC_AE; break;
                default: cc2 = X86_CC_NE; break;   // ord/uno/true/false: approx
            }
            if (swap) { cm_vreg tmp = a; a = bb2; bb2 = tmp; }
            cm_mir_inst *uc = cm_mir_emit(c->mf, b, X86_UCOMI, 2);
            uc->operands[0] = cm_mop_vreg(a, false, true, sz);
            uc->operands[1] = cm_mop_vreg(bb2, false, true, sz);
            cm_mir_inst *sc = cm_mir_emit(c->mf, b, X86_SETCC, 2);
            sc->operands[0] = cm_mop_vreg(dst, true, false, 1);
            sc->operands[1] = cm_mop_imm((int64_t)cc2);
            // Zero-extend the 1-byte SETCC result to a clean 32-bit 0/1 (see the
            // ICMP case): a later wider spill/reload/compare must not see junk
            // in bits 8-63.
            cm_mir_inst *zx = cm_mir_emit(c->mf, b, X86_MOVZX, 2);
            zx->operands[0] = cm_mop_vreg(dst, true, false, 4);
            zx->operands[1] = cm_mop_vreg(dst, false, true, 1);
            return;
        }
        case CM_OP_SITOFP: case CM_OP_UITOFP: {
            uint8_t dsz = ty_size(c->t, in->result->type);     // fp size
            uint8_t ssz = ty_size(c->t, in->operands[0]->type);
            cm_vreg src = materialize(c, b, in->operands[0]);
            cm_vreg dst = vreg_of(c, in->result);
            // cvtsi2ss/sd uses 32- or 64-bit source. UITOFP from <64 bits is the
            // same as SITOFP after zero-extension (value fits); widen to 8 bytes
            // for the unsigned 32-bit case to keep the high bits clear.
            cm_vreg s = src; uint8_t opsz = ssz < 4 ? 4 : ssz;
            if (in->op == CM_OP_UITOFP && ssz <= 4) {
                s = cm_mir_new_vreg(c->mf, CLS_GR);
                cm_mir_inst *zx = cm_mir_emit(c->mf, b, X86_MOVZX, 2);
                zx->operands[0] = cm_mop_vreg(s, true, false, 8);
                zx->operands[1] = cm_mop_vreg(src, false, true, ssz < 4 ? ssz : 4);
                opsz = 8;
            } else if (ssz < 4) {
                s = cm_mir_new_vreg(c->mf, CLS_GR);
                cm_mir_inst *sx = cm_mir_emit(c->mf, b, X86_MOVSX, 2);
                sx->operands[0] = cm_mop_vreg(s, true, false, 4);
                sx->operands[1] = cm_mop_vreg(src, false, true, ssz);
                opsz = 4;
            }
            cm_mir_inst *cv = cm_mir_emit(c->mf, b, X86_CVTSI2F, 2);
            cv->operands[0] = cm_mop_vreg(dst, true, false, dsz);
            cv->operands[1] = cm_mop_vreg(s, false, true, opsz);
            return;
        }
        case CM_OP_FPTOSI: case CM_OP_FPTOUI: {
            uint8_t dsz = ty_size(c->t, in->result->type);
            uint8_t ssz = ty_size(c->t, in->operands[0]->type);   // fp size
            cm_vreg src = materialize(c, b, in->operands[0]);
            cm_vreg dst = vreg_of(c, in->result);
            // cvttss/sd2si truncates toward zero. Use a 64-bit dest GPR so the
            // unsigned-32 case captures the full value, then the result reg is
            // already correct for the (<=32-bit) integer use.
            uint8_t dgr = dsz <= 4 ? 4 : 8;
            cm_mir_inst *cv = cm_mir_emit(c->mf, b, X86_CVTTF2SI, 2);
            cv->operands[0] = cm_mop_vreg(dst, true, false, dgr);
            cv->operands[1] = cm_mop_vreg(src, false, true, ssz);
            return;
        }
        case CM_OP_FPEXT: case CM_OP_FPTRUNC: {
            uint8_t dsz = ty_size(c->t, in->result->type);
            uint8_t ssz = ty_size(c->t, in->operands[0]->type);
            cm_vreg src = materialize(c, b, in->operands[0]);
            cm_vreg dst = vreg_of(c, in->result);
            cm_mir_inst *cv = cm_mir_emit(c->mf, b, X86_CVTF2F, 2);
            cv->operands[0] = cm_mop_vreg(dst, true, false, dsz);
            cv->operands[1] = cm_mop_vreg(src, false, true, ssz);
            return;
        }
        case CM_OP_CALL: {
            isel_ctx *cc = c;
            const cm_value *callee = in->operands[0];
            uint32_t nargs = in->num_operands - 1;
            const uint8_t *iargs = cc->t->cc.int_arg_regs;
            const cm_type *fnty = in->x.call.fnty;
            uint32_t nint = 0, nsse = 0;
            const cm_type *ret = fnty ? fnty->u.fn.ret : nullptr;

            // sret: a large (>16B) aggregate return uses a hidden pointer in rdi
            // (the caller's destination object); rax returns it. Consume the
            // first integer arg reg for it.
            const cm_value *sret = in->x.call.sret;
            bool ret_byref = false;
            if (sret && ret && ty_is_aggregate(ret)) {
                cm_arg_class rc; cc->t->classify_return(cc->t, ret, &rc);
                ret_byref = rc.by_ref;
                if (ret_byref) {
                    cm_vreg d = addr_of(cc, b, sret);
                    cm_mir_inst *mv = cm_mir_emit(cc->mf, b, X86_MOV, 2);
                    mv->is_move = true;
                    mv->operands[0] = cm_mop_preg(iargs[nint++], true, false, 8);
                    mv->operands[1] = cm_mop_vreg(d, false, true, 8);
                }
            }

            // Aggregate ARGUMENTS arrive as pointer-typed values (the "aggregate
            // rvalue == address" invariant): the formal type (from fnty) decides
            // by-value handling, NOT av->type (which is a pointer). A variadic
            // tail arg (i >= nparams) is by value of its own type.
            uint32_t nformal = fnty ? fnty->u.fn.nparams : 0;
            // First pass over args to size the outgoing MEMORY (byval) stack area.
            // SysV all-or-nothing: an INTEGER/SSE-class aggregate is passed in
            // registers ONLY if ALL of its eightbytes fit in the remaining int/sse
            // arg registers; otherwise the WHOLE aggregate is passed in memory on
            // the stack (it does NOT split reg+stack). We simulate the register
            // cursor in argument order so the sizing here matches the emit pass
            // exactly. (Scalar args also consume registers, advancing the cursor.)
            uint32_t n_int_max = (uint32_t)cc->t->cc.n_int_arg;
            uint32_t n_sse_max = (uint32_t)cc->t->cc.n_sse_arg;
            uint32_t sim_int = (uint32_t)nint;   // sret may already have taken one
            uint32_t sim_sse = 0;
            uint32_t stk = 0;
            for (uint32_t i = 0; i < nargs; i++) {
                const cm_value *av = in->operands[1 + i];
                const cm_type *ft = (i < nformal) ? fnty->u.fn.params[i] : av->type;
                if (ft && ty_is_aggregate(ft)) {
                    cm_arg_class ac; cc->t->classify_arg(cc->t, ft, &ac);
                    if (ac.by_ref) {
                        stk += (uint32_t)((agg_size(cc->t, ft) + 7u) & ~7u);
                        continue;
                    }
                    uint32_t need_int = 0, need_sse = 0;
                    for (uint8_t p = 0; p < ac.n_parts; p++)
                        if (ac.loc[p] == CM_ARG_SSE) need_sse++; else need_int++;
                    if (sim_int + need_int <= n_int_max &&
                        sim_sse + need_sse <= n_sse_max) {
                        sim_int += need_int; sim_sse += need_sse;
                    } else {
                        stk += (uint32_t)((agg_size(cc->t, ft) + 7u) & ~7u);
                    }
                } else if (av->type && ty_is_fp(av->type)) {
                    if (sim_sse < n_sse_max) sim_sse++;
                    else stk += 8u;     // overflow scalar FP -> 8-byte stack slot
                } else {
                    if (sim_int < n_int_max) sim_int++;
                    else stk += 8u;     // overflow scalar INT -> 8-byte stack slot
                }
            }
            if (stk > cc->mf->outgoing_args) cc->mf->outgoing_args = stk;
            uint32_t stkoff = 0;

            // Deferred scalar-arg move bookkeeping (see the second loop below).
            cm_vreg *scalar_src  = CM_ARENA_NEW_N(cc->arena, cm_vreg, nargs ? nargs : 1);
            uint8_t *scalar_sz   = CM_ARENA_NEW_N(cc->arena, uint8_t, nargs ? nargs : 1);
            uint8_t *scalar_preg = CM_ARENA_NEW_N(cc->arena, uint8_t, nargs ? nargs : 1);
            bool    *scalar_fp   = CM_ARENA_NEW_N(cc->arena, bool,    nargs ? nargs : 1);
            uint32_t nscalar = 0;

            // Deferred in-register AGGREGATE eightbyte-load bookkeeping. Like the
            // scalar moves, the loads into argument pregs (rcx, r8, xmmN, ...)
            // MUST be emitted AFTER the arg-clobber barrier below: the barrier's
            // implicit_defs covers every argument preg, so loading an eightbyte
            // into an arg preg BEFORE the barrier would have that value killed by
            // the barrier (the allocator treats the preg as redefined there),
            // silently dropping the argument. We capture the source ADDRESS vreg
            // in this first loop (so its live range spans the barrier and the
            // allocator keeps it off the arg pregs) and replay the actual
            // preg-targeted loads after the barrier. Upper bound: at most one
            // eightbyte per integer/SSE arg reg.
            uint32_t max_eb = (uint32_t)(cc->t->cc.n_int_arg + cc->t->cc.n_sse_arg) + 1u;
            cm_vreg *agg_base = CM_ARENA_NEW_N(cc->arena, cm_vreg, max_eb);
            int32_t *agg_off  = CM_ARENA_NEW_N(cc->arena, int32_t, max_eb);
            uint8_t *agg_preg = CM_ARENA_NEW_N(cc->arena, uint8_t, max_eb);
            uint8_t *agg_step = CM_ARENA_NEW_N(cc->arena, uint8_t, max_eb);
            bool    *agg_sse  = CM_ARENA_NEW_N(cc->arena, bool,    max_eb);
            uint32_t nagg = 0;

            for (uint32_t i = 0; i < nargs; i++) {
                const cm_value *av = in->operands[1 + i];
                const cm_type *ft = (i < nformal) ? fnty->u.fn.params[i] : av->type;
                if (ft && ty_is_aggregate(ft)) {
                    cm_arg_class ac; cc->t->classify_arg(cc->t, ft, &ac);
                    cm_vreg srcb = addr_of(cc, b, av);   // av is &object
                    uint64_t osz = agg_size(cc->t, ft);
                    // SysV all-or-nothing: an INTEGER/SSE aggregate that does not
                    // fit entirely in the remaining int/sse arg registers is passed
                    // wholly in memory (NOT split). Decide here exactly as the
                    // sizing pass did.
                    bool to_stack = ac.by_ref;
                    if (!ac.by_ref) {
                        uint32_t need_int = 0, need_sse = 0;
                        for (uint8_t p = 0; p < ac.n_parts; p++)
                            if (ac.loc[p] == CM_ARG_SSE) need_sse++; else need_int++;
                        if (nint + need_int > (uint32_t)cc->t->cc.n_int_arg ||
                            nsse + need_sse > (uint32_t)cc->t->cc.n_sse_arg)
                            to_stack = true;
                    }
                    if (to_stack) {
                        // MEMORY-class: copy the object onto the outgoing stack
                        // area at [%rsp + stkoff]; the callee reads it there.
                        cm_vreg rspv = cm_mir_new_vreg(cc->mf, CLS_GR);
                        cm_mir_inst *mv = cm_mir_emit(cc->mf, b, X86_MOV, 2);
                        mv->is_move = true;
                        mv->operands[0] = cm_mop_vreg(rspv, true, false, 8);
                        mv->operands[1] = cm_mop_preg(X64_RSP, false, true, 8);
                        block_copy(cc, b, rspv, (int32_t)stkoff, srcb, 0, osz);
                        stkoff += (uint32_t)((osz + 7u) & ~7u);
                    } else {
                        uint8_t nparts = (uint8_t)((osz + 7) / 8); if (!nparts) nparts = 1;
                        for (uint8_t p = 0; p < nparts; p++) {
                            uint64_t rem = osz - (uint64_t)p * 8u;
                            uint8_t step = rem >= 8 ? 8 : (uint8_t)rem;
                            // Record (don't emit yet): the actual load into the
                            // arg preg is deferred past the clobber barrier. srcb
                            // is defined here so its live range spans the barrier.
                            agg_base[nagg] = srcb;
                            agg_off[nagg]  = (int32_t)(p * 8);
                            if (ac.loc[p] == CM_ARG_SSE) {
                                agg_sse[nagg]  = true;
                                agg_preg[nagg] = (uint8_t)(X64_XMM0 + (nsse++));
                                agg_step[nagg] = 8;
                            } else {
                                agg_sse[nagg]  = false;
                                agg_preg[nagg] = iargs[nint++];
                                agg_step[nagg] = step;
                            }
                            nagg++;
                        }
                    }
                } else if (ty_is_fp(av->type)) {
                    uint8_t sz = ty_size(cc->t, av->type);
                    if (nsse >= (uint32_t)cc->t->cc.n_sse_arg) {
                        // Overflow scalar FP: store onto the outgoing stack area
                        // at [%rsp + stkoff]. Memory store, so no clobber-barrier
                        // interaction (it does not write an arg preg).
                        cm_vreg sv = materialize(cc, b, av);
                        cm_vreg rspv = cm_mir_new_vreg(cc->mf, CLS_GR);
                        cm_mir_inst *mv = cm_mir_emit(cc->mf, b, X86_MOV, 2);
                        mv->is_move = true;
                        mv->operands[0] = cm_mop_vreg(rspv, true, false, 8);
                        mv->operands[1] = cm_mop_preg(X64_RSP, false, true, 8);
                        cm_mir_inst *st = cm_mir_emit(cc->mf, b, X86_MOVF_STORE, 2);
                        cm_mop d = mem_base_disp(rspv, (int32_t)stkoff, sz);
                        d.is_def = true; d.is_use = false;
                        st->operands[0] = d;
                        st->operands[1] = cm_mop_vreg(sv, false, true, sz);
                        stkoff += 8u;
                    } else {
                        // Scalar FP argument: record source vreg + target xmm; the
                        // actual preg move is deferred (see below) so that a later
                        // argument's constant materialization cannot be allocated
                        // to an arg xmm already loaded (regalloc only sees vregs,
                        // not the arg pregs, so eager moves clobber).
                        scalar_src[nscalar]  = materialize(cc, b, av);
                        scalar_sz[nscalar]   = sz;
                        scalar_preg[nscalar] = X64_XMM0 + nsse;
                        scalar_fp[nscalar]   = true;
                        nscalar++; nsse++;
                    }
                } else {
                    uint8_t sz = ty_size(cc->t, av->type);
                    if (nint >= (uint32_t)cc->t->cc.n_int_arg) {
                        // Overflow scalar INT: store onto the outgoing stack area
                        // at [%rsp + stkoff]. A SysV stack arg occupies a full
                        // eightbyte; we store the natural width (zero/garbage in
                        // the upper bytes is irrelevant — the callee reads sz).
                        cm_vreg sv = materialize(cc, b, av);
                        cm_vreg rspv = cm_mir_new_vreg(cc->mf, CLS_GR);
                        cm_mir_inst *mv = cm_mir_emit(cc->mf, b, X86_MOV, 2);
                        mv->is_move = true;
                        mv->operands[0] = cm_mop_vreg(rspv, true, false, 8);
                        mv->operands[1] = cm_mop_preg(X64_RSP, false, true, 8);
                        cm_mir_inst *st = cm_mir_emit(cc->mf, b, X86_MOV, 2);
                        uint8_t ssz = sz < 4 ? 4 : sz;
                        cm_mop d = mem_base_disp(rspv, (int32_t)stkoff, ssz);
                        d.is_def = true; d.is_use = false;
                        st->operands[0] = d;
                        st->operands[1] = cm_mop_vreg(sv, false, true, ssz);
                        stkoff += 8u;
                    } else {
                        scalar_src[nscalar]  = materialize(cc, b, av);
                        scalar_sz[nscalar]   = sz < 4 ? 4 : sz;
                        scalar_preg[nscalar] = iargs[nint];
                        scalar_fp[nscalar]   = false;
                        nscalar++; nint++;
                    }
                }
            }
            // Deferred pass: every scalar source is now materialized into a
            // distinct vreg. Copy each into its argument register.
            //
            // SOUNDNESS (arg-reg clobber): the moves below write the argument
            // pregs (rdi,rsi,... / xmm0,...) SEQUENTIALLY. If the register
            // allocator had placed any source vreg INTO an argument preg, an
            // earlier move would clobber that source before a later move reads
            // it — a real parallel-move hazard that bites calls of >=4 integer
            // args (e.g. a 6-arg mmap, where rsi/rdx were overwritten before
            // they fed rdx/rcx, corrupting the 5th/6th args). Merely
            // materializing into distinct vregs does NOT prevent the allocator
            // from assigning those vregs to arg pregs. We fix it the same way
            // the backend models any fixed-register clobber: a barrier whose
            // implicit_defs covers every argument preg. The source vregs are
            // defined above (before the barrier) and used in the moves below
            // (after it), so their live ranges SPAN the barrier and the
            // allocator (cm_regalloc.c §forbidden) keeps them off the arg regs.
            // With no source in an arg preg, the sequential writes are safe.
            if (nscalar > 0 || nagg > 0) {
                uint64_t argmask = 0;
                const cm_target_desc *tt = cc->t;
                for (size_t r = 0; r < tt->cc.n_int_arg; r++)
                    argmask |= (1ull << tt->cc.int_arg_regs[r]);
                for (size_t r = 0; r < tt->cc.n_sse_arg; r++)
                    argmask |= (1ull << tt->cc.sse_arg_regs[r]);
                cm_mir_inst *pin = cm_mir_emit(cc->mf, b, X86_NOP, 0);
                pin->implicit_defs = argmask;
            }
            // Deferred aggregate eightbyte loads (after the barrier): load each
            // in-register aggregate eightbyte from [base + off] into its arg preg.
            for (uint32_t k = 0; k < nagg; k++) {
                if (agg_sse[k])
                    ld_xmm_mem(cc, b, agg_preg[k], agg_base[k], agg_off[k]);
                else
                    ld_int_mem(cc, b, agg_preg[k], agg_base[k], agg_off[k], agg_step[k]);
            }
            for (uint32_t k = 0; k < nscalar; k++) {
                cm_mir_inst *mv = cm_mir_emit(cc->mf, b,
                    scalar_fp[k] ? X86_MOVF_RR : X86_MOV, 2);
                mv->is_move = true;
                mv->operands[0] = cm_mop_preg(scalar_preg[k], true, false, scalar_sz[k]);
                mv->operands[1] = cm_mop_vreg(scalar_src[k], false, true, scalar_sz[k]);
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
            // Aggregate return: write the small (in-reg) result into [sret].
            if (sret && ret && ty_is_aggregate(ret)) {
                if (!ret_byref) {
                    cm_arg_class rc; cc->t->classify_return(cc->t, ret, &rc);
                    uint64_t osz = agg_size(cc->t, ret);
                    // CAPTURE the INTEGER return regs (rax/rdx) into fresh vregs
                    // FIRST: computing the dest address uses GR registers and the
                    // allocator may pick rax/rdx, which would clobber the result
                    // before we store it. SSE parts stay in xmm (untouched by GR
                    // address math), so store those directly.
                    static const uint8_t IRET[2] = { X64_RAX, X64_RDX };
                    cm_vreg cap[2] = { CM_VREG_NONE, CM_VREG_NONE };
                    uint8_t ni0 = 0;
                    for (uint8_t p = 0; p < rc.n_parts; p++) {
                        if (rc.loc[p] == CM_ARG_SSE) continue;
                        cm_vreg v = cm_mir_new_vreg(cc->mf, CLS_GR);
                        cm_mir_inst *mv = cm_mir_emit(cc->mf, b, X86_MOV, 2);
                        mv->is_move = true;
                        mv->operands[0] = cm_mop_vreg(v, true, false, 8);
                        mv->operands[1] = cm_mop_preg(IRET[ni0++], false, true, 8);
                        cap[p] = v;
                    }
                    cm_vreg dst = addr_of(cc, b, sret);
                    uint8_t ns = 0;
                    for (uint8_t p = 0; p < rc.n_parts; p++) {
                        uint64_t rem = osz - (uint64_t)p * 8u;
                        uint8_t step = rem >= 8 ? 8 : (uint8_t)rem;
                        if (rc.loc[p] == CM_ARG_SSE) {
                            st_xmm_mem(cc, b, X64_XMM0 + (ns++), dst, (int32_t)(p * 8));
                        } else {
                            cm_mir_inst *m = cm_mir_emit(cc->mf, b, X86_MOV, 2);
                            cm_mop d = mem_base_disp(dst, (int32_t)(p * 8), step);
                            d.is_def = true; d.is_use = false;
                            m->operands[0] = d;
                            m->operands[1] = cm_mop_vreg(cap[p], false, true, step);
                        }
                    }
                }
                // by_ref: callee wrote [rdi]; nothing to copy.
            } else if (in->result) {
                cm_vreg dst = vreg_of(cc, in->result);
                uint8_t sz = ty_size(cc->t, in->result->type);
                if (ty_is_fp(in->result->type)) {
                    cm_mir_inst *mv = cm_mir_emit(cc->mf, b, X86_MOVF_RR, 2);
                    mv->is_move = true;
                    mv->operands[0] = cm_mop_vreg(dst, true, false, sz);
                    mv->operands[1] = cm_mop_preg(X64_XMM0, false, true, sz);
                } else {
                    cm_mir_inst *mv = cm_mir_emit(cc->mf, b, X86_MOV, 2);
                    mv->is_move = true;
                    mv->operands[0] = cm_mop_vreg(dst, true, false, sz);
                    mv->operands[1] = cm_mop_preg(X64_RAX, false, true, sz);
                }
            }
            return;
        }
        case CM_OP_RET: {
            const cm_type *frt = c->fn->type->u.fn.ret;
            if (in->num_operands == 1) {
                if (ty_is_aggregate(frt)) {
                    // The return value arrives as a POINTER (aggregate rvalue ==
                    // address); frt is the real aggregate type to classify.
                    cm_arg_class rc; c->t->classify_return(c->t, frt, &rc);
                    cm_vreg srcb = addr_of(c, b, in->operands[0]);
                    uint64_t osz = agg_size(c->t, frt);
                    if (rc.by_ref) {
                        // Large: copy into [sret] (the rdi pointer saved at entry);
                        // rax must return that pointer.
                        cm_vreg dstb = cm_mir_new_vreg(c->mf, CLS_GR);
                        cm_mir_inst *ld = cm_mir_emit(c->mf, b, X86_MOV, 2);
                        ld->operands[0] = cm_mop_vreg(dstb, true, false, 8);
                        cm_mop fm = { .kind = CM_MOP_FRAME, .is_use = true, .size = 8 };
                        fm.u.frame_slot = (uint32_t)c->sret_slot;
                        ld->operands[1] = fm;
                        block_copy(c, b, dstb, 0, srcb, 0, osz);
                        cm_mir_inst *rx = cm_mir_emit(c->mf, b, X86_MOV, 2);
                        rx->operands[0] = cm_mop_preg(X64_RAX, true, false, 8);
                        cm_mop fm2 = { .kind = CM_MOP_FRAME, .is_use = true, .size = 8 };
                        fm2.u.frame_slot = (uint32_t)c->sret_slot;
                        rx->operands[1] = fm2;
                    } else {
                        // Small: place eightbytes in rax:rdx / xmm0:xmm1 per class.
                        // INTEGER parts go via fresh vregs first so loading them
                        // cannot clobber `srcb` (which the allocator may have put
                        // in rax/rdx) before every load has read it.
                        static const uint8_t IRET[2] = { X64_RAX, X64_RDX };
                        cm_vreg cap[2] = { CM_VREG_NONE, CM_VREG_NONE };
                        uint8_t step0[2] = { 8, 8 };
                        uint8_t ns = 0;
                        for (uint8_t p = 0; p < rc.n_parts; p++) {
                            uint64_t rem = osz - (uint64_t)p * 8u;
                            uint8_t step = rem >= 8 ? 8 : (uint8_t)rem; step0[p] = step;
                            if (rc.loc[p] == CM_ARG_SSE) {
                                ld_xmm_mem(c, b, X64_XMM0 + (ns++), srcb, (int32_t)(p * 8));
                            } else {
                                cm_vreg v = cm_mir_new_vreg(c->mf, CLS_GR);
                                cm_mir_inst *m = cm_mir_emit(c->mf, b, X86_MOV, 2);
                                m->operands[0] = cm_mop_vreg(v, true, false, step < 4 ? 4 : step);
                                m->operands[1] = mem_base_disp(srcb, (int32_t)(p * 8), step);
                                cap[p] = v;
                            }
                        }
                        uint8_t ni = 0;
                        for (uint8_t p = 0; p < rc.n_parts; p++) {
                            if (rc.loc[p] == CM_ARG_SSE) continue;
                            cm_mir_inst *mv = cm_mir_emit(c->mf, b, X86_MOV, 2);
                            mv->operands[0] = cm_mop_preg(IRET[ni++], true, false, step0[p] < 4 ? 4 : step0[p]);
                            mv->operands[1] = cm_mop_vreg(cap[p], false, true, step0[p] < 4 ? 4 : step0[p]);
                        }
                    }
                } else if (ty_is_fp(frt)) {
                    uint8_t sz = ty_size(c->t, in->operands[0]->type);
                    cm_vreg src = materialize(c, b, in->operands[0]);
                    cm_mir_inst *mv = cm_mir_emit(c->mf, b, X86_MOVF_RR, 2);
                    mv->operands[0] = cm_mop_preg(X64_XMM0, true, false, sz);
                    mv->operands[1] = cm_mop_vreg(src, false, true, sz);
                } else {
                    uint8_t sz = ty_size(c->t, in->operands[0]->type);
                    cm_vreg src = materialize(c, b, in->operands[0]);
                    cm_mir_inst *mv = cm_mir_emit(c->mf, b, X86_MOV, 2);
                    mv->is_move = true;   // reg<-reg copy hint (enables peephole
                                          // self-move elimination when src==rax)
                    mv->operands[0] = cm_mop_preg(X64_RAX, true, false, sz);
                    mv->operands[1] = cm_mop_vreg(src, false, true, sz);
                }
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
        case CM_OP_INLINE_ASM: {
            isel_x86_inline_asm(c, b, in);
            return;
        }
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
                uint32_t al = in->x.alloca_.align ? in->x.alloca_.align
                                                  : (oal ? oal : 8);
                // Honor alloca_.count: the slot holds `count` elements, not one.
                // A CONSTANT count (e.g. alloca(64) -> i8 x 64) becomes a larger
                // static frame slot of `padded_elt_size * count` bytes. A DYNAMIC
                // (runtime) count would need a true variable stack allocation
                // (sub rsp at runtime + realignment); that is not yet implemented,
                // so hard-error rather than silently under-allocate (a stack smash).
                const cm_value *cnt = in->x.alloca_.count;
                if (cnt) {
                    uint64_t k;
                    if (!alloca_count_const(cnt, &k)) {
                        isel_errf(&c, "dynamic alloca/VLA (runtime element count)");
                        c.val2slot[in->result->id] =
                            (int32_t)cm_mir_new_slot(mf, 8, al);
                        continue;
                    }
                    if (k == 0) k = 1;            // never reserve a zero-size slot
                    // Per-element stride padded up to the element alignment so
                    // element[i] lands at the correct boundary.
                    uint64_t am = al ? (uint64_t)al - 1u : 0u;
                    uint64_t pad = (osz + am) & ~am;
                    if (pad == 0) pad = osz ? osz : 1;
                    // Overflow-guarded total; cap at a sane static frame size.
                    if (k > (0x7fffffffull / pad)) {
                        isel_errf(&c, "alloca too large for static frame");
                        c.val2slot[in->result->id] =
                            (int32_t)cm_mir_new_slot(mf, 8, al);
                        continue;
                    }
                    osz = pad * k;
                }
                if (osz < 8) osz = 8;
                c.val2slot[in->result->id] = (int32_t)cm_mir_new_slot(mf, (uint32_t)osz, al);
            }
        }
    }

    // -g: resolve the CMIR debug side table (name/alloca/is_param) into MIR debug
    // locals (name/IR type/frame slot). The frame offset is read post-PEI.
    if (fn->n_dbg_locals) {
        mf->dbg_locals = CM_ARENA_NEW_N(a, cm_mir_dbg_local, fn->n_dbg_locals);
        mf->n_dbg_locals = 0;
        for (uint32_t i = 0; i < fn->n_dbg_locals; i++) {
            const cm_dbg_local *dl = &fn->dbg_locals[i];
            if (!dl->alloca || dl->alloca->kind != CM_VAL_INST) continue;
            uint32_t vid = dl->alloca->id;
            if (vid >= c.nvals || c.val2slot[vid] < 0) continue;
            mf->dbg_locals[mf->n_dbg_locals++] = (cm_mir_dbg_local){
                .name = dl->name, .type = dl->alloca->u.inst->x.alloca_.elt,
                .slot = c.val2slot[vid], .is_param = dl->is_param };
        }
    }

    // ---- SysV incoming-argument register assignment ------------------------
    // Classify each parameter, recording which INTEGER/SSE arg regs (or stack
    // byval slot) it occupies, so the param-prologue STORE can reconstruct an
    // aggregate from its registers. Mirrors x64_classify_arg eightbyte rules.
    c.nparm = fn->nparams;
    c.parm_ireg   = CM_ARENA_NEW_N(a, uint8_t, c.nparm ? c.nparm : 1);
    c.parm_sse    = CM_ARENA_NEW_N(a, uint8_t, c.nparm ? c.nparm : 1);
    c.parm_isagg  = CM_ARENA_NEW_N(a, bool,    c.nparm ? c.nparm : 1);
    c.parm_byref  = CM_ARENA_NEW_N(a, bool,    c.nparm ? c.nparm : 1);
    c.parm_onstk  = CM_ARENA_NEW_N(a, bool,    c.nparm ? c.nparm : 1);
    c.parm_stkoff = CM_ARENA_NEW_N(a, int32_t, c.nparm ? c.nparm : 1);
    c.parm_aggslot = CM_ARENA_NEW_N(a, int32_t, c.nparm ? c.nparm : 1);
    for (uint32_t i = 0; i < c.nparm; i++) c.parm_aggslot[i] = -1;
    c.parm_loc    = CM_ARENA_NEW_N(a, cm_arg_loc, (c.nparm ? c.nparm : 1) * 2);

    const cm_type *frt = fn->type->u.fn.ret;
    uint8_t nint = 0, nsse = 0;
    // Large aggregate return consumes rdi (sret hidden pointer); save it.
    c.has_sret = false;
    if (ty_is_aggregate(frt)) {
        cm_arg_class rc; t->classify_return(t, frt, &rc);
        c.has_sret = rc.by_ref;
    }
    cm_mir_block *entry = fn->nblocks > 0 ? c.mblocks[0] : nullptr;
    if (c.has_sret && entry) {
        c.sret_slot = (int32_t)cm_mir_new_slot(mf, 8, 8);
        const uint8_t *iargs = t->cc.int_arg_regs;
        cm_mir_inst *mv = cm_mir_emit(mf, entry, X86_MOV, 2);
        cm_mop d = { .kind = CM_MOP_FRAME, .is_def = true, .size = 8 };
        d.u.frame_slot = (uint32_t)c.sret_slot;
        mv->operands[0] = d;
        mv->operands[1] = cm_mop_preg(iargs[nint++], false, true, 8);
    }

    // Incoming byval (MEMORY-class) params live above the return address; the
    // first is at [rbp+16] (saved rbp + return addr = 16 bytes).
    int32_t in_stk = 16;
    for (uint32_t i = 0; i < fn->nparams; i++) {
        const cm_value *p = fn->params[i];
        c.parm_isagg[i] = ty_is_aggregate(p->type);
        c.parm_byref[i] = false;
        c.parm_onstk[i] = false;
        c.parm_ireg[i] = nint; c.parm_sse[i] = nsse;
        c.parm_loc[i*2+0] = CM_ARG_INTEGER; c.parm_loc[i*2+1] = CM_ARG_INTEGER;
        if (c.parm_isagg[i]) {
            cm_arg_class ac; t->classify_arg(t, p->type, &ac);
            // SysV all-or-nothing (mirrors the call site): an INTEGER/SSE
            // aggregate that does not fit in the remaining int/sse arg registers
            // is passed wholly on the stack (above the return address), not split.
            bool agg_stack = ac.by_ref;
            if (!ac.by_ref) {
                uint8_t need_int = 0, need_sse = 0;
                for (uint8_t q = 0; q < ac.n_parts && q < 2; q++)
                    if (ac.loc[q] == CM_ARG_SSE) need_sse++; else need_int++;
                if (nint + need_int > (uint8_t)t->cc.n_int_arg ||
                    nsse + need_sse > (uint8_t)t->cc.n_sse_arg)
                    agg_stack = true;
            }
            if (agg_stack) {
                c.parm_byref[i] = true;
                c.parm_stkoff[i] = in_stk;
                in_stk += (int32_t)((agg_size(t, p->type) + 7u) & ~7u);
            } else {
                for (uint8_t q = 0; q < ac.n_parts && q < 2; q++) {
                    c.parm_loc[i*2+q] = ac.loc[q];
                    if (ac.loc[q] == CM_ARG_SSE) nsse++; else nint++;
                }
            }
        } else if (ty_is_fp(p->type)) {
            if (nsse >= (uint8_t)t->cc.n_sse_arg) {
                // Overflow scalar FP param: arrives on the stack above the return
                // address (8-byte slot, in parameter order).
                c.parm_onstk[i] = true;
                c.parm_stkoff[i] = in_stk;
                in_stk += 8;
            } else {
                c.parm_sse[i] = nsse;     // scalar FP param: next SSE arg reg
                nsse++;
            }
        } else {
            if (nint >= (uint8_t)t->cc.n_int_arg) {
                // Overflow scalar INT param: arrives on the stack (8-byte slot).
                c.parm_onstk[i] = true;
                c.parm_stkoff[i] = in_stk;
                in_stk += 8;
            } else {
                c.parm_ireg[i] = nint;
                nint++;   // one integer reg per scalar
            }
        }
    }

    // A DEAD scalar parameter (one referenced by no instruction operand or phi
    // edge) must NOT get an entry copy emitted: its dest vreg does not span the
    // arg-clobber barrier below, so the allocator may place that copy into an
    // argument register a LATER param still needs to read — clobbering the live
    // sibling's incoming value before its own copy runs (a confirmed -O0
    // backend miscompile: a dead int arg shifted the next int arg's source reg).
    // Eliding the dead copy removes the clobber entirely; the dead param's value
    // is by definition never used, so dropping the copy is semantics-preserving.
    // Reference model mirrors cm_dce: a value is used iff it appears in some
    // instruction `operands[]` or some phi edge value.
    bool *parm_used = nullptr;
    if (fn->nparams > 0) {
        bool *val_used = CM_ARENA_NEW_N(a, bool, c.nvals);
        memset(val_used, 0, c.nvals * sizeof *val_used);
        for (uint32_t bi = 0; bi < fn->nblocks; bi++) {
            for (cm_inst *in = fn->blocks[bi]->first; in; in = in->next) {
                for (uint32_t o = 0; o < in->num_operands; o++) {
                    const cm_value *ov = in->operands[o];
                    if (ov && ov->id < c.nvals) val_used[ov->id] = true;
                }
                if (in->op == CM_OP_PHI)
                    for (uint32_t e = 0; e < in->x.phi.nedges; e++) {
                        const cm_value *ev = in->x.phi.edges[e].value;
                        if (ev && ev->id < c.nvals) val_used[ev->id] = true;
                    }
            }
        }
        parm_used = CM_ARENA_NEW_N(a, bool, fn->nparams);
        for (uint32_t i = 0; i < fn->nparams; i++)
            parm_used[i] = fn->params[i]->id >= c.nvals ||
                           val_used[fn->params[i]->id];
    }

    // Entry: copy incoming SCALAR argument registers into their vregs. Aggregate
    // params are reconstructed by the param-prologue STORE handler from regs.
    if (entry) {
        const uint8_t *iargs = t->cc.int_arg_regs;
        for (uint32_t i = 0; i < fn->nparams; i++) {
            const cm_value *p = fn->params[i];
            if (c.parm_isagg[i]) continue;
            // Skip the copy for a dead scalar param (see note above). Aggregates
            // are handled by the spill loop below; on-stack params arrive in
            // memory and never clobber an arg register, but eliding their dead
            // copies too is harmless and keeps the rule uniform.
            if (parm_used && !parm_used[i]) continue;
            uint8_t sz = ty_size(t, p->type);
            cm_vreg dst = vreg_of(&c, p);
            if (c.parm_onstk[i]) {
                // Overflow scalar passed on the stack: load from [rbp + stkoff].
                cm_mem sm = { .base = X64_RBP, .base_is_preg = true,
                              .index = CM_VREG_NONE, .disp = c.parm_stkoff[i],
                              .scale = 1 };
                if (ty_is_fp(p->type)) {
                    cm_mir_inst *mv = cm_mir_emit(mf, entry, X86_MOVF_LOAD, 2);
                    mv->operands[0] = cm_mop_vreg(dst, true, false, sz);
                    mv->operands[1] = (cm_mop){ .kind = CM_MOP_MEM, .is_use = true,
                                                .size = sz, .u.mem = sm };
                } else {
                    uint8_t ssz = sz < 4 ? 4 : sz;
                    cm_mir_inst *mv = cm_mir_emit(mf, entry, X86_MOV, 2);
                    mv->operands[0] = cm_mop_vreg(dst, true, false, ssz);
                    mv->operands[1] = (cm_mop){ .kind = CM_MOP_MEM, .is_use = true,
                                                .size = ssz, .u.mem = sm };
                }
                continue;
            }
            if (ty_is_fp(p->type)) {
                cm_mir_inst *mv = cm_mir_emit(mf, entry, X86_MOVF_RR, 2);
                mv->is_move = true;
                mv->operands[0] = cm_mop_vreg(dst, true, false, sz);
                mv->operands[1] = cm_mop_preg(X64_XMM0 + c.parm_sse[i], false, true, sz);
                continue;
            }
            cm_mir_inst *mv = cm_mir_emit(mf, entry, X86_MOV, 2);
            mv->is_move = true;
            mv->operands[0] = cm_mop_vreg(dst, true, false, sz < 4 ? 4 : sz);
            mv->operands[1] = cm_mop_preg(iargs[c.parm_ireg[i]], false, true, sz < 4 ? 4 : sz);
        }
        // In-register AGGREGATE params: spill their eightbytes from the argument
        // registers into a dedicated frame slot AT ENTRY. The arg registers are
        // caller-saved and are destroyed by the first call the function makes; a
        // CM_VAL_ARG aggregate used after such a call (e.g. passed straight to
        // another function, like a 4-byte cm_loc handed to a hook) would then read
        // garbage. Spilling here makes the param addressable for its whole life.
        // These stores READ arg pregs, so they sit before the clobber barrier.
        for (uint32_t i = 0; i < fn->nparams; i++) {
            if (!c.parm_isagg[i] || c.parm_byref[i]) continue;  // byref already in memory
            const cm_value *p = fn->params[i];
            uint64_t osz = agg_size(t, p->type);
            // Spill each eightbyte from its arg preg DIRECTLY to a frame slot via a
            // FRAME-destination store. We must NOT compute the slot address into a
            // scratch GP vreg first: the allocator can place that vreg into the
            // very arg register that still holds the param's bytes, and the LEA
            // would clobber the value before the store reads it. A FRAME store
            // resolves to [rbp+off] in the encoder with no GP scratch.
            //
            // PEI lays slots out at DECREASING rbp offsets in allocation order, so
            // a later-allocated slot has a LOWER address. block_copy reads the
            // aggregate as [base+0], [base+8], ... (ASCENDING), so we want eightbyte
            // 0 at the LOWEST address. We therefore allocate the high parts FIRST
            // and part 0 LAST, and record part 0's slot as the aggregate base; the
            // parts are then contiguous and ascending from that base.
            uint8_t nparts = (uint8_t)((osz + 7) / 8); if (!nparts) nparts = 1;
            if (nparts > 2) nparts = 2;
            int32_t pslot[2] = { -1, -1 };
            for (int q = nparts - 1; q >= 0; q--)
                pslot[q] = (int32_t)cm_mir_new_slot(mf, 8, 8);
            c.parm_aggslot[i] = pslot[0];
            uint8_t ni = c.parm_ireg[i], ns = c.parm_sse[i];
            for (uint8_t q = 0; q < nparts; q++) {
                uint64_t rem = osz - (uint64_t)q * 8u;
                uint8_t step = rem >= 8 ? 8 : (uint8_t)rem;
                if (c.parm_loc[i*2+q] == CM_ARG_SSE) {
                    cm_mir_inst *st = cm_mir_emit(mf, entry, X86_MOVSD_STORE, 2);
                    cm_mop d = { .kind = CM_MOP_FRAME, .is_def = true, .size = 8 };
                    d.u.frame_slot = (uint32_t)pslot[q];
                    st->operands[0] = d;
                    st->operands[1] = cm_mop_preg(X64_XMM0 + (ns++), false, true, 8);
                } else {
                    uint8_t ssz = (uint8_t)(step < 4 ? 4 : step);
                    cm_mir_inst *st = cm_mir_emit(mf, entry, X86_MOV, 2);
                    cm_mop d = { .kind = CM_MOP_FRAME, .is_def = true, .size = ssz };
                    d.u.frame_slot = (uint32_t)pslot[q];
                    st->operands[0] = d;
                    st->operands[1] = cm_mop_preg(iargs[ni++], false, true, ssz);
                }
            }
        }
        // SOUNDNESS (incoming arg-reg clobber): these moves READ the argument
        // pregs (rdi/rsi/rdx/rcx/...) and write per-parameter vregs. If the
        // register allocator placed an EARLIER parameter's destination vreg into
        // an argument preg that a LATER parameter still needs to read, that later
        // read sees clobbered data — e.g. with an sret hidden pointer the params
        // shift up by one, and `p` arriving in %rcx is destroyed by the move that
        // copies the previous param into a vreg the allocator put in %rcx. Mirror
        // the call-site fix: a barrier whose implicit_defs cover every argument
        // preg, placed AFTER all the param-copy moves. Each LIVE param-dest vreg
        // is defined by the copy above and used later in the body, so its live
        // range spans the barrier and the allocator keeps it off all argument
        // registers — making the sequential reads above safe regardless of
        // parameter count or sret.
        //
        // A DEAD parameter (e.g. `int v1` with `(void)v1;`) does NOT span the
        // barrier (its vreg is defined by the copy and never used), so the
        // barrier's forbidden mask does not protect it and the allocator may hand
        // its copy an argument register that a LATER parameter's copy still needs
        // to read — clobbering the sibling's incoming value (a confirmed -O0
        // miscompile). Dead-param copies are elided at the emission site above, so
        // they cannot clobber; the barrier here protects the remaining live ones.
        if (fn->nparams > 0) {
            uint64_t argmask = 0;
            for (size_t r = 0; r < t->cc.n_int_arg; r++)
                argmask |= (1ull << t->cc.int_arg_regs[r]);
            for (size_t r = 0; r < t->cc.n_sse_arg; r++)
                argmask |= (1ull << t->cc.sse_arg_regs[r]);
            cm_mir_inst *pin = cm_mir_emit(mf, entry, X86_NOP, 0);
            pin->implicit_defs = argmask;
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
            // The materialize + moves were appended AFTER the terminator(s).
            // Detach that copy chain.
            if (!term || !term->next) continue;
            cm_mir_inst *first_copy = term->next;
            term->next = nullptr;
            pmb->last = term;
            first_copy->prev = nullptr;

            // Decide WHERE the edge pred->bb physically transfers control, and
            // place the copies there. A CONDBR/SWITCH predecessor ends in one or
            // more conditional jumps (X86_JCC, targeting bb by label) followed by
            // a final unconditional X86_JMP (the fall-through edge). Splicing the
            // copies before the LAST instruction (the JMP) is only correct when
            // bb IS that JMP's target; for a JCC (taken) edge the copies would be
            // skipped when the branch is taken, corrupting the phi. So for a JCC
            // edge we SPLIT the critical edge: redirect the JCC to a fresh block
            // holding the copies + a JMP to the original target.
            uint32_t bbmir = c.blk2mir[bb->id];
            cm_mir_inst *jcc = nullptr;
            for (cm_mir_inst *it = pmb->first; it; it = it->next) {
                if (it->op == X86_JCC && it->noperands >= 1 &&
                    it->operands[0].kind == CM_MOP_LABEL &&
                    it->operands[0].u.label == bbmir) { jcc = it; break; }
            }
            if (jcc) {
                // Edge is the conditional (taken) edge: split it. Give the new
                // block a unique local label: .L<fn>_split<index>.
                size_t nlen = strlen(fn->name);
                char *lbl = CM_ARENA_NEW_N(a, char, nlen + 32);
                size_t lp = 0; lbl[lp++]='.'; lbl[lp++]='L';
                memcpy(lbl+lp, fn->name, nlen); lp += nlen;
                const char *sfx = "_split"; for (const char *s=sfx; *s; s++) lbl[lp++]=*s;
                uint32_t sid = mf->nblocks; char tb[12]; int tn=0;
                if (sid==0) tb[tn++]='0'; else { while(sid){tb[tn++]=(char)('0'+sid%10); sid/=10;} }
                for (int k=tn-1;k>=0;k--) lbl[lp++]=tb[k];
                lbl[lp]='\0';
                cm_mir_block *split = cm_mir_block_new(mf, lbl);
                jcc->operands[0].u.label = split->index;   // JCC now -> split
                for (cm_mir_inst *it = first_copy; it; ) {
                    cm_mir_inst *nx = it->next;
                    it->prev = nullptr; it->next = nullptr;
                    if (split->last) { split->last->next = it; it->prev = split->last; }
                    else split->first = it;
                    split->last = it;
                    it = nx;
                }
                cm_mir_inst *jmp = cm_mir_inst_alloc(mf, X86_JMP, 1);
                jmp->is_terminator = true;
                jmp->operands[0] = cm_mop_label(bbmir);
                if (split->last) { split->last->next = jmp; jmp->prev = split->last; }
                else split->first = jmp;
                split->last = jmp;
                // CFG MAINTENANCE (soundness): the JCC edge pred -> bb now goes
                // pred -> split -> bb. The regalloc's liveness dataflow walks
                // succs[]; without these links the split block has NO successor
                // (so values live across the edge, e.g. a loop-carried pointer,
                // look dead inside it and the allocator reuses their registers —
                // a real miscompile: a long-lived param in %rax clobbered by a
                // constant materialized into %rax inside a loop). Record both new
                // edges. (The stale pred -> bb succ is a harmless liveness
                // over-approximation if it remains; pred may still reach bb via
                // its fall-through edge anyway.)
                cm_mir_add_succ(mf, pmb, split->index);
                cm_mir_add_succ(mf, split, bbmir);
            } else {
                // Edge is the final unconditional JMP (fall-through): inline the
                // copies before the terminator, preserving their order.
                for (cm_mir_inst *it = first_copy; it; ) {
                    cm_mir_inst *nx = it->next;
                    it->prev = nullptr; it->next = nullptr;
                    cm_mir_insert_before(pmb, term, it);
                    it = nx;
                }
            }
        }
        // Finally, the phi instructions themselves emit nothing (isel skips PHI;
        // see CM_OP_PHI case). Nothing to remove from MIR.
    }

    if (c.had_error) return nullptr;
    return mf;
}
