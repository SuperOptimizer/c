// cm_type.h — the STRUCTURAL type model (docs/04 §7.1).
//
// For M2 (parse-only) this is a faithful REPRESENTATION of what the declarator
// grammar yields: base types, qualifiers, pointer/array/function/record/enum,
// typedef-name references, _BitInt(N), _Atomic, typeof. Interning and
// canonicalization are MINIMAL here — sema (M3) canonicalizes, computes layout,
// checks compatibility, and folds array lengths. Layout sizes are owned by 07's
// cm_target_layout (docs/04 §7.9) and are left UNKNOWN at parse time.
//
// Arena-owned. Every cm_type lives in the AST context's arena and dies with it.
// No global mutable state.
#ifndef CM_PARSE_CM_TYPE_H
#define CM_PARSE_CM_TYPE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_arena.h"
#include "cm_interner.h"
#include "cm_status.h"

// Forward decls: types reference AST nodes for VLA sizes, array lengths (pre-fold),
// enum/record bodies, and typeof operands. The AST owns these.
typedef struct cm_ast_node cm_ast_node;

// ---------------------------------------------------------------------------
// Type kind (docs/04 §7.1). uint8_t.
// ---------------------------------------------------------------------------
typedef enum : uint8_t {
    CM_TYPE_NONE = 0,        // pending/unknown (M2: not-yet-sema'd expression type)

    // void / bool
    CM_TYPE_VOID,
    CM_TYPE_BOOL,

    // integer zoo (the "builtin" range; layout indices align with §7.9 table)
    CM_TYPE_CHAR, CM_TYPE_SCHAR, CM_TYPE_UCHAR,
    CM_TYPE_SHORT, CM_TYPE_USHORT,
    CM_TYPE_INT, CM_TYPE_UINT,
    CM_TYPE_LONG, CM_TYPE_ULONG,
    CM_TYPE_LLONG, CM_TYPE_ULLONG,
    CM_TYPE_INT128, CM_TYPE_UINT128,        // gnu, gated
    CM_TYPE_BITINT,                          // _BitInt(N): N in payload

    // floating zoo
    CM_TYPE_FLOAT, CM_TYPE_DOUBLE, CM_TYPE_LDOUBLE,
    CM_TYPE_DECIMAL32, CM_TYPE_DECIMAL64, CM_TYPE_DECIMAL128, // gated
    CM_TYPE_COMPLEX, CM_TYPE_IMAGINARY,      // wraps a real float type (payload.pointee)

    CM_TYPE_NULLPTR_T,                       // C23

    // derived
    CM_TYPE_POINTER,
    CM_TYPE_ARRAY,                           // sized (constant) or unsized ([])
    CM_TYPE_VLA,                             // [expr] / [*]
    CM_TYPE_FUNCTION,
    CM_TYPE_STRUCT, CM_TYPE_UNION, CM_TYPE_ENUM,

    // wrappers / sugar
    CM_TYPE_ATOMIC,                          // _Atomic(T)  -> payload.pointee = T
    CM_TYPE_TYPEDEF,                         // typedef-name reference (sugar)
    CM_TYPE_TYPEOF,                          // typeof(expr) / typeof(type) (unresolved)

    CM_TYPE__BUILTIN_COUNT = CM_TYPE_NULLPTR_T + 1, // index bound for layout table
                                                    // (nullptr_t is the last
                                                    // builtin scalar kind)
} cm_type_kind;

// ---------------------------------------------------------------------------
// Qualifier bitset (docs/04 §7.1, §7.6).
// ---------------------------------------------------------------------------
enum {
    CM_QUAL_CONST    = 1u << 0,
    CM_QUAL_VOLATILE = 1u << 1,
    CM_QUAL_RESTRICT = 1u << 2,
    CM_QUAL_ATOMIC   = 1u << 3,   // _Atomic used as a qualifier (vs _Atomic(T))
};

#define CM_SIZE_UNKNOWN UINT32_MAX

// ---------------------------------------------------------------------------
// A function parameter (docs/04 §7.7). For K&R/unprototyped functions the
// param list is empty and `unprototyped` is set.
// ---------------------------------------------------------------------------
typedef struct {
    cm_strid       name;     // CM_STRID_NONE for abstract/unnamed params
    struct cm_type *type;    // parameter type (after array/function decay? NO —
                             // decay is sema's job; recorded as written)
    cm_ast_node   *attrs;    // attribute list node, or null
} cm_param;

