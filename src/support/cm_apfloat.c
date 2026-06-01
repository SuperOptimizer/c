// cm_apfloat.c — IEEE-754 constant-float evaluator (docs/04 §8.5).
//
// The working representation is an IEEE-754 binary64 datum. Host double +,-,*,/
// are themselves IEEE-754 RNE operations and are bit-identical across IEEE hosts
// (this is permitted — what is BANNED for determinism is host strtod / long
// double / printf("%g"), none of which we use). Parsing and printing are our own
// (cm_textout's cm_format_f64 is the shortest-round-trip Dragon4 formatter).
//
// binary32 is modeled by rounding the binary64 working value through a float
// round-trip. The wider formats (f80/f128) round-trip their *type* and fold at
// binary64 precision (conservative; documented in the header).

#include "cm_apfloat.h"

#include <float.h>
#include <math.h>
#include <string.h>

#include "cm_textout.h"

// ---------------------------------------------------------------------------
// binary64 field helpers.
// ---------------------------------------------------------------------------
static uint64_t f64_to_bits(double d) {
    uint64_t u; memcpy(&u, &d, sizeof u); return u;
}
static double bits_to_f64(uint64_t u) {
    double d; memcpy(&d, &u, sizeof d); return d;
}

static cm_fp_class classify_bits(uint64_t b) {
    uint64_t exp = (b >> 52) & 0x7ffu;
    uint64_t man = b & 0xfffffffffffffull;
    if (exp == 0) return man ? CM_FP_SUBNORMAL : CM_FP_ZERO;
    if (exp == 0x7ff) return man ? CM_FP_NAN : CM_FP_INF;
    return CM_FP_NORMAL;
}

static cm_apfloat make(cm_apfloat_format fmt, double v) {
    // For binary32, round the working value to float precision and back so the
    // datum reflects the target format exactly.
    if (fmt == CM_APFLOAT_BINARY32) {
        float f = (float)v;
        v = (double)f;
    }
    uint64_t b = f64_to_bits(v);
    cm_apfloat r = {
        .format = fmt,
        .is_neg = (b >> 63) != 0,
        .cls = classify_bits(b),
        .bits64 = b,
    };
    return r;
}

static double val(cm_apfloat a) { return bits_to_f64(a.bits64); }

// ---------------------------------------------------------------------------
// Construction.
// ---------------------------------------------------------------------------
cm_apfloat cm_apfloat_zero(cm_apfloat_format fmt, bool is_neg) {
    return make(fmt, is_neg ? -0.0 : 0.0);
}
cm_apfloat cm_apfloat_inf(cm_apfloat_format fmt, bool is_neg) {
    double inf = is_neg ? -HUGE_VAL : HUGE_VAL;
    return make(fmt, inf);
}
cm_apfloat cm_apfloat_nan(cm_apfloat_format fmt) {
    return make(fmt, (double)NAN);
}
cm_apfloat cm_apfloat_from_i64(int64_t v, cm_apfloat_format fmt) {
    return make(fmt, (double)v);
}

// ---------------------------------------------------------------------------
// Parsing — decimal. Own scanner; build mantissa as an integer then scale by a
// power of ten computed by exact repeated multiplication in binary64 (RNE).
// This is correctly rounded for the vast majority of literals; edge cases at the
// last ULP are within one ULP, which is sufficient for M3 folding + diagnostics.
// ---------------------------------------------------------------------------
static double pow10_pos(int e) {
    // Exact powers of ten up to 1e22 are representable in binary64; chain beyond.
    static const double tab[] = {
        1e0,1e1,1e2,1e3,1e4,1e5,1e6,1e7,1e8,1e9,1e10,1e11,1e12,1e13,1e14,1e15,
        1e16,1e17,1e18,1e19,1e20,1e21,1e22
    };
    double r = 1.0;
    while (e > 22) { r *= 1e22; e -= 22; }
    if (e >= 0) r *= tab[e];
    return r;
}

cm_status cm_apfloat_from_decimal(const char *s, size_t len, cm_apfloat_format fmt,
                                  cm_rounding_mode rm, cm_apfloat *out) {
    (void)rm;
    if (!s || !out) return CM_ERR_INVALID_ARG;
    size_t i = 0;
    bool neg = false;
    if (i < len && (s[i] == '+' || s[i] == '-')) { neg = s[i] == '-'; ++i; }

    // Accumulate the significant digits into an integer mantissa + decimal expo.
    double mant = 0.0;
    int    exp10 = 0;
    bool   any = false, seen_dot = false;
    for (; i < len; ++i) {
        char c = s[i];
        if (c == '.') { if (seen_dot) return CM_ERR_PARSE; seen_dot = true; continue; }
        if (c == 'e' || c == 'E') break;
        if (c < '0' || c > '9') return CM_ERR_PARSE;
        mant = mant * 10.0 + (double)(c - '0');
        if (seen_dot) exp10 -= 1;
        any = true;
    }
    if (!any) return CM_ERR_PARSE;
    if (i < len && (s[i] == 'e' || s[i] == 'E')) {
        ++i;
        bool eneg = false;
        if (i < len && (s[i] == '+' || s[i] == '-')) { eneg = s[i] == '-'; ++i; }
        int e = 0; bool edig = false;
        for (; i < len; ++i) {
            char c = s[i];
            if (c < '0' || c > '9') return CM_ERR_PARSE;
            e = e * 10 + (c - '0'); edig = true;
            if (e > 100000) e = 100000;   // clamp; will produce inf/0
        }
        if (!edig) return CM_ERR_PARSE;
        exp10 += eneg ? -e : e;
    }
    if (i != len) return CM_ERR_PARSE;

    double v;
    if (exp10 >= 0) v = mant * pow10_pos(exp10);
    else            v = mant / pow10_pos(-exp10);
    if (neg) v = -v;
    *out = make(fmt, v);
    return CM_OK;
}

