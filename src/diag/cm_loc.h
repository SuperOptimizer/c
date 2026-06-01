// cm_loc.h — the universal location token + resolved position types.
//
// Owned by docs/03-diagnostics.md §3. A cm_loc is an opaque 32-bit handle into
// the source manager (docs/03 §3.1): 4 bytes per token because a TU can carry
// tens of millions of them, and line/col are derived on demand. The resolved,
// human-facing position is cm_pos; a half-open span is cm_range.
//
// This header depends only on src/support/cm_status.h and the support string
// view (cm_strview). It defines NO storage — the source manager (cm_source.h)
// turns a cm_loc into a cm_pos.
#ifndef CM_DIAG_CM_LOC_H
#define CM_DIAG_CM_LOC_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#include "cm_status.h"

// cm_strview — a non-owning view of a byte range. This is a support-layer type
// (Pillar A owns the canonical definition in src/support). We declare it here
// under a shared guard so this header is self-sufficient for syntax checking and
// never double-defines the struct when the support header is also included.
#ifndef CM_STRVIEW_DEFINED
#define CM_STRVIEW_DEFINED
typedef struct {
    const char *ptr;   // not NUL-terminated; may be nullptr when len == 0
    size_t      len;   // length in bytes
} cm_strview;
#endif // CM_STRVIEW_DEFINED

// CM_SV — build a cm_strview from a string *literal* (compile-time length).
#define CM_SV(lit) ((cm_strview){ .ptr = ("" lit), .len = (sizeof(lit) - 1) })

// The opaque location handle. raw == 0 is "no location".
typedef struct {
    uint32_t raw;
} cm_loc;

#define CM_LOC_NONE ((cm_loc){ 0 })

[[nodiscard]] static inline bool cm_loc_is_valid(cm_loc l) {
    return l.raw != 0;
}

[[nodiscard]] static inline bool cm_loc_eq(cm_loc a, cm_loc b) {
    return a.raw == b.raw;
}

// Compare two locs by their dense creation order (docs/03 §3.1). cm_loc values
// are monotonically increasing in lex/expansion order, giving the diag engine a
// cheap stable tiebreak key (docs/03 §5.4). Returns <0, 0, >0.
[[nodiscard]] static inline int cm_loc_cmp(cm_loc a, cm_loc b) {
    if (a.raw < b.raw) return -1;
    if (a.raw > b.raw) return 1;
    return 0;
}

// A resolved, human-facing position. Produced by the source manager on demand
// (docs/03 §3.1). `filename` is a non-owning view valid for the srcmgr lifetime.
typedef struct {
    const char *filename;   // as the user would name it (post-#line)
    uint32_t    line;       // 1-based
    uint32_t    col;        // 1-based; byte column by default (docs/03 §3.3)
    uint64_t    byte_off;   // 0-based byte offset into the presumed file buffer
    bool        in_macro;   // true if this came from a macro expansion
} cm_pos;

// A half-open source range [begin, end). end == begin means a point.
typedef struct {
    cm_loc begin, end;
} cm_range;

[[nodiscard]] static inline cm_range cm_range_point(cm_loc l) {
    return (cm_range){ .begin = l, .end = l };
}

[[nodiscard]] static inline bool cm_range_is_point(cm_range r) {
    return r.begin.raw == r.end.raw;
}

[[nodiscard]] static inline bool cm_range_is_valid(cm_range r) {
    return cm_loc_is_valid(r.begin);
}

// Out-of-line helpers (impl in cm_loc.c).
[[nodiscard]] int      cm_range_cmp(cm_range a, cm_range b);
[[nodiscard]] cm_range cm_range_hull(cm_range a, cm_range b);

#endif // CM_DIAG_CM_LOC_H
