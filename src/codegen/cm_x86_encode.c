// cm_x86_encode.c — x86-64 machine-code encoder (docs/07 §5.2).
//
// The byte-level half of the x86-64 backend: the single source of truth for
// "what bytes does this MIR instruction become". Driven by the integrated object
// emitter (cm_compile.c) and by cmas through the shared cm_mc streamer. The text
// emitter (cm_x86_emit.c) is the *printed* mirror of this table; the asm-path
// equivalence invariant (docs/01 §4) holds because both consume the identical
// MIR and this is the only encoder.
//
// Scope: the AT&T/-S instruction subset the M4/M5 exec path emits — reg/reg and
// reg/imm ALU, mov/movabs/lea, frame (disp(%rbp)) loads/stores, rip-relative
// symbol references (R_X86_64_PC32 via the model's CM_REL_PC32), call (PLT32),
// the standard rbp prologue/epilogue, and conditional/unconditional branches
// with intra-function PC-relative fixups resolved at encode time. Unencodable
// forms return a hard status (verify-at-boundary; never a silent drop).
#include "cm_mc_encode.h"

#include <stdlib.h>
#include <string.h>

#include "cm_mir.h"
#include "cm_target.h"
#include "cm_x86.h"
#include "cm_objemit.h"
#include "cm_bytesink.h"
#include "../as/cm_asm_parse.h"

// x86 physreg ids 0..15 are defined in cm_x86.h (X64_RAX..X64_R15) and match the
// hardware register-number low 3 bits + REX.* high bit.

// ---------------------------------------------------------------------------
// A tiny code buffer that batches bytes per basic block so intra-function jumps
// can be resolved against final block offsets after a layout pass. Symbol relocs
// are recorded with the offset (relative to the function-text start) at which
// they apply; the driver re-bases them to the section offset.
// ---------------------------------------------------------------------------
typedef struct {
    uint8_t  *bytes;    // arena buffer for the whole function body
    size_t    len;
    size_t    cap;
    cm_arena *arena;
} x86_buf;

static void buf_init(x86_buf *b, cm_arena *a) {
    b->bytes = nullptr; b->len = 0; b->cap = 0; b->arena = a;
}
static void buf_reserve(x86_buf *b, size_t need) {
    if (b->len + need <= b->cap) return;
    size_t ncap = b->cap ? b->cap * 2 : 256;
    while (ncap < b->len + need) ncap *= 2;
    uint8_t *nb = cm_arena_alloc(b->arena, ncap, 16);
    if (b->len) memcpy(nb, b->bytes, b->len);
    b->bytes = nb; b->cap = ncap;
}
static void emit8(x86_buf *b, uint8_t v) { buf_reserve(b, 1); b->bytes[b->len++] = v; }
static void emit32(x86_buf *b, uint32_t v) {
    buf_reserve(b, 4);
    b->bytes[b->len++] = (uint8_t)v;
    b->bytes[b->len++] = (uint8_t)(v >> 8);
    b->bytes[b->len++] = (uint8_t)(v >> 16);
    b->bytes[b->len++] = (uint8_t)(v >> 24);
}
static void emit64(x86_buf *b, uint64_t v) { emit32(b, (uint32_t)v); emit32(b, (uint32_t)(v >> 32)); }

// REX prefix. w=64-bit operand, r=ModRM.reg high bit, x=SIB.index high, b=ModRM.rm/base high.
static void rex(x86_buf *b, bool w, uint32_t reg, uint32_t idx, uint32_t rm) {
    uint8_t v = 0x40u | (w ? 8u : 0u) | ((reg >> 3) << 2) | ((idx >> 3) << 1) | (rm >> 3);
    if (v != 0x40u || w) emit8(b, v);
}
// True if `r` is one of SPL/BPL/SIL/DIL (legacy regs 4..7): when used as an
// 8-bit register, the *presence* of any REX prefix (even empty 0x40) is what
// selects the byte form; without REX, ModRM.reg/rm 4..7 mean AH/CH/DH/BH. So
// any 8-bit access of these registers must force a REX prefix.
static bool byte_needs_rex(uint32_t r) { return r >= 4 && r <= 7; }
// REX that is forced (always emitted) when a byte-register operand requires it.
static void rex_byte(x86_buf *b, bool w, uint32_t reg, uint32_t idx, uint32_t rm,
                     bool force) {
    uint8_t v = 0x40u | (w ? 8u : 0u) | ((reg >> 3) << 2) | ((idx >> 3) << 1) | (rm >> 3);
    if (v != 0x40u || w || force) emit8(b, v);
}
static void modrm(x86_buf *b, uint8_t mod, uint32_t reg, uint32_t rm) {
    emit8(b, (uint8_t)((mod << 6) | ((reg & 7) << 3) | (rm & 7)));
}

// A pending symbol fixup recorded during encode (function-relative offset).
typedef struct {
    size_t        off;       // byte offset within the function body
    uint32_t      sym;       // cm_obj symbol index
    cm_reloc_kind kind;
    int64_t       addend;
} x86_fixup;

// Encoder state for one function.
typedef struct {
    x86_buf            buf;
    const cm_mir_func *f;
    const cm_mc_encode_env *env;
    const cm_mc_sink  *sink;
    uint32_t          *block_off;   // [nblocks] resolved offset of each block, or filled in layout
    x86_fixup         *fixups; size_t nfix; size_t fixcap;
    cm_arena          *arena;
    uint32_t           csr[16]; int ncsr;
    cm_status          status;
} x86_enc;

static void add_fixup(x86_enc *e, size_t off, uint32_t sym, cm_reloc_kind k, int64_t add) {
    if (e->nfix == e->fixcap) {
        size_t nc = e->fixcap ? e->fixcap * 2 : 8;
        x86_fixup *nf = cm_arena_alloc(e->arena, nc * sizeof *nf, alignof(x86_fixup));
        if (e->nfix) memcpy(nf, e->fixups, e->nfix * sizeof *nf);
        e->fixups = nf; e->fixcap = nc;
    }
    e->fixups[e->nfix++] = (x86_fixup){ off, sym, k, add };
}

// ---- PEI: identical frame layout to cm_x86_emit.c (one frame policy) --------
static int x86_callee_saved(const cm_mir_func *f, uint32_t *out) {
    int n = 0;
    const cm_reginfo *ri = f->target->regs;
    for (uint32_t pr = 0; pr < 16; pr++) {
        if (pr == ri->fp_reg || pr == ri->sp_reg) continue;
        if (f->used_callee_saved & (1ull << pr)) out[(unsigned)n++] = pr;
    }
    return n;
}
static void x86_pei_layout(cm_mir_func *f, uint32_t ncsr) {
    uint32_t base = 8u * ncsr;
    uint32_t off = base;
    for (uint32_t i = 0; i < f->nslots; i++) {
        uint32_t al = f->slots[i].align ? f->slots[i].align : 1;
        off = (off + al - 1) & ~(al - 1);
        off += f->slots[i].size;
        f->slots[i].offset = -(int32_t)off;
        f->slots[i].assigned = true;
    }
    uint32_t outgoing = (f->outgoing_args + 15u) & ~15u;  // bottom-of-frame [rsp+k]
    uint32_t local = (off - base) + outgoing;
    local = (local + 15u) & ~15u;
    if (ncsr & 1u) local += 8u;
    f->frame_size = local;
}