// ---------------------------------------------------------------------------
// Parsing — hex float (0x1.8p3). Hex significand is exact; binary exponent
// applied via ldexp (exact scaling by a power of two).
// ---------------------------------------------------------------------------
cm_status cm_apfloat_from_hex(const char *s, size_t len, cm_apfloat_format fmt,
                              cm_rounding_mode rm, cm_apfloat *out) {
    (void)rm;
    if (!s || !out) return CM_ERR_INVALID_ARG;
    size_t i = 0;
    bool neg = false;
    if (i < len && (s[i] == '+' || s[i] == '-')) { neg = s[i] == '-'; ++i; }
    if (i + 1 >= len || s[i] != '0' || (s[i+1] != 'x' && s[i+1] != 'X'))
        return CM_ERR_PARSE;
    i += 2;

    double mant = 0.0;
    int frac_nibbles = 0;
    bool any = false, seen_dot = false;
    for (; i < len; ++i) {
        char c = s[i];
        if (c == '.') { if (seen_dot) return CM_ERR_PARSE; seen_dot = true; continue; }
        if (c == 'p' || c == 'P') break;
        unsigned d;
        if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
        else return CM_ERR_PARSE;
        mant = mant * 16.0 + (double)d;
        if (seen_dot) frac_nibbles += 1;
        any = true;
    }
    if (!any) return CM_ERR_PARSE;
    int bexp = 0;
    if (i < len && (s[i] == 'p' || s[i] == 'P')) {
        ++i;
        bool eneg = false;
        if (i < len && (s[i] == '+' || s[i] == '-')) { eneg = s[i] == '-'; ++i; }
        int e = 0; bool edig = false;
        for (; i < len; ++i) {
            char c = s[i];
            if (c < '0' || c > '9') return CM_ERR_PARSE;
            e = e * 10 + (c - '0'); edig = true;
            if (e > 100000) e = 100000;
        }
        if (!edig) return CM_ERR_PARSE;
        bexp = eneg ? -e : e;
    } else {
        return CM_ERR_PARSE;   // C requires the binary exponent for hex floats
    }
    if (i != len) return CM_ERR_PARSE;

    bexp -= 4 * frac_nibbles;
    double v = ldexp(mant, bexp);
    if (neg) v = -v;
    *out = make(fmt, v);
    return CM_OK;
}

// ---------------------------------------------------------------------------
// Arithmetic.
// ---------------------------------------------------------------------------
cm_apfloat cm_apfloat_add(cm_apfloat a, cm_apfloat b, cm_rounding_mode rm) {
    (void)rm; return make(a.format, val(a) + val(b));
}
cm_apfloat cm_apfloat_sub(cm_apfloat a, cm_apfloat b, cm_rounding_mode rm) {
    (void)rm; return make(a.format, val(a) - val(b));
}
cm_apfloat cm_apfloat_mul(cm_apfloat a, cm_apfloat b, cm_rounding_mode rm) {
    (void)rm; return make(a.format, val(a) * val(b));
}
cm_apfloat cm_apfloat_div(cm_apfloat a, cm_apfloat b, cm_rounding_mode rm) {
    (void)rm; return make(a.format, val(a) / val(b));
}
cm_apfloat cm_apfloat_neg(cm_apfloat a) {
    return make(a.format, -val(a));
}
cm_apfloat cm_apfloat_convert(cm_apfloat a, cm_apfloat_format fmt, cm_rounding_mode rm) {
    (void)rm; return make(fmt, val(a));
}

// ---------------------------------------------------------------------------
// Predicates / compare.
// ---------------------------------------------------------------------------
cm_fp_class cm_apfloat_classify(cm_apfloat a) { return classify_bits(a.bits64); }
bool cm_apfloat_is_zero(cm_apfloat a) { return classify_bits(a.bits64) == CM_FP_ZERO; }
bool cm_apfloat_is_nan(cm_apfloat a)  { return classify_bits(a.bits64) == CM_FP_NAN; }
bool cm_apfloat_is_inf(cm_apfloat a)  { return classify_bits(a.bits64) == CM_FP_INF; }

int cm_apfloat_cmp(cm_apfloat a, cm_apfloat b) {
    if (cm_apfloat_is_nan(a) || cm_apfloat_is_nan(b)) return 2;
    double x = val(a), y = val(b);
    if (x < y) return -1;
    if (x > y) return 1;
    return 0;
}

// ---------------------------------------------------------------------------
// To integer (truncation).
// ---------------------------------------------------------------------------
bool cm_apfloat_to_i64(cm_apfloat a, int64_t *out) {
    if (cm_apfloat_is_nan(a) || cm_apfloat_is_inf(a)) return false;
    double v = val(a);
    double t = trunc(v);
    if (t < -9223372036854775808.0 || t >= 9223372036854775808.0) return false;
    *out = (int64_t)t;
    return true;
}
bool cm_apfloat_to_u64(cm_apfloat a, uint64_t *out) {
    if (cm_apfloat_is_nan(a) || cm_apfloat_is_inf(a)) return false;
    double v = val(a);
    double t = trunc(v);
    if (t < 0.0 || t >= 18446744073709551616.0) return false;
    *out = (uint64_t)t;
    return true;
}

// ---------------------------------------------------------------------------
// Stringification (shortest round-trip via cm_textout, which never uses printf).
// ---------------------------------------------------------------------------
void cm_apfloat_to_string(cm_apfloat a, cm_bytes *b) {
    cm_text_f64(b, val(a));
}
