// cm_type_rules.h — canonicalization, rank, promotion, UAC, compatibility,
// composite types (docs/04 §7.1, §7.2, §7.3, §7.8).
//
// These are the PURE type-algebra functions sema's checkers call. They live in
// src/sema (not cm_type.c) so M2's structural builders + the parse-conformance
// goldens are untouched. All allocation goes through the cm_type_ctx arena.
// Deterministic: results depend only on the input type structure.
#ifndef CM_SEMA_CM_TYPE_RULES_H
#define CM_SEMA_CM_TYPE_RULES_H

#include <stdbool.h>
#include <stdint.h>

#include "cm_type.h"
#include "cm_target_layout.h"

// ---------------------------------------------------------------------------
// Sugar stripping & canonicalization (docs/04 §7.1).
// ---------------------------------------------------------------------------
// Strip ONE layer of typedef/typeof sugar (and resolve typeof's resolved type),
// returning the underlying type; identity for non-sugar. Qualifiers on the sugar
// node are merged onto the result.
[[nodiscard]] cm_type *cm_type_desugar(cm_type_ctx *tc, cm_type *t);

// The fully canonical type for `t`: sugar fully stripped, qualifiers normalized,
// children canonicalized; the result is interned per (cm_type_ctx) so that
// type-equality is POINTER equality on canonical nodes (docs/04 §7.1). Caches
// the result on t->canonical. `t` itself is preserved for diagnostics.
[[nodiscard]] cm_type *cm_type_canonical(cm_type_ctx *tc, cm_type *t);

// Pointer-equality type identity AFTER canonicalization (the cheap path once
// both operands have been canonicalized). For convenience when one side may be
// sugar, callers use cm_type_canonical first.
[[nodiscard]] bool cm_type_same(cm_type_ctx *tc, cm_type *a, cm_type *b);

// The CM_QUAL_* bits carried by `t` after desugaring (merging sugar quals).
[[nodiscard]] uint8_t cm_type_quals_of(cm_type_ctx *tc, cm_type *t);

// ---------------------------------------------------------------------------
// Signedness / rank (docs/04 §7.2, §7.3).
// ---------------------------------------------------------------------------
// True if `t` (after desugar) is an integer type whose representation is signed.
// Plain char follows the target (docs/13 §04-OQ5). enum follows its underlying.
[[nodiscard]] bool cm_type_int_is_signed(cm_type_ctx *tc, const cm_target_layout *tl,
                                         cm_type *t);

// Integer conversion rank (docs/04 §7.2). A larger number is a higher rank.
// bool < char family < short < int < long < long long < __int128; _BitInt(N)
// ranked by N; enum ranks as its underlying. Returns 0 for non-integers.
[[nodiscard]] uint32_t cm_type_int_rank(cm_type_ctx *tc, const cm_target_layout *tl,
                                        cm_type *t);

// ---------------------------------------------------------------------------
// Integer promotions & usual arithmetic conversions (docs/04 §7.2, §7.3).
// ---------------------------------------------------------------------------
// The integer promotions: a type of rank < int promotes to int (or unsigned int
// if int can't hold all its values). _BitInt below int width does NOT promote
// (C23 §7.3). float/double/etc. are returned unchanged (this is integer-only).
// Returns the promoted type (canonical builtin singleton), or `t` if no change.
[[nodiscard]] cm_type *cm_type_promote(cm_type_ctx *tc, const cm_target_layout *tl,
                                       cm_type *t);

// Usual arithmetic conversions (docs/04 §7.2). Returns the COMMON type both
// operands convert to. Floating rules first (higher format wins, complex/decimal
// ordering), else integer promotions then sign/rank rules. Returns null only if
// an operand is non-arithmetic (caller already diagnosed). The conversions to
// insert are: convert each operand whose canonical type != the result.
[[nodiscard]] cm_type *cm_type_uac(cm_type_ctx *tc, const cm_target_layout *tl,
                                   cm_type *a, cm_type *b);

// ---------------------------------------------------------------------------
// Compatibility & composite (docs/04 §7.8).
// ---------------------------------------------------------------------------
// Structural type compatibility after sugar stripping (qualifiers must match;
// arrays compatible if element types compatible and lengths agree where both
// known; functions per prototype rules; tags by tag+members). `std_c23` selects
// the C23-tightened tag rules where they differ.
[[nodiscard]] bool cm_type_compatible(cm_type_ctx *tc, cm_type *a, cm_type *b,
                                      bool std_c23);

// Composite type of two compatible types (docs/04 §7.8): merges []+[N] to [N],
// prototype+non-prototype to the prototype, etc. Returns null if incompatible.
[[nodiscard]] cm_type *cm_type_composite(cm_type_ctx *tc, cm_type *a, cm_type *b,
                                         bool std_c23);

#endif // CM_SEMA_CM_TYPE_RULES_H
