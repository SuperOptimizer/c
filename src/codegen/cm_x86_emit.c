// cm_x86_emit.c — x86-64 PEI + AT&T-syntax assembly emitter (docs/07 §5, §6).
//
// Consumes a post-regalloc MIR function. First runs prologue/epilogue insertion
// (PEI): lays out the stack frame (locals + spill slots), 16-byte aligned per
// SysV, records the frame size, then the emitter prints GNU-as/clang-compatible
// AT&T assembly: a standard rbp frame, callee-saved pushes, frame slot accesses
// relative to rbp, and the reserved RELOAD/SPILL pseudo-ops.
#include "cm_codegen.h"

#include <string.h>

#include "cm_ir.h"
#include "cm_mir.h"
#include "cm_target.h"
#include "cm_textout.h"
#include "cm_regalloc.h"
#include "cm_x86.h"

// ---------------------------------------------------------------------------
// Register name tables (AT&T, with leading %). Indexed by physreg id 0..15.
// ---------------------------------------------------------------------------
static const char *const X64_R64[16] = {
    "%rax","%rcx","%rdx","%rbx","%rsp","%rbp","%rsi","%rdi",
    "%r8","%r9","%r10","%r11","%r12","%r13","%r14","%r15",
};
static const char *const X64_R32[16] = {
    "%eax","%ecx","%edx","%ebx","%esp","%ebp","%esi","%edi",
    "%r8d","%r9d","%r10d","%r11d","%r12d","%r13d","%r14d","%r15d",
};
static const char *const X64_R16[16] = {
    "%ax","%cx","%dx","%bx","%sp","%bp","%si","%di",
    "%r8w","%r9w","%r10w","%r11w","%r12w","%r13w","%r14w","%r15w",
};
static const char *const X64_R8L[16] = {
    "%al","%cl","%dl","%bl","%spl","%bpl","%sil","%dil",
    "%r8b","%r9b","%r10b","%r11b","%r12b","%r13b","%r14b","%r15b",
};
static const char *const X64_CC[10] = {
    "e","ne","l","le","g","ge","b","be","a","ae",
};

static const char *const X64_XMM[16] = {
    "%xmm0","%xmm1","%xmm2","%xmm3","%xmm4","%xmm5","%xmm6","%xmm7",
    "%xmm8","%xmm9","%xmm10","%xmm11","%xmm12","%xmm13","%xmm14","%xmm15",
};

static const char *reg_name(uint32_t pr, uint8_t size) {
    if (pr >= 16) return X64_XMM[(pr - 16) & 15];
    switch (size) {
        case 1: return X64_R8L[pr];
        case 2: return X64_R16[pr];
        case 4: return X64_R32[pr];
        default: return X64_R64[pr];
    }
}

static const char *size_suffix(uint8_t size) {
    switch (size) { case 1: return "b"; case 2: return "w"; case 4: return "l"; default: return "q"; }
}

// ---------------------------------------------------------------------------
// PEI — frame layout. All locals + spills sit below rbp at negative offsets.
// ---------------------------------------------------------------------------
static void x86_pei(cm_mir_func *f, uint32_t ncsr) {
    // Callee-saved registers are pushed right after the rbp frame is set up, so
    // they occupy 8*ncsr bytes immediately below rbp. Local/spill slots live
    // below that area; their rbp-relative offsets account for the csr block.
    uint32_t base = 8u * ncsr;
    uint32_t off = base;
    for (uint32_t i = 0; i < f->nslots; i++) {
        uint32_t al = f->slots[i].align ? f->slots[i].align : 1;
        off = (off + al - 1) & ~(al - 1);
        off += f->slots[i].size;
        f->slots[i].offset = -(int32_t)off;   // below rbp + csr area
        f->slots[i].assigned = true;
    }
    // Outgoing MEMORY-class call-arg area sits at the very BOTTOM of the frame
    // (lowest addresses == the call-time rsp), below all locals; it is addressed
    // as [%rsp + k]. Reserve it as part of frame_size after the locals.
    uint32_t outgoing = (f->outgoing_args + 15u) & ~15u;
    // Local area size (excludes csr pushes), 16-byte aligned for SysV call sites.
    uint32_t local = (off - base) + outgoing;
    local = (local + 15u) & ~15u;
    // SysV: rsp must be 16-byte aligned immediately before any `call`. At entry
    // rsp ≡ 8 (mod 16); `pushq %rbp` makes it ≡ 0; each of the `ncsr`
    // callee-saved pushes subtracts 8. After the 16-aligned `local` reservation,
    // rsp ≡ -8*ncsr (mod 16). When ncsr is odd that leaves rsp ≡ 8 (misaligned),
    // so pad the local area by 8 to restore 16-byte alignment at call sites.
    if (ncsr & 1u) local += 8u;
    f->frame_size = local;
}

