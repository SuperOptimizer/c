// cm_arm64.h — arm64 (AArch64) AAPCS backend: CMIR -> arm64 MIR -> -S text.
//
// PHASE 2 PART C of M4. Consumes the target-neutral MIR (cm_mir.h) and the
// arm64 cm_target_desc (cm_target_arm64_linux). Produces AAPCS-conformant code
// at -O0 in standard gas/UAL syntax that `clang -target aarch64-linux-gnu -c`
// assembles into a static Linux ELF (linked with ld.lld).
//
// Design (docs/07 §3-§6): instruction selection lowers CMIR to arm64 MIR whose
// `op` field uses the cm_arm64_op enum below (the cm_mir.h `op` member is a
// backend-defined uint16). At -O0 we use a memory-of-everything model: each
// CMIR value lives in a frame slot; operands are loaded into scratch x-regs,
// the operation runs, the result is stored back. This is trivially correct
// (no register pressure, no interference) and meets the M4 exec-conformance
// gate. PEI (§6) lays out the AAPCS frame: 16-byte SP alignment, FP(x29)/LR(x30)
// save, callee-saved x19-x28 as needed.
#ifndef CM_CODEGEN_CM_ARM64_H
#define CM_CODEGEN_CM_ARM64_H

#include <stdbool.h>
#include <stdint.h>

#include "cm_mir.h"
#include "cm_target.h"
#include "cm_bytesink.h"

typedef struct cm_module cm_module;          // src/ir/cm_ir.h
typedef struct cm_func cm_func;              // src/ir/cm_ir.h
typedef struct cm_diag_engine cm_diag_engine;// src/diag/cm_diag_engine.h

// Substitute an inline-asm template into final UAL text (operands are pinned
// pregs at isel). Implemented in cm_arm64_emit.c; shared with the object encoder.
void cm_arm64_inline_asm_text(cm_bytes *o, const cm_mir_func *mf,
                              const cm_mir_asm *ma);

// ---------------------------------------------------------------------------
// arm64 MIR opcodes (stored in cm_mir_inst.op). UAL spelling is in the emitter.
// Width (32 vs 64) is carried by operand `size` (4 => w-regs, 8 => x-regs).
// ---------------------------------------------------------------------------
typedef enum cm_arm64_op : uint16_t {
    A64_INVALID = 0,

    // moves / immediates
    A64_MOV,        // dst, src        (reg<-reg)
    A64_MOVZ,       // dst, #imm16 (lsl s)   zero-fill move
    A64_MOVK,       // dst, #imm16 (lsl s)   keep, insert
    A64_MOVN,       // dst, #imm16 (lsl s)   move NOT
    A64_ADR,        // dst, symbol     (PC-relative page+lo via ADRP/ADD pseudo)

    // memory
    A64_LDR,        // dst, [base, #disp]    (size selects w/x; signed loads via _S)
    A64_LDRB, A64_LDRH,           // unsigned byte/half load
    A64_LDRSB, A64_LDRSH, A64_LDRSW, // signed loads
    A64_STR,        // src, [base, #disp]
    A64_STRB, A64_STRH,

    // integer ALU (reg, reg) -> reg ; or (reg, #imm) when last op is IMM
    A64_ADD, A64_SUB, A64_MUL,
    A64_SDIV, A64_UDIV,
    A64_MSUB,       // dst = a - b*c   (used to synthesize rem)
    A64_AND, A64_ORR, A64_EOR,
    A64_LSL, A64_LSR, A64_ASR,
    A64_NEG,        // dst = -src

    // sign/zero extend (within GPR): handled via SXTB/SXTH/SXTW / UXTB/...
    A64_SXTB, A64_SXTH, A64_SXTW,
    A64_UXTB, A64_UXTH, A64_UXTW,   // UXTW = mov w (zero upper)

    // compare + conditional set
    A64_CMP,        // a, b   (sets NZCV)
    A64_CMP_IMM,    // a, #imm
    A64_CSET,       // dst, cond  (1 if cond else 0)
    A64_CSEL,       // dst, a, b, cond  (dst = cond ? a : b)

    // control flow
    A64_B,          // unconditional branch -> label operand
    A64_BCOND,      // b.<cond> -> label operand (cond in inst-level field via op)
    A64_CBZ,        // cbz reg, label
    A64_CBNZ,       // cbnz reg, label
    A64_BL,         // bl symbol
    A64_BLR,        // blr reg
    A64_RET,        // ret (x30)

    // ---- scalar floating-point (FP/SIMD, AAPCS) ----------------------------
    // Operate on FPR-class (v) registers. Operand size selects single (4 -> s)
    // vs double (8 -> d) precision.
    A64_FMOV,       // fmov dst, src   reg<-reg (v<-v)        (size selects s/d)
    A64_LDRF,       // ldr  v, [base,#disp]   (size selects s/d FP load)
    A64_STRF,       // str  v, [base,#disp]   (size selects s/d FP store)
    A64_FADD, A64_FSUB, A64_FMUL, A64_FDIV,   // dst, a, b   (3 reg operands)
    A64_FNEG,       // fneg dst, src
    A64_FCMP,       // fcmp a, b  (sets NZCV)
    A64_SCVTF,      // scvtf v, x   integer -> fp   (op1 size = int width)
    A64_UCVTF,      // ucvtf v, x   unsigned int -> fp
    A64_FCVTZS,     // fcvtzs x, v  fp -> signed int (truncate)
    A64_FCVTZU,     // fcvtzu x, v  fp -> unsigned int (truncate)
    A64_FCVT,       // fcvt  dst, src   precision convert (s<->d via sizes)
    A64_FMOV_F2I,   // fmov x, d / w, s   bit-copy FP -> GPR (constant materialize)
    A64_FMOV_I2F,   // fmov d, x / s, w   bit-copy GPR -> FP

    // structural pseudos (consumed by PEI/emitter; emit raw)
    A64_PROLOGUE,   // placeholder, replaced by PEI
    A64_EPILOGUE,   // placeholder, replaced by PEI

    A64_INLINEASM,  // GNU extended inline asm; aux = cm_mir_asm*

    A64__COUNT,
} cm_arm64_op;