// ---- register resolution (post-RA) -----------------------------------------
static uint32_t resolve_reg(const cm_mir_func *f, uint32_t id, bool is_preg) {
    if (is_preg) return id;
    int32_t pr = (id < f->next_vreg) ? f->vreg_assign[id] : -1;
    return pr >= 0 ? (uint32_t)pr : 0;
}
static uint32_t op_reg(const cm_mir_func *f, const cm_mop *m) {
    if (m->kind == CM_MOP_PREG) return m->u.preg;
    return resolve_reg(f, m->u.vreg, false);
}

// ModRM for [%rbp + disp] (frame slot). Uses mod=10 (disp32) form uniformly so
// the encoding is constant-width and deterministic regardless of disp size.
static void encode_mem_rbp(x86_buf *b, uint32_t reg, int32_t disp) {
    modrm(b, 2, reg, X64_RBP);
    emit32(b, (uint32_t)disp);
}

// Resolve a CM_MOP_MEM base to a physical register id (post-regalloc).
static uint32_t mem_base_reg(const cm_mir_func *f, const cm_mem *m) {
    if (m->base_is_preg) return m->base;
    return resolve_reg(f, m->base, false);
}

// ModRM (+SIB) for a [base + disp32] memory operand. `reg` is the ModRM.reg
// field (the register operand). Uses mod=10 (disp32) uniformly for determinism.
// Index/scale are not used by current isel for base-pointer dereferences.
static void encode_mem_base(x86_buf *b, uint32_t reg, uint32_t base, int32_t disp) {
    uint8_t rm = (uint8_t)(base & 7);
    if (rm == X64_RSP) {                 // RSP/R12 base require a SIB byte
        modrm(b, 2, reg, X64_RSP);
        emit8(b, (uint8_t)((0u << 6) | (X64_RSP << 3) | X64_RSP)); // scale=1,no idx
    } else {
        modrm(b, 2, reg, rm);
    }
    emit32(b, (uint32_t)disp);
}

// Two-operand reg/reg or reg/imm ALU with a primary opcode (reg<-reg form uses
// the /r reg-to-rm encoding; operand[0]=dst, operand[1]=src per MIR convention).
static cm_status enc_alu_rr(x86_enc *e, uint8_t op_rr, const cm_mir_inst *in,
                            uint8_t op_ri, uint8_t ri_ext) {
    const cm_mop *dst = &in->operands[0];
    const cm_mop *src = &in->operands[1];
    bool w = (dst->size ? dst->size : 8) == 8;
    if (src->kind == CM_MOP_IMM) {
        uint32_t r = op_reg(e->f, dst);
        rex(&e->buf, w, 0, 0, r);
        emit8(&e->buf, op_ri);
        modrm(&e->buf, 3, ri_ext, r);
        emit32(&e->buf, (uint32_t)src->u.imm);   // imm32 (sign-extended by CPU)
        return CM_OK;
    }
    if (src->kind == CM_MOP_PREG || src->kind == CM_MOP_VREG) {
        uint32_t rd = op_reg(e->f, dst), rs = op_reg(e->f, src);
        // Honor the operand width. The reg-reg ALU byte form is `op_rr - 1`
        // (e.g. CMP 0x39 -> 0x38), word adds the 0x66 prefix. Emitting a narrow
        // compare/and as 32-bit is a miscompile when only the low byte/word is
        // meaningful (e.g. an 8-bit `(unsigned char)x != 0` test — pr20187-1).
        uint8_t msz = dst->size ? dst->size : (w ? 8 : 4);
        if (msz == 2) emit8(&e->buf, 0x66);
        rex_byte(&e->buf, msz == 8, rs, 0, rd,
                 msz == 1 && (byte_needs_rex(rs) || byte_needs_rex(rd)));
        emit8(&e->buf, msz == 1 ? (uint8_t)(op_rr - 1) : op_rr);
        modrm(&e->buf, 3, rs, rd);
        return CM_OK;
    }
    return CM_ERR_UNSUPPORTED;
}

// mov dst,src for the reg/reg, reg/imm, reg<-frame, frame<-reg, reg<-sym forms.
static cm_status enc_mov(x86_enc *e, const cm_mir_inst *in) {
    const cm_mop *dst = &in->operands[0];
    const cm_mop *src = &in->operands[1];
    bool w = (dst->size ? dst->size : 8) == 8;

    if (dst->kind == CM_MOP_FRAME) {                 // store reg -> [rbp+disp]
        uint32_t rs = op_reg(e->f, src);
        rex(&e->buf, w, rs, 0, X64_RBP);
        emit8(&e->buf, 0x89);
        encode_mem_rbp(&e->buf, rs, e->f->slots[dst->u.frame_slot].offset);
        return CM_OK;
    }
    if (src->kind == CM_MOP_FRAME) {                 // load [rbp+disp] -> reg
        uint32_t rd = op_reg(e->f, dst);
        rex(&e->buf, w, rd, 0, X64_RBP);
        emit8(&e->buf, 0x8B);
        encode_mem_rbp(&e->buf, rd, e->f->slots[src->u.frame_slot].offset);
        return CM_OK;
    }
    if (src->kind == CM_MOP_IMM) {                   // mov imm32 -> reg
        uint32_t rd = op_reg(e->f, dst);
        rex(&e->buf, w, 0, 0, rd);
        emit8(&e->buf, 0xC7);
        modrm(&e->buf, 3, 0, rd);
        emit32(&e->buf, (uint32_t)src->u.imm);
        return CM_OK;
    }
    if (src->kind == CM_MOP_SYM) {                   // mov sym(%rip) -> reg
        uint32_t rd = op_reg(e->f, dst);
        rex(&e->buf, w, rd, 0, 0);
        emit8(&e->buf, 0x8B);
        modrm(&e->buf, 0, rd, 5 /* rip */);
        uint32_t sym = e->env->resolve_sym(e->env->ctx, src->u.sym);
        add_fixup(e, e->buf.len, sym, CM_REL_PC32, -4);
        emit32(&e->buf, 0);
        return CM_OK;
    }
    if (dst->kind == CM_MOP_MEM) {                   // store reg -> [base+disp]
        uint32_t rs = op_reg(e->f, src);
        uint32_t base = mem_base_reg(e->f, &dst->u.mem);
        uint8_t  msz = dst->size ? dst->size : (src->size ? src->size : 8);
        bool w2 = msz == 8;
        if (msz == 2) emit8(&e->buf, 0x66);
        rex_byte(&e->buf, w2, rs, 0, base, msz == 1 && byte_needs_rex(rs));
        emit8(&e->buf, msz == 1 ? 0x88 : 0x89);
        encode_mem_base(&e->buf, rs, base, dst->u.mem.disp);
        return CM_OK;
    }
    if (src->kind == CM_MOP_MEM) {                   // load [base+disp] -> reg
        uint32_t rd = op_reg(e->f, dst);
        uint32_t base = mem_base_reg(e->f, &src->u.mem);
        uint8_t  msz = src->size ? src->size : (dst->size ? dst->size : 8);
        if (msz == 1) {                              // movzx byte -> 32-bit
            rex(&e->buf, false, rd, 0, base);
            emit8(&e->buf, 0x0F); emit8(&e->buf, 0xB6);
            encode_mem_base(&e->buf, rd, base, src->u.mem.disp);
            return CM_OK;
        }
        if (msz == 2) {                              // movzx word -> 32-bit
            rex(&e->buf, false, rd, 0, base);
            emit8(&e->buf, 0x0F); emit8(&e->buf, 0xB7);
            encode_mem_base(&e->buf, rd, base, src->u.mem.disp);
            return CM_OK;
        }
        rex(&e->buf, msz == 8, rd, 0, base);
        emit8(&e->buf, 0x8B);
        encode_mem_base(&e->buf, rd, base, src->u.mem.disp);
        return CM_OK;
    }
    // reg <- reg. A reg-reg mov is emitted at 32/64-bit width even for a narrow
    // logical value: copying the full register is harmless because every
    // size-sensitive *reader* (an i8/i16 cmp, a narrow store) masks down to the
    // meaningful low bits itself. (Emitting a true byte mov here regressed the
    // self-hosted compiler, which relies on the wider copy — keep it wide.)
    uint32_t rd = op_reg(e->f, dst), rs = op_reg(e->f, src);
    rex(&e->buf, w, rs, 0, rd);
    emit8(&e->buf, 0x89);
    modrm(&e->buf, 3, rs, rd);
    return CM_OK;
}

