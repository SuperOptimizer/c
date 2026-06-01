// cm_apint.c — width-tracked arbitrary-precision integer (docs/04 §8.5).
//
// Little-endian limb array, normalized so bits >= width are zero. Two's-
// complement semantics are realized by masking to width after each op and
// interpreting the top width-bit as a sign for signed values. No host wide
// integer, no printf — fully deterministic (docs/02 §7, docs/13 §00-OQ4).

#include "cm_apint.h"

#include "cm_panic.h"
#include "cm_textout.h"

// ---------------------------------------------------------------------------
// Limb helpers.
// ---------------------------------------------------------------------------
// Mask `a` to its width: clear all bits at and above `width`.
static void ap_mask(cm_apint *a) {
    uint32_t total = (uint32_t)((a->width + CM_APINT_LIMB_BITS - 1u) / CM_APINT_LIMB_BITS);
    for (uint32_t i = total; i < CM_APINT_MAX_LIMBS; ++i) a->limbs[i] = 0;
    uint32_t rem = a->width % CM_APINT_LIMB_BITS;
    if (rem != 0 && total > 0) {
        uint64_t m = (rem == 0) ? UINT64_MAX : ((uint64_t)1 << rem) - 1u;
        a->limbs[total - 1] &= m;
    }
}

// The value of bit `i` (0-based) within the magnitude.
static unsigned ap_bit(const cm_apint *a, uint32_t i) {
    if (i >= a->width) return 0;
    return (unsigned)((a->limbs[i / CM_APINT_LIMB_BITS] >> (i % CM_APINT_LIMB_BITS)) & 1u);
}

static unsigned ap_sign_bit(const cm_apint *a) {
    return a->width ? ap_bit(a, a->width - 1u) : 0u;
}

static bool ap_check_width(uint16_t width) {
    return width >= 1u && width <= CM_APINT_MAX_BITS;
}

// ---------------------------------------------------------------------------
// Construction.
// ---------------------------------------------------------------------------
cm_apint cm_apint_zero(uint16_t width, bool is_signed) {
    if (!ap_check_width(width)) cm_panic("cm_apint: bad width");
    cm_apint r = (cm_apint){ .width = width, .is_signed = is_signed };
    return r;
}

cm_apint cm_apint_from_u64(uint64_t v, uint16_t width, bool is_signed) {
    cm_apint r = cm_apint_zero(width, is_signed);
    r.limbs[0] = v;
    ap_mask(&r);
    return r;
}

cm_apint cm_apint_from_i64(int64_t v, uint16_t width, bool is_signed) {
    cm_apint r = cm_apint_zero(width, is_signed);
    // Sign-extend across all limbs, then mask to width.
    uint64_t fill = (v < 0) ? UINT64_MAX : 0u;
    r.limbs[0] = (uint64_t)v;
    for (uint32_t i = 1; i < CM_APINT_MAX_LIMBS; ++i) r.limbs[i] = fill;
    // If width > 64 and v negative, the high limbs must reflect sign extension
    // within width; ap_mask clears bits >= width.
    ap_mask(&r);
    return r;
}

// ---------------------------------------------------------------------------
// Width changes.
// ---------------------------------------------------------------------------
cm_apint cm_apint_cast(cm_apint a, uint16_t width, bool is_signed, bool *overflow_out) {
    if (!ap_check_width(width)) cm_panic("cm_apint: bad width");
    bool ov = false;
    cm_apint r = (cm_apint){ .width = width, .is_signed = is_signed };
    bool src_neg = a.is_signed && ap_sign_bit(&a);
    // Copy magnitude bits, sign-extending from the source width if source signed.
    for (uint32_t i = 0; i < CM_APINT_MAX_LIMBS; ++i) r.limbs[i] = a.limbs[i];
    if (src_neg) {
        // Set bits [a.width, width) to 1 within r before masking.
        for (uint32_t bit = a.width; bit < width; ++bit) {
            r.limbs[bit / CM_APINT_LIMB_BITS] |= ((uint64_t)1 << (bit % CM_APINT_LIMB_BITS));
        }
    }
    // Detect value-changing narrowing: any bit dropped that wasn't the sign fill.
    if (width < a.width) {
        for (uint32_t bit = width; bit < a.width; ++bit) {
            unsigned expect = src_neg ? 1u : 0u;
            if (ap_bit(&a, bit) != expect) { ov = true; break; }
        }
        // Also: sign of the narrowed value differs from source sign meaning.
    }
    ap_mask(&r);
    if (overflow_out) *overflow_out = ov;
    return r;
}