static int callee_saved_list(const cm_mir_func *f, uint32_t *out) {
    int n = 0;
    const cm_reginfo *ri = f->target->regs;
    for (uint32_t pr = 0; pr < 16; pr++) {
        if (pr == ri->fp_reg || pr == ri->sp_reg) continue;
        if (f->used_callee_saved & (1ull << pr)) out[n++] = pr;
    }
    return n;
}

// ---------------------------------------------------------------------------
// Operand printing
// ---------------------------------------------------------------------------
static void emit_frame_ref(const cm_mir_func *f, cm_bytes *out, uint32_t slot) {
    int32_t disp = f->slots[slot].offset;
    cm_text_i64(out, disp);
    cm_text_puts(out, "(%rbp)");
}

// Resolve a register operand (vreg or preg) to its physreg id.
static uint32_t resolve_reg(const cm_mir_func *f, uint32_t id, bool is_preg) {
    if (is_preg) return id;
    int32_t pr = (id < f->next_vreg) ? f->vreg_assign[id] : -1;
    return pr >= 0 ? (uint32_t)pr : 0;   // unassigned should not occur post-RA
}

static void emit_mem(const cm_mir_func *f, cm_bytes *out, const cm_mem *m) {
    if (m->disp != 0 || (m->base == CM_VREG_NONE)) cm_text_i64(out, m->disp);
    cm_text_putc(out, '(');
    if (m->base != CM_VREG_NONE)
        cm_text_puts(out, reg_name(resolve_reg(f, m->base, m->base_is_preg), 8));
    if (m->index != CM_VREG_NONE) {
        cm_text_putc(out, ',');
        cm_text_puts(out, reg_name(resolve_reg(f, m->index, m->index_is_preg), 8));
        cm_text_putc(out, ',');
        cm_text_u64(out, m->scale ? m->scale : 1);
    }
    cm_text_putc(out, ')');
}

static void emit_operand(const cm_mir_func *f, cm_bytes *out, const cm_mop *m) {
    switch (m->kind) {
        case CM_MOP_VREG:
            cm_text_puts(out, reg_name(resolve_reg(f, m->u.vreg, false), m->size ? m->size : 8));
            break;
        case CM_MOP_PREG: cm_text_puts(out, reg_name(m->u.preg, m->size ? m->size : 8)); break;
        case CM_MOP_IMM:  cm_text_putc(out, '$'); cm_text_i64(out, m->u.imm); break;
        case CM_MOP_FRAME: emit_frame_ref(f, out, m->u.frame_slot); break;
        case CM_MOP_MEM:  emit_mem(f, out, &m->u.mem); break;
        case CM_MOP_SYM:  cm_text_puts(out, m->u.sym); cm_text_puts(out, "(%rip)"); break;
        case CM_MOP_LABEL:
            cm_text_puts(out, f->blocks[m->u.label]->label ? f->blocks[m->u.label]->label : "?");
            break;
        default: cm_text_putc(out, '?'); break;
    }
}

// A standard "mnemonic<suffix>\tsrc, dst" two-operand AT&T print where MIR
// operand[0] is the destination and operand[1] the source.
static void emit_two(const cm_mir_func *f, cm_bytes *out, const char *mn,
                     const cm_mir_inst *in) {
    uint8_t sz = in->operands[0].size ? in->operands[0].size : 8;
    cm_text_putc(out, '\t');
    cm_text_puts(out, mn);
    cm_text_puts(out, size_suffix(sz));
    cm_text_putc(out, '\t');
    emit_operand(f, out, &in->operands[1]);
    cm_text_puts(out, ", ");
    emit_operand(f, out, &in->operands[0]);
    cm_text_putc(out, '\n');
}

