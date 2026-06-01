// cm_textout.c — deterministic integer + shortest-round-trip float formatting
// (docs/02 §4.2, docs/13 [00-OQ4]).
//
// The float path is a self-contained Dragon4 / Steele–White "free-format"
// algorithm: it decomposes the IEEE-754 binary64 into mantissa*2^exp, then runs
// exact rational arithmetic over big integers to emit the SHORTEST decimal that
// rounds back to the same double. It is pure integer math — no host printf, no
// host float formatting, no locale — so the same value yields identical bytes on
// every host (the hard requirement of docs/13 [00-OQ4]).

#include "cm_textout.h"

#include <stdint.h>
#include <string.h>

#include "cm_panic.h"

// --- raw text ---------------------------------------------------------------
void cm_text_putc(cm_bytes *b, char c) { cm_put_u8(b, (uint8_t)c); }
void cm_text_write(cm_bytes *b, const char *s, size_t n) { cm_bytes_write(b, s, n); }
void cm_text_puts(cm_bytes *b, const char *s) {
    if (s) cm_bytes_write(b, s, strlen(s));
}

// --- integers ---------------------------------------------------------------
// Emit decimal digits of `v` with at least `width` digits (zero-padded).
static void cm_emit_u64(cm_bytes *b, uint64_t v, size_t width) {
    char tmp[20];                  // 2^64-1 is 20 digits
    size_t n = 0;
    do { tmp[n++] = (char)('0' + (v % 10)); v /= 10; } while (v != 0);
    while (n < width) { cm_put_u8(b, '0'); width--; }   // leading zeros
    while (n > 0) cm_put_u8(b, (uint8_t)tmp[--n]);
}

void cm_text_u64(cm_bytes *b, uint64_t v) { cm_emit_u64(b, v, 0); }
void cm_text_u64_pad(cm_bytes *b, uint64_t v, size_t width) { cm_emit_u64(b, v, width); }

void cm_text_i64(cm_bytes *b, int64_t v) {
    uint64_t mag;
    if (v < 0) {
        cm_put_u8(b, '-');
        mag = (uint64_t)(-(v + 1)) + 1u;   // negate without UB at INT64_MIN
    } else {
        mag = (uint64_t)v;
    }
    cm_emit_u64(b, mag, 0);
}

void cm_text_hex_u64(cm_bytes *b, uint64_t v, size_t width) {
    static const char hexd[] = "0123456789abcdef";
    char tmp[16];
    size_t n = 0;
    do { tmp[n++] = hexd[v & 0xF]; v >>= 4; } while (v != 0);
    while (n < width) { cm_put_u8(b, '0'); width--; }
    while (n > 0) cm_put_u8(b, (uint8_t)tmp[--n]);
}

// ===========================================================================
// Shortest-round-trip binary64 formatting (Dragon4 / Steele & White).
// ===========================================================================
//
// Small arbitrary-precision unsigned integer: little-endian array of uint32_t
// limbs. Sized generously for the binary64 range (the scaled numerator/
// denominator stay within a few hundred bits).
#define CM_BIG_LIMBS 40
typedef struct { uint32_t v[CM_BIG_LIMBS]; size_t n; } cm_big;

static void big_from_u64(cm_big *a, uint64_t x) {
    a->n = 0;
    while (x) { a->v[a->n++] = (uint32_t)(x & 0xFFFFFFFFu); x >>= 32; }
}
static void big_norm(cm_big *a) { while (a->n && a->v[a->n - 1] == 0) a->n--; }

static void big_mul_small(cm_big *a, uint32_t m) {
    uint64_t carry = 0;
    for (size_t i = 0; i < a->n; i++) {
        uint64_t p = (uint64_t)a->v[i] * m + carry;
        a->v[i] = (uint32_t)(p & 0xFFFFFFFFu);
        carry = p >> 32;
    }
    if (carry) {
        if (a->n >= CM_BIG_LIMBS) cm_panic("bignum overflow (mul)");
        a->v[a->n++] = (uint32_t)carry;
    }
}

// a <<= bits (multiply by 2^bits).
static void big_shl(cm_big *a, unsigned bits) {
    if (a->n == 0) return;
    unsigned words = bits / 32, rem = bits % 32;
    if (words) {
        if (a->n + words > CM_BIG_LIMBS) cm_panic("bignum overflow (shl words)");
        for (size_t i = a->n; i-- > 0; ) a->v[i + words] = a->v[i];
        for (unsigned i = 0; i < words; i++) a->v[i] = 0;
        a->n += words;
    }
    if (rem) {
        uint32_t carry = 0;
        for (size_t i = words; i < a->n; i++) {
            uint64_t x = ((uint64_t)a->v[i] << rem) | carry;
            a->v[i] = (uint32_t)(x & 0xFFFFFFFFu);
            carry = (uint32_t)(x >> 32);
        }
        if (carry) {
            if (a->n >= CM_BIG_LIMBS) cm_panic("bignum overflow (shl carry)");
            a->v[a->n++] = carry;
        }
    }
}