// ---------------------------------------------------------------------------
// Magnitude add/sub primitives (operate on limb arrays at a given limb count).
// ---------------------------------------------------------------------------
static uint64_t ap_add_limbs(uint64_t *dst, const uint64_t *a, const uint64_t *b,
                             uint32_t n) {
    uint64_t carry = 0;
    for (uint32_t i = 0; i < n; ++i) {
        uint64_t s = a[i] + carry;
        uint64_t c1 = (s < a[i]) ? 1u : 0u;
        uint64_t s2 = s + b[i];
        uint64_t c2 = (s2 < s) ? 1u : 0u;
        dst[i] = s2;
        carry = c1 + c2;
    }
    return carry;
}

cm_apint cm_apint_add(cm_apint a, cm_apint b, bool *overflow_out) {
    if (a.width != b.width || a.is_signed != b.is_signed) cm_panic("cm_apint_add: mismatch");
    cm_apint r = cm_apint_zero(a.width, a.is_signed);
    (void)ap_add_limbs(r.limbs, a.limbs, b.limbs, CM_APINT_MAX_LIMBS);
    bool ov = false;
    if (overflow_out) {
        if (a.is_signed) {
            unsigned sa = ap_sign_bit(&a), sb = ap_sign_bit(&b);
            ap_mask(&r);
            unsigned sr = ap_sign_bit(&r);
            ov = (sa == sb) && (sr != sa);
        } else {
            // Unsigned overflow iff the result magnitude wrapped below `a`.
            ap_mask(&r);
            cm_apint ua = a; ua.is_signed = false;
            cm_apint ur = r; ur.is_signed = false;
            ov = cm_apint_cmp(ur, ua) < 0;
        }
    }
    ap_mask(&r);
    if (overflow_out) *overflow_out = ov;
    return r;
}

cm_apint cm_apint_sub(cm_apint a, cm_apint b, bool *overflow_out) {
    if (a.width != b.width || a.is_signed != b.is_signed) cm_panic("cm_apint_sub: mismatch");
    bool ov = false;
    cm_apint nb = cm_apint_neg(b, nullptr);
    cm_apint r = cm_apint_add(a, nb, nullptr);
    if (overflow_out) {
        if (a.is_signed) {
            unsigned sa = ap_sign_bit(&a), sb = ap_sign_bit(&b), sr = ap_sign_bit(&r);
            ov = (sa != sb) && (sr != sa);
        } else {
            cm_apint ua = a; ua.is_signed = false;
            cm_apint ub = b; ub.is_signed = false;
            ov = cm_apint_cmp(ua, ub) < 0;   // a < b => unsigned underflow
        }
    }
    if (overflow_out) *overflow_out = ov;
    return r;
}

cm_apint cm_apint_neg(cm_apint a, bool *overflow_out) {
    // -a = ~a + 1 at width.
    cm_apint r = cm_apint_not(a);
    cm_apint one = cm_apint_from_u64(1u, a.width, a.is_signed);
    bool ov = false;
    cm_apint res = cm_apint_add(r, one, nullptr);
    if (overflow_out) {
        // Signed INT_MIN negation overflows (stays INT_MIN).
        if (a.is_signed && !cm_apint_is_zero(a) && cm_apint_cmp(res, a) == 0)
            ov = true;
    }
    if (overflow_out) *overflow_out = ov;
    return res;
}

cm_apint cm_apint_not(cm_apint a) {
    cm_apint r = a;
    for (uint32_t i = 0; i < CM_APINT_MAX_LIMBS; ++i) r.limbs[i] = ~a.limbs[i];
    ap_mask(&r);
    return r;
}