// Resolve an inline-asm operand to a register name at the requested width.
static const char *asm_op_regname(const cm_mir_func *f, const cm_asm_mop *mo,
                                  uint8_t force) {
    uint32_t pr = (mo->vreg != CM_VREG_NONE) ? resolve_reg(f, mo->vreg, false)
                                             : mo->preg;
    return reg_name(pr, force ? force : mo->size);
}
static int asm_op_by_name(const cm_mir_asm *ma, const char *name, size_t len) {
    for (uint32_t i = 0; i < ma->nops; i++)
        if (ma->ops[i].symname && strlen(ma->ops[i].symname) == len &&
            memcmp(ma->ops[i].symname, name, len) == 0) return (int)i;
    return -1;
}
static void asm_emit_op(const cm_mir_func *f, cm_bytes *o, const cm_asm_mop *mo,
                        uint8_t force) {
    if (mo->is_imm) { cm_text_putc(o, '$'); cm_text_i64(o, mo->imm); return; }
    cm_text_puts(o, asm_op_regname(f, mo, force));
}

// Substitute the inline-asm template into final AT&T assembly text (post-RA).
// Shared by the text emitter and the integrated object encoder.
void cm_x86_inline_asm_text(const cm_mir_func *f, const cm_mir_asm *ma, cm_bytes *o) {
    cm_text_putc(o, '\t');
    for (const char *p = ma->templ; *p; ) {
        char ch = *p;
        if (ch == '\n') { cm_text_puts(o, "\n\t"); p++; continue; }
        if (ch != '%') { cm_text_putc(o, ch); p++; continue; }
        p++;
        char m = *p;
        if (m == '%') { cm_text_putc(o, '%'); p++; continue; }
        if (m == '=') { p++; continue; }
        uint8_t force = 0; bool is_label = false;
        if (m == 'l') { is_label = true; p++; m = *p; }
        else if (m == 'b') { force = 1; p++; m = *p; }
        else if (m == 'w') { force = 2; p++; m = *p; }
        else if (m == 'k') { force = 4; p++; m = *p; }
        else if (m == 'q') { force = 8; p++; m = *p; }
        if (m == '[') {
            p++; const char *nm = p;
            while (*p && *p != ']') p++;
            size_t len = (size_t)(p - nm);
            if (*p == ']') p++;
            if (is_label) {
                for (uint32_t i = 0; i < ma->nlabels; i++)
                    if (ma->labelnames[i] && strlen(ma->labelnames[i]) == len &&
                        memcmp(ma->labelnames[i], nm, len) == 0) {
                        cm_text_puts(o, f->blocks[ma->labels[i]]->label); break;
                    }
            } else {
                int oi = asm_op_by_name(ma, nm, len);
                if (oi >= 0) asm_emit_op(f, o, &ma->ops[oi], force);
            }
            continue;
        }
        if (m >= '0' && m <= '9') {
            uint32_t idx = 0;
            while (*p >= '0' && *p <= '9') { idx = idx*10 + (uint32_t)(*p-'0'); p++; }
            if (is_label) {
                if (idx < ma->nlabels) cm_text_puts(o, f->blocks[ma->labels[idx]]->label);
            } else if (idx < ma->nops) asm_emit_op(f, o, &ma->ops[idx], force);
            continue;
        }
        cm_text_putc(o, '%');
        if (m) { cm_text_putc(o, m); p++; }
    }
    cm_text_putc(o, '\n');
}

// GNU extended inline asm in the text (-S) path.
static void emit_inline_asm(const cm_mir_func *f, cm_bytes *out, const cm_mir_inst *in) {
    const cm_mir_asm *ma = (const cm_mir_asm *)in->aux;
    if (!ma) return;
    cm_x86_inline_asm_text(f, ma, out);
}