static cm_status enc_movabs(x86_enc *e, const cm_mir_inst *in) {
    uint32_t rd = op_reg(e->f, &in->operands[0]);
    rex(&e->buf, true, 0, 0, rd);
    emit8(&e->buf, (uint8_t)(0xB8 + (rd & 7)));
    emit64(&e->buf, (uint64_t)in->operands[1].u.imm);
    return CM_OK;
}

static cm_status enc_lea(x86_enc *e, const cm_mir_inst *in) {
    const cm_mop *dst = &in->operands[0];
    const cm_mop *src = &in->operands[1];
    uint32_t rd = op_reg(e->f, dst);
    if (src->kind == CM_MOP_SYM) {                   // lea sym(%rip), reg
        rex(&e->buf, true, rd, 0, 0);
        emit8(&e->buf, 0x8D);
        modrm(&e->buf, 0, rd, 5);
        uint32_t sym = e->env->resolve_sym(e->env->ctx, src->u.sym);
        add_fixup(e, e->buf.len, sym, CM_REL_PC32, -4);
        emit32(&e->buf, 0);
        return CM_OK;
    }
    if (src->kind == CM_MOP_FRAME) {                 // lea disp(%rbp), reg
        rex(&e->buf, true, rd, 0, X64_RBP);
        emit8(&e->buf, 0x8D);
        encode_mem_rbp(&e->buf, rd, e->f->slots[src->u.frame_slot].offset);
        return CM_OK;
    }
    if (src->kind == CM_MOP_MEM) {                   // lea disp(%base), reg
        uint32_t base = mem_base_reg(e->f, &src->u.mem);
        rex(&e->buf, true, rd, 0, base);
        emit8(&e->buf, 0x8D);
        encode_mem_base(&e->buf, rd, base, src->u.mem.disp);
        return CM_OK;
    }
    return CM_ERR_UNSUPPORTED;
}

// jmp/jcc to a block: emit near rel32 form, record a *local* fixup against the
// block via a sentinel symbol index stored in the fixup with kind PC32 and the
// addend carrying the target block index (resolved in the layout pass below).
typedef struct { size_t patch_off; uint32_t target_block; } x86_branch;

static cm_status enc_branch(x86_enc *e, const cm_mir_inst *in, x86_branch **brs,
                            size_t *nbr, size_t *brcap) {
    uint32_t blk;
    if (in->op == X86_JMP) {
        emit8(&e->buf, 0xE9);
        blk = in->operands[0].u.label;
    } else { // X86_JCC
        uint8_t cc = (uint8_t)in->operands[1].u.imm;
        static const uint8_t cc2op[10] = {
            0x84,0x85,0x8C,0x8E,0x8F,0x8D,0x82,0x86,0x87,0x83,
        };
        emit8(&e->buf, 0x0F);
        emit8(&e->buf, cc2op[cc]);
        blk = in->operands[0].u.label;
    }
    if (*nbr == *brcap) {
        size_t nc = *brcap ? *brcap * 2 : 8;
        x86_branch *nb = cm_arena_alloc(e->arena, nc * sizeof *nb, alignof(x86_branch));
        if (*nbr) memcpy(nb, *brs, *nbr * sizeof *nb);
        *brs = nb; *brcap = nc;
    }
    (*brs)[(*nbr)++] = (x86_branch){ e->buf.len, blk };
    emit32(&e->buf, 0);
    return CM_OK;
}

// CC index (cm_x86_cc) -> jcc/setcc/cmovcc opcode2 low byte (jcc form; setcc is
// this - 0x10, cmovcc is 0x40+...). Order: E,NE,L,LE,G,GE,B,BE,A,AE.
static const uint8_t X86_CC2OP[10] = {
    0x84,0x85,0x8C,0x8E,0x8F,0x8D,0x82,0x86,0x87,0x83,
};

// movzx/movsx reg8/reg16 -> reg: 0F B6/B7 (zx) or BE/BF (sx). src size selects.
static cm_status enc_movzx(x86_enc *e, const cm_mir_inst *in, bool sx) {
    uint32_t rd = op_reg(e->f, &in->operands[0]);
    uint32_t rs = op_reg(e->f, &in->operands[1]);
    uint8_t ss = in->operands[1].size ? in->operands[1].size : 1;
    bool w = (in->operands[0].size ? in->operands[0].size : 8) == 8;
    // movslq (sign-extend 32->64) has its own one-byte opcode 63 /r (MOVSXD).
    if (sx && ss == 4) {
        rex(&e->buf, true, rd, 0, rs);
        emit8(&e->buf, 0x63);
        modrm(&e->buf, 3, rd, rs);
        return CM_OK;
    }
    // Zero-extend a 32-bit source to 64 bits: there is no MOVZX form for a 32-bit
    // source (0F B6/B7 only take 8/16-bit sources). The canonical encoding is a
    // plain 32-bit MOV (8B /r with NO REX.W), which implicitly zeroes the upper
    // 32 bits of the destination. Emitting 0F B6 here would zero-extend only the
    // low BYTE — silently truncating the value (e.g. divisor 86400 -> 128).
    if (!sx && ss == 4) {
        rex(&e->buf, false, rd, 0, rs);   // 32-bit op; REX.B/R only if rd/rs>=8
        emit8(&e->buf, 0x8B);
        modrm(&e->buf, 3, rd, rs);
        return CM_OK;
    }
    // An 8-bit SOURCE register in 4..7 (SPL/BPL/SIL/DIL) needs a forced REX, or
    // the byte operand decodes as AH/CH/DH/BH and reads the wrong (garbage) bits.
    rex_byte(&e->buf, w, rd, 0, rs, ss == 1 && byte_needs_rex(rs));
    emit8(&e->buf, 0x0F);
    uint8_t op2 = (ss == 2) ? (sx ? 0xBF : 0xB7) : (sx ? 0xBE : 0xB6);
    emit8(&e->buf, op2);
    modrm(&e->buf, 3, rd, rs);
    return CM_OK;
}

// Shift by %cl: D3 /4 (sal/shl), /7 (sar), /5 (shr).
static cm_status enc_shift_cl(x86_enc *e, const cm_mir_inst *in, uint8_t ext) {
    uint32_t rd = op_reg(e->f, &in->operands[0]);
    bool w = (in->operands[0].size ? in->operands[0].size : 8) == 8;
    rex(&e->buf, w, 0, 0, rd);
    emit8(&e->buf, 0xD3);
    modrm(&e->buf, 3, ext, rd);
    return CM_OK;
}

