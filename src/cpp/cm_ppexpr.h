// cm_ppexpr.h — the #if / #elif controlling-expression evaluator (docs/04 §4.7).
//
// Phase 4 conditional inclusion evaluates a preprocessor constant-expression in
// the widest integer types (intmax_t / uintmax_t), with the full C operator set
// and precedence: ?:  ||  &&  |  ^  &  ==  !=  <  <=  >  >=  <<  >>  +  -  *  /
// %  and the unary +  -  ~  !  operators (docs/04 §4.7). This module is the pure
// arithmetic evaluator over an ALREADY-PREPARED pp-token run: the directive layer
// has, in order (docs/04 §4.7):
//   1. handled `defined X` / `defined(X)` (BEFORE macro expansion of the operand),
//   2. handled __has_include / __has_include_next / __has_embed / __has_attribute
//      / __has_c_attribute / __has_builtin / __has_feature / __has_extension,
//   3. macro-expanded the remaining line,
//   4. replaced surviving identifiers with 0 (true->1 / false->0 in C23).
// So by the time tokens reach here they are numbers, char-constants, and
// punctuators only — every identifier has already become a literal. This keeps
// the evaluator a clean, testable, deterministic arithmetic engine.
//
// All diagnostics flow through the M0 diag engine (docs/03). Char constants are
// evaluated to their (target-independent here: value as a small integer) numeric
// value; full target char semantics live in §5 phase-5 and are out of scope for
// the #if integer engine, which only needs the numeric value.
#ifndef CM_CPP_CM_PPEXPR_H
#define CM_CPP_CM_PPEXPR_H

#include <stddef.h>
#include <stdint.h>

#include "cm_status.h"
#include "cm_interner.h"
#include "cm_diag_engine.h"
#include "cm_loc.h"
#include "cm_pptok.h"
#include "cm_lex.h"   // cm_langopts

// The widest integer the #if engine computes in (docs/04 §4.7). We use 64-bit
// two's-complement as intmax_t/uintmax_t (our targets are LP64, docs/13 §07);
// signedness is tracked alongside the bit pattern.
typedef struct {
    uint64_t bits;     // two's-complement bit pattern of the value
    bool     is_unsigned;
} cm_ppexpr_val;

// Evaluate the controlling expression in `toks[0..n)` (a prepared run: see the
// file header). On success sets *out_true to whether the value is non-zero (the
// #if take/skip decision) and, if `out_val` is non-null, the full evaluated
// value. `at` is the directive location used for diagnostics when the run is
// empty or malformed. `lo` selects C23 semantics where they differ.
//
// Never aborts on malformed input: a syntax error (e.g. a stray operator, an
// empty expression, an unbalanced paren) is reported via `dg` and the result is
// a defined recovery value (false) so the directive layer can continue. Returns
// CM_OK on a well-formed expression and CM_ERR_PARSE when it had to recover from
// a syntax error (the take/skip decision in *out_true is still valid: false).
[[nodiscard]] cm_status cm_ppexpr_eval(const cm_pptok *toks, size_t n,
                                       const cm_langopts *lo,
                                       cm_interner *in, cm_diag_engine *dg,
                                       cm_loc at,
                                       bool *out_true, cm_ppexpr_val *out_val);

// Parse and evaluate ONE pp-number token's integer value into `*out` (the same
// routine the evaluator uses for primaries). Returns CM_OK on a valid integer
// pp-number, CM_ERR_PARSE on a malformed/float one (diagnosed via `dg`). Exposed
// for the directive layer's `#line` digit-sequence handling and for tests.
[[nodiscard]] cm_status cm_ppexpr_parse_int(const cm_pptok *tok,
                                            cm_interner *in, cm_diag_engine *dg,
                                            cm_ppexpr_val *out);

#endif // CM_CPP_CM_PPEXPR_H
