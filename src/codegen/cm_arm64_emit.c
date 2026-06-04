// cm_arm64_emit.c — arm64 PEI + UAL/gas assembly text emitter (docs/07 §5, §6).
//
// Consumes a register-assigned arm64 cm_mir_func (produced by cm_arm64_isel)
// and writes standard AArch64 assembly that `clang -target aarch64-linux-gnu -c`
// assembles. PEI (§6) finalizes the AAPCS frame: 16-byte SP alignment, FP(x29)/
// LR(x30) save via stp/ldp, frame-slot offset assignment. All emission goes
// through cm_textout for determinism (no host printf reaching output).
#include "cm_arm64.h"

#include <string.h>

#include "cm_ir.h"
#include "cm_bytesink.h"
#include "cm_textout.h"

// physreg ids (match cm_target.c A64 numbering)
enum { E_X29 = 29, E_X30 = 30, E_SP = 31 };

// ---------------------------------------------------------------------------
// PEI: assign frame-slot offsets and total frame size (AAPCS).
//
// Frame layout (low -> high address), SP after prologue == x29:
//   [sp + 0]  : saved x29  (FP)
//   [sp + 8]  : saved x30  (LR)
//   [sp + 16] : first local slot ... (grows upward)
// frame_size is rounded up to a multiple of 16.
// ---------------------------------------------------------------------------
void cm_arm64_run_pei(cm_mir_func *mf) {
    uint32_t off = 16;   // reserve [0..16) for saved FP/LR
    for (uint32_t i = 0; i < mf->nslots; i++) {
        cm_frame_slot *s = &mf->slots[i];
        uint32_t al = s->align ? s->align : 8;
        off = (off + al - 1u) & ~(al - 1u);
        s->offset = (int32_t)off;
        s->assigned = true;
        off += s->size;
    }
    off = (off + 15u) & ~15u;   // 16-byte SP alignment
    mf->frame_size = off;
    mf->used_callee_saved = (1ull << E_X29) | (1ull << E_X30);
}

// ---------------------------------------------------------------------------
// register-name helpers
// ---------------------------------------------------------------------------
// x-register name for a physreg id at the given operand size (4 => w, else x).
static void emit_reg(cm_bytes *o, uint32_t preg, uint8_t size) {
    if (preg == E_SP) { cm_text_puts(o, "sp"); return; }
    // AArch64 has only 32-bit (w) and 64-bit (x) GPR views; sub-word operands
    // (byte/half) use the w view. size 0 defaults to x.
    char letter = (size != 0 && size <= 4) ? 'w' : 'x';
    cm_text_putc(o, letter);
    cm_text_u64(o, preg);
}

// FP/SIMD register name: physreg id 32+n -> v-reg n; size 4 => s<n>, else d<n>.
static void emit_freg(cm_bytes *o, uint32_t preg, uint8_t size) {
    uint32_t n = preg >= 32 ? preg - 32 : preg;
    cm_text_putc(o, (size == 4) ? 's' : 'd');
    cm_text_u64(o, n);
}

static const char *cc_name(cm_arm64_cc cc) {
    switch (cc) {
        case A64CC_EQ: return "eq"; case A64CC_NE: return "ne";
        case A64CC_LT: return "lt"; case A64CC_LE: return "le";
        case A64CC_GT: return "gt"; case A64CC_GE: return "ge";
        case A64CC_LO: return "lo"; case A64CC_LS: return "ls";
        case A64CC_HI: return "hi"; case A64CC_HS: return "hs";
    }
    return "eq";
}

// emit a block label: .L<func>_<index> (deterministic).
static void emit_block_label(cm_bytes *o, const cm_mir_func *mf, uint32_t idx) {
    cm_text_puts(o, ".L");
    cm_text_puts(o, mf->name);
    cm_text_putc(o, '_');
    cm_text_u64(o, idx);
}

// frame slot -> [sp, #offset]
// The integrated encoder addresses frame slots via sp (cm_arm64_encode.c line
// 261: rn=E_SP), not x29. x29==sp post-prologue, but the bytes differ, so the
// text emitter must also use sp for cmcc -c == cmcc -S|cmas equivalence.
static void emit_frame_addr(cm_bytes *o, const cm_mir_func *mf, uint32_t slot) {
    int32_t off = (slot < mf->nslots) ? mf->slots[slot].offset : 0;
    cm_text_puts(o, "[sp, #");
    cm_text_i64(o, off);
    cm_text_putc(o, ']');
}