// Unary group F7 /ext on a register (neg=/3, not=/2, idiv=/7, div=/6).
static cm_status enc_unary_f7(x86_enc *e, const cm_mir_inst *in, uint8_t ext) {
    uint32_t rd = op_reg(e->f, &in->operands[0]);
    bool w = (in->operands[0].size ? in->operands[0].size : 8) == 8;
    rex(&e->buf, w, 0, 0, rd);
    emit8(&e->buf, 0xF7);
    modrm(&e->buf, 3, ext, rd);
    return CM_OK;
}

// setcc %r8 : 0F 9x /0.
static cm_status enc_setcc(x86_enc *e, const cm_mir_inst *in) {
    uint8_t cc = (uint8_t)in->operands[1].u.imm;
    uint32_t r = op_reg(e->f, &in->operands[0]);
    // Byte destination. For SPL/BPL/SIL/DIL (legacy regs 4..7) the *presence* of
    // any REX prefix is what selects the low-byte form; a plain rex() would
    // suppress the empty 0x40 and silently encode AH/CH/DH/BH instead, clobbering
    // the wrong (high-byte) register. Force REX for 4..7; regs 8..15 need REX.B.
    if (byte_needs_rex(r) || r >= 8)
        rex_byte(&e->buf, false, 0, 0, r, true);
    emit8(&e->buf, 0x0F);
    emit8(&e->buf, (uint8_t)(X86_CC2OP[cc] + 0x10));   // jcc 0x8x -> setcc 0x9x
    modrm(&e->buf, 3, 0, r);
    return CM_OK;
}

// cmovcc reg<-reg : 0F 4x /r.
static cm_status enc_cmovcc(x86_enc *e, const cm_mir_inst *in) {
    uint8_t cc = (uint8_t)in->operands[2].u.imm;
    uint32_t rd = op_reg(e->f, &in->operands[0]);
    uint32_t rs = op_reg(e->f, &in->operands[1]);
    bool w = (in->operands[0].size ? in->operands[0].size : 4) == 8;
    rex(&e->buf, w, rd, 0, rs);
    emit8(&e->buf, 0x0F);
    emit8(&e->buf, (uint8_t)(0x40 + (X86_CC2OP[cc] & 0x0F)));
    modrm(&e->buf, 3, rd, rs);
    return CM_OK;
}

static cm_status enc_call(x86_enc *e, const cm_mir_inst *in) {
    const cm_mop *t = &in->operands[0];
    if (t->kind == CM_MOP_SYM) {
        emit8(&e->buf, 0xE8);
        uint32_t sym = e->env->resolve_sym(e->env->ctx, t->u.sym);
        add_fixup(e, e->buf.len, sym, CM_REL_PLT32, -4);
        emit32(&e->buf, 0);
        return CM_OK;
    }
    // indirect call *reg
    uint32_t r = op_reg(e->f, t);
    rex(&e->buf, false, 0, 0, r);
    emit8(&e->buf, 0xFF);
    modrm(&e->buf, 3, 2, r);
    return CM_OK;
}

// movsd between an xmm physreg and memory ([rbp+disp] frame slot or [base+disp]).
// load:  F2 0F 10 /r   xmm <- mem      (op0 = xmm preg, op1 = mem/frame)
// store: F2 0F 11 /r   mem <- xmm      (op0 = mem/frame, op1 = xmm preg)
static cm_status enc_movsd_mem(x86_enc *e, const cm_mir_inst *in, bool store) {
    const cm_mop *xm  = store ? &in->operands[1] : &in->operands[0];
    const cm_mop *mem = store ? &in->operands[0] : &in->operands[1];
    uint32_t x = xm->u.preg;            // 16..23 for xmm0..7
    uint8_t  xr = (uint8_t)(x - 16u);   // modrm.reg = xmm number (0..7)
    emit8(&e->buf, 0xF2);
    uint32_t base = (mem->kind == CM_MOP_FRAME) ? X64_RBP
                                                : mem_base_reg(e->f, &mem->u.mem);
    if (base >= 8) emit8(&e->buf, 0x41);   // REX.B for r8..r15 base
    emit8(&e->buf, 0x0F);
    emit8(&e->buf, store ? 0x11 : 0x10);
    if (mem->kind == CM_MOP_FRAME)
        encode_mem_rbp(&e->buf, xr, e->f->slots[mem->u.frame_slot].offset);
    else
        encode_mem_base(&e->buf, xr, base, mem->u.mem.disp);
    return CM_OK;
}

// xmm hardware number (0..15) from a physreg id (16..31) or a resolved vreg.
static uint32_t xmm_hw(const cm_mir_func *f, const cm_mop *m) {
    uint32_t p = (m->kind == CM_MOP_PREG) ? m->u.preg : resolve_reg(f, m->u.vreg, false);
    return p >= 16 ? p - 16 : p;   // post-RA an xmm vreg resolves to 16..31
}

// SSE reg<-reg: [pfx] [REX] 0F [opc] modrm(3, dst, src). dst is ModRM.reg.
static void sse_rr(x86_buf *b, uint8_t pfx, uint8_t opc, uint32_t dst, uint32_t src,
                   bool w) {
    if (pfx) emit8(b, pfx);
    uint8_t r = 0x40u | (w ? 8u : 0u) | ((dst >> 3) << 2) | (src >> 3);
    if (r != 0x40u) emit8(b, r);
    emit8(b, 0x0F); emit8(b, opc);
    modrm(b, 3, dst, src);
}

// SSE reg<->mem: [pfx] [REX] 0F [opc] mem(reg=xreg). mem from a MOP_MEM/FRAME.
static void sse_mem(x86_enc *e, uint8_t pfx, uint8_t opc, uint32_t xreg,
                    const cm_mop *mem) {
    x86_buf *b = &e->buf;
    if (pfx) emit8(b, pfx);
    uint32_t base = (mem->kind == CM_MOP_FRAME) ? X64_RBP : mem_base_reg(e->f, &mem->u.mem);
    uint8_t rexv = 0x40u | ((xreg >> 3) << 2) | (base >> 3);
    if (rexv != 0x40u) emit8(b, rexv);
    emit8(b, 0x0F); emit8(b, opc);
    if (mem->kind == CM_MOP_FRAME)
        encode_mem_rbp(b, xreg, e->f->slots[mem->u.frame_slot].offset);
    else
        encode_mem_base(b, xreg, base, mem->u.mem.disp);
}

// movss/movsd reg<->mem (vreg-capable). MOVF_LOAD: op0=xmm,op1=mem; STORE rev.
static cm_status enc_movf_mem(x86_enc *e, const cm_mir_inst *in, bool store) {
    const cm_mop *xm  = store ? &in->operands[1] : &in->operands[0];
    const cm_mop *mem = store ? &in->operands[0] : &in->operands[1];
    uint8_t sz = xm->size ? xm->size : 8;
    sse_mem(e, sz == 4 ? 0xF3 : 0xF2, store ? 0x11 : 0x10, xmm_hw(e->f, xm), mem);
    return CM_OK;
}

