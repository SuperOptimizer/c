// cm_apint.h — width-tracked arbitrary-precision integer (docs/04 §8.5).
//
// The constant-expression evaluator's integer core. A cm_apint is a (width,
// signedness, magnitude) triple where the magnitude is held in a fixed-capacity
// little-endian array of 64-bit limbs. Width is in BITS (1..CM_APINT_MAX_BITS),
// matching _BitInt(N)/__int128/intmax_t needs. All arithmetic is performed at
// the value's declared width with two's-complement wrap, and overflow is
// reported out-of-band so callers (UAC, ICE contexts) can react.
//
// DETERMINISM (docs/02 §7, docs/13 §00-OQ4): the representation and every
// operation are host-independent — no host wide integer, no printf. Decimal/hex
// stringification routes through cm_textout's byte sink. cm_apint is a VALUE
// type (passed/returned by value); it owns no heap and needs no arena.
#ifndef CM_SUPPORT_CM_APINT_H
#define CM_SUPPORT_CM_APINT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_bytesink.h"
#include "cm_status.h"

// Generous upper bound: covers __int128 and a healthy _BitInt(N). 4096 bits is
// well above any sane BITINT_MAXWIDTH the frontend will accept (07 caps lower).
#define CM_APINT_MAX_BITS  4096u
#define CM_APINT_LIMB_BITS 64u
#define CM_APINT_MAX_LIMBS ((CM_APINT_MAX_BITS + CM_APINT_LIMB_BITS - 1u) / CM_APINT_LIMB_BITS)

// A width-tracked integer value. `limbs` is little-endian (limbs[0] is least
// significant). Bits at and above `width` are kept ZERO in the canonical form
// (the value is normalized after every operation); `is_signed` selects how the
// top bit of the `width`-bit field is interpreted on extension/compare/print.
typedef struct {
    uint16_t width;       // value width in bits (1..CM_APINT_MAX_BITS)
    bool     is_signed;
    uint64_t limbs[CM_APINT_MAX_LIMBS];
} cm_apint;

// --- construction -----------------------------------------------------------
// Zero value of the given width/signedness.
[[nodiscard]] cm_apint cm_apint_zero(uint16_t width, bool is_signed);
// From a host u64/i64 magnitude, then masked/sign-fit to `width`.
[[nodiscard]] cm_apint cm_apint_from_u64(uint64_t v, uint16_t width, bool is_signed);
[[nodiscard]] cm_apint cm_apint_from_i64(int64_t v, uint16_t width, bool is_signed);

// --- width changes (extend / truncate) --------------------------------------
// Re-fit `a` to `width`/`is_signed`. Narrowing truncates (keeps low bits);
// widening zero- or sign-extends per the SOURCE signedness. Returns the result;
// if `overflow_out` is non-null it is set true when a narrowing changed the
// represented value (truncation lost significant bits).
[[nodiscard]] cm_apint cm_apint_cast(cm_apint a, uint16_t width, bool is_signed,
                                     bool *overflow_out);

// --- arithmetic (all at lhs width; both operands must share width+signedness) -
// Each returns the wrapped result; `*overflow_out` (if non-null) is true when
// the mathematical result was not representable in the (width, signedness).
[[nodiscard]] cm_apint cm_apint_add(cm_apint a, cm_apint b, bool *overflow_out);
[[nodiscard]] cm_apint cm_apint_sub(cm_apint a, cm_apint b, bool *overflow_out);
[[nodiscard]] cm_apint cm_apint_mul(cm_apint a, cm_apint b, bool *overflow_out);
// Division/remainder. Returns false (and leaves *out untouched) on divide-by-zero
// or signed INT_MIN/-1 overflow; *overflow_out distinguishes the latter.
[[nodiscard]] bool     cm_apint_div(cm_apint a, cm_apint b, cm_apint *out, bool *overflow_out);
[[nodiscard]] bool     cm_apint_rem(cm_apint a, cm_apint b, cm_apint *out, bool *overflow_out);

[[nodiscard]] cm_apint cm_apint_neg(cm_apint a, bool *overflow_out);
[[nodiscard]] cm_apint cm_apint_not(cm_apint a);          // bitwise ~ at width
[[nodiscard]] cm_apint cm_apint_and(cm_apint a, cm_apint b);
[[nodiscard]] cm_apint cm_apint_or (cm_apint a, cm_apint b);
[[nodiscard]] cm_apint cm_apint_xor(cm_apint a, cm_apint b);

// Shifts by a host bit count. shl reports overflow if any 1-bit (or, for signed,
// a sign-changing bit) is shifted out. shr is arithmetic when `a.is_signed`.
[[nodiscard]] cm_apint cm_apint_shl(cm_apint a, uint64_t bits, bool *overflow_out);
[[nodiscard]] cm_apint cm_apint_shr(cm_apint a, uint64_t bits);

// --- predicates / compare ----------------------------------------------------
[[nodiscard]] bool cm_apint_is_zero(cm_apint a);
[[nodiscard]] bool cm_apint_is_negative(cm_apint a);   // signed + top bit set
// Three-way compare interpreting both per their own signedness. Operands need
// not share width; both are compared as mathematical integers.
[[nodiscard]] int  cm_apint_cmp(cm_apint a, cm_apint b);
[[nodiscard]] bool cm_apint_eq(cm_apint a, cm_apint b);

// --- extraction --------------------------------------------------------------
// Low 64 bits of the magnitude (sign-unaware). For host-side small uses.
[[nodiscard]] uint64_t cm_apint_to_u64(cm_apint a);
// True if the value fits in a host int64_t / uint64_t respectively.
[[nodiscard]] bool cm_apint_fits_i64(cm_apint a);
[[nodiscard]] bool cm_apint_fits_u64(cm_apint a);

// --- stringification (locale-free, via cm_textout) ---------------------------
// Append the decimal (signed-aware) / hex (magnitude, no 0x) text to `b`.
void cm_apint_to_decimal(cm_apint a, cm_bytes *b);
void cm_apint_to_hex(cm_apint a, cm_bytes *b);

// --- parsing -----------------------------------------------------------------
// Parse a non-negative integer literal `s`/`len` in `base` (2/8/10/16; digits
// only, no prefix/sign/suffix) into a value of `width`/`is_signed`. Returns
// CM_ERR_PARSE on a bad digit, CM_ERR_LIMIT if the value does not fit `width`.
// On success *out holds the fitted value and *overflow_out (if non-null) flags
// whether the literal exceeded the width (caller decides if that is an error).
[[nodiscard]] cm_status cm_apint_from_string(const char *s, size_t len, unsigned base,
                                             uint16_t width, bool is_signed,
                                             cm_apint *out, bool *overflow_out);

#endif // CM_SUPPORT_CM_APINT_H
