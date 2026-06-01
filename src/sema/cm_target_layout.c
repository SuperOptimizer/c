// cm_target_layout.c — built-in frontend layout views (docs/04 §7.9).
//
// Two co-equal LP64 Linux targets. Sizes/aligns follow the SysV x86-64 psABI and
// the AArch64 AAPCS64 (they agree on all builtins except `long double`). Plain
// char is SIGNED on both (docs/13 §04-OQ5). This is the M3 stand-in; 07 supplies
// the production descriptor at M4+.

#include "cm_target_layout.h"

#include "cm_panic.h"

// Common LP64 integer/float sizes (bytes) shared by both targets, indexed by
// cm_type_kind for the builtin range. Long double differs and is patched below.
static void fill_lp64_common(cm_target_layout *t) {
    for (uint32_t i = 0; i < CM_TYPE__BUILTIN_COUNT; ++i) {
        t->size_of[i] = 0; t->align_of[i] = 0;
    }
    #define SET(K, SZ, AL) do { t->size_of[K] = (SZ); t->align_of[K] = (AL); } while (0)
    SET(CM_TYPE_VOID,   1, 1);   // gnu: sizeof(void)==1
    SET(CM_TYPE_BOOL,   1, 1);
    SET(CM_TYPE_CHAR,   1, 1);
    SET(CM_TYPE_SCHAR,  1, 1);
    SET(CM_TYPE_UCHAR,  1, 1);
    SET(CM_TYPE_SHORT,  2, 2);
    SET(CM_TYPE_USHORT, 2, 2);
    SET(CM_TYPE_INT,    4, 4);
    SET(CM_TYPE_UINT,   4, 4);
    SET(CM_TYPE_LONG,   8, 8);
    SET(CM_TYPE_ULONG,  8, 8);
    SET(CM_TYPE_LLONG,  8, 8);
    SET(CM_TYPE_ULLONG, 8, 8);
    SET(CM_TYPE_INT128, 16, 16);
    SET(CM_TYPE_UINT128,16, 16);
    SET(CM_TYPE_FLOAT,  4, 4);
    SET(CM_TYPE_DOUBLE, 8, 8);
    // long double patched per target.
    SET(CM_TYPE_DECIMAL32,  4, 4);
    SET(CM_TYPE_DECIMAL64,  8, 8);
    SET(CM_TYPE_DECIMAL128, 16, 16);
    // NOTE: CM_TYPE_NULLPTR_T sits AFTER CM_TYPE__BUILTIN_COUNT in the M2 enum
    // (the count bounds at CM_TYPE_IMAGINARY+1), so it is NOT table-indexable.
    // nullptr_t is pointer-sized/aligned: callers use pointer_size/pointer_align.
    // COMPLEX/IMAGINARY wrap a real float; size is 2x pointee (filled by sema
    // from the pointee), left 0 here as "computed".
    #undef SET
}

static void noop_layout_record(const cm_target_layout *tl, cm_type *record) {
    // M3 skeleton: real member-offset/bit-field computation is filled by the
    // record-layout area agent. Left as a no-op chokepoint so the seam links.
    (void)tl; (void)record;
}
static void noop_layout_enum(const cm_target_layout *tl, cm_type *enum_type) {
    (void)tl; (void)enum_type;
}

bool cm_target_layout_init(cm_target_layout *out, cm_target_id id) {
    if (!out) return false;
    fill_lp64_common(out);
    out->char_bit = 8;
    out->char_is_signed = true;             // docs/13 §04-OQ5
    out->size_t_kind = CM_TYPE_ULONG;
    out->ptrdiff_t_kind = CM_TYPE_LONG;
    out->wchar_kind = CM_TYPE_INT;          // Linux: wchar_t == int
    out->wint_kind = CM_TYPE_UINT;
    out->bitint_maxwidth = 128;             // conservative M3 cap; 07 may raise
    out->pointer_size = 8;
    out->pointer_align = 8;
    out->endianness = CM_ENDIAN_LITTLE;
    out->id = id;
    out->layout_record = noop_layout_record;
    out->layout_enum = noop_layout_enum;

    switch (id) {
        case CM_TARGET_X86_64_LINUX:
            // x87 80-bit extended, stored in 16 bytes, 16-aligned.
            out->size_of[CM_TYPE_LDOUBLE]  = 16;
            out->align_of[CM_TYPE_LDOUBLE] = 16;
            out->biggest_alignment = 16;
            return true;
        case CM_TARGET_ARM64_LINUX:
            // IEEE binary128, 16 bytes, 16-aligned.
            out->size_of[CM_TYPE_LDOUBLE]  = 16;
            out->align_of[CM_TYPE_LDOUBLE] = 16;
            out->biggest_alignment = 16;
            return true;
    }
    return false;
}

uint16_t cm_target_size_of(const cm_target_layout *tl, cm_type_kind k) {
    if (!tl || (uint32_t)k >= CM_TYPE__BUILTIN_COUNT) cm_panic("cm_target_size_of: bad kind");
    return tl->size_of[k];
}
uint16_t cm_target_align_of(const cm_target_layout *tl, cm_type_kind k) {
    if (!tl || (uint32_t)k >= CM_TYPE__BUILTIN_COUNT) cm_panic("cm_target_align_of: bad kind");
    return tl->align_of[k];
}