cm_apint cm_apint_and(cm_apint a, cm_apint b) {
    cm_apint r = cm_apint_zero(a.width, a.is_signed);
    for (uint32_t i = 0; i < CM_APINT_MAX_LIMBS; ++i) r.limbs[i] = a.limbs[i] & b.limbs[i];
    ap_mask(&r);
    return r;
}
cm_apint cm_apint_or(cm_apint a, cm_apint b) {
    cm_apint r = cm_apint_zero(a.width, a.is_signed);
    for (uint32_t i = 0; i < CM_APINT_MAX_LIMBS; ++i) r.limbs[i] = a.limbs[i] | b.limbs[i];
    ap_mask(&r);
    return r;
}
cm_apint cm_apint_xor(cm_apint a, cm_apint b) {
    cm_apint r = cm_apint_zero(a.width, a.is_signed);
    for (uint32_t i = 0; i < CM_APINT_MAX_LIMBS; ++i) r.limbs[i] = a.limbs[i] ^ b.limbs[i];
    ap_mask(&r);
    return r;
}

// ---------------------------------------------------------------------------
// Multiply (schoolbook on limbs).
// ---------------------------------------------------------------------------
cm_apint cm_apint_mul(cm_apint a, cm_apint b, bool *overflow_out) {
    if (a.width != b.width || a.is_signed != b.is_signed) cm_panic("cm_apint_mul: mismatch");
    // Operate on magnitudes for signed; track sign separately.
    bool neg_a = a.is_signed && ap_sign_bit(&a);
    bool neg_b = b.is_signed && ap_sign_bit(&b);
    cm_apint ma = neg_a ? cm_apint_neg(a, nullptr) : a;
    cm_apint mb = neg_b ? cm_apint_neg(b, nullptr) : b;

    // Full product into a double-width buffer of limbs.
    uint64_t prod[2 * CM_APINT_MAX_LIMBS] = { 0 };
    uint32_t n = CM_APINT_MAX_LIMBS;
    for (uint32_t i = 0; i < n; ++i) {
        if (ma.limbs[i] == 0) continue;
        unsigned __int128 carry = 0;
        for (uint32_t j = 0; j < n; ++j) {
            unsigned __int128 cur = (unsigned __int128)ma.limbs[i] * mb.limbs[j]
                                  + prod[i + j] + carry;
            prod[i + j] = (uint64_t)cur;
            carry = cur >> 64;
        }
        uint32_t k = i + n;
        while (carry && k < 2 * CM_APINT_MAX_LIMBS) {
            unsigned __int128 cur = (unsigned __int128)prod[k] + carry;
            prod[k] = (uint64_t)cur;
            carry = cur >> 64;
            ++k;
        }
    }

    cm_apint r = cm_apint_zero(a.width, a.is_signed);
    for (uint32_t i = 0; i < CM_APINT_MAX_LIMBS; ++i) r.limbs[i] = prod[i];
    bool result_neg = neg_a ^ neg_b;
    if (result_neg) r = cm_apint_neg(r, nullptr);
    ap_mask(&r);

    if (overflow_out) {
        bool ov = false;
        // Overflow if any product bit at/above width survives (ignoring sign fill).
        // Recompute the unsigned magnitude product width.
        uint32_t topbit = 0;
        for (uint32_t bit = 2 * CM_APINT_MAX_BITS; bit-- > 0; ) {
            uint64_t limb = prod[bit / CM_APINT_LIMB_BITS];
            if ((limb >> (bit % CM_APINT_LIMB_BITS)) & 1u) { topbit = bit + 1; break; }
        }
        if (a.is_signed) {
            // signed: magnitude must fit in width-1 bits.
            if (topbit > (uint32_t)(a.width - 1)) ov = true;
            // exact INT_MIN edge handled conservatively as overflow above.
        } else {
            if (topbit > a.width) ov = true;
        }
        *overflow_out = ov;
    }
    return r;
}

// ---------------------------------------------------------------------------
// Compare (as mathematical integers, honoring each operand's signedness).
// ---------------------------------------------------------------------------
static int ap_cmp_mag(const cm_apint *a, const cm_apint *b) {
    for (uint32_t i = CM_APINT_MAX_LIMBS; i-- > 0; ) {
        if (a->limbs[i] != b->limbs[i]) return a->limbs[i] < b->limbs[i] ? -1 : 1;
    }
    return 0;
}