static int big_cmp(const cm_big *a, const cm_big *b) {
    if (a->n != b->n) return a->n < b->n ? -1 : 1;
    for (size_t i = a->n; i-- > 0; ) {
        if (a->v[i] != b->v[i]) return a->v[i] < b->v[i] ? -1 : 1;
    }
    return 0;
}

// a += b
static void big_add(cm_big *a, const cm_big *b) {
    size_t n = a->n > b->n ? a->n : b->n;
    uint64_t carry = 0;
    for (size_t i = 0; i < n; i++) {
        uint64_t s = carry;
        if (i < a->n) s += a->v[i];
        if (i < b->n) s += b->v[i];
        if (i >= CM_BIG_LIMBS) cm_panic("bignum overflow (add)");
        a->v[i] = (uint32_t)(s & 0xFFFFFFFFu);
        carry = s >> 32;
    }
    a->n = n;
    if (carry) {
        if (a->n >= CM_BIG_LIMBS) cm_panic("bignum overflow (add carry)");
        a->v[a->n++] = (uint32_t)carry;
    }
}

// a -= b (requires a >= b)
static void big_sub(cm_big *a, const cm_big *b) {
    int64_t borrow = 0;
    for (size_t i = 0; i < a->n; i++) {
        int64_t d = (int64_t)a->v[i] - borrow - (i < b->n ? (int64_t)b->v[i] : 0);
        if (d < 0) { d += (int64_t)1 << 32; borrow = 1; } else borrow = 0;
        a->v[i] = (uint32_t)d;
    }
    big_norm(a);
}

// Quotient digit q = floor(num / den) with 0 <= q < 10 (caller guarantees the
// range), and num -= q*den. den is not modified. Returns q.
static uint32_t big_divmod_digit(cm_big *num, const cm_big *den) {
    uint32_t q = 0;
    // Subtract den from num up to 9 times (digit is < 10 in Dragon4's loop).
    while (big_cmp(num, den) >= 0) {
        big_sub(num, den);
        q++;
        if (q > 9) cm_panic("dragon4: digit overflow");
    }
    return q;
}

// Format special values; returns length or 0 if not special.
static size_t f64_special(uint64_t bits, char *buf) {
    uint64_t exp = (bits >> 52) & 0x7FF;
    uint64_t man = bits & 0xFFFFFFFFFFFFFull;
    bool neg = (bits >> 63) != 0;
    if (exp == 0x7FF) {
        size_t k = 0;
        if (neg) buf[k++] = '-';
        const char *s = man ? "nan" : "inf";
        memcpy(buf + k, s, 3); k += 3; buf[k] = '\0';
        return k;
    }
    if (exp == 0 && man == 0) {           // +/-0 prints "0" / "-0"
        if (neg) { buf[0] = '-'; buf[1] = '0'; buf[2] = '\0'; return 2; }
        buf[0] = '0'; buf[1] = '\0'; return 1;
    }
    return 0;
}

// Core: produce shortest decimal digits + decimal exponent. Fills `digits` with
// ASCII digits (no sign, no point), sets *ndig and *decpt (position of decimal
// point relative to the first digit, i.e. value = 0.digits * 10^decpt scaled —
// here we use: value = digits * 10^(decpt - ndig)). Returns nothing.
static void f64_shortest_digits(uint64_t mant, int e2, bool is_pow2_boundary,
                                char *digits, int *ndig, int *decpt) {
    // Represent value v = mant * 2^e2. Set up Dragon4 rationals:
    //   R = mant, S = 1, then scale by powers of two; m+ = m- = 1 (ulp/2 in the
    //   scaled space). Lower boundary is closer when mant is a power of two.
    cm_big R, S, Mp, Mm;
    big_from_u64(&R, mant);
    big_from_u64(&S, 1);
    big_from_u64(&Mp, 1);
    big_from_u64(&Mm, 1);

    if (e2 >= 0) {
        // R *= 2^(e2+1); S *= 2; Mp = Mm = 2^e2
        big_shl(&R, (unsigned)e2 + 1);
        big_shl(&S, 1);
        big_shl(&Mp, (unsigned)e2);
        big_shl(&Mm, (unsigned)e2);
    } else {
        // R *= 2; S *= 2^(-e2+1); Mp = Mm = 1
        big_shl(&R, 1);
        big_shl(&S, (unsigned)(-e2) + 1);
    }
    if (is_pow2_boundary) {
        // Lower gap is half: scale everything by 2 and double Mp so the upper
        // boundary stays at one ulp while the lower stays at half-ulp.
        big_shl(&R, 1);
        big_shl(&S, 1);
        big_shl(&Mp, 1);
    }

    // Estimate the decimal exponent and scale so the first digit is in [1,9].
    // Simple, exact approach: find k such that (R+Mp) <= S*10^k by scaling S.
    int k = 0;
    // Increase S (k++) while R+Mp > S  -> too big; or scale R up while too small.
    // First, scale up by 10 until R+Mp <= S*10^k is the boundary; we instead use
    // the standard "fixup" loop after choosing k=0.
    cm_big RplusMp;
    for (;;) {
        RplusMp = R; big_add(&RplusMp, &Mp);
        if (big_cmp(&RplusMp, &S) > 0) { big_mul_small(&S, 10); k++; }
        else break;
    }
    for (;;) {
        // If R*10 + Mp*10 <= S, then we overshot; scale R,Mp,Mm up and k--.
        cm_big t = R; big_mul_small(&t, 10);
        cm_big tm = Mp; big_mul_small(&tm, 10);
        big_add(&t, &tm);
        if (big_cmp(&t, &S) <= 0) {
            big_mul_small(&R, 10); big_mul_small(&Mp, 10); big_mul_small(&Mm, 10);
            k--;
        } else break;
    }

    *decpt = k;
    int count = 0;
    for (;;) {
        big_mul_small(&R, 10);
        big_mul_small(&Mp, 10);
        big_mul_small(&Mm, 10);
        uint32_t d = big_divmod_digit(&R, &S);   // current digit

        // Termination tests (Steele & White): low = R < Mm ; high = R+Mp > S.
        cm_big RpMp = R; big_add(&RpMp, &Mp);
        bool low  = big_cmp(&R, &Mm) < 0;
        bool high = big_cmp(&RpMp, &S) > 0;

        if (!low && !high) {
            digits[count++] = (char)('0' + d);
        } else {
            // Round the last digit per which boundary we are closest to.
            if (low && !high) {
                digits[count++] = (char)('0' + d);
            } else if (high && !low) {
                digits[count++] = (char)('0' + d + 1);
            } else {
                // both: compare 2R vs S to round to nearest, ties up.
                cm_big twoR = R; big_shl(&twoR, 1);
                int c = big_cmp(&twoR, &S);
                digits[count++] = (char)('0' + d + (c >= 0 ? 1 : 0));
            }
            break;
        }
        if (count >= 18) break;   // safety; binary64 needs <= 17 significant
    }
    *ndig = count;
}

