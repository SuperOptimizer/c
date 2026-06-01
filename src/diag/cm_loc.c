// cm_loc.c — non-inline helpers for the location data model (docs/03 §3).
//
// The bulk of cm_loc/cm_range is header-inline (trivial accessors). This TU
// carries the few helpers that benefit from being out of line and provides a
// translation unit for the loc layer so it links into libcm_support.
#include "cm_loc.h"

// Order two ranges by their begin loc, then by their end loc. Used by the diag
// engine when it needs a stable, loc-dense ordering of spans (docs/03 §5.4).
[[nodiscard]] int cm_range_cmp(cm_range a, cm_range b) {
    int c = cm_loc_cmp(a.begin, b.begin);
    if (c != 0) return c;
    return cm_loc_cmp(a.end, b.end);
}

// Hull of two ranges: the smallest range covering both, by dense loc order.
// CM_LOC_NONE operands are treated as absent (the other range wins).
[[nodiscard]] cm_range cm_range_hull(cm_range a, cm_range b) {
    if (!cm_range_is_valid(a)) return b;
    if (!cm_range_is_valid(b)) return a;
    cm_loc begin = (cm_loc_cmp(a.begin, b.begin) <= 0) ? a.begin : b.begin;
    cm_loc end   = (cm_loc_cmp(a.end,   b.end)   >= 0) ? a.end   : b.end;
    return (cm_range){ .begin = begin, .end = end };
}
