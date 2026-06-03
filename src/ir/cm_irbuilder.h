// cm_irbuilder.h — IRBuilder-style construction API (docs/05 §13).
//
// Insertion-point based builder. Each cm_build_* appends an instruction at the
// end of the current block, allocates the result value (with a dense unnamed id),
// and returns it (null result for void ops). The builder does NOT itself run the
// verifier; debug builds assert local preconditions, the verifier (§11) is the
// hard gate. Deterministic value numbering: result ids are dense in def order.
#ifndef CM_IR_CM_IRBUILDER_H
#define CM_IR_CM_IRBUILDER_H

#include "cm_ir.h"

typedef struct cm_builder cm_builder;

// Create a builder bound to `f`. Insert point starts unset; call set_insert.
[[nodiscard]] cm_builder *cm_builder_new(cm_func *f);
void cm_builder_set_insert(cm_builder *b, cm_block *bb);   // append at end of bb
[[nodiscard]] cm_block *cm_builder_block(const cm_builder *b);

// Attach a source location to the next instruction(s) built.
void cm_builder_set_loc(cm_builder *b, cm_loc loc);

// --- integer / bitwise (§5.1) ---------------------------------------------
[[nodiscard]] cm_value *cm_build_add (cm_builder *b, const cm_value *x, const cm_value *y, uint32_t flags);
[[nodiscard]] cm_value *cm_build_sub (cm_builder *b, const cm_value *x, const cm_value *y, uint32_t flags);
[[nodiscard]] cm_value *cm_build_mul (cm_builder *b, const cm_value *x, const cm_value *y, uint32_t flags);
[[nodiscard]] cm_value *cm_build_udiv(cm_builder *b, const cm_value *x, const cm_value *y, uint32_t flags);
[[nodiscard]] cm_value *cm_build_sdiv(cm_builder *b, const cm_value *x, const cm_value *y, uint32_t flags);
[[nodiscard]] cm_value *cm_build_urem(cm_builder *b, const cm_value *x, const cm_value *y);
[[nodiscard]] cm_value *cm_build_srem(cm_builder *b, const cm_value *x, const cm_value *y);
[[nodiscard]] cm_value *cm_build_and (cm_builder *b, const cm_value *x, const cm_value *y);
[[nodiscard]] cm_value *cm_build_or  (cm_builder *b, const cm_value *x, const cm_value *y);
[[nodiscard]] cm_value *cm_build_xor (cm_builder *b, const cm_value *x, const cm_value *y);
[[nodiscard]] cm_value *cm_build_shl (cm_builder *b, const cm_value *x, const cm_value *y, uint32_t flags);
[[nodiscard]] cm_value *cm_build_lshr(cm_builder *b, const cm_value *x, const cm_value *y, uint32_t flags);
[[nodiscard]] cm_value *cm_build_ashr(cm_builder *b, const cm_value *x, const cm_value *y, uint32_t flags);

// --- floating (§5.2) -------------------------------------------------------
[[nodiscard]] cm_value *cm_build_fadd(cm_builder *b, const cm_value *x, const cm_value *y, uint32_t flags);
[[nodiscard]] cm_value *cm_build_fsub(cm_builder *b, const cm_value *x, const cm_value *y, uint32_t flags);
[[nodiscard]] cm_value *cm_build_fmul(cm_builder *b, const cm_value *x, const cm_value *y, uint32_t flags);
[[nodiscard]] cm_value *cm_build_fdiv(cm_builder *b, const cm_value *x, const cm_value *y, uint32_t flags);
[[nodiscard]] cm_value *cm_build_fneg(cm_builder *b, const cm_value *x, uint32_t flags);

// --- comparisons (§5.3) ----------------------------------------------------
[[nodiscard]] cm_value *cm_build_icmp(cm_builder *b, cm_icmp_pred p, const cm_value *x, const cm_value *y);
[[nodiscard]] cm_value *cm_build_fcmp(cm_builder *b, cm_fcmp_pred p, const cm_value *x, const cm_value *y);

// --- casts (§5.4) ----------------------------------------------------------
[[nodiscard]] cm_value *cm_build_cast(cm_builder *b, cm_opcode op,
                                      const cm_value *x, const cm_type *to);

// --- memory (§5.6) ---------------------------------------------------------
[[nodiscard]] cm_value *cm_build_alloca(cm_builder *b, const cm_type *elt,
                                        const cm_value *count /*nullable*/, uint32_t align);
[[nodiscard]] cm_value *cm_build_load (cm_builder *b, const cm_type *t,
                                       const cm_value *p, uint32_t align, uint32_t flags);
void                    cm_build_store(cm_builder *b, const cm_value *v,
                                       const cm_value *p, uint32_t align, uint32_t flags);

// --- gep (§5.7) ------------------------------------------------------------
[[nodiscard]] cm_value *cm_build_gep(cm_builder *b, const cm_type *elt, const cm_value *base,
                                     const cm_value *const *idx, uint32_t nidx, uint32_t flags);

// --- select / call (§5.8) --------------------------------------------------
[[nodiscard]] cm_value *cm_build_select(cm_builder *b, const cm_value *cond,
                                        const cm_value *t, const cm_value *f);
[[nodiscard]] cm_value *cm_build_call(cm_builder *b, const cm_type *fnty, const cm_value *callee,
                                      const cm_value *const *args, uint32_t nargs,
                                      cm_block *unwind_to /*nullable*/);

// --- phi (§6) --------------------------------------------------------------
// Build a phi with `nedges` incoming (value, pred) pairs. Result type is `t`.
[[nodiscard]] cm_value *cm_build_phi(cm_builder *b, const cm_type *t,
                                     const cm_phi_edge *edges, uint32_t nedges);

// --- terminators (§5.9) ----------------------------------------------------
void cm_build_ret  (cm_builder *b, const cm_value *v /*nullable for void*/);
void cm_build_br   (cm_builder *b, cm_block *dest);
void cm_build_condbr(cm_builder *b, const cm_value *cond, cm_block *t, cm_block *f);
void cm_build_switch(cm_builder *b, const cm_value *v, cm_block *default_dest,
                     const cm_switch_case *cases, uint32_t ncases);
void cm_build_unreachable(cm_builder *b);
// GNU extended inline asm. `payload` is arena-owned (constraints/clobbers/labels);
// `ops` are the output destination pointers (first payload->noutputs) followed by
// the input values.
void cm_build_inline_asm(cm_builder *b, const cm_ir_asm *payload,
                         const cm_value *const *ops, uint32_t nops);

#endif // CM_IR_CM_IRBUILDER_H