// Condition codes (subset used at -O0). Stored in the implicit_defs high bits
// is avoided; instead BCOND/CSET carry the cond in a dedicated channel: we pack
// it into operand[0] for CSET/BCOND as an IMM with these values.
typedef enum cm_arm64_cc : uint8_t {
    A64CC_EQ = 0, A64CC_NE,
    A64CC_LT, A64CC_LE, A64CC_GT, A64CC_GE,   // signed
    A64CC_LO, A64CC_LS, A64CC_HI, A64CC_HS,   // unsigned (lower/.. higher/..)
} cm_arm64_cc;

// ---------------------------------------------------------------------------
// Pipeline entry points.
// ---------------------------------------------------------------------------

// Instruction selection: lower one CMIR function to a fully register-assigned,
// PEI-complete arm64 cm_mir_func (ready for emission). At -O0 this performs the
// memory-of-everything lowering and frame layout internally; `diag` (nullable)
// receives any lowering diagnostics. Returns null on unsupported construct.
[[nodiscard]] cm_mir_func *cm_arm64_isel_func(cm_arena *a, const cm_target_desc *t,
                                              cm_func *fn, cm_diag_engine *diag);

// Prologue/epilogue insertion + frame finalization (AAPCS §6). Idempotent;
// isel calls it, exposed for testing.
void cm_arm64_run_pei(cm_mir_func *mf);

// Emit a complete arm64 assembly module (UAL / gas syntax) for `m` into `out`
// via cm_textout. Deterministic and byte-stable. clang -target
// aarch64-linux-gnu -c must assemble the result. Returns false on failure.
[[nodiscard]] bool cm_arm64_emit_module(cm_arena *a, const cm_target_desc *t,
                                        cm_module *m, cm_bytes *out,
                                        cm_diag_engine *diag);

// Emit a single already-lowered machine function (used by emit_module and tests).
void cm_arm64_emit_func(const cm_mir_func *mf, cm_bytes *out);

#endif // CM_CODEGEN_CM_ARM64_H