// memory operand [base, #disp]
static void emit_mem(cm_bytes *o, const cm_mem *m) {
    cm_text_putc(o, '[');
    emit_reg(o, m->base, 8);
    if (m->disp != 0) {
        cm_text_puts(o, ", #");
        cm_text_i64(o, m->disp);
    }
    cm_text_putc(o, ']');
}

// ---------------------------------------------------------------------------
// per-instruction emission
// ---------------------------------------------------------------------------
// Print one inline-asm operand register/immediate. `force`: 'w'(32)/'x'(64)/0.
static void a64_asm_op(cm_bytes *o, const cm_asm_mop *mo, char force) {
    if (mo->is_imm) { cm_text_putc(o, '#'); cm_text_i64(o, mo->imm); return; }
    char letter = force ? force : ((mo->size && mo->size <= 4) ? 'w' : 'x');
    cm_text_putc(o, letter);
    cm_text_u64(o, mo->preg);
}
static int a64_op_by_name(const cm_mir_asm *ma, const char *nm, size_t len) {
    for (uint32_t i = 0; i < ma->nops; i++)
        if (ma->ops[i].symname && strlen(ma->ops[i].symname) == len &&
            memcmp(ma->ops[i].symname, nm, len) == 0) return (int)i;
    return -1;
}
// GNU extended inline asm (arm64): substitute %N / %w0 / %x0 / %[name] / %lN.
void cm_arm64_inline_asm_text(cm_bytes *o, const cm_mir_func *mf,
                              const cm_mir_asm *ma) {
    cm_text_putc(o, '\t');
    for (const char *p = ma->templ; *p; ) {
        char ch = *p;
        if (ch == '\n') { cm_text_puts(o, "\n\t"); p++; continue; }
        if (ch != '%') { cm_text_putc(o, ch); p++; continue; }
        p++; char m = *p;
        if (m == '%') { cm_text_putc(o, '%'); p++; continue; }
        if (m == '=') { p++; continue; }
        char force = 0; bool is_label = false;
        if (m == 'l') { is_label = true; p++; m = *p; }
        else if (m == 'w') { force = 'w'; p++; m = *p; }
        else if (m == 'x') { force = 'x'; p++; m = *p; }
        if (m == '[') {
            p++; const char *nm = p;
            while (*p && *p != ']') p++;
            size_t len = (size_t)(p - nm);
            if (*p == ']') p++;
            if (is_label) {
                for (uint32_t i = 0; i < ma->nlabels; i++)
                    if (ma->labelnames[i] && strlen(ma->labelnames[i]) == len &&
                        memcmp(ma->labelnames[i], nm, len) == 0) {
                        emit_block_label(o, mf, ma->labels[i]); break;
                    }
            } else {
                int oi = a64_op_by_name(ma, nm, len);
                if (oi >= 0) a64_asm_op(o, &ma->ops[oi], force);
            }
            continue;
        }
        if (m >= '0' && m <= '9') {
            uint32_t idx = 0;
            while (*p >= '0' && *p <= '9') { idx = idx*10 + (uint32_t)(*p-'0'); p++; }
            if (is_label) { if (idx < ma->nlabels) emit_block_label(o, mf, ma->labels[idx]); }
            else if (idx < ma->nops) a64_asm_op(o, &ma->ops[idx], force);
            continue;
        }
        cm_text_putc(o, '%');
        if (m) { cm_text_putc(o, m); p++; }
    }
}