int cm_apint_cmp(cm_apint a, cm_apint b) {
    bool na = a.is_signed && ap_sign_bit(&a);
    bool nb = b.is_signed && ap_sign_bit(&b);
    if (na && !nb) return -1;
    if (!na && nb) return 1;
    if (!na && !nb) return ap_cmp_mag(&a, &b);
    // both negative: compare magnitudes of negations, reversed.
    cm_apint ma = cm_apint_neg(a, nullptr);
    cm_apint mb = cm_apint_neg(b, nullptr);
    return -ap_cmp_mag(&ma, &mb);
}

bool cm_apint_eq(cm_apint a, cm_apint b) { return cm_apint_cmp(a, b) == 0; }

bool cm_apint_is_zero(cm_apint a) {
    for (uint32_t i = 0; i < CM_APINT_MAX_LIMBS; ++i) if (a.limbs[i]) return false;
    return true;
}
bool cm_apint_is_negative(cm_apint a) { return a.is_signed && ap_sign_bit(&a); }

// ---------------------------------------------------------------------------
// Division / remainder (long division on magnitudes; sign rules C99 trunc).
// ---------------------------------------------------------------------------
static void ap_divmod_mag(const cm_apint *num, const cm_apint *den,
                          cm_apint *q, cm_apint *r) {
    // Bitwise long division on magnitudes. Both q and r start zero at num width.
    *q = cm_apint_zero(num->width, false);
    *r = cm_apint_zero(num->width, false);
    for (uint32_t bit = num->width; bit-- > 0; ) {
        // r <<= 1
        cm_apint sh = cm_apint_shl(*r, 1u, nullptr);
        *r = sh;
        // r |= num bit
        if (ap_bit(num, bit)) r->limbs[0] |= 1u;
        ap_mask(r);
        // if r >= den: r -= den; q bit = 1
        cm_apint rr = *r; rr.is_signed = false;
        cm_apint dd = *den; dd.is_signed = false;
        if (ap_cmp_mag(&rr, &dd) >= 0) {
            // r = r - den (magnitudes, same width)
            cm_apint nd = cm_apint_neg(dd, nullptr);
            cm_apint nr = cm_apint_add(rr, nd, nullptr);
            *r = nr; r->is_signed = false;
            q->limbs[bit / CM_APINT_LIMB_BITS] |= ((uint64_t)1 << (bit % CM_APINT_LIMB_BITS));
        }
    }
    ap_mask(q);
    ap_mask(r);
}

bool cm_apint_div(cm_apint a, cm_apint b, cm_apint *out, bool *overflow_out) {
    if (overflow_out) *overflow_out = false;
    if (cm_apint_is_zero(b)) return false;
    bool na = a.is_signed && ap_sign_bit(&a);
    bool nb = b.is_signed && ap_sign_bit(&b);
    cm_apint ma = na ? cm_apint_neg(a, nullptr) : a;
    cm_apint mb = nb ? cm_apint_neg(b, nullptr) : b;
    ma.is_signed = false; mb.is_signed = false;
    cm_apint q, r;
    ap_divmod_mag(&ma, &mb, &q, &r);
    q.width = a.width; q.is_signed = a.is_signed;
    if (na ^ nb) q = cm_apint_neg(q, nullptr);
    *out = q;
    return true;
}

bool cm_apint_rem(cm_apint a, cm_apint b, cm_apint *out, bool *overflow_out) {
    if (overflow_out) *overflow_out = false;
    if (cm_apint_is_zero(b)) return false;
    bool na = a.is_signed && ap_sign_bit(&a);
    bool nb = b.is_signed && ap_sign_bit(&b);
    cm_apint ma = na ? cm_apint_neg(a, nullptr) : a;
    cm_apint mb = nb ? cm_apint_neg(b, nullptr) : b;
    ma.is_signed = false; mb.is_signed = false;
    cm_apint q, r;
    ap_divmod_mag(&ma, &mb, &q, &r);
    r.width = a.width; r.is_signed = a.is_signed;
    // C truncation: remainder takes the sign of the dividend.
    if (na) r = cm_apint_neg(r, nullptr);
    *out = r;
    return true;
}