// movaps/movapd xmm<-xmm. op0=dst,op1=src.
static cm_status enc_movf_rr(x86_enc *e, const cm_mir_inst *in) {
    uint8_t sz = in->operands[0].size ? in->operands[0].size : 8;
    // movaps = 0F 28 (no pfx); movapd = 66 0F 28
    sse_rr(&e->buf, sz == 4 ? 0 : 0x66, 0x28,
           xmm_hw(e->f, &in->operands[0]), xmm_hw(e->f, &in->operands[1]), false);
    return CM_OK;
}

// addss/sd subss/sd mulss/sd divss/sd xorps/pd: op0=dst(rm? no, reg), op1=src.
// SSE arith uses [pfx] 0F [opc] modrm(reg=dst, rm=src).
static cm_status enc_fbin(x86_enc *e, const cm_mir_inst *in, uint8_t opc, bool packed) {
    uint8_t sz = in->operands[0].size ? in->operands[0].size : 8;
    uint8_t pfx = packed ? (sz == 4 ? 0 : 0x66) : (sz == 4 ? 0xF3 : 0xF2);
    sse_rr(&e->buf, pfx, opc, xmm_hw(e->f, &in->operands[0]),
           xmm_hw(e->f, &in->operands[1]), false);
    return CM_OK;
}

// ucomiss/ucomisd: [66] 0F 2E reg,rm. op0,op1 both uses.
static cm_status enc_ucomi(x86_enc *e, const cm_mir_inst *in) {
    uint8_t sz = in->operands[0].size ? in->operands[0].size : 8;
    sse_rr(&e->buf, sz == 4 ? 0 : 0x66, 0x2E,
           xmm_hw(e->f, &in->operands[0]), xmm_hw(e->f, &in->operands[1]), false);
    return CM_OK;
}

// cvtsi2ss/sd: F3/F2 [REX.W] 0F 2A xmm<-gpr. op0=xmm, op1=gpr (size selects W).
static cm_status enc_cvtsi2f(x86_enc *e, const cm_mir_inst *in) {
    uint8_t fsz = in->operands[0].size ? in->operands[0].size : 8;
    uint8_t isz = in->operands[1].size ? in->operands[1].size : 4;
    uint32_t x = xmm_hw(e->f, &in->operands[0]);
    uint32_t g = op_reg(e->f, &in->operands[1]);
    emit8(&e->buf, fsz == 4 ? 0xF3 : 0xF2);
    uint8_t rexv = 0x40u | ((isz == 8 ? 8u : 0u)) | ((x >> 3) << 2) | (g >> 3);
    if (rexv != 0x40u) emit8(&e->buf, rexv);
    emit8(&e->buf, 0x0F); emit8(&e->buf, 0x2A);
    modrm(&e->buf, 3, x, g);
    return CM_OK;
}

// cvttss2si/cvttsd2si: F3/F2 [REX.W] 0F 2C gpr<-xmm. op0=gpr, op1=xmm.
static cm_status enc_cvttf2si(x86_enc *e, const cm_mir_inst *in) {
    uint8_t fsz = in->operands[1].size ? in->operands[1].size : 8;
    uint8_t dsz = in->operands[0].size ? in->operands[0].size : 4;
    uint32_t g = op_reg(e->f, &in->operands[0]);
    uint32_t x = xmm_hw(e->f, &in->operands[1]);
    emit8(&e->buf, fsz == 4 ? 0xF3 : 0xF2);
    uint8_t rexv = 0x40u | ((dsz == 8 ? 8u : 0u)) | ((g >> 3) << 2) | (x >> 3);
    if (rexv != 0x40u) emit8(&e->buf, rexv);
    emit8(&e->buf, 0x0F); emit8(&e->buf, 0x2C);
    modrm(&e->buf, 3, g, x);
    return CM_OK;
}

// cvtss2sd/cvtsd2ss: F3 (ss2sd) / F2 (sd2ss) 0F 5A xmm<-xmm. op0=dst,op1=src.
static cm_status enc_cvtf2f(x86_enc *e, const cm_mir_inst *in) {
    uint8_t dsz = in->operands[0].size ? in->operands[0].size : 8;
    // dest f64 (8) => from f32 => cvtss2sd (F3); dest f32 (4) => cvtsd2ss (F2)
    sse_rr(&e->buf, dsz == 8 ? 0xF3 : 0xF2, 0x5A,
           xmm_hw(e->f, &in->operands[0]), xmm_hw(e->f, &in->operands[1]), false);
    return CM_OK;
}

// movd/movq gpr<->xmm. TO_XMM: 66 [REX.W] 0F 6E xmm<-gpr (op0=xmm,op1=gpr).
// FROM_XMM: 66 [REX.W] 0F 7E xmm->gpr (op0=gpr,op1=xmm); ModRM.reg=xmm always.
static cm_status enc_movq_xmm(x86_enc *e, const cm_mir_inst *in, bool to_xmm) {
    const cm_mop *xm = to_xmm ? &in->operands[0] : &in->operands[1];
    const cm_mop *gp = to_xmm ? &in->operands[1] : &in->operands[0];
    uint8_t sz = gp->size ? gp->size : 8;
    uint32_t x = xmm_hw(e->f, xm);
    uint32_t g = op_reg(e->f, gp);
    emit8(&e->buf, 0x66);
    uint8_t rexv = 0x40u | ((sz == 8 ? 8u : 0u)) | ((x >> 3) << 2) | (g >> 3);
    if (rexv != 0x40u) emit8(&e->buf, rexv);
    emit8(&e->buf, 0x0F); emit8(&e->buf, to_xmm ? 0x6E : 0x7E);
    modrm(&e->buf, 3, x, g);   // ModRM.reg = xmm, rm = gpr (both directions)
    return CM_OK;
}

static cm_status enc_push_pop(x86_enc *e, uint32_t r, bool push) {
    if (r >= 8) emit8(&e->buf, 0x41);   // REX.B for r8..r15
    emit8(&e->buf, (uint8_t)((push ? 0x50 : 0x58) + (r & 7)));
    return CM_OK;
}

// Encode the prologue: push %rbp; mov %rsp,%rbp; push csr...; sub $frame,%rsp.
static void enc_prologue(x86_enc *e) {
    enc_push_pop(e, X64_RBP, true);
    // mov %rsp,%rbp
    rex(&e->buf, true, X64_RSP, 0, X64_RBP);
    emit8(&e->buf, 0x89);
    modrm(&e->buf, 3, X64_RSP, X64_RBP);
    for (int i = 0; i < e->ncsr; i++) enc_push_pop(e, e->csr[(unsigned)i], true);
    if (e->f->frame_size > 0) {
        rex(&e->buf, true, 0, 0, X64_RSP);
        emit8(&e->buf, 0x81);
        modrm(&e->buf, 3, 5 /* /5 = sub */, X64_RSP);
        emit32(&e->buf, e->f->frame_size);
    }
}

static void enc_epilogue(x86_enc *e) {
    if (e->f->frame_size > 0) {
        rex(&e->buf, true, 0, 0, X64_RSP);
        emit8(&e->buf, 0x81);
        modrm(&e->buf, 3, 0 /* /0 = add */, X64_RSP);
        emit32(&e->buf, e->f->frame_size);
    }
    for (int i = e->ncsr - 1; i >= 0; i--) enc_push_pop(e, e->csr[(unsigned)i], false);
    emit8(&e->buf, 0xC9);   // leave
    emit8(&e->buf, 0xC3);   // ret
}

