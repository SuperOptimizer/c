// cm_x86.h — x86-64 backend opcode space (private to the x86 backend).
//
// The MIR `op` field for x86-64 functions draws from this enum. The emitter
// (cm_x86_emit.c) maps each to an AT&T mnemonic; isel (cm_x86_isel.c) produces
// them. Suffixless here; the emitter appends the b/w/l/q size suffix from the
// operand size. Kept private so the shared MIR/regalloc stay target-neutral.
#ifndef CM_CODEGEN_CM_X86_H
#define CM_CODEGEN_CM_X86_H

#include <stdint.h>

#include "cm_bytesink.h"   // cm_bytes

typedef struct cm_mir_func cm_mir_func;
typedef struct cm_mir_asm  cm_mir_asm;

// Substitute an inline-asm template into final AT&T text (post-regalloc).
// Implemented in cm_x86_emit.c; shared with the object encoder.
void cm_x86_inline_asm_text(const cm_mir_func *f, const cm_mir_asm *ma, cm_bytes *o);

// x86-64 physreg ids (must match cm_target.c layout).
enum {
    X64_RAX=0, X64_RCX, X64_RDX, X64_RBX, X64_RSP, X64_RBP, X64_RSI, X64_RDI,
    X64_R8, X64_R9, X64_R10, X64_R11, X64_R12, X64_R13, X64_R14, X64_R15,
};

typedef enum cm_x86_op : uint16_t {
    X86_NOP = 0,
    X86_MOV,        // mov  src -> dst   (operand0 = dst def, operand1 = src use)
    X86_MOVABS,     // movabs imm64 -> reg
    X86_MOVZX,      // zero-extend
    X86_MOVSX,      // sign-extend
    X86_LEA,        // lea  mem -> reg
    X86_ADD, X86_SUB, X86_IMUL,
    X86_AND, X86_OR, X86_XOR,
    X86_SAL, X86_SAR, X86_SHR,
    X86_NEG, X86_NOT,
    X86_CQO,        // sign-extend rax->rdx:rax (for idiv)
    X86_XOR_RDX,    // zero rdx (for div) -- pseudo: xor %edx,%edx
    X86_IDIV, X86_DIV,
    X86_CMP, X86_TEST,
    X86_CMOVCC,     // operand[0]=dst(def,use), operand[1]=src, operand[2]=imm cc
    X86_SETCC,      // operand[0]=dst(8-bit), payload = condition code in imm
    X86_PUSH, X86_POP,
    X86_CALL,
    X86_RET,
    X86_JMP,        // operand[0] = label
    X86_JCC,        // operand[0] = label, operand[1] = imm condition code
    // ---- SSE moves used ONLY on the aggregate (SysV SSE-eightbyte) path ----
    // These move an 8-byte eightbyte between memory and a *fixed* xmm physreg
    // (xmm0..7). They never reference vregs, so the integer regallocator needs
    // no XMM class. operand[0]=dst, operand[1]=src (MIR convention).
    X86_MOVSD_LOAD,  // movsd  mem/frame -> xmm   (operand0=preg xmm, operand1=mem/frame)
    X86_MOVSD_STORE, // movsd  xmm -> mem/frame   (operand0=mem/frame, operand1=preg xmm)
    // ---- scalar floating-point (SSE/SSE2) -----------------------------------
    // These operate on XMM-class vregs/pregs. The size field on the operands
    // selects single (4) vs double (8) precision -> movss/movsd, addss/addsd...
    X86_MOVF_LOAD,   // movss/movsd  mem -> xmm   (operand0=xmm def, operand1=mem)
    X86_MOVF_STORE,  // movss/movsd  xmm -> mem   (operand0=mem,     operand1=xmm use)
    X86_MOVF_RR,     // movaps/movapd reg<-reg copy between xmm (is_move)
    X86_FADD, X86_FSUB, X86_FMUL, X86_FDIV,   // addss/sd ...; op0=def+use, op1=use
    X86_FXOR,        // xorps/xorpd  (sign-flip / zero of xmm)
    X86_UCOMI,       // ucomiss/ucomisd  op0=use, op1=use  (sets EFLAGS)
    X86_CVTSI2F,     // cvtsi2ss/sd   gpr -> xmm   (op0=xmm def, op1=gpr use; size=fp sz)
    X86_CVTTF2SI,    // cvttss/sd2si  xmm -> gpr   (op0=gpr def, op1=xmm use)
    X86_CVTF2F,      // cvtss2sd / cvtsd2ss  (op0=xmm def, op1=xmm use; sizes differ)
    X86_MOVQ_TO_XMM, // movq/movd gpr -> xmm  (op0=xmm def, op1=gpr use)
    X86_MOVQ_FROM_XMM,// movq/movd xmm -> gpr (op0=gpr def, op1=xmm use)
    X86_INLINEASM,    // GNU extended inline asm; aux = cm_mir_asm*
    X86__COUNT,
} cm_x86_op;

// Condition codes (encoded into the SETCC/JCC imm operand). Values are the
// suffix index used by the emitter's CC name table.
typedef enum cm_x86_cc : uint8_t {
    X86_CC_E=0, X86_CC_NE, X86_CC_L, X86_CC_LE, X86_CC_G, X86_CC_GE,
    X86_CC_B, X86_CC_BE, X86_CC_A, X86_CC_AE,
} cm_x86_cc;

#endif // CM_CODEGEN_CM_X86_H