// ---------------------------------------------------------------------------
// A struct/union member (docs/04 §7.5). Bit-field width is an AST expr (pre-fold).
// ---------------------------------------------------------------------------
typedef struct {
    cm_strid       name;       // CM_STRID_NONE for anonymous struct/union members
    struct cm_type *type;
    cm_ast_node   *bitwidth;   // bit-field width expr, or null
    cm_ast_node   *attrs;      // attribute list, or null
    bool           is_anonymous; // anonymous struct/union (C11 flatten target)
    // Byte offset of this member within its enclosing record (filled by sema's
    // record layout; CM_SIZE_UNKNOWN until laid out). For union members this is 0.
    // For a bit-field, `offset` is the byte offset of the storage unit and
    // `bit_offset` is the field's least-significant-bit position within the
    // little-endian storage unit starting at `offset`.
    uint32_t       offset;
    // Bit-field placement (filled by record layout). `bit_width` > 0 marks a
    // named bit-field; `bit_offset` is the field's LSB within the byte at
    // `offset`. For a zero-width (unnamed) bit-field these stay 0 and the member
    // is not accessible. `bit_width == 0` => ordinary (non-bit-field) member.
    uint32_t       bit_offset;
    uint32_t       bit_width;
} cm_member;

// ---------------------------------------------------------------------------
// An enumerator (docs/04 §7.5). Value expr pre-fold for M2.
// ---------------------------------------------------------------------------
typedef struct {
    cm_strid     name;
    cm_ast_node *value;        // explicit `= expr`, or null
    cm_ast_node *attrs;
} cm_enumerator;

// ---------------------------------------------------------------------------
// The type node (docs/04 §7.1). Arena-owned; one payload arm per kind.
// ---------------------------------------------------------------------------
typedef struct cm_type cm_type;
struct cm_type {
    cm_type_kind kind;
    uint8_t      quals;        // CM_QUAL_* bitset on THIS type node

    // Layout cache (filled by 07's cm_target_layout in sema; UNKNOWN at parse).
    uint32_t     size;         // bytes, or CM_SIZE_UNKNOWN
    uint32_t     align;        // bytes, or 0 if unknown

    // Canonical pointer: strips typedef/typeof sugar (docs/04 §7.1). Self for a
    // node that is already canonical; filled lazily by sema. Null at parse time.
    cm_type     *canonical;

    union {
        // BITINT
        struct { uint32_t width; bool is_signed; } bitint;

        // POINTER / ATOMIC / COMPLEX / IMAGINARY: single referenced type.
        struct { cm_type *pointee; } ptr;

        // ARRAY (sized/unsized) — length is an AST expr until sema folds it.
        struct {
            cm_type     *elem;
            cm_ast_node *length;   // constant-expr (sized) or null ([])
            bool         is_static;// [static N] in a parameter
            uint8_t      quals;    // qualifiers inside [] in a parameter
        } array;

        // VLA — runtime length expression (or null for [*]).
        struct {
            cm_type     *elem;
            cm_ast_node *size_expr; // runtime length, or null for [*]
            bool         is_star;   // [*] unspecified-size VLA in prototype
        } vla;

        // FUNCTION
        struct {
            cm_type   *ret;
            cm_param  *params;      // arena array, param_count entries
            uint32_t   param_count;
            bool       variadic;    // trailing ...
            bool       unprototyped;// K&R () pre-C23 (no params declared)
        } func;

        // STRUCT / UNION
        struct {
            cm_strid    tag;        // CM_STRID_NONE for anonymous
            cm_member  *members;    // arena array; null + count 0 if incomplete
            uint32_t    member_count;
            bool        is_complete;
            cm_ast_node *attrs;
        } record;

        // ENUM
        struct {
            cm_strid       tag;
            cm_enumerator *enumerators;
            uint32_t       enumerator_count;
            cm_type       *underlying;  // C23 fixed type `enum E : T`, or null
            bool           is_complete;
            cm_ast_node   *attrs;
        } enum_;

        // TYPEDEF (sugar) — name + the type it currently aliases (best-effort).
        struct { cm_strid name; cm_type *aliased; } typedef_;