// ---------------------------------------------------------------------------
// Shifts.
// ---------------------------------------------------------------------------
cm_apint cm_apint_shl(cm_apint a, uint64_t bits, bool *overflow_out) {
    cm_apint r = cm_apint_zero(a.width, a.is_signed);
    bool ov = false;
    if (bits >= a.width) {
        if (!cm_apint_is_zero(a)) ov = true;
        if (overflow_out) *overflow_out = ov;
        return r;   // all bits shifted out
    }
    uint32_t limb_sh = (uint32_t)(bits / CM_APINT_LIMB_BITS);
    uint32_t bit_sh = (uint32_t)(bits % CM_APINT_LIMB_BITS);
    for (uint32_t i = CM_APINT_MAX_LIMBS; i-- > 0; ) {
        uint64_t v = 0;
        if (i >= limb_sh) {
            v = a.limbs[i - limb_sh] << bit_sh;
            if (bit_sh && i > limb_sh)
                v |= a.limbs[i - limb_sh - 1] >> (CM_APINT_LIMB_BITS - bit_sh);
        }
        r.limbs[i] = v;
    }
    if (overflow_out) {
        // Overflow if any 1-bit was shifted past width (or sign change for signed).
        for (uint32_t bit = a.width; bit < a.width + bits && bit < CM_APINT_MAX_BITS; ++bit) {
            uint32_t src = (uint32_t)(bit - bits);
            if (src < a.width && ap_bit(&a, src)) { ov = true; break; }
        }
        *overflow_out = ov;
    }
    ap_mask(&r);
    return r;
}

cm_apint cm_apint_shr(cm_apint a, uint64_t bits) {
    cm_apint r = cm_apint_zero(a.width, a.is_signed);
    bool arith = a.is_signed && ap_sign_bit(&a);
    if (bits >= a.width) {
        if (arith) { r = cm_apint_from_i64(-1, a.width, a.is_signed); }
        return r;
    }
    uint32_t limb_sh = (uint32_t)(bits / CM_APINT_LIMB_BITS);
    uint32_t bit_sh = (uint32_t)(bits % CM_APINT_LIMB_BITS);
    for (uint32_t i = 0; i < CM_APINT_MAX_LIMBS; ++i) {
        uint64_t v = 0;
        if (i + limb_sh < CM_APINT_MAX_LIMBS) {
            v = a.limbs[i + limb_sh] >> bit_sh;
            if (bit_sh && i + limb_sh + 1 < CM_APINT_MAX_LIMBS)
                v |= a.limbs[i + limb_sh + 1] << (CM_APINT_LIMB_BITS - bit_sh);
        }
        r.limbs[i] = v;
    }
    ap_mask(&r);
    if (arith) {
        // Fill the vacated high bits [width-bits, width) with 1.
        for (uint32_t bit = (uint32_t)(a.width - bits); bit < a.width; ++bit)
            r.limbs[bit / CM_APINT_LIMB_BITS] |= ((uint64_t)1 << (bit % CM_APINT_LIMB_BITS));
        ap_mask(&r);
    }
    return r;
}

// ---------------------------------------------------------------------------
// Extraction.
// ---------------------------------------------------------------------------
uint64_t cm_apint_to_u64(cm_apint a) { return a.limbs[0]; }

bool cm_apint_fits_u64(cm_apint a) {
    if (cm_apint_is_negative(a)) return false;
    for (uint32_t i = 1; i < CM_APINT_MAX_LIMBS; ++i) if (a.limbs[i]) return false;
    return true;
}
bool cm_apint_fits_i64(cm_apint a) {
    bool neg = cm_apint_is_negative(a);
    if (!neg) {
        for (uint32_t i = 1; i < CM_APINT_MAX_LIMBS; ++i) if (a.limbs[i]) return false;
        return (a.limbs[0] >> 63) == 0;       // top bit clear => fits positive i64
    }
    cm_apint m = cm_apint_neg(a, nullptr);
    for (uint32_t i = 1; i < CM_APINT_MAX_LIMBS; ++i) if (m.limbs[i]) return false;
    return m.limbs[0] <= ((uint64_t)1 << 63);  // |INT64_MIN| == 2^63
}