static void emit_inst(const cm_mir_func *f, cm_bytes *out, const cm_mir_inst *in) {
    switch (in->op) {
        case X86_MOV:     emit_two(f, out, "mov", in); break;
        case X86_ADD:     emit_two(f, out, "add", in); break;
        case X86_SUB:     emit_two(f, out, "sub", in); break;
        case X86_IMUL:    emit_two(f, out, "imul", in); break;
        case X86_AND:     emit_two(f, out, "and", in); break;
        case X86_OR:      emit_two(f, out, "or", in); break;
        case X86_XOR:     emit_two(f, out, "xor", in); break;
        case X86_CMP:     emit_two(f, out, "cmp", in); break;
        case X86_TEST:    emit_two(f, out, "test", in); break;
        case X86_MOVABS: {
            cm_text_puts(out, "\tmovabsq\t");
            emit_operand(f, out, &in->operands[1]);
            cm_text_puts(out, ", ");
            emit_operand(f, out, &in->operands[0]);
            cm_text_putc(out, '\n');
            break;
        }
        case X86_LEA: {
            cm_text_puts(out, "\tleaq\t");
            emit_operand(f, out, &in->operands[1]);
            cm_text_puts(out, ", ");
            emit_operand(f, out, &in->operands[0]);
            cm_text_putc(out, '\n');
            break;
        }
        case X86_MOVZX: case X86_MOVSX: {
            uint8_t ss = in->operands[1].size ? in->operands[1].size : 4;
            uint8_t ds = in->operands[0].size ? in->operands[0].size : 8;
            cm_text_putc(out, '\t');
            cm_text_puts(out, in->op == X86_MOVZX ? "movz" : "movs");
            cm_text_puts(out, size_suffix(ss));
            cm_text_puts(out, size_suffix(ds));
            cm_text_putc(out, '\t');
            emit_operand(f, out, &in->operands[1]);
            cm_text_puts(out, ", ");
            emit_operand(f, out, &in->operands[0]);
            cm_text_putc(out, '\n');
            break;
        }
        case X86_SAL: case X86_SAR: case X86_SHR: {
            const char *mn = in->op == X86_SAL ? "sal" : in->op == X86_SAR ? "sar" : "shr";
            uint8_t sz = in->operands[0].size ? in->operands[0].size : 8;
            cm_text_putc(out, '\t');
            cm_text_puts(out, mn); cm_text_puts(out, size_suffix(sz));
            cm_text_puts(out, "\t%cl, ");
            emit_operand(f, out, &in->operands[0]);
            cm_text_putc(out, '\n');
            break;
        }
        case X86_NEG: case X86_NOT: {
            uint8_t sz = in->operands[0].size ? in->operands[0].size : 8;
            cm_text_putc(out, '\t');
            cm_text_puts(out, in->op == X86_NEG ? "neg" : "not");
            cm_text_puts(out, size_suffix(sz)); cm_text_putc(out, '\t');
            emit_operand(f, out, &in->operands[0]);
            cm_text_putc(out, '\n');
            break;
        }
        case X86_CQO: {
            // Sign-extend RAX into RDX:RAX at the operand width: cltd (32-bit) or
            // cqto (64-bit). Width comes from the operand-0 size hint.
            uint8_t sz = (in->noperands && in->operands[0].size)
                             ? in->operands[0].size : 8;
            cm_text_puts(out, sz <= 4 ? "\tcltd\n" : "\tcqto\n");
            break;
        }
        case X86_XOR_RDX: cm_text_puts(out, "\txorl\t%edx, %edx\n"); break;
        case X86_IDIV: case X86_DIV: {
            uint8_t sz = in->operands[0].size ? in->operands[0].size : 8;
            cm_text_putc(out, '\t');
            cm_text_puts(out, in->op == X86_IDIV ? "idiv" : "div");
            cm_text_puts(out, size_suffix(sz)); cm_text_putc(out, '\t');
            emit_operand(f, out, &in->operands[0]);
            cm_text_putc(out, '\n');
            break;
        }
        case X86_SETCC: {
            uint8_t cc = (uint8_t)in->operands[1].u.imm;
            cm_text_puts(out, "\tset"); cm_text_puts(out, X64_CC[cc]);
            cm_text_putc(out, '\t');
            // set writes an 8-bit reg
            cm_mop b8 = in->operands[0]; b8.size = 1;
            emit_operand(f, out, &b8);
            cm_text_putc(out, '\n');
            break;
        }
        case X86_CMOVCC: {
            uint8_t cc = (uint8_t)in->operands[2].u.imm;
            uint8_t sz = in->operands[0].size ? in->operands[0].size : 4;
            cm_text_puts(out, "\tcmov"); cm_text_puts(out, X64_CC[cc]);
            cm_text_puts(out, size_suffix(sz)); cm_text_putc(out, '\t');
            emit_operand(f, out, &in->operands[1]);
            cm_text_puts(out, ", ");
            emit_operand(f, out, &in->operands[0]);
            cm_text_putc(out, '\n');
            break;
        }
        case X86_CALL: {
            cm_text_puts(out, "\tcall\t");
            if (in->operands[0].kind == CM_MOP_SYM) {
                cm_text_puts(out, in->operands[0].u.sym);
            } else {
                cm_text_putc(out, '*');
                emit_operand(f, out, &in->operands[0]);
            }
            cm_text_putc(out, '\n');
            break;
        }
        case X86_MOVSD_LOAD: case X86_MOVSD_STORE:
            cm_text_puts(out, "\tmovsd\t");
            emit_operand(f, out, &in->operands[1]);
            cm_text_puts(out, ", ");
            emit_operand(f, out, &in->operands[0]);
            cm_text_putc(out, '\n');
            break;
        case X86_MOVF_LOAD: case X86_MOVF_STORE: case X86_MOVF_RR: {
            uint8_t sz = in->operands[0].size ? in->operands[0].size : 8;
            if (in->op == X86_MOVF_STORE) sz = in->operands[1].size ? in->operands[1].size : 8;
            const char *mn = in->op == X86_MOVF_RR
                                 ? (sz == 4 ? "movaps" : "movapd")
                                 : (sz == 4 ? "movss" : "movsd");
            cm_text_putc(out, '\t'); cm_text_puts(out, mn); cm_text_putc(out, '\t');
            emit_operand(f, out, &in->operands[1]);
            cm_text_puts(out, ", ");
            emit_operand(f, out, &in->operands[0]);
            cm_text_putc(out, '\n');
            break;
        }
        case X86_FADD: case X86_FSUB: case X86_FMUL: case X86_FDIV: case X86_FXOR: {
            uint8_t sz = in->operands[0].size ? in->operands[0].size : 8;
            const char *base = in->op == X86_FADD ? "add" : in->op == X86_FSUB ? "sub"
                             : in->op == X86_FMUL ? "mul" : in->op == X86_FDIV ? "div" : "xor";
            cm_text_putc(out, '\t'); cm_text_puts(out, base);
            if (in->op == X86_FXOR) cm_text_puts(out, sz == 4 ? "ps" : "pd");
            else cm_text_puts(out, sz == 4 ? "ss" : "sd");
            cm_text_putc(out, '\t');
            emit_operand(f, out, &in->operands[1]);
            cm_text_puts(out, ", ");
            emit_operand(f, out, &in->operands[0]);
            cm_text_putc(out, '\n');
            break;
        }
        case X86_UCOMI: {
            uint8_t sz = in->operands[0].size ? in->operands[0].size : 8;
            cm_text_putc(out, '\t');
            cm_text_puts(out, sz == 4 ? "ucomiss" : "ucomisd");
            cm_text_putc(out, '\t');
            emit_operand(f, out, &in->operands[1]);
            cm_text_puts(out, ", ");
            emit_operand(f, out, &in->operands[0]);
            cm_text_putc(out, '\n');
            break;
        }
        case X86_CVTSI2F: {
            uint8_t fsz = in->operands[0].size ? in->operands[0].size : 8;
            uint8_t isz = in->operands[1].size ? in->operands[1].size : 4;
            cm_text_putc(out, '\t');
            cm_text_puts(out, fsz == 4 ? "cvtsi2ss" : "cvtsi2sd");
            cm_text_puts(out, isz == 8 ? "q\t" : "l\t");
            emit_operand(f, out, &in->operands[1]);
            cm_text_puts(out, ", ");
            emit_operand(f, out, &in->operands[0]);
            cm_text_putc(out, '\n');
            break;
        }
        case X86_CVTTF2SI: {
            uint8_t fsz = in->operands[1].size ? in->operands[1].size : 8;
            cm_text_putc(out, '\t');
            cm_text_puts(out, fsz == 4 ? "cvttss2si" : "cvttsd2si");
            cm_text_putc(out, '\t');
            emit_operand(f, out, &in->operands[1]);
            cm_text_puts(out, ", ");
            emit_operand(f, out, &in->operands[0]);
            cm_text_putc(out, '\n');
            break;
        }
        case X86_CVTF2F: {
            uint8_t dsz = in->operands[0].size ? in->operands[0].size : 8;
            cm_text_putc(out, '\t');
            cm_text_puts(out, dsz == 4 ? "cvtsd2ss" : "cvtss2sd");
            cm_text_putc(out, '\t');
            emit_operand(f, out, &in->operands[1]);
            cm_text_puts(out, ", ");
            emit_operand(f, out, &in->operands[0]);
            cm_text_putc(out, '\n');
            break;
        }
        case X86_MOVQ_TO_XMM: case X86_MOVQ_FROM_XMM: {
            uint8_t sz = in->op == X86_MOVQ_TO_XMM
                ? (in->operands[1].size ? in->operands[1].size : 8)
                : (in->operands[0].size ? in->operands[0].size : 8);
            cm_text_putc(out, '\t');
            cm_text_puts(out, sz == 4 ? "movd" : "movq");
            cm_text_putc(out, '\t');
            emit_operand(f, out, &in->operands[1]);
            cm_text_puts(out, ", ");
            emit_operand(f, out, &in->operands[0]);
            cm_text_putc(out, '\n');
            break;
        }
        case X86_JMP:
            cm_text_puts(out, "\tjmp\t");
            emit_operand(f, out, &in->operands[0]);
            cm_text_putc(out, '\n');
            break;
        case X86_JCC: {
            uint8_t cc = (uint8_t)in->operands[1].u.imm;
            cm_text_puts(out, "\tj"); cm_text_puts(out, X64_CC[cc]);
            cm_text_putc(out, '\t');
            emit_operand(f, out, &in->operands[0]);
            cm_text_putc(out, '\n');
            break;
        }
        case X86_INLINEASM:
            emit_inline_asm(f, out, in);
            break;
        case X86_RET:
            // handled by epilogue; explicit ret printed by caller wrapper.
            break;
        case CM_MIR_OP_RELOAD: {
            // operand[0]=preg(def), operand[1]=frame
            uint8_t sz = in->operands[0].size ? in->operands[0].size : 8;
            bool xmm = in->operands[0].kind == CM_MOP_PREG && in->operands[0].u.preg >= 16;
            cm_text_putc(out, '\t');
            if (xmm) cm_text_puts(out, sz == 4 ? "movss" : "movsd");
            else { cm_text_puts(out, "mov"); cm_text_puts(out, size_suffix(sz)); }
            cm_text_putc(out, '\t');
            emit_operand(f, out, &in->operands[1]);
            cm_text_puts(out, ", ");
            emit_operand(f, out, &in->operands[0]);
            if (in->comment) { cm_text_puts(out, "\t# "); cm_text_puts(out, in->comment); }
            cm_text_putc(out, '\n');
            break;
        }
        case CM_MIR_OP_SPILL: {
            // operand[0]=frame(def), operand[1]=preg
            uint8_t sz = in->operands[1].size ? in->operands[1].size : 8;
            bool xmm = in->operands[1].kind == CM_MOP_PREG && in->operands[1].u.preg >= 16;
            cm_text_putc(out, '\t');
            if (xmm) cm_text_puts(out, sz == 4 ? "movss" : "movsd");
            else { cm_text_puts(out, "mov"); cm_text_puts(out, size_suffix(sz)); }
            cm_text_putc(out, '\t');
            emit_operand(f, out, &in->operands[1]);
            cm_text_puts(out, ", ");
            emit_operand(f, out, &in->operands[0]);
            if (in->comment) { cm_text_puts(out, "\t# "); cm_text_puts(out, in->comment); }
            cm_text_putc(out, '\n');
            break;
        }
        default:
            break;
    }
}

