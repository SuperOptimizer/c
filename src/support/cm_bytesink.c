// cm_bytesink.c — deterministic output buffer + endian-explicit writers
// (docs/02 §4.1).
//
// Integer writers compose the output byte-by-byte with explicit shifts, never a
// host memcpy of a multibyte integer (which would leak host endianness, docs/02
// §4.1). Signed writers reinterpret through the matching unsigned width, which
// is the two's-complement bit pattern on every host C23 targets.

#include "cm_bytesink.h"

#include <string.h>

#include "cm_platform.h"
#include "cm_panic.h"

#define CM_BYTES_MIN_CAP ((size_t)64)

void cm_bytes_init(cm_bytes *b, cm_arena *arena) {
    if (!b) cm_panic("bytes_init on null sink");
    b->data = nullptr;
    b->len = 0;
    b->cap = 0;
    b->arena = arena;
}

void cm_bytes_free(cm_bytes *b) {
    if (!b) return;
    if (!b->arena && b->data) cm_os_free(b->data, b->cap);
    b->data = nullptr;
    b->len = 0;
    b->cap = 0;
}

void cm_bytes_reserve(cm_bytes *b, size_t min_cap) {
    if (!b) cm_panic("bytes_reserve on null sink");
    if (min_cap <= b->cap) return;
    size_t new_cap = b->cap ? b->cap : CM_BYTES_MIN_CAP;
    while (new_cap < min_cap) {
        size_t doubled = new_cap * 2;
        if (doubled < new_cap) { new_cap = min_cap; break; }
        new_cap = doubled;
    }
    uint8_t *nd;
    if (b->arena) {
        nd = (uint8_t *)cm_arena_alloc(b->arena, new_cap, alignof(max_align_t));
    } else {
        nd = (uint8_t *)cm_os_alloc(new_cap);
        if (!nd) cm_panic("out of memory (byte sink)");
    }
    if (b->len) memcpy(nd, b->data, b->len);
    if (!b->arena && b->data) cm_os_free(b->data, b->cap);
    b->data = nd;
    b->cap = new_cap;
}

void cm_bytes_write(cm_bytes *b, const void *p, size_t n) {
    if (n == 0) return;
    cm_bytes_reserve(b, b->len + n);
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

void cm_bytes_fill(cm_bytes *b, uint8_t byte, size_t n) {
    if (n == 0) return;
    cm_bytes_reserve(b, b->len + n);
    memset(b->data + b->len, byte, n);
    b->len += n;
}

void cm_bytes_zero(cm_bytes *b, size_t n) { cm_bytes_fill(b, 0x00, n); }

void cm_bytes_align(cm_bytes *b, size_t align, uint8_t pad) {
    if (align == 0 || (align & (align - 1)) != 0) cm_panic("bytes_align: not power of two");
    size_t rem = b->len & (align - 1);
    if (rem) cm_bytes_fill(b, pad, align - rem);
}

// --- fixed-width writers ----------------------------------------------------
void cm_put_u8(cm_bytes *b, uint8_t v) {
    cm_bytes_reserve(b, b->len + 1);
    b->data[b->len++] = v;
}

void cm_put_u16le(cm_bytes *b, uint16_t v) {
    uint8_t t[2] = { (uint8_t)(v), (uint8_t)(v >> 8) };
    cm_bytes_write(b, t, 2);
}
void cm_put_u16be(cm_bytes *b, uint16_t v) {
    uint8_t t[2] = { (uint8_t)(v >> 8), (uint8_t)(v) };
    cm_bytes_write(b, t, 2);
}
void cm_put_u32le(cm_bytes *b, uint32_t v) {
    uint8_t t[4] = { (uint8_t)(v), (uint8_t)(v >> 8),
                     (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    cm_bytes_write(b, t, 4);
}
void cm_put_u32be(cm_bytes *b, uint32_t v) {
    uint8_t t[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16),
                     (uint8_t)(v >> 8), (uint8_t)(v) };
    cm_bytes_write(b, t, 4);
}
void cm_put_u64le(cm_bytes *b, uint64_t v) {
    uint8_t t[8];
    for (int i = 0; i < 8; i++) t[i] = (uint8_t)(v >> (8 * i));
    cm_bytes_write(b, t, 8);
}
void cm_put_u64be(cm_bytes *b, uint64_t v) {
    uint8_t t[8];
    for (int i = 0; i < 8; i++) t[i] = (uint8_t)(v >> (8 * (7 - i)));
    cm_bytes_write(b, t, 8);
}

// Signed: reinterpret as the same-width unsigned (two's-complement bit pattern).
void cm_put_i8   (cm_bytes *b, int8_t  v) { cm_put_u8   (b, (uint8_t)v); }
void cm_put_i16le(cm_bytes *b, int16_t v) { cm_put_u16le(b, (uint16_t)v); }
void cm_put_i16be(cm_bytes *b, int16_t v) { cm_put_u16be(b, (uint16_t)v); }
void cm_put_i32le(cm_bytes *b, int32_t v) { cm_put_u32le(b, (uint32_t)v); }
void cm_put_i32be(cm_bytes *b, int32_t v) { cm_put_u32be(b, (uint32_t)v); }
void cm_put_i64le(cm_bytes *b, int64_t v) { cm_put_u64le(b, (uint64_t)v); }
void cm_put_i64be(cm_bytes *b, int64_t v) { cm_put_u64be(b, (uint64_t)v); }