// ---------------------------------------------------------------------------
// Atomic intrinsic emission (the 0x01-sentinel inline-asm carrier from
// cm_lower.c). Emits real lock-prefixed atomic instructions using the post-RA
// registers assigned to the carrier's operands. Operand order (see lower_atomic):
//   ops[0]=result reg R (if has_result), ops[1]=scratch S, then ptr P,
//   [val V], [cmp/expected C].  Sizes 1/2/4/8.
// ---------------------------------------------------------------------------
static uint32_t am_reg(const cm_mir_func *f, const cm_mir_asm *ma, uint32_t k) {
    const cm_asm_mop *mo = &ma->ops[k];
    return (mo->vreg != CM_VREG_NONE) ? resolve_reg(f, mo->vreg, false) : mo->preg;
}
// Emit `mov src->dst` (reg/reg) at width w (8 => REX.W).
static void am_mov_rr(x86_buf *b, uint32_t dst, uint32_t src, bool w) {
    rex(b, w, src, 0, dst); emit8(b, 0x89); modrm(b, 3, src, dst);
}
// reg,[base] memory op: REX + (optional 0x66) + opcode(s) + ModRM/SIB/disp32.
// `op2` is a 0F-escape second byte (0 => one-byte opcode `op1`).
static void am_mem(x86_buf *b, uint32_t reg, uint32_t base, bool w, uint32_t sz,
                   uint8_t op1, uint8_t op2) {
    if (sz == 2) emit8(b, 0x66);
    rex(b, w, reg, 0, base);
    emit8(b, op1);
    if (op2) emit8(b, op2);
    encode_mem_base(b, reg, base, 0);
}
static bool am_emit_atomic(x86_enc *e, const cm_mir_inst *in) {
    const cm_mir_asm *ma = (const cm_mir_asm *)in->aux;
    if (!ma || !ma->templ || ma->templ[0] != '\x01') return false;
    const char *t = ma->templ + 1;
    char mn[16]; uint32_t mi = 0;
    bool ret_new = false;
    while (*t && *t != ',' && mi < sizeof mn - 1) {
        if (*t == '+') { ret_new = true; t++; continue; }
        mn[mi++] = *t++;
    }
    mn[mi] = 0;
    uint32_t sz = 4, ord = 5;
    if (*t == ',') { t++; sz = (uint32_t)atoi(t); while (*t && *t != ',') t++; }
    if (*t == ',') { t++; ord = (uint32_t)atoi(t); }
    bool w = (sz == 8);
    x86_buf *b = &e->buf;

    if (strcmp(mn, "fence") == 0) { emit8(b,0x0F); emit8(b,0xAE); emit8(b,0xF0); return true; } // mfence
    if (strcmp(mn, "sfence_compiler") == 0) { return true; }  // compiler-only barrier

    bool is_store = (strcmp(mn,"st")==0);
    bool has_result = !is_store;
    uint32_t oi = 0;
    uint32_t R = has_result ? am_reg(e->f, ma, oi++) : 0;
    uint32_t S = am_reg(e->f, ma, oi++);           // scratch GP reg (distinct)
    uint32_t P = am_reg(e->f, ma, oi++);
    bool has_val = (strcmp(mn,"ld")!=0);
    uint32_t V = has_val && ma->nops > oi ? am_reg(e->f, ma, oi) : 0;
    if (has_val) oi++;
    uint32_t C = (ma->nops > oi) ? am_reg(e->f, ma, oi) : 0;
    uint8_t mr = (sz==1) ? 0u : 1u;                // 8-bit opcode = base-1

    // The CAS-loop / bitop / cmpxchg forms below use RAX as the architectural
    // cmpxchg accumulator. If the allocator placed one of our operands in RAX,
    // relocate it into the scratch register S first (all operands are live
    // simultaneously, so they occupy distinct pregs => at most one equals RAX and
    // S is then guaranteed != RAX). Done only for the RAX-using forms.
    bool uses_rax = (strncmp(mn,"cas",3)==0) ||
                    strcmp(mn,"and")==0 || strcmp(mn,"or")==0 || strcmp(mn,"xor")==0;
    (void)S;
    // On x86 the operands are pinned by lower_atomic to fixed registers:
    // ptr->RDI, value->RSI, expected->RDX (none of them RAX). RAX and R11 are
    // declared clobbered. The only operand that may still land in RAX is the
    // generic "=r" RESULT register; since RAX is the cmpxchg accumulator we
    // compute the result in R11 and copy it back to RAX at the end (the isel
    // write-back reads the result's assigned preg = RAX).
    bool rax_result = uses_rax && has_result && R == X64_RAX;
    uint32_t Rorig = R;
    if (rax_result) R = X64_R11;

    if (strcmp(mn,"ld")==0) {                       // R = *(P)
        am_mem(b, R, P, w, sz, (uint8_t)(0x8A + mr), 0);
        return true;
    }
    if (is_store) {                                // *(P) = V
        if (ord >= 5) am_mem(b, V, P, w, sz, (uint8_t)(0x86 + mr), 0);  // xchg V,(P)
        else          am_mem(b, V, P, w, sz, (uint8_t)(0x88 + mr), 0);  // mov V,(P)
        return true;
    }
    if (strcmp(mn,"xchg")==0) {                     // R = xchg(*(P), V)
        am_mov_rr(b, R, V, w);
        am_mem(b, R, P, w, sz, (uint8_t)(0x86 + mr), 0);
        return true;
    }
    if (strcmp(mn,"add")==0 || strcmp(mn,"sub")==0) {
        // lock xadd R,(P), R preloaded with V (sub: -V). xadd leaves OLD in R.
        am_mov_rr(b, R, V, w);
        if (strcmp(mn,"sub")==0) { rex(b,w,0,0,R); emit8(b,(uint8_t)(0xF6+mr)); modrm(b,3,3,R); } // neg R
        emit8(b,0xF0);                              // lock
        am_mem(b, R, P, w, sz, 0x0F, (uint8_t)(0xC0 + mr));  // xadd R,(P)
        if (ret_new) {                              // new = old (+/-) V
            if (strcmp(mn,"add")==0) { rex(b,w,V,0,R); emit8(b,(uint8_t)(0x00+mr)); modrm(b,3,V,R); }
            else { rex(b,w,V,0,R); emit8(b,(uint8_t)(0x28+mr)); modrm(b,3,V,R); }
        }
        return true;
    }
    if (strcmp(mn,"and")==0 || strcmp(mn,"or")==0 || strcmp(mn,"xor")==0) {
        // CAS retry loop; RAX is the (clobber-declared) cmpxchg accumulator.
        size_t loop = b->len;
        am_mem(b, X64_RAX, P, w, sz, (uint8_t)(0x8A + mr), 0);  // mov (P),%rax
        am_mov_rr(b, R, X64_RAX, w);                // R = old
        { uint8_t opc = strcmp(mn,"and")==0?0x21 : strcmp(mn,"or")==0?0x09 : 0x31;
          rex(b,w,V,0,R); emit8(b,(uint8_t)(opc - (sz==1?1:0))); modrm(b,3,V,R); } // R = R OP V
        emit8(b,0xF0);
        am_mem(b, R, P, w, sz, 0x0F, (uint8_t)(0xB0 + mr));     // lock cmpxchg R,(P)
        emit8(b,0x75);                              // jne loop (rel8)
        emit8(b,(uint8_t)((int32_t)loop - (int32_t)(b->len + 1)));
        if (!ret_new) am_mov_rr(b, R, X64_RAX, w);  // R = old value
        if (rax_result) am_mov_rr(b, Rorig, R, w);  // copy result into RAX
        return true;
    }
    if (strncmp(mn,"cas",3)==0) {
        bool exp_is_ptr = (strcmp(mn,"cas")==0);
        if (exp_is_ptr) am_mem(b, X64_RAX, C, w, sz, (uint8_t)(0x8A + mr), 0); // rax=*C
        else            am_mov_rr(b, X64_RAX, C, w);                            // rax=expected
        emit8(b,0xF0);
        am_mem(b, V, P, w, sz, 0x0F, (uint8_t)(0xB0 + mr));   // lock cmpxchg V,(P)
        if (strcmp(mn,"casv")==0) {
            am_mov_rr(b, R, X64_RAX, w);            // R = old value
        } else {
            // R = ZF: sete R(8-bit), movzx to width. Byte regs 4..7 need a forced
            // REX so the low-byte form (spl/bpl/sil/dil) is selected, not ah..bh.
            rex_byte(b, false, 0, 0, R, byte_needs_rex(R));
            emit8(b,0x0F); emit8(b,0x94); modrm(b,3,0,R);
            rex_byte(b,false,R,0,R, byte_needs_rex(R)); emit8(b,0x0F); emit8(b,0xB6); modrm(b,3,R,R);
            if (exp_is_ptr) {                        // on failure *C = rax
                emit8(b,0x74); size_t jz = b->len; emit8(b,0x00);
                am_mem(b, X64_RAX, C, w, sz, (uint8_t)(0x88 + mr), 0);
                b->bytes[jz] = (uint8_t)((int32_t)b->len - (int32_t)(jz+1));
            }
        }
        if (rax_result) am_mov_rr(b, Rorig, R, w);  // copy result into RAX
        return true;
    }
    return false;
}