// ---------------------------------------------------------------------------
// Function emission with standard rbp frame.
// ---------------------------------------------------------------------------
static void emit_epilogue(const cm_mir_func *f, cm_bytes *out,
                          const uint32_t *csr, int ncsr) {
    // Tear down the local area, restore callee-saved in reverse, then leave/ret.
    if (f->frame_size > 0) {
        cm_text_puts(out, "\taddq\t$");
        cm_text_u64(out, f->frame_size);
        cm_text_puts(out, ", %rsp\n");
    }
    for (int i = ncsr - 1; i >= 0; i--) {
        cm_text_puts(out, "\tpopq\t");
        cm_text_puts(out, X64_R64[csr[i]]);
        cm_text_putc(out, '\n');
    }
    cm_text_puts(out, "\tleave\n\tret\n");
}

void cm_x86_emit_func(const cm_mir_func *cf, cm_bytes *out) {
    cm_mir_func *f = (cm_mir_func *)cf;
    uint32_t csr[16]; int ncsr = callee_saved_list(f, csr);
    x86_pei(f, (uint32_t)ncsr);

    if (f->is_global) {
        cm_text_puts(out, "\t.globl\t");
        cm_text_puts(out, f->name);
        cm_text_putc(out, '\n');
    }
    cm_text_puts(out, "\t.type\t");
    cm_text_puts(out, f->name);
    cm_text_puts(out, ",@function\n");
    cm_text_puts(out, f->name);
    cm_text_puts(out, ":\n");

    // Prologue: standard rbp frame, push callee-saved, then reserve locals.
    cm_text_puts(out, "\tpushq\t%rbp\n\tmovq\t%rsp, %rbp\n");
    for (int i = 0; i < ncsr; i++) {
        cm_text_puts(out, "\tpushq\t");
        cm_text_puts(out, X64_R64[csr[i]]);
        cm_text_putc(out, '\n');
    }
    if (f->frame_size > 0) {
        cm_text_puts(out, "\tsubq\t$");
        cm_text_u64(out, f->frame_size);
        cm_text_puts(out, ", %rsp\n");
    }

    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_mir_block *b = f->blocks[bi];
        if (b->label) { cm_text_puts(out, b->label); cm_text_puts(out, ":\n"); }
        for (cm_mir_inst *in = b->first; in; in = in->next) {
            if (in->op == X86_RET) { emit_epilogue(f, out, csr, ncsr); continue; }
            emit_inst(f, out, in);
        }
    }
    cm_text_puts(out, "\t.size\t");
    cm_text_puts(out, f->name);
    cm_text_puts(out, ", .-");
    cm_text_puts(out, f->name);
    cm_text_putc(out, '\n');
}

[[nodiscard]] cm_status cm_x86_emit_module(cm_arena *a, const cm_target_desc *t,
                                           const cm_module *m, cm_bytes *out,
                                           cm_diag_engine *diag) {
    cm_text_puts(out, "\t.text\n");
    for (const cm_func *fn = m->funcs; fn; fn = fn->next) {
        if (!fn->is_definition) continue;
        cm_mir_func *mf = cm_x86_isel_func(a, t, fn, diag);
        if (!mf) return CM_ERR_INTERNAL;
        CM_TRY(cm_regalloc_run(mf, diag));
        (void)cm_peephole_run(mf);   // late peephole: drop post-regalloc no-ops
        (void)cm_sched_run(mf);      // local list scheduler (DEFAULT OFF: CM_SCHED)
        cm_x86_emit_func(mf, out);
        cm_text_putc(out, '\n');
    }
    return CM_OK;
}
