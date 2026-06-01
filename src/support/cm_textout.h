// cm_textout.h — deterministic text formatting on top of the byte sink
// (docs/02 §4.2, docs/13 [00-OQ4]).
//
// All textual emission (diagnostics, -S asm, textual CMIR) routes through these
// helpers so that NO emitted byte derives from host printf("%g"), the C locale,
// or host integer formatting. We provide:
//   * our own base-10 integer formatting (signed/unsigned, fixed width pad);
//   * our own SHORTEST-ROUND-TRIP float→decimal (a Dragon4/Steele–White free-
//     format algorithm on the IEEE-754 bits), correctly rounded and host-
//     independent;
//   * fixed newline policy ('\n') — emitters never write host line endings.
//
// Everything writes through a cm_bytes sink (cm_bytesink.h); none of it consults
// locale or wall-clock state.
#ifndef CM_SUPPORT_CM_TEXTOUT_H
#define CM_SUPPORT_CM_TEXTOUT_H

#include <stddef.h>
#include <stdint.h>

#include "cm_bytesink.h"

// --- raw text ---------------------------------------------------------------
void cm_text_putc(cm_bytes *b, char c);
void cm_text_puts(cm_bytes *b, const char *s);          // until NUL
void cm_text_write(cm_bytes *b, const char *s, size_t n);

// --- integers (base 10, locale-free) ----------------------------------------
void cm_text_u64(cm_bytes *b, uint64_t v);
void cm_text_i64(cm_bytes *b, int64_t v);
// Zero-padded to at least `width` digits (sign, if any, precedes the padding for
// signed values). width 0 means "natural width".
void cm_text_u64_pad(cm_bytes *b, uint64_t v, size_t width);

// --- hex (lowercase, locale-free) -------------------------------------------
// `width` zero-pads the hex digits (no "0x" prefix is emitted).
void cm_text_hex_u64(cm_bytes *b, uint64_t v, size_t width);

// --- floating point (shortest round-trip, host-independent) -----------------
// Format `v` (a binary64) as the SHORTEST decimal string that parses back to the
// exact same double (docs/13 [00-OQ4]). Produces forms like "0", "1.5",
// "3.14159", "1e+30", "inf", "-inf", "nan". Never uses host printf.
void cm_text_f64(cm_bytes *b, double v);

// Lower-level: write the shortest decimal of `v` into `buf` (size `cap`),
// NUL-terminating; returns the length written (excluding NUL). `cap` must be at
// least CM_F64_BUF_MIN. Useful for tests and callers that want the chars first.
#define CM_F64_BUF_MIN ((size_t)32)
size_t cm_format_f64(double v, char *buf, size_t cap);

#endif // CM_SUPPORT_CM_TEXTOUT_H
