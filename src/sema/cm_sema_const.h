// cm_sema_const.h — Area D internal: constant-expression evaluator shared surface
// (docs/04 §8.5, §8.6, §8.7).
//
// Private to the sema constant/initializer area. Exposes the tagged constant
// value used by the evaluator and a handful of helpers the initializer checker
// (cm_sema_init.c) reuses so it does not re-walk the fold logic. NOT part of the
// public sema seam (cm_sema.h owns that). Determinism: every value flows through
// cm_apint/cm_apfloat; nothing here touches host long double / strtod / printf.
#ifndef CM_SEMA_CM_SEMA_CONST_H
#define CM_SEMA_CM_SEMA_CONST_H

#include <stdbool.h>
#include <stdint.h>

#include "cm_sema.h"

// A folded constant value. `kind` selects which arm is live. ADDRESS models an
// address-constant (object/function/string-literal designator + integer byte
// offset) so &arr[3], (char*)0 + 5, and "abc" can be checked in static contexts
// (docs/04 §8.5 context 4) without being foldable to a pure integer.
typedef enum : uint8_t {
    CM_CV_INT = 0,     // integer-constant-expression value
    CM_CV_FLOAT,       // arithmetic (floating) constant value
    CM_CV_ADDRESS,     // address constant (base + offset); not a pure integer
} cm_const_kind;

typedef struct {
    cm_const_kind kind;
    cm_apint      i;        // CM_CV_INT (and the byte offset for CM_CV_ADDRESS)
    cm_apfloat    f;        // CM_CV_FLOAT
    // CM_CV_ADDRESS base designator (the AST node naming the object / string lit
    // / function whose address is taken), or null for a null-pointer-constant
    // cast to a pointer (e.g. (int*)0).
    cm_ast_node  *base;
} cm_const_value;

// Evaluate `expr` to a folded constant value. Returns true on success. When
// `require_int` is set, a non-integer (float/address) result yields false and (if
// `emit`) an "integer constant expression required" diagnostic. `emit` controls
// whether hard errors (overflow in a required-ICE context, division by zero) are
// reported; the initializer checker probes with emit=false then commits with
// emit=true. Shared by both eval hooks and the initializer checker.
[[nodiscard]] bool cm_sema_fold(cm_sema *s, cm_ast_node *expr, bool require_int,
                                bool emit, cm_const_value *out);

// Pick the cm_apfloat format that models a (canonical) floating cm_type on the
// active target (binary32/64 or the target's long-double representation).
[[nodiscard]] cm_apfloat_format cm_sema_float_format(cm_sema *s, cm_type *t);

// Width/signedness an integer cm_type evaluates at (its target size in bits and
// signedness). Returns false for non-integer types.
[[nodiscard]] bool cm_sema_int_repr(cm_sema *s, cm_type *t, uint16_t *width_out,
                                    bool *signed_out);

#endif // CM_SEMA_CM_SEMA_CONST_H
