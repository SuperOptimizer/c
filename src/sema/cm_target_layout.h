// cm_target_layout.h — frontend-facing target ABI sub-view (docs/04 §7.9, §8.10).
//
// This is the M3 STAND-IN for 07's cm_target_desc: the narrow, read-only view
// of type sizes/alignments + record/enum layout the frontend needs to size
// types and compute member offsets. 07 lands M4+ and will supply the real
// descriptor; this struct is shaped so 07 can construct it (or project it) with
// no frontend changes. The frontend NEVER hardcodes sizeof(long): it reads this
// table. Two co-equal targets are provided (x86_64-linux LP64, arm64-linux),
// selectable by enum so nothing is x86-only-hardcoded (DECISIONS.md "Targets").
#ifndef CM_SEMA_CM_TARGET_LAYOUT_H
#define CM_SEMA_CM_TARGET_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>

#include "cm_type.h"   // cm_type, cm_type_kind, CM_TYPE__BUILTIN_COUNT

// Byte order of the target (docs/04 §7.9 cm_endianness). Defined here for M3;
// 07 owns the canonical definition later (compatible layout).
#ifndef CM_ENDIANNESS_DEFINED
#define CM_ENDIANNESS_DEFINED
typedef enum : uint8_t {
    CM_ENDIAN_LITTLE = 0,
    CM_ENDIAN_BIG,
} cm_endianness;
#endif

// Which built-in target's layout to materialize.
typedef enum : uint8_t {
    CM_TARGET_X86_64_LINUX = 0,   // LP64, long double = x87 80-bit, char signed
    CM_TARGET_ARM64_LINUX,        // LP64, long double = IEEE binary128, char signed
} cm_target_id;

// The frontend layout view (docs/04 §7.9). `layout_record` is the record-layout
// hook (sizes/offsets/padding/bit-field packing); DISTINCT from 07's call-ABI
// classify_aggregate. `layout_enum` computes an enum's underlying integer type +
// size when not C23-fixed.
typedef struct cm_target_layout cm_target_layout;
struct cm_target_layout {
    uint16_t size_of [CM_TYPE__BUILTIN_COUNT];   // bytes; 0 == not applicable
    uint16_t align_of[CM_TYPE__BUILTIN_COUNT];

    uint8_t  char_bit;          // 8 on our targets
    bool     char_is_signed;    // true on both our targets (docs/13 §04-OQ5)

    cm_type_kind size_t_kind, ptrdiff_t_kind, wchar_kind, wint_kind;
    uint16_t bitint_maxwidth;
    uint8_t  pointer_size, pointer_align;
    uint8_t  biggest_alignment;
    cm_endianness endianness;
    cm_target_id  id;

    // Record-layout hook: compute size/align of `record` and the byte offset of
    // each member (writes into the type's member array / size+align fields).
    // Bit-field straddling is handled here per the target ABI.
    void (*layout_record)(const cm_target_layout *tl, cm_type *record);
    // Enum-layout hook: pick the underlying integer type + size/align for a
    // (non-fixed) enum given the min/max enumerator values already computed.
    void (*layout_enum)(const cm_target_layout *tl, cm_type *enum_type);
};

// Populate `*out` with the layout for `id`. Returns false on an unknown id.
[[nodiscard]] bool cm_target_layout_init(cm_target_layout *out, cm_target_id id);

// The locked M3 default target (docs/13: x86_64-linux).
[[nodiscard]] static inline cm_target_id cm_target_default(void) {
    return CM_TARGET_X86_64_LINUX;
}

// Convenience size/align lookups for a builtin scalar kind (assert-guarded).
[[nodiscard]] uint16_t cm_target_size_of(const cm_target_layout *tl, cm_type_kind k);
[[nodiscard]] uint16_t cm_target_align_of(const cm_target_layout *tl, cm_type_kind k);

#endif // CM_SEMA_CM_TARGET_LAYOUT_H