static void emit_inst(cm_bytes *o, const cm_mir_func *mf, const cm_mir_inst *in, int32_t fs) {
    if (in->op == A64_INLINEASM) {
        cm_arm64_inline_asm_text(o, mf, (const cm_mir_asm *)in->aux);
        cm_text_putc(o, '\n');
        return;
    }
    cm_text_puts(o, "\t");
    const cm_mop *ops = in->operands;

    switch ((cm_arm64_op)in->op) {
        case A64_MOV:
            cm_text_puts(o, "mov\t");
            emit_reg(o, ops[0].u.preg, ops[0].size);
            cm_text_puts(o, ", ");
            emit_reg(o, ops[1].u.preg, ops[1].size);
            break;
        case A64_MOVZ: case A64_MOVK: case A64_MOVN: {
            cm_text_puts(o, in->op == A64_MOVZ ? "movz\t" : in->op == A64_MOVK ? "movk\t" : "movn\t");
            emit_reg(o, ops[0].u.preg, 8);
            cm_text_puts(o, ", #");
            cm_text_u64(o, (uint64_t)ops[1].u.imm);
            if (ops[2].u.imm != 0) {
                cm_text_puts(o, ", lsl #");
                cm_text_i64(o, ops[2].u.imm);
            }
            break;
        }
        case A64_ADR:
            // ADRP/ADD pair to materialize a symbol address (PIC-agnostic at -O0).
            cm_text_puts(o, "adrp\t");
            emit_reg(o, ops[0].u.preg, 8);
            cm_text_puts(o, ", ");
            cm_text_puts(o, ops[1].u.sym);
            cm_text_puts(o, "\n\tadd\t");
            emit_reg(o, ops[0].u.preg, 8);
            cm_text_puts(o, ", ");
            emit_reg(o, ops[0].u.preg, 8);
            cm_text_puts(o, ", :lo12:");
            cm_text_puts(o, ops[1].u.sym);
            break;

        case A64_LDR: case A64_LDRB: case A64_LDRH: case A64_LDRSB:
        case A64_LDRSH: case A64_LDRSW: {
            const char *mn = in->op == A64_LDR ? "ldr" : in->op == A64_LDRB ? "ldrb" :
                             in->op == A64_LDRH ? "ldrh" : in->op == A64_LDRSB ? "ldrsb" :
                             in->op == A64_LDRSH ? "ldrsh" : "ldrsw";
            cm_text_puts(o, mn); cm_text_putc(o, '\t');
            emit_reg(o, ops[0].u.preg, ops[0].size);
            cm_text_puts(o, ", ");
            if (ops[1].kind == CM_MOP_FRAME) emit_frame_addr(o, mf, ops[1].u.frame_slot);
            else emit_mem(o, &ops[1].u.mem);
            break;
        }
        case A64_STR: case A64_STRB: case A64_STRH: {
            const char *mn = in->op == A64_STR ? "str" : in->op == A64_STRB ? "strb" : "strh";
            cm_text_puts(o, mn); cm_text_putc(o, '\t');
            emit_reg(o, ops[0].u.preg, ops[0].size);
            cm_text_puts(o, ", ");
            if (ops[1].kind == CM_MOP_FRAME) emit_frame_addr(o, mf, ops[1].u.frame_slot);
            else emit_mem(o, &ops[1].u.mem);
            break;
        }

        case A64_ADD:
            // frame-LEA form: add dst, x29, #off   when operand[1] is a FRAME.
            if (in->noperands == 2 && ops[1].kind == CM_MOP_FRAME) {
                int32_t off = (ops[1].u.frame_slot < mf->nslots)
                                ? mf->slots[ops[1].u.frame_slot].offset : 0;
                cm_text_puts(o, "add\t");
                emit_reg(o, ops[0].u.preg, 8);
                cm_text_puts(o, ", sp, #");   // frame base is sp (matches -c)
                cm_text_i64(o, off);
                break;
            }
            goto alu3;
        case A64_SUB: case A64_MUL: case A64_SDIV: case A64_UDIV:
        case A64_AND: case A64_ORR: case A64_EOR:
        case A64_LSL: case A64_LSR: case A64_ASR: alu3: {
            const char *mn = in->op == A64_ADD ? "add" : in->op == A64_SUB ? "sub" :
                in->op == A64_MUL ? "mul" : in->op == A64_SDIV ? "sdiv" :
                in->op == A64_UDIV ? "udiv" : in->op == A64_AND ? "and" :
                in->op == A64_ORR ? "orr" : in->op == A64_EOR ? "eor" :
                in->op == A64_LSL ? "lsl" : in->op == A64_LSR ? "lsr" : "asr";
            cm_text_puts(o, mn); cm_text_putc(o, '\t');
            emit_reg(o, ops[0].u.preg, ops[0].size);
            cm_text_puts(o, ", ");
            emit_reg(o, ops[1].u.preg, ops[1].size);
            cm_text_puts(o, ", ");
            emit_reg(o, ops[2].u.preg, ops[2].size);
            break;
        }
        case A64_MSUB:
            cm_text_puts(o, "msub\t");
            emit_reg(o, ops[0].u.preg, ops[0].size);
            cm_text_puts(o, ", ");
            emit_reg(o, ops[1].u.preg, ops[1].size);
            cm_text_puts(o, ", ");
            emit_reg(o, ops[2].u.preg, ops[2].size);
            cm_text_puts(o, ", ");
            emit_reg(o, ops[3].u.preg, ops[3].size);
            break;
        case A64_NEG:
            cm_text_puts(o, "neg\t");
            emit_reg(o, ops[0].u.preg, ops[0].size);
            cm_text_puts(o, ", ");
            emit_reg(o, ops[1].u.preg, ops[1].size);
            break;

        case A64_SXTB: case A64_SXTH: case A64_SXTW:
        case A64_UXTB: case A64_UXTH: case A64_UXTW: {
            const char *mn = in->op == A64_SXTB ? "sxtb" : in->op == A64_SXTH ? "sxth" :
                in->op == A64_SXTW ? "sxtw" : in->op == A64_UXTB ? "uxtb" :
                in->op == A64_UXTH ? "uxth" : "mov";   // UXTW == mov w,w
            if (in->op == A64_UXTW) {
                cm_text_puts(o, "mov\t");
                emit_reg(o, ops[0].u.preg, 4);
                cm_text_puts(o, ", ");
                emit_reg(o, ops[1].u.preg, 4);
            } else {
                // sxtw widens w->x; sxtb/sxth take a w source into an x dst.
                cm_text_puts(o, mn); cm_text_putc(o, '\t');
                emit_reg(o, ops[0].u.preg, 8);
                cm_text_puts(o, ", ");
                emit_reg(o, ops[1].u.preg, 4);
            }
            break;
        }

        case A64_CMP:
            cm_text_puts(o, "cmp\t");
            emit_reg(o, ops[0].u.preg, ops[0].size);
            cm_text_puts(o, ", ");
            emit_reg(o, ops[1].u.preg, ops[1].size);
            break;
        case A64_CMP_IMM:
            cm_text_puts(o, "cmp\t");
            emit_reg(o, ops[0].u.preg, ops[0].size);
            cm_text_puts(o, ", #");
            cm_text_i64(o, ops[1].u.imm);
            break;
        case A64_CSET:
            cm_text_puts(o, "cset\t");
            emit_reg(o, ops[0].u.preg, ops[0].size);
            cm_text_puts(o, ", ");
            cm_text_puts(o, cc_name((cm_arm64_cc)ops[1].u.imm));
            break;
        case A64_CSEL:
            cm_text_puts(o, "csel\t");
            emit_reg(o, ops[0].u.preg, ops[0].size);
            cm_text_puts(o, ", ");
            emit_reg(o, ops[1].u.preg, ops[1].size);
            cm_text_puts(o, ", ");
            emit_reg(o, ops[2].u.preg, ops[2].size);
            cm_text_puts(o, ", ");
            cm_text_puts(o, cc_name((cm_arm64_cc)ops[3].u.imm));
            break;

        case A64_B:
            cm_text_puts(o, "b\t");
            emit_block_label(o, mf, ops[0].u.label);
            break;
        case A64_BCOND:
            cm_text_puts(o, "b.");
            cm_text_puts(o, cc_name((cm_arm64_cc)ops[0].u.imm));
            cm_text_putc(o, '\t');
            emit_block_label(o, mf, ops[1].u.label);
            break;
        case A64_CBZ: case A64_CBNZ:
            cm_text_puts(o, in->op == A64_CBZ ? "cbz\t" : "cbnz\t");
            emit_reg(o, ops[0].u.preg, ops[0].size);
            cm_text_puts(o, ", ");
            emit_block_label(o, mf, ops[1].u.label);
            break;
        case A64_BL:
            cm_text_puts(o, "bl\t");
            cm_text_puts(o, ops[0].u.sym);
            break;
        case A64_BLR:
            cm_text_puts(o, "blr\t");
            emit_reg(o, ops[0].u.preg, 8);
            break;
        case A64_RET:
            // Inline post-index epilogue + ret, matching the integrated encoder
            // (cm_arm64_encode.c A64_RET). Small frame: ldp x29,x30,[sp],#fs.
            // Large frame (fs>504): add sp,sp,#(fs-16) ; ldp x29,x30,[sp],#16.
            if (fs > 504) {
                // ldp x29,x30,[sp] ; add sp,sp,#fs ; ret
                cm_text_puts(o, "ldp\tx29, x30, [sp]\n\t");
                if (fs & 0xFFF) {
                    cm_text_puts(o, "add\tsp, sp, #");
                    cm_text_i64(o, fs & 0xFFF);
                    cm_text_puts(o, "\n\t");
                }
                if (fs >> 12) {
                    cm_text_puts(o, "add\tsp, sp, #");
                    cm_text_i64(o, fs >> 12);
                    cm_text_puts(o, ", lsl #12\n\t");
                }
                cm_text_puts(o, "ret");
            } else {
                cm_text_puts(o, "ldp\tx29, x30, [sp], #");
                cm_text_i64(o, fs);
                cm_text_puts(o, "\n\tret");
            }
            break;

        // ---- floating-point ------------------------------------------------
        case A64_FMOV:
            cm_text_puts(o, "fmov\t");
            emit_freg(o, ops[0].u.preg, ops[0].size); cm_text_puts(o, ", ");
            emit_freg(o, ops[1].u.preg, ops[1].size);
            break;
        case A64_LDRF:
            cm_text_puts(o, "ldr\t");
            emit_freg(o, ops[0].u.preg, ops[0].size); cm_text_puts(o, ", ");
            if (ops[1].kind == CM_MOP_FRAME) emit_frame_addr(o, mf, ops[1].u.frame_slot);
            else emit_mem(o, &ops[1].u.mem);
            break;
        case A64_STRF:
            cm_text_puts(o, "str\t");
            emit_freg(o, ops[0].u.preg, ops[0].size); cm_text_puts(o, ", ");
            if (ops[1].kind == CM_MOP_FRAME) emit_frame_addr(o, mf, ops[1].u.frame_slot);
            else emit_mem(o, &ops[1].u.mem);
            break;
        case A64_FADD: case A64_FSUB: case A64_FMUL: case A64_FDIV:
            cm_text_puts(o, in->op == A64_FADD ? "fadd\t" : in->op == A64_FSUB ? "fsub\t"
                          : in->op == A64_FMUL ? "fmul\t" : "fdiv\t");
            emit_freg(o, ops[0].u.preg, ops[0].size); cm_text_puts(o, ", ");
            emit_freg(o, ops[1].u.preg, ops[1].size); cm_text_puts(o, ", ");
            emit_freg(o, ops[2].u.preg, ops[2].size);
            break;
        case A64_FNEG:
            cm_text_puts(o, "fneg\t");
            emit_freg(o, ops[0].u.preg, ops[0].size); cm_text_puts(o, ", ");
            emit_freg(o, ops[1].u.preg, ops[1].size);
            break;
        case A64_FCMP:
            cm_text_puts(o, "fcmp\t");
            emit_freg(o, ops[0].u.preg, ops[0].size); cm_text_puts(o, ", ");
            emit_freg(o, ops[1].u.preg, ops[1].size);
            break;
        case A64_SCVTF: case A64_UCVTF:
            cm_text_puts(o, in->op == A64_SCVTF ? "scvtf\t" : "ucvtf\t");
            emit_freg(o, ops[0].u.preg, ops[0].size); cm_text_puts(o, ", ");
            emit_reg(o, ops[1].u.preg, ops[1].size);
            break;
        case A64_FCVTZS: case A64_FCVTZU:
            cm_text_puts(o, in->op == A64_FCVTZS ? "fcvtzs\t" : "fcvtzu\t");
            emit_reg(o, ops[0].u.preg, ops[0].size); cm_text_puts(o, ", ");
            emit_freg(o, ops[1].u.preg, ops[1].size);
            break;
        case A64_FCVT:
            cm_text_puts(o, "fcvt\t");
            emit_freg(o, ops[0].u.preg, ops[0].size); cm_text_puts(o, ", ");
            emit_freg(o, ops[1].u.preg, ops[1].size);
            break;
        case A64_FMOV_I2F:
            cm_text_puts(o, "fmov\t");
            emit_freg(o, ops[0].u.preg, ops[0].size); cm_text_puts(o, ", ");
            emit_reg(o, ops[1].u.preg, ops[1].size == 4 ? 4 : 8);
            break;
        case A64_FMOV_F2I:
            cm_text_puts(o, "fmov\t");
            emit_reg(o, ops[0].u.preg, ops[0].size == 4 ? 4 : 8); cm_text_puts(o, ", ");
            emit_freg(o, ops[1].u.preg, ops[1].size);
            break;

        case A64_INVALID:
        case A64_PROLOGUE: case A64_EPILOGUE: case A64__COUNT:
        default:
            cm_text_puts(o, "nop");
            break;
    }
    cm_text_putc(o, '\n');
}