// GNU extended inline asm in the object (-c) path: assemble the already-
// substituted asm text via the shared assembler into a temporary unit, then
// splice its .text bytes (and any symbol relocations) into the function buffer.
static cm_status enc_inline_asm(x86_enc *e, const cm_mir_inst *in,
                                x86_branch **brs, size_t *nbr, size_t *brcap) {
    const cm_mir_asm *ma = (const cm_mir_asm *)in->aux;
    if (!ma) return CM_OK;
    // Atomic intrinsic carrier (0x01 sentinel): emit raw atomic bytes directly.
    if (ma->templ && ma->templ[0] == '\x01') {
        if (am_emit_atomic(e, in)) return CM_OK;
        return CM_ERR_UNSUPPORTED;
    }
    cm_bytes txtbuf; cm_bytes_init(&txtbuf, e->arena);
    cm_x86_inline_asm_text(e->f, ma, &txtbuf);
    cm_put_u8(&txtbuf, 0);   // NUL-terminate for the parser
    const char *text = (const char *)txtbuf.data;
    cm_asm_options opt = { .target = CM_ASM_X86_64, .intel_syntax = false };
    cm_emit_unit u; memset(&u, 0, sizeof u);
    size_t tlen = strlen(text);
    cm_status s = cm_asm_parse(e->arena, &opt, "<inline-asm>",
                               (const uint8_t *)text, tlen, &u, nullptr);
    if (s != CM_OK) return s;
    // Find the .text section produced by the fragment.
    const cm_emit_section *txt = nullptr; uint32_t txt_idx = 0;
    for (size_t i = 0; i < u.nsec; i++) {
        if (u.secs[i].is_code && u.secs[i].name && strcmp(u.secs[i].name, ".text") == 0) {
            txt = &u.secs[i]; txt_idx = (uint32_t)i; break;
        }
    }
    if (!txt || !txt->data) return CM_OK;   // empty fragment
    size_t base = e->buf.len;
    buf_reserve(&e->buf, base + txt->size);
    memcpy(e->buf.bytes + base, txt->data, txt->size);
    e->buf.len = base + txt->size;
    // Translate fragment relocations: a reference to a function-local block label
    // (asm goto target, named ".L<fn>_<n>") becomes an intra-function branch
    // fixup resolved against block offsets; any other symbol resolves to an outer
    // symbol id. Both are re-based to this function's buffer offset.
    for (size_t i = 0; i < u.nreloc; i++) {
        const cm_emit_reloc *r = &u.relocs[i];
        if (r->section != txt_idx) continue;
        if (r->sym >= u.nsym) continue;
        const char *nm = u.syms[r->sym].name;
        if (!nm) continue;
        // Match a local block label by name to its MIR block index.
        bool local = false;
        for (uint32_t bi = 0; bi < e->f->nblocks; bi++) {
            const char *bl = e->f->blocks[bi]->label;
            if (bl && strcmp(bl, nm) == 0) {
                // Record a PC-relative branch fixup (rel32 in the displacement).
                if (*nbr == *brcap) {
                    size_t nc = *brcap ? *brcap * 2 : 8;
                    x86_branch *nb = cm_arena_alloc(e->arena, nc * sizeof *nb,
                                                    alignof(x86_branch));
                    if (*nbr) memcpy(nb, *brs, *nbr * sizeof *nb);
                    *brs = nb; *brcap = nc;
                }
                (*brs)[(*nbr)++] = (x86_branch){ base + r->offset, bi };
                local = true;
                break;
            }
        }
        if (local) continue;
        uint32_t sid = e->env->resolve_sym(e->env->ctx, nm);
        add_fixup(e, base + r->offset, sid, r->kind, r->addend);
    }
    return CM_OK;
}

