// cm_bytesink.h — deterministic, endian-explicit output buffer (docs/02 §4.1).
//
// A cm_bytes is a growable byte buffer that every emitter writes through. Its
// integer writers are FIXED-WIDTH and ENDIAN-EXPLICIT: the caller picks le/be
// per the target format, so the same logical artifact yields identical bytes on
// any host (docs/02 §4.1, §7.4). Host-width writes (long, size_t, pointers) are
// banned from emit paths — there is deliberately no cm_put_size_t.
//
// Padding is explicit and fills with a defined byte (default 0x00) so alignment
// gaps never carry stale memory (docs/02 §4.1). Backing memory is arena- or
// OS-allocated; growth aborts on OOM (docs/02 §2.6).
#ifndef CM_SUPPORT_CM_BYTESINK_H
#define CM_SUPPORT_CM_BYTESINK_H

#include <stddef.h>
#include <stdint.h>

#include "cm_arena.h"

typedef struct {
    uint8_t  *data;    // buffer base (arena- or OS-backed)
    size_t    len;     // bytes written
    size_t    cap;     // capacity
    cm_arena *arena;   // nullptr ⇒ OS-backed (cm_bytes_free releases)
} cm_bytes;

void cm_bytes_init(cm_bytes *b, cm_arena *arena);   // arena nullptr ⇒ OS-backed
void cm_bytes_free(cm_bytes *b);                    // OS-backed only; no-op for arena
void cm_bytes_reserve(cm_bytes *b, size_t min_cap);

void cm_bytes_write(cm_bytes *b, const void *p, size_t n);
void cm_bytes_zero(cm_bytes *b, size_t n);                   // n zero bytes
void cm_bytes_fill(cm_bytes *b, uint8_t byte, size_t n);     // n copies of byte
void cm_bytes_align(cm_bytes *b, size_t align, uint8_t pad); // pad to alignment

// Fixed-width, endian-explicit integer writers. NEVER write host-width values.
void cm_put_u8   (cm_bytes *b, uint8_t  v);
void cm_put_u16le(cm_bytes *b, uint16_t v);
void cm_put_u16be(cm_bytes *b, uint16_t v);
void cm_put_u32le(cm_bytes *b, uint32_t v);
void cm_put_u32be(cm_bytes *b, uint32_t v);
void cm_put_u64le(cm_bytes *b, uint64_t v);
void cm_put_u64be(cm_bytes *b, uint64_t v);

// Signed variants write the two's-complement bit pattern of the same width.
void cm_put_i8   (cm_bytes *b, int8_t  v);
void cm_put_i16le(cm_bytes *b, int16_t v);
void cm_put_i16be(cm_bytes *b, int16_t v);
void cm_put_i32le(cm_bytes *b, int32_t v);
void cm_put_i32be(cm_bytes *b, int32_t v);
void cm_put_i64le(cm_bytes *b, int64_t v);
void cm_put_i64be(cm_bytes *b, int64_t v);

#endif // CM_SUPPORT_CM_BYTESINK_H