// ---------------------------------------------------------------------------
// function emission: prologue, body, shared epilogue.
// ---------------------------------------------------------------------------
void cm_arm64_emit_func(const cm_mir_func *mf, cm_bytes *o) {
    if (mf->is_global) {
        cm_text_puts(o, "\t.globl\t");
        cm_text_puts(o, mf->name);
        cm_text_putc(o, '\n');
    }
    cm_text_puts(o, "\t.type\t");
    cm_text_puts(o, mf->name);
    cm_text_puts(o, ", @function\n");
    cm_text_puts(o, mf->name);
    cm_text_puts(o, ":\n");

    // Prologue (AAPCS) — canonical policy, byte-identical to the integrated
    // encoder (cm_arm64_encode.c lines 171-180): pre-index STP that allocates the
    // frame and saves FP/LR in one insn, then set FP. The frame size matches the
    // integrated encoder's `fs = frame_size ? frame_size : 16` (always >=16,
    // always pre-index), so cmcc -c and cmcc -S|cmas produce identical .text.
    int32_t fs = mf->frame_size ? mf->frame_size : 16;
    // STP's pre-index immediate caps at 504 bytes; larger frames save FP/LR in a
    // 16-byte slot then drop SP by the remainder (matches the integrated encoder
    // so cmcc -c and cmcc -S|cmas stay byte-identical).
    bool large_frame = fs > 504;
    if (!large_frame) {
        cm_text_puts(o, "\tstp\tx29, x30, [sp, #-");
        cm_text_i64(o, fs);
        cm_text_puts(o, "]!\n");
        cm_text_puts(o, "\tmov\tx29, sp\n");
    } else {
        // sub sp,sp,#fs ; stp x29,x30,[sp] ; mov x29,sp  (FP/LR at sp+0 to match
        // PEI, which reserves frame offsets 0..15 for them).
        if (fs & 0xFFF) {
            cm_text_puts(o, "\tsub\tsp, sp, #");
            cm_text_i64(o, fs & 0xFFF);
            cm_text_putc(o, '\n');
        }
        if (fs >> 12) {
            cm_text_puts(o, "\tsub\tsp, sp, #");
            cm_text_i64(o, fs >> 12);
            cm_text_puts(o, ", lsl #12\n");
        }
        cm_text_puts(o, "\tstp\tx29, x30, [sp]\n");
        cm_text_puts(o, "\tmov\tx29, sp\n");
    }

    // Body. Each A64_RET inlines the post-index epilogue (no shared label),
    // matching the integrated encoder (cm_arm64_encode.c lines 343-347).
    for (uint32_t i = 0; i < mf->nblocks; i++) {
        const cm_mir_block *b = mf->blocks[i];
        emit_block_label(o, mf, b->index);
        cm_text_puts(o, ":\n");
        for (const cm_mir_inst *in = b->first; in; in = in->next)
            emit_inst(o, mf, in, fs);
    }

    cm_text_puts(o, "\t.size\t");
    cm_text_puts(o, mf->name);
    cm_text_puts(o, ", .-");
    cm_text_puts(o, mf->name);
    cm_text_putc(o, '\n');
}

// ---------------------------------------------------------------------------
// module emission.
// ---------------------------------------------------------------------------
[[nodiscard]] bool cm_arm64_emit_module(cm_arena *a, const cm_target_desc *t,
                                        cm_module *m, cm_bytes *o,
                                        cm_diag_engine *diag) {
    cm_text_puts(o, "\t.text\n");

    bool ok = true;
    for (cm_func *fn = m->funcs; fn; fn = fn->next) {
        if (!fn->is_definition) continue;
        cm_mir_func *mf = cm_arm64_isel_func(a, t, fn, diag);
        if (!mf) { ok = false; continue; }
        cm_arm64_emit_func(mf, o);
        cm_text_putc(o, '\n');
    }

    // GNU note: mark non-executable stack (Linux/ELF convention).
    cm_text_puts(o, "\t.section\t.note.GNU-stack,\"\",@progbits\n");
    return ok;
}