cm_status cm_x86_encode_func(const cm_mir_func *cf, const cm_mc_sink *sink,
                             const cm_mc_encode_env *env) {
    if (!cf || !sink || !env) return CM_ERR_INVALID_ARG;
    cm_mir_func *f = (cm_mir_func *)cf;

    x86_enc e;
    memset(&e, 0, sizeof e);
    e.f = f; e.env = env; e.sink = sink; e.arena = f->arena; e.status = CM_OK;
    buf_init(&e.buf, f->arena);
    e.ncsr = x86_callee_saved(f, e.csr);
    x86_pei_layout(f, (uint32_t)e.ncsr);

    e.block_off = cm_arena_alloc(f->arena, (f->nblocks ? f->nblocks : 1) * sizeof(uint32_t),
                                 alignof(uint32_t));
    x86_branch *brs = nullptr; size_t nbr = 0, brcap = 0;

    enc_prologue(&e);

    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_mir_block *b = f->blocks[bi];
        e.block_off[bi] = (uint32_t)e.buf.len;
        for (cm_mir_inst *in = b->first; in; in = in->next) {
            if (env->line_row && cm_loc_is_valid(in->loc))
                env->line_row(env->line_ctx, env->sec_base + e.buf.len, in->loc);
            cm_status s = CM_OK;
            switch (in->op) {
                case X86_MOV:    s = enc_mov(&e, in); break;
                case X86_MOVABS: s = enc_movabs(&e, in); break;
                case X86_LEA:    s = enc_lea(&e, in); break;
                case X86_ADD:    s = enc_alu_rr(&e, 0x01, in, 0x81, 0); break;
                case X86_SUB:    s = enc_alu_rr(&e, 0x29, in, 0x81, 5); break;
                case X86_AND:    s = enc_alu_rr(&e, 0x21, in, 0x81, 4); break;
                case X86_OR:     s = enc_alu_rr(&e, 0x09, in, 0x81, 1); break;
                case X86_XOR:    s = enc_alu_rr(&e, 0x31, in, 0x81, 6); break;
                case X86_CMP:    s = enc_alu_rr(&e, 0x39, in, 0x81, 7); break;
                case X86_IMUL: {
                    // imul r/m -> reg : 0F AF /r (reg<-reg)
                    uint32_t rd = op_reg(f, &in->operands[0]);
                    uint32_t rs = op_reg(f, &in->operands[1]);
                    bool w = (in->operands[0].size ? in->operands[0].size : 8) == 8;
                    rex(&e.buf, w, rd, 0, rs);
                    emit8(&e.buf, 0x0F); emit8(&e.buf, 0xAF);
                    modrm(&e.buf, 3, rd, rs);
                    break;
                }
                case X86_MOVZX:  s = enc_movzx(&e, in, false); break;
                case X86_MOVSX:  s = enc_movzx(&e, in, true); break;
                case X86_SAL:    s = enc_shift_cl(&e, in, 4); break;
                case X86_SAR:    s = enc_shift_cl(&e, in, 7); break;
                case X86_SHR:    s = enc_shift_cl(&e, in, 5); break;
                case X86_NEG:    s = enc_unary_f7(&e, in, 3); break;
                case X86_NOT:    s = enc_unary_f7(&e, in, 2); break;
                case X86_IDIV:   s = enc_unary_f7(&e, in, 7); break;
                case X86_DIV:    s = enc_unary_f7(&e, in, 6); break;
                case X86_TEST: {
                    // 8-bit test uses opcode 0x84 (test r/m8,r8); wider forms 0x85.
                    uint8_t osz = in->operands[0].size ? in->operands[0].size : 4;
                    uint32_t rd = op_reg(f, &in->operands[0]);
                    uint32_t rs = op_reg(f, &in->operands[1]);
                    if (osz == 1) {
                        // SPL/BPL/SIL/DIL (regs 4..7) as a byte operand need a
                        // forced REX (the empty 0x40) to select the low-byte form;
                        // a plain rex() would drop it and encode AH/CH/DH/BH.
                        bool force = byte_needs_rex(rd) || byte_needs_rex(rs);
                        rex_byte(&e.buf, false, rs, 0, rd, force);
                        emit8(&e.buf, 0x84);
                        modrm(&e.buf, 3, rs, rd);
                    } else {
                        s = enc_alu_rr(&e, 0x85, in, 0xF7, 0);
                    }
                    break;
                }
                case X86_CQO: {
                    uint8_t sz = (in->noperands && in->operands[0].size)
                                     ? in->operands[0].size : 8;
                    if (sz > 4) emit8(&e.buf, 0x48);   // REX.W -> cqto
                    emit8(&e.buf, 0x99);               // cltd / cqto
                    break;
                }
                case X86_XOR_RDX:                      // xorl %edx,%edx
                    emit8(&e.buf, 0x31); emit8(&e.buf, 0xD2);
                    break;
                case X86_SETCC:  s = enc_setcc(&e, in); break;
                case X86_CMOVCC: s = enc_cmovcc(&e, in); break;
                case X86_CALL:   s = enc_call(&e, in); break;
                case X86_MOVSD_LOAD:  s = enc_movsd_mem(&e, in, false); break;
                case X86_MOVSD_STORE: s = enc_movsd_mem(&e, in, true);  break;
                case X86_MOVF_LOAD:   s = enc_movf_mem(&e, in, false); break;
                case X86_MOVF_STORE:  s = enc_movf_mem(&e, in, true);  break;
                case X86_MOVF_RR:     s = enc_movf_rr(&e, in); break;
                case X86_FADD: s = enc_fbin(&e, in, 0x58, false); break;
                case X86_FSUB: s = enc_fbin(&e, in, 0x5C, false); break;
                case X86_FMUL: s = enc_fbin(&e, in, 0x59, false); break;
                case X86_FDIV: s = enc_fbin(&e, in, 0x5E, false); break;
                case X86_FXOR: s = enc_fbin(&e, in, 0x57, true);  break;
                case X86_UCOMI:    s = enc_ucomi(&e, in); break;
                case X86_CVTSI2F:  s = enc_cvtsi2f(&e, in); break;
                case X86_CVTTF2SI: s = enc_cvttf2si(&e, in); break;
                case X86_CVTF2F:   s = enc_cvtf2f(&e, in); break;
                case X86_MOVQ_TO_XMM:   s = enc_movq_xmm(&e, in, true);  break;
                case X86_MOVQ_FROM_XMM: s = enc_movq_xmm(&e, in, false); break;
                case X86_JMP:
                case X86_JCC:    s = enc_branch(&e, in, &brs, &nbr, &brcap); break;
                case X86_RET:    enc_epilogue(&e); break;
                case X86_NOP:    emit8(&e.buf, 0x90); break;
                case X86_INLINEASM: s = enc_inline_asm(&e, in, &brs, &nbr, &brcap); break;
                case CM_MIR_OP_RELOAD: {
                    // xmm reload uses movss/movsd; integer reload uses mov.
                    if (in->operands[0].kind == CM_MOP_PREG && in->operands[0].u.preg >= 16) {
                        uint8_t sz = in->operands[0].size ? in->operands[0].size : 8;
                        sse_mem(&e, sz == 4 ? 0xF3 : 0xF2, 0x10,
                                in->operands[0].u.preg - 16, &in->operands[1]);
                    } else { cm_mir_inst t = *in; s = enc_mov(&e, &t); }
                    break;
                }
                case CM_MIR_OP_SPILL: {
                    if (in->operands[1].kind == CM_MOP_PREG && in->operands[1].u.preg >= 16) {
                        uint8_t sz = in->operands[1].size ? in->operands[1].size : 8;
                        sse_mem(&e, sz == 4 ? 0xF3 : 0xF2, 0x11,
                                in->operands[1].u.preg - 16, &in->operands[0]);
                    } else { cm_mir_inst t = *in; s = enc_mov(&e, &t); }
                    break;
                }
                default: s = CM_ERR_UNSUPPORTED; break;
            }
            if (s != CM_OK) return s;
        }
    }

    // Resolve intra-function branches now that block offsets are final.
    for (size_t i = 0; i < nbr; i++) {
        uint32_t tb = brs[i].target_block;
        if (tb >= f->nblocks) return CM_ERR_INTERNAL;
        int32_t rel = (int32_t)e.block_off[tb] - (int32_t)(brs[i].patch_off + 4);
        uint8_t *p = &e.buf.bytes[brs[i].patch_off];
        p[0] = (uint8_t)rel; p[1] = (uint8_t)(rel >> 8);
        p[2] = (uint8_t)(rel >> 16); p[3] = (uint8_t)(rel >> 24);
    }

    // Stream the finished function body + relocations into the object section.
    // emit_label for the function symbol is done by the caller; block labels are
    // purely local PC32 fixups already resolved above (no symbols needed).
    sink->emit_bytes(sink->self, e.buf.bytes, e.buf.len);
    // Fixups were recorded function-relative; emit_reloc wants section-relative,
    // so re-base by env->sec_base (the section length before this function).
    for (size_t i = 0; i < e.nfix; i++) {
        sink->emit_reloc(sink->self, env->sec_base + e.fixups[i].off,
                         e.fixups[i].sym, e.fixups[i].kind, e.fixups[i].addend);
    }
    return CM_OK;
}
