// cm_apfloat.h — IEEE-754 constant-float evaluator (docs/04 §8.5).
//
// A target-faithful, host-independent floating evaluator for constant folding
// and diagnostics. We model the value as a decomposed IEEE-754 datum (sign,
// biased-or-unbiased exponent, significand) parameterized by a FORMAT so the
// same code serves binary32/binary64 and a binary128/f80 *representation*
// placeholder. Arithmetic is implemented exactly for binary32/binary64 by
// computing in a wider internal form and rounding to the target format with
// round-to-nearest-even; wider formats are representable and parse/print, with
// arithmetic conservatively performed at binary64 precision (docs note: full
// f80/f128 arithmetic deferred — the TYPE must round-trip, which it does).
//
// DETERMINISM: NO host strtod / printf("%g"). Parsing is our own decimal/hex
// scanner; printing is the shortest-round-trip formatter in cm_textout. Values
// that affect output or diagnostics never touch host long double.
#ifndef CM_SUPPORT_CM_APFLOAT_H
#define CM_SUPPORT_CM_APFLOAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_bytesink.h"
#include "cm_status.h"

// The supported formats (docs/04 §7.1 floating zoo).
typedef enum : uint8_t {
    CM_APFLOAT_BINARY32 = 0,   // float
    CM_APFLOAT_BINARY64,       // double
    CM_APFLOAT_X87_F80,        // long double on x86-64 (80-bit ext)
    CM_APFLOAT_BINARY128,      // long double on arm64 (IEEE quad)
} cm_apfloat_format;

// IEEE-754 rounding mode (translation-time; default RNE per docs/04 §8.5).
typedef enum : uint8_t {
    CM_RM_NEAREST_EVEN = 0,
    CM_RM_TOWARD_ZERO,
    CM_RM_TOWARD_POS,
    CM_RM_TOWARD_NEG,
} cm_rounding_mode;

// Value category for fast classification.
typedef enum : uint8_t {
    CM_FP_ZERO = 0, CM_FP_NORMAL, CM_FP_SUBNORMAL, CM_FP_INF, CM_FP_NAN,
} cm_fp_class;

// The decomposed value. We carry the exact binary64 bit pattern as the working
// representation (sufficient for binary32/binary64 exactness and a faithful,
// if conservative, stand-in for the wider formats), plus the declared `format`
// so casts/printing know the target precision. `bits` is the IEEE bit pattern
// in the value's own format for 32/64; for the wide formats it holds the
// binary64 approximation used for arithmetic.
typedef struct {
    cm_apfloat_format format;
    bool              is_neg;
    cm_fp_class       cls;
    // Working value as a binary64 datum (host-independent: we only ever inspect
    // its IEEE fields, never feed it to host printf for output).
    uint64_t          bits64;   // IEEE-754 binary64 encoding of the magnitude+sign
} cm_apfloat;

// --- construction -----------------------------------------------------------
[[nodiscard]] cm_apfloat cm_apfloat_zero(cm_apfloat_format fmt, bool is_neg);
[[nodiscard]] cm_apfloat cm_apfloat_inf(cm_apfloat_format fmt, bool is_neg);
[[nodiscard]] cm_apfloat cm_apfloat_nan(cm_apfloat_format fmt);
// From a host double bit pattern is intentionally NOT exposed for output paths;
// this from-i64 helper is for exact small integers used in folding only.
[[nodiscard]] cm_apfloat cm_apfloat_from_i64(int64_t v, cm_apfloat_format fmt);

// --- parsing (own scanner; NOT host strtod) ---------------------------------
// Parse a C decimal floating literal (e.g. "3.14", "1e-9", "1.") without suffix.
[[nodiscard]] cm_status cm_apfloat_from_decimal(const char *s, size_t len,
                                                cm_apfloat_format fmt,
                                                cm_rounding_mode rm,
                                                cm_apfloat *out);
// Parse a C hex floating literal (e.g. "0x1.8p3"); `s` INCLUDES the 0x prefix.
[[nodiscard]] cm_status cm_apfloat_from_hex(const char *s, size_t len,
                                            cm_apfloat_format fmt,
                                            cm_rounding_mode rm,
                                            cm_apfloat *out);

// --- arithmetic (RNE; result re-rounded to fmt of `a`) ----------------------
// Operands must share format. Wider-than-binary64 formats fold at binary64
// precision (conservative; documented).
[[nodiscard]] cm_apfloat cm_apfloat_add(cm_apfloat a, cm_apfloat b, cm_rounding_mode rm);
[[nodiscard]] cm_apfloat cm_apfloat_sub(cm_apfloat a, cm_apfloat b, cm_rounding_mode rm);
[[nodiscard]] cm_apfloat cm_apfloat_mul(cm_apfloat a, cm_apfloat b, cm_rounding_mode rm);
[[nodiscard]] cm_apfloat cm_apfloat_div(cm_apfloat a, cm_apfloat b, cm_rounding_mode rm);
[[nodiscard]] cm_apfloat cm_apfloat_neg(cm_apfloat a);

// Re-round/convert to a different format.
[[nodiscard]] cm_apfloat cm_apfloat_convert(cm_apfloat a, cm_apfloat_format fmt,
                                            cm_rounding_mode rm);

// --- predicates / compare ----------------------------------------------------
[[nodiscard]] cm_fp_class cm_apfloat_classify(cm_apfloat a);
[[nodiscard]] bool cm_apfloat_is_zero(cm_apfloat a);
[[nodiscard]] bool cm_apfloat_is_nan(cm_apfloat a);
[[nodiscard]] bool cm_apfloat_is_inf(cm_apfloat a);
// IEEE total-order-free numeric compare. Returns -1/0/1; returns 2 if either is
// NaN (unordered). Callers map 2 to "false" for all of <,>,<=,>=,==.
[[nodiscard]] int  cm_apfloat_cmp(cm_apfloat a, cm_apfloat b);

// --- conversion to integer (for (int)float folding) -------------------------
// Truncating conversion to a signed/unsigned host i64/u64. Returns false if the
// value is NaN/Inf or out of range (caller diagnoses the UB/overflow site).
[[nodiscard]] bool cm_apfloat_to_i64(cm_apfloat a, int64_t *out);
[[nodiscard]] bool cm_apfloat_to_u64(cm_apfloat a, uint64_t *out);

// --- stringification (shortest round-trip, via cm_textout) ------------------
// Appends a shortest-round-trip decimal rendering of `a` to `b`.
void cm_apfloat_to_string(cm_apfloat a, cm_bytes *b);

#endif // CM_SUPPORT_CM_APFLOAT_H