size_t cm_format_f64(double v, char *buf, size_t cap) {
    if (cap < CM_F64_BUF_MIN) cm_panic("cm_format_f64: buffer too small");
    uint64_t bits;
    memcpy(&bits, &v, sizeof bits);   // reinterpret; no host float formatting

    size_t sp = f64_special(bits, buf);
    if (sp) return sp;

    bool neg = (bits >> 63) != 0;
    uint64_t rawexp = (bits >> 52) & 0x7FF;
    uint64_t rawman = bits & 0xFFFFFFFFFFFFFull;

    uint64_t mant;
    int e2;
    bool is_pow2_boundary;
    if (rawexp == 0) {                 // subnormal
        mant = rawman;
        e2 = 1 - 1023 - 52;
        is_pow2_boundary = false;
    } else {
        mant = rawman | (1ull << 52);  // implicit leading 1
        e2 = (int)rawexp - 1023 - 52;
        is_pow2_boundary = (rawman == 0) && (rawexp > 1);
    }

    char digits[24];
    int ndig = 0, decpt = 0;
    f64_shortest_digits(mant, e2, is_pow2_boundary, digits, &ndig, &decpt);

    // Compose the string. value = digits * 10^(decpt - ndig).
    // We choose between plain decimal and scientific for compactness/readability,
    // using a fixed deterministic policy (no host heuristics).
    size_t k = 0;
    if (neg) buf[k++] = '-';

    int exp10 = decpt - 1;             // exponent if written as d.dddE
    // Use scientific when the magnitude is very large or very small.
    if (decpt > 21 || decpt < -5) {
        buf[k++] = digits[0];
        if (ndig > 1) {
            buf[k++] = '.';
            for (int i = 1; i < ndig; i++) buf[k++] = (char)digits[i];
        }
        buf[k++] = 'e';
        buf[k++] = (exp10 < 0) ? '-' : '+';
        int ae = exp10 < 0 ? -exp10 : exp10;
        char eb[6]; int en = 0;
        do { eb[en++] = (char)('0' + ae % 10); ae /= 10; } while (ae);
        while (en > 0) buf[k++] = eb[--en];
    } else if (decpt <= 0) {
        // 0.00ddd
        buf[k++] = '0'; buf[k++] = '.';
        for (int i = 0; i < -decpt; i++) buf[k++] = '0';
        for (int i = 0; i < ndig; i++) buf[k++] = (char)digits[i];
    } else if (decpt >= ndig) {
        // ddd000
        for (int i = 0; i < ndig; i++) buf[k++] = (char)digits[i];
        for (int i = 0; i < decpt - ndig; i++) buf[k++] = '0';
    } else {
        // dd.ddd
        for (int i = 0; i < ndig; i++) {
            if (i == decpt) buf[k++] = '.';
            buf[k++] = (char)digits[i];
        }
    }
    buf[k] = '\0';
    return k;
}

void cm_text_f64(cm_bytes *b, double v) {
    char buf[CM_F64_BUF_MIN];
    size_t n = cm_format_f64(v, buf, sizeof buf);
    cm_bytes_write(b, buf, n);
}