        // TYPEOF — operand is an expression or a type-name (resolved by sema).
        struct { cm_ast_node *expr; cm_type *type; bool unqual; } typeof_;
    } u;
};

// ---------------------------------------------------------------------------
// The type context: an arena handle + the cached builtin singletons. Minimal
// interning for M2 (one shared node per unqualified builtin kind).
// ---------------------------------------------------------------------------
typedef struct cm_type_ctx cm_type_ctx;

[[nodiscard]] cm_status cm_type_ctx_create(cm_type_ctx **out, cm_arena *arena);

// The arena backing `tc` (for sema's type-rule allocations: canonical nodes,
// promoted/UAC result types, composite types). Additive accessor; M2 unaffected.
[[nodiscard]] cm_arena *cm_type_ctx_arena(cm_type_ctx *tc);

// Get the shared unqualified builtin singleton for a builtin `kind` (VOID..NULLPTR_T,
// not the derived kinds). For derived/qualified types use the constructors below.
// Aborts (programmer error) if `kind` is not a builtin scalar kind.
[[nodiscard]] cm_type *cm_type_builtin(cm_type_ctx *tc, cm_type_kind kind);

// Constructors (arena-owned; minimal/no dedup for M2). Each returns a fresh node
// faithfully describing the shape; sema canonicalizes later.
[[nodiscard]] cm_type *cm_type_pointer(cm_type_ctx *tc, cm_type *pointee,
                                       uint8_t quals);
[[nodiscard]] cm_type *cm_type_array(cm_type_ctx *tc, cm_type *elem,
                                     cm_ast_node *length, bool is_static,
                                     uint8_t inner_quals);
[[nodiscard]] cm_type *cm_type_vla(cm_type_ctx *tc, cm_type *elem,
                                   cm_ast_node *size_expr, bool is_star);
[[nodiscard]] cm_type *cm_type_function(cm_type_ctx *tc, cm_type *ret,
                                        cm_param *params, uint32_t param_count,
                                        bool variadic, bool unprototyped);
[[nodiscard]] cm_type *cm_type_record(cm_type_ctx *tc, cm_type_kind su_kind,
                                      cm_strid tag);

// Tag interning (docs/04 §7.5). Returns the single canonical cm_type node for a
// named struct/union/enum's (kind, tag): the first interned node for that tag is
// the representative; later references map to it and a completing definition's
// body is adopted into the representative in place. Anonymous tags (and non-
// record/enum kinds) are returned unchanged. Called by sema during resolution so
// canonical equality (pointer identity) holds for same-tag types and completion
// of any reference is observed by all. Deterministic (insertion-ordered table).
[[nodiscard]] cm_type *cm_type_ctx_intern_tag(cm_type_ctx *tc, cm_type *t);
[[nodiscard]] cm_type *cm_type_enum(cm_type_ctx *tc, cm_strid tag,
                                    cm_type *underlying);
[[nodiscard]] cm_type *cm_type_bitint(cm_type_ctx *tc, uint32_t width,
                                      bool is_signed);
[[nodiscard]] cm_type *cm_type_atomic(cm_type_ctx *tc, cm_type *inner);
[[nodiscard]] cm_type *cm_type_typedef(cm_type_ctx *tc, cm_strid name,
                                       cm_type *aliased);
[[nodiscard]] cm_type *cm_type_typeof(cm_type_ctx *tc, cm_ast_node *expr,
                                      cm_type *type, bool unqual);

// Return a copy of `t` carrying the additional qualifier bits in `add_quals`.
// If no new bits, returns `t` unchanged. Used by the declarator folder.
[[nodiscard]] cm_type *cm_type_qualify(cm_type_ctx *tc, cm_type *t,
                                       uint8_t add_quals);

// Predicates (structural, pre-canonicalization; sugar-aware best effort).
[[nodiscard]] bool cm_type_is_integer(const cm_type *t);
[[nodiscard]] bool cm_type_is_floating(const cm_type *t);
[[nodiscard]] bool cm_type_is_arithmetic(const cm_type *t);
[[nodiscard]] bool cm_type_is_scalar(const cm_type *t);

// Stable ASCII name of a type kind (for --dump-ast). Static read-only data.
[[nodiscard]] const char *cm_type_kind_name(cm_type_kind k);

#endif // CM_PARSE_CM_TYPE_H