// ---------------------------------------------------------------------------
// Stringification.
// ---------------------------------------------------------------------------
void cm_apint_to_hex(cm_apint a, cm_bytes *b) {
    // Print magnitude (sign-unaware), most significant nonzero nibble first.
    uint32_t top = 0;
    for (uint32_t i = CM_APINT_MAX_LIMBS; i-- > 0; ) {
        if (a.limbs[i]) { top = i; break; }
    }
    bool started = false;
    for (uint32_t i = top + 1; i-- > 0; ) {
        for (uint32_t nib = 16; nib-- > 0; ) {
            unsigned d = (unsigned)((a.limbs[i] >> (nib * 4)) & 0xfu);
            if (!started) {
                if (d == 0 && !(i == 0 && nib == 0)) continue;
                started = true;
            }
            char c = (char)(d < 10 ? '0' + d : 'a' + (d - 10));
            cm_text_putc(b, c);
        }
    }
    if (!started) cm_text_putc(b, '0');
}

void cm_apint_to_decimal(cm_apint a, cm_bytes *b) {
    bool neg = cm_apint_is_negative(a);
    cm_apint mag = neg ? cm_apint_neg(a, nullptr) : a;
    mag.is_signed = false;
    if (cm_apint_is_zero(mag)) { if (neg) {} cm_text_putc(b, '0'); return; }

    // The divide-by-10 step needs a divisor that can actually hold the value 10,
    // so the working width must be >= 4 bits. Narrow magnitudes (e.g. an i1
    // constant) would otherwise truncate `ten` to 0 and divide by zero. Widen
    // the (already non-negative) magnitude to a safe width; the value is
    // unchanged because zero-extension preserves an unsigned magnitude.
    if (mag.width < 4) {
        bool ov = false;
        mag = cm_apint_cast(mag, 4, false, &ov);
        (void)ov;
    }

    // Repeated divide-by-10 collecting digits, then reverse.
    char digits[CM_APINT_MAX_BITS]; // generous (>= decimal length)
    size_t n = 0;
    cm_apint ten = cm_apint_from_u64(10u, mag.width, false);
    cm_apint cur = mag;
    while (!cm_apint_is_zero(cur)) {
        cm_apint q, r;
        ap_divmod_mag(&cur, &ten, &q, &r);
        digits[n++] = (char)('0' + (unsigned)(r.limbs[0] % 10u));
        cur = q;
    }
    if (neg) cm_text_putc(b, '-');
    while (n-- > 0) cm_text_putc(b, digits[n]);
}

// ---------------------------------------------------------------------------
// Parsing.
// ---------------------------------------------------------------------------
cm_status cm_apint_from_string(const char *s, size_t len, unsigned base,
                               uint16_t width, bool is_signed,
                               cm_apint *out, bool *overflow_out) {
    if (!s || !out) return CM_ERR_INVALID_ARG;
    if (base != 2 && base != 8 && base != 10 && base != 16) return CM_ERR_INVALID_ARG;
    if (!ap_check_width(width)) return CM_ERR_INVALID_ARG;
    // Accumulate at a generous wide unsigned, detect overflow against width.
    cm_apint acc = cm_apint_zero(CM_APINT_MAX_BITS, false);
    cm_apint b_ap = cm_apint_from_u64(base, CM_APINT_MAX_BITS, false);
    bool any = false;
    for (size_t i = 0; i < len; ++i) {
        char c = s[i];
        unsigned d;
        if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
        else return CM_ERR_PARSE;
        if (d >= base) return CM_ERR_PARSE;
        any = true;
        acc = cm_apint_mul(acc, b_ap, nullptr);
        cm_apint dig = cm_apint_from_u64(d, CM_APINT_MAX_BITS, false);
        acc = cm_apint_add(acc, dig, nullptr);
    }
    if (!any) return CM_ERR_PARSE;
    // Fit to target width.
    bool ov = false;
    cm_apint fitted = cm_apint_cast(acc, width, is_signed, &ov);
    if (overflow_out) *overflow_out = ov;
    *out = fitted;
    return ov ? CM_ERR_LIMIT : CM_OK;
}
