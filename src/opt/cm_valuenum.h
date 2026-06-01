// cm_valuenum.h — deterministic structural value-numbering key for cse/gvn.
//
// A value number (VN) is a dense uint32 assigned to each SSA value such that two
// values with the same VN are provably equal for all defined executions. The key
// for a pure instruction is (opcode, type, sub-payload, operand VNs); commutative
// opcodes canonicalize their two operand VNs (ascending) so `a+b` and `b+a` get
// one number. Determinism (docs/06 §4.8, §6.4): the structural hash is used for
// *bucketing only*; assignment and replacement order is the stable IR walk order.
#ifndef CM_OPT_CM_VALUENUM_H
#define CM_OPT_CM_VALUENUM_H

#include <stdint.h>

#include "cm_ir.h"

typedef struct cm_vn_table cm_vn_table;

// Create a value-numbering table on `arena`. `nvalues` is an upper bound on the
// number of distinct SSA values that will be numbered (function value-id span).
[[nodiscard]] cm_vn_table *cm_vn_new(cm_arena *arena, uint32_t nvalues);

// Get (assigning if new) the value number of a leaf value: a constant, argument,
// global, block param, or any value treated as opaque (e.g. a load result, a
// phi). Equal leaves (same cm_value*) share a number; distinct opaque values get
// distinct numbers. Constants with identical (kind,type,bits) share a number.
[[nodiscard]] uint32_t cm_vn_leaf(cm_vn_table *t, const cm_value *v);

// Compute the value number for a PURE instruction `i` whose operands have
// already been numbered. If a congruent expression was previously interned,
// returns its (existing) number and sets *is_new=false; otherwise interns a new
// number bound to `i->result` and sets *is_new=true. The instruction MUST be a
// pure VN candidate (cm_opt_inst_is_pure_vn_candidate). Returns CM_VN_OPAQUE for
// instructions that must be treated opaquely.
#define CM_VN_OPAQUE UINT32_MAX
[[nodiscard]] uint32_t cm_vn_expr(cm_vn_table *t, const cm_inst *i,
                                  const uint32_t *operand_vns,
                                  bool *is_new);

// The representative value for a value number (the first value interned with it),
// or null if none. Used to find the dominating equivalent to replace with.
[[nodiscard]] const cm_value *cm_vn_leader(const cm_vn_table *t, uint32_t vn);

// Override/record the leader value for a value number (cse/gvn set this to the
// dominating definition they choose as the canonical representative).
void cm_vn_set_leader(cm_vn_table *t, uint32_t vn, const cm_value *v);

#endif // CM_OPT_CM_VALUENUM_H
