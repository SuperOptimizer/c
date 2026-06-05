// cm_parse_decl.c — Phase-2 Area A: declarations + the full declarator grammar
// (docs/04 §6.3) + the typedef-name disambiguation USE (§6.2).
//
// This file owns:
//   - cm_parse_decl_specifiers   declaration-specifiers multiset -> base type + flags
//   - cm_parse_at_decl_specifier declaration-vs-statement / proto fork lookahead
//   - cm_parse_declarator        the inside-out declarator -> cm_type folder
//   - cm_parse_declaration       full external/block declaration, init-declarator
//                                lists, function definitions (incl. K&R <= gnu17)
//   - cm_parse_type_name         (type-name) for casts/sizeof/_Generic/va_arg
//   - cm_parse_at_type_name      cast-vs-paren disambiguation
//
// SCOPE FENCE: M2 is PARSE-ONLY. We build faithful structural cm_type shapes and
// register typedef-names in the scope table so subsequent parsing disambiguates.
// We do NOT do constraint checking, conversions, constexpr folding, or
// redeclaration merges — that is M3. Expression children (array lengths, enum
// values, bit-field widths, alignas/typeof operands) are recorded as raw AST.
#include "cm_parser_internal.h"

#include "cm_diag.h"
#include "cm_wgroups.h"

// ---------------------------------------------------------------------------
// Small helpers over the parser context.
// ---------------------------------------------------------------------------
static cm_ast_ctx  *P_AST(cm_parser *p)   { return p->ast; }
static cm_type_ctx *P_TYPES(cm_parser *p) { return cm_ast_ctx_types(p->ast); }

static cm_range cur_range(cm_parser *p) { return cm_p_cur(p).range; }

// Reclassify the current token as a typedef-name if §6.2 says so. The converter
// always emits CM_TOK_IDENT for non-keyword identifiers; the parser is the sole
// authority on the typedef-name decision.
static bool cur_is_typedef_name(cm_parser *p) {
    cm_token t = cm_p_cur(p);
    return t.kind == CM_TOK_IDENT && cm_p_ident_is_typedef(p, t);
}

// ---------------------------------------------------------------------------
// declaration-specifiers (docs/04 §6.3).
//
// The specifiers form an ORDER-INDEPENDENT MULTISET. We accumulate counts of
// the primitive type-specifier keywords (signed/unsigned/short/long/int/char/
// ...) and resolve to a builtin cm_type kind at the end, GNU/C23 extensions
// included. Storage-class + function-specifiers go into the flags bitset.
// Type-qualifiers accumulate into a qual bitset applied to the base type.
// ---------------------------------------------------------------------------
typedef struct {
    // primitive type-specifier tallies
    int n_void, n_bool, n_char, n_int, n_signed, n_unsigned;
    int n_short, n_long, n_float, n_double;
    int n_complex, n_imaginary;
    int n_int128;
    int n_dec32, n_dec64, n_dec128;

    // A non-primitive base type chosen (typedef-name, struct/union/enum, typeof,
    // _BitInt, _Atomic(T), bool). Mutually exclusive with the primitive tally.
    cm_type *explicit_type;

    uint8_t  quals;        // CM_QUAL_* (const/volatile/restrict/atomic-as-qual)
    uint32_t flags;        // CM_DECLF_*
    bool     any_type_spec;// saw at least one type-specifier
    bool     saw_specifier;// saw anything that belongs to declaration-specifiers
    // Attributes appearing among the declaration-specifiers (e.g. GNU
    // __attribute__((section(..))) written before the declarator). Captured so
    // the lowerer can apply section/weak/visibility/used/noreturn (slice 3b);
    // null until the first specifier-attribute is seen.
    cm_ast_node *attrs;    // CM_AST_ATTR_LIST accumulator, or null
} dspec;

// Resolve the primitive tally into a builtin cm_type kind. Best-effort for M2:
// we accept the GNU/C23 combinations and pick the canonical kind; sema validates
// illegal multisets (e.g. `long long long`). Returns CM_TYPE_NONE if no
// primitive specifier was seen.
static cm_type_kind resolve_primitive_kind(const dspec *d) {
    if (d->n_void)   return CM_TYPE_VOID;
    if (d->n_bool)   return CM_TYPE_BOOL;

    if (d->n_double) {
        return d->n_long ? CM_TYPE_LDOUBLE : CM_TYPE_DOUBLE;
    }
    if (d->n_float)  return CM_TYPE_FLOAT;
    if (d->n_dec32)  return CM_TYPE_DECIMAL32;
    if (d->n_dec64)  return CM_TYPE_DECIMAL64;
    if (d->n_dec128) return CM_TYPE_DECIMAL128;

    if (d->n_int128) {
        return d->n_unsigned ? CM_TYPE_UINT128 : CM_TYPE_INT128;
    }
    if (d->n_char) {
        if (d->n_unsigned) return CM_TYPE_UCHAR;
        if (d->n_signed)   return CM_TYPE_SCHAR;
        return CM_TYPE_CHAR;
    }
    if (d->n_short) {
        return d->n_unsigned ? CM_TYPE_USHORT : CM_TYPE_SHORT;
    }
    if (d->n_long >= 2) {
        return d->n_unsigned ? CM_TYPE_ULLONG : CM_TYPE_LLONG;
    }
    if (d->n_long == 1) {
        return d->n_unsigned ? CM_TYPE_ULONG : CM_TYPE_LONG;
    }
    if (d->n_int || d->n_signed || d->n_unsigned) {
        return d->n_unsigned ? CM_TYPE_UINT : CM_TYPE_INT;
    }
    return CM_TYPE_NONE;
}

// Forward declarations for the larger specifier sub-parsers.
static cm_type *parse_struct_or_union(cm_parser *p, cm_type_kind su_kind);
static cm_type *parse_enum_specifier(cm_parser *p);
static cm_type *parse_typeof_specifier(cm_parser *p, bool unqual);
static cm_type *parse_bitint_specifier(cm_parser *p);
static cm_type *parse_atomic_type_specifier(cm_parser *p);

// Map a qualifier keyword to its CM_QUAL_* bit (0 if not a qualifier).
static uint8_t qual_bit(cm_tokkind k) {
    switch (k) {
        case CM_TOK_KW_CONST:    return CM_QUAL_CONST;
        case CM_TOK_KW_VOLATILE: return CM_QUAL_VOLATILE;
        case CM_TOK_KW_RESTRICT: return CM_QUAL_RESTRICT;
        default:                 return 0;
    }
}

// Try to consume ONE declaration-specifier at the cursor, updating `d`. Returns
// true if it consumed a specifier; false if the current token does not begin a
// declaration-specifier (the caller stops). On a recovered error it still
// returns true (progress made) with d->flags unchanged.
static bool parse_one_decl_specifier(cm_parser *p, dspec *d) {
    cm_token t = cm_p_cur(p);

    // type-qualifiers (also includes _Atomic used as a qualifier when NOT
    // followed by '(' — that fork is handled below).
    uint8_t qb = qual_bit(t.kind);
    if (qb != 0) {
        (void)cm_p_advance(p);
        d->quals |= qb;
        d->saw_specifier = true;
        return true;
    }

    switch (t.kind) {
        // --- storage-class specifiers ---
        case CM_TOK_KW_TYPEDEF:      d->flags |= CM_DECLF_TYPEDEF;      goto sc;
        case CM_TOK_KW_EXTERN:       d->flags |= CM_DECLF_EXTERN;       goto sc;
        case CM_TOK_KW_STATIC:       d->flags |= CM_DECLF_STATIC;       goto sc;
        case CM_TOK_KW_REGISTER:     d->flags |= CM_DECLF_REGISTER;     goto sc;
        case CM_TOK_KW_THREAD_LOCAL:
        case CM_TOK_KW_THREAD_LOCAL_:
        case CM_TOK_KW_THREAD_GNU:   d->flags |= CM_DECLF_THREAD_LOCAL; goto sc;
        case CM_TOK_KW_CONSTEXPR:    d->flags |= CM_DECLF_CONSTEXPR;    goto sc;
        // C23 `auto` is a storage-class specifier (type inference); `register`/
        // `auto` keep their classic role syntactically here.
        case CM_TOK_KW_AUTO:         d->flags |= CM_DECLF_AUTO;         goto sc;

        // --- function-specifiers ---
        case CM_TOK_KW_INLINE:       d->flags |= CM_DECLF_INLINE;       goto sc;
        case CM_TOK_KW_NORETURN_:    d->flags |= CM_DECLF_NORETURN;     goto sc;

        // --- primitive type-specifiers ---
        case CM_TOK_KW_VOID:     d->n_void++;      goto prim;
        case CM_TOK_KW_BOOL:
        case CM_TOK_KW_BOOL_:    d->n_bool++;      goto prim;
        case CM_TOK_KW_CHAR:     d->n_char++;      goto prim;
        case CM_TOK_KW_INT:      d->n_int++;       goto prim;
        case CM_TOK_KW_SHORT:    d->n_short++;     goto prim;
        case CM_TOK_KW_LONG:     d->n_long++;      goto prim;
        case CM_TOK_KW_SIGNED:   d->n_signed++;    goto prim;
        case CM_TOK_KW_UNSIGNED: d->n_unsigned++;  goto prim;
        case CM_TOK_KW_FLOAT:    d->n_float++;     goto prim;
        case CM_TOK_KW_DOUBLE:   d->n_double++;    goto prim;
        case CM_TOK_KW_COMPLEX_:   d->n_complex++;   goto prim;
        case CM_TOK_KW_IMAGINARY_: d->n_imaginary++; goto prim;
        case CM_TOK_KW_INT128:   d->n_int128++;    goto prim;
        case CM_TOK_KW_DECIMAL32_:  d->n_dec32++;  goto prim;
        case CM_TOK_KW_DECIMAL64_:  d->n_dec64++;  goto prim;
        case CM_TOK_KW_DECIMAL128_: d->n_dec128++; goto prim;

        // --- struct / union / enum ---
        case CM_TOK_KW_STRUCT:
            d->explicit_type = parse_struct_or_union(p, CM_TYPE_STRUCT);
            d->any_type_spec = true; d->saw_specifier = true; return true;
        case CM_TOK_KW_UNION:
            d->explicit_type = parse_struct_or_union(p, CM_TYPE_UNION);
            d->any_type_spec = true; d->saw_specifier = true; return true;
        case CM_TOK_KW_ENUM:
            d->explicit_type = parse_enum_specifier(p);
            d->any_type_spec = true; d->saw_specifier = true; return true;

        // --- typeof / typeof_unqual (C23) and GNU __typeof__ ---
        case CM_TOK_KW_TYPEOF:
        case CM_TOK_KW_TYPEOF_GNU:
            d->explicit_type = parse_typeof_specifier(p, /*unqual=*/false);
            d->any_type_spec = true; d->saw_specifier = true; return true;
        case CM_TOK_KW_TYPEOF_UNQUAL:
            d->explicit_type = parse_typeof_specifier(p, /*unqual=*/true);
            d->any_type_spec = true; d->saw_specifier = true; return true;

        // --- __builtin_va_list : a builtin opaque type-specifier (GNU) ---
        // cm itself never defines variadic functions (no va_start/va_arg in the
        // codebase), so the only role of __builtin_va_list is to let system
        // headers declare `typedef __builtin_va_list va_list;` and pass va_list
        // through prototypes/locals. Both the SysV-x86_64 and AAPCS64 ABIs pass
        // the underlying `__va_list_tag[1]` by decaying to a pointer; a plain
        // `void *` is the least-invasive representation that lowers correctly and
        // matches that decayed parameter/storage shape for cm's usage.
        case CM_TOK_KW_BUILTIN_VA_LIST:
            (void)cm_p_advance(p);
            d->explicit_type =
                cm_type_pointer(P_TYPES(p),
                                cm_type_builtin(P_TYPES(p), CM_TYPE_VOID),
                                /*quals=*/0);
            d->any_type_spec = true; d->saw_specifier = true; return true;

        // --- _BitInt(N) ---
        case CM_TOK_KW_BITINT_:
            d->explicit_type = parse_bitint_specifier(p);
            d->any_type_spec = true; d->saw_specifier = true; return true;

        // --- _Atomic : type-specifier `_Atomic(T)` vs qualifier `_Atomic` ---
        case CM_TOK_KW_ATOMIC_:
            if (cm_p_peek(p, 1).kind == CM_TOK_LPAREN) {
                d->explicit_type = parse_atomic_type_specifier(p);
                d->any_type_spec = true; d->saw_specifier = true; return true;
            }
            (void)cm_p_advance(p);
            d->quals |= CM_QUAL_ATOMIC;
            d->saw_specifier = true;
            return true;

        // --- alignment-specifier: alignas(...) / _Alignas(...) ---
        // Parsed for syntax; the value is left as a raw expr/type the declaration
        // node could carry. For M2 we consume and discard the operand (sema reads
        // it from the attribute/align machinery in M3). Recorded as align bytes 0.
        case CM_TOK_KW_ALIGNAS:
        case CM_TOK_KW_ALIGNAS_: {
            (void)cm_p_advance(p);
            cm_token lp;
            if (cm_p_expect(p, CM_TOK_LPAREN, &lp)) {
                // operand is either a type-name or a constant-expression; for M2
                // we just balance-skip to the matching ')'.
                int depth = 1;
                while (depth > 0 && !cm_p_at(p, CM_TOK_EOF)) {
                    cm_token x = cm_p_advance(p);
                    if (x.kind == CM_TOK_LPAREN) depth++;
                    else if (x.kind == CM_TOK_RPAREN) depth--;
                }
            }
            d->saw_specifier = true;
            return true;
        }

        // --- __extension__ : transparent specifier prefix (GNU) ---
        case CM_TOK_KW_EXTENSION:
            (void)cm_p_advance(p);
            d->saw_specifier = true;
            return true;

        // --- attribute-specifiers may appear among declaration-specifiers ---
        case CM_TOK_KW_ATTRIBUTE:
        case CM_TOK_KW_DECLSPEC:
        case CM_TOK_LBRACKET: {
            // [[...]] only when it is actually an attribute (`[[`).
            if (t.kind == CM_TOK_LBRACKET &&
                cm_p_peek(p, 1).kind != CM_TOK_LBRACKET) {
                return false;   // a '[' that is not an attribute ends specifiers
            }
            cm_ast_node *a = cm_parse_attributes(p);
            if (a == nullptr) return false;
            d->attrs = (d->attrs == nullptr) ? a : d->attrs;  // first wins; rest below
            if (d->attrs != a) {
                // Accumulate additional specifier-attribute runs by chaining via
                // the parser arena (rare; most decls have one run).
                cm_vec all;
                cm_vec_init(&all, sizeof(cm_ast_node *), p->arena);
                cm_ast_node *prev = d->attrs;
                if (prev->kind == CM_AST_ATTR_LIST)
                    for (uint32_t k = 0; k < prev->kid_count; k++)
                        CM_VEC_PUSH(&all, cm_ast_node *, prev->kids[k]);
                else CM_VEC_PUSH(&all, cm_ast_node *, prev);
                if (a->kind == CM_AST_ATTR_LIST)
                    for (uint32_t k = 0; k < a->kid_count; k++)
                        CM_VEC_PUSH(&all, cm_ast_node *, a->kids[k]);
                else CM_VEC_PUSH(&all, cm_ast_node *, a);
                cm_ast_node *list = cm_ast_new(P_AST(p), CM_AST_ATTR_LIST,
                                               prev->range);
                cm_ast_set_kids(P_AST(p), list, (cm_ast_node *const *)all.data,
                                (uint32_t)all.len);
                d->attrs = list;
            }
            d->saw_specifier = true;
            return true;
        }

        // --- typedef-name (only if no primitive type-specifier seen yet) ---
        case CM_TOK_IDENT:
            if (!d->any_type_spec && cur_is_typedef_name(p)) {
                cm_token id = cm_p_advance(p);
                d->explicit_type =
                    cm_type_typedef(P_TYPES(p), id.ident, /*aliased=*/nullptr);
                d->any_type_spec = true;
                d->saw_specifier = true;
                return true;
            }
            return false;
        case CM_TOK_TYPEDEF_NAME: {
            if (d->any_type_spec) return false;
            cm_token id = cm_p_advance(p);
            d->explicit_type =
                cm_type_typedef(P_TYPES(p), id.ident, /*aliased=*/nullptr);
            d->any_type_spec = true;
            d->saw_specifier = true;
            return true;
        }

        default:
            return false;
    }

sc:
    (void)cm_p_advance(p);
    d->saw_specifier = true;
    return true;

prim:
    (void)cm_p_advance(p);
    d->any_type_spec = true;
    d->saw_specifier = true;
    return true;
}

// Fold the accumulated dspec into a base cm_type (with quals applied).
static cm_type *dspec_to_base(cm_parser *p, dspec *d) {
    cm_type *base = d->explicit_type;
    if (base == nullptr) {
        cm_type_kind k = resolve_primitive_kind(d);
        if (k == CM_TYPE_NONE) {
            // No type-specifier: implicit int (pre-C23) — record as int and let
            // sema diagnose under C23 if appropriate. M2 stays permissive.
            k = CM_TYPE_INT;
        }
        // _Complex / _Imaginary wrap the chosen real float (default double when no
        // explicit float kind was given). Use the dedicated wrapper kinds.
        if (d->n_complex || d->n_imaginary) {
            cm_type_kind real_kind =
                (k == CM_TYPE_INT || k == CM_TYPE_NONE) ? CM_TYPE_DOUBLE : k;
            cm_type *real = cm_type_builtin(P_TYPES(p), real_kind);
            cm_type *w = CM_ARENA_NEW(p->arena, cm_type);
            *w = (cm_type){
                .kind = d->n_imaginary ? CM_TYPE_IMAGINARY : CM_TYPE_COMPLEX,
                .size = CM_SIZE_UNKNOWN,
                .u.ptr.pointee = real,
            };
            base = w;
        } else {
            base = cm_type_builtin(P_TYPES(p), k);
        }
    }
    if (d->quals != 0) {
        base = cm_type_qualify(P_TYPES(p), base, d->quals);
    }
    return base;
}

cm_status cm_parse_decl_specifiers(cm_parser *p, cm_type **out_base,
                                   uint32_t *out_flags, cm_ast_node **out_attrs) {
    dspec d = (dspec){ 0 };
    while (parse_one_decl_specifier(p, &d)) { /* consume the multiset */ }

    if (!d.saw_specifier) {
        if (out_base != nullptr)  *out_base = nullptr;
        if (out_flags != nullptr) *out_flags = 0;
        if (out_attrs != nullptr) *out_attrs = nullptr;
        return CM_ERR_PARSE;
    }

    if (out_base != nullptr)  *out_base = dspec_to_base(p, &d);
    if (out_flags != nullptr) *out_flags = d.flags;
    // Surface declaration-specifier attributes (slice 3b) so the caller can
    // attach them to the decl node; the var/func path applies section/weak/etc.
    if (out_attrs != nullptr) *out_attrs = d.attrs;
    return CM_OK;
}

// Bounded lookahead: with the cursor at a leading `[[` attribute-specifier,
// decide whether what follows the attribute(s) begins a STATEMENT (a label
// `IDENT ':'` or a statement keyword) rather than a declaration. Scans only
// within the fixed lookahead window (CM_PARSE_LOOKAHEAD); if it cannot see past
// the attribute it returns false (caller defaults to declaration). Never
// consumes tokens.
static bool attr_seq_precedes_statement(cm_parser *p) {
    // Walk the `[[ ... ]]` runs by bracket depth across the window. n indexes
    // the lookahead; n==0 is the first '['.
    uint32_t n = 0;
    while (n < CM_PARSE_LOOKAHEAD - 1) {
        if (cm_p_peek(p, n).kind != CM_TOK_LBRACKET ||
            cm_p_peek(p, n + 1).kind != CM_TOK_LBRACKET) {
            break;
        }
        // Skip the inner tokens until the matching `]]`, tracking [ ] depth so
        // a subscript-looking arg inside the attribute does not end it early.
        uint32_t depth = 0;  // brackets seen beyond the opening `[[`
        n += 2;
        while (n < CM_PARSE_LOOKAHEAD) {
            cm_tokkind k = cm_p_peek(p, n).kind;
            if (k == CM_TOK_EOF) return false;
            if (k == CM_TOK_LBRACKET) {
                depth++;
            } else if (k == CM_TOK_RBRACKET) {
                if (depth == 0) {
                    // Closing `]`; expect a second `]` to complete `]]`.
                    if (n + 1 < CM_PARSE_LOOKAHEAD &&
                        cm_p_peek(p, n + 1).kind == CM_TOK_RBRACKET) {
                        n += 2;  // consumed `]]`; loop checks for another `[[`
                        break;
                    }
                    return false;  // malformed / out of window
                }
                depth--;
            }
            n++;
        }
        if (n >= CM_PARSE_LOOKAHEAD) return false;  // ran out of window
    }
    // `n` now indexes the token following the attribute-specifier-seq.
    if (n >= CM_PARSE_LOOKAHEAD) return false;
    cm_token after = cm_p_peek(p, n);
    switch (after.kind) {
        // Statement keywords that can carry a leading attribute-specifier-seq.
        case CM_TOK_KW_IF: case CM_TOK_KW_SWITCH: case CM_TOK_KW_WHILE:
        case CM_TOK_KW_DO: case CM_TOK_KW_FOR: case CM_TOK_KW_GOTO:
        case CM_TOK_KW_BREAK: case CM_TOK_KW_CONTINUE: case CM_TOK_KW_RETURN:
        case CM_TOK_KW_CASE: case CM_TOK_KW_DEFAULT: case CM_TOK_LBRACE:
        case CM_TOK_SEMI:
            return true;
        case CM_TOK_IDENT:
            // A label: `IDENT ':'` (but not `::`, the attribute separator).
            return (n + 1 < CM_PARSE_LOOKAHEAD &&
                    cm_p_peek(p, n + 1).kind == CM_TOK_COLON);
        default:
            return false;
    }
}

bool cm_parse_at_decl_specifier(cm_parser *p) {
    cm_token t = cm_p_cur(p);
    switch (t.kind) {
        case CM_TOK_KW_TYPEDEF: case CM_TOK_KW_EXTERN: case CM_TOK_KW_STATIC:
        case CM_TOK_KW_REGISTER: case CM_TOK_KW_AUTO:
        case CM_TOK_KW_THREAD_LOCAL: case CM_TOK_KW_THREAD_LOCAL_:
        case CM_TOK_KW_THREAD_GNU: case CM_TOK_KW_CONSTEXPR:
        case CM_TOK_KW_INLINE: case CM_TOK_KW_NORETURN_:
        case CM_TOK_KW_CONST: case CM_TOK_KW_VOLATILE: case CM_TOK_KW_RESTRICT:
        case CM_TOK_KW_VOID: case CM_TOK_KW_BOOL: case CM_TOK_KW_BOOL_:
        case CM_TOK_KW_CHAR: case CM_TOK_KW_INT: case CM_TOK_KW_SHORT:
        case CM_TOK_KW_LONG: case CM_TOK_KW_SIGNED: case CM_TOK_KW_UNSIGNED:
        case CM_TOK_KW_FLOAT: case CM_TOK_KW_DOUBLE:
        case CM_TOK_KW_COMPLEX_: case CM_TOK_KW_IMAGINARY_:
        case CM_TOK_KW_INT128:
        case CM_TOK_KW_DECIMAL32_: case CM_TOK_KW_DECIMAL64_:
        case CM_TOK_KW_DECIMAL128_:
        case CM_TOK_KW_STRUCT: case CM_TOK_KW_UNION: case CM_TOK_KW_ENUM:
        case CM_TOK_KW_TYPEOF: case CM_TOK_KW_TYPEOF_UNQUAL:
        case CM_TOK_KW_TYPEOF_GNU:
        case CM_TOK_KW_BITINT_: case CM_TOK_KW_ATOMIC_:
        case CM_TOK_KW_ALIGNAS: case CM_TOK_KW_ALIGNAS_:
        case CM_TOK_KW_EXTENSION:
        case CM_TOK_KW_ATTRIBUTE: case CM_TOK_KW_DECLSPEC:
        case CM_TOK_TYPEDEF_NAME:
            return true;
        case CM_TOK_IDENT:
            return cur_is_typedef_name(p);
        case CM_TOK_LBRACKET:
            // `[[` is an attribute-specifier-seq, which can prefix BOTH a
            // declaration and a statement (C23). Disambiguate by scanning past
            // the (bracket-balanced) attribute within the bounded lookahead
            // window and inspecting the following token: if it is a label
            // (IDENT ':') or a statement keyword, this is a statement, not a
            // declaration. If the window is too short to tell, default to
            // declaration (the prior behavior).
            if (cm_p_peek(p, 1).kind != CM_TOK_LBRACKET) return false;
            return !attr_seq_precedes_statement(p);
        default:
            return false;
    }
}

// ---------------------------------------------------------------------------
// struct / union specifier (docs/04 §6.3, §7.5).
//   struct-or-union attr? ident? { struct-decl-list }   (definition)
//   struct-or-union attr? ident                          (reference)
// ---------------------------------------------------------------------------
static void parse_struct_decl_list(cm_parser *p, cm_vec *members);

static cm_type *parse_struct_or_union(cm_parser *p, cm_type_kind su_kind) {
    (void)cm_p_advance(p);                 // 'struct' / 'union'
    // Leading attribute-specifier-seq (e.g. `struct __attribute__((packed)) S`).
    cm_ast_node *attrs = cm_parse_attributes(p);

    cm_strid tag = CM_STRID_NONE;
    if (cm_p_at(p, CM_TOK_IDENT) || cm_p_at(p, CM_TOK_TYPEDEF_NAME)) {
        tag = cm_p_advance(p).ident;
    }

    cm_type *t = cm_type_record(P_TYPES(p), su_kind, tag);

    if (cm_p_at(p, CM_TOK_LBRACE)) {
        // Recursion-depth guard: nested `struct { struct { ... } }` member bodies
        // recurse here; bound the nesting so 10^6-deep inputs fail cleanly. On
        // overflow we still consume the brace body best-effort (the member loop is
        // itself guarded by forward-progress) but do not descend further.
        bool entered = cm_p_enter(p, cm_p_cur(p).range);
        (void)cm_p_advance(p);
        cm_vec members;
        cm_vec_init(&members, sizeof(cm_member), p->arena);
        if (entered) parse_struct_decl_list(p, &members);
        else cm_p_recover_to_sync(p);
        cm_token rb;
        (void)cm_p_expect(p, CM_TOK_RBRACE, &rb);

        // Fill the record body.
        t->u.record.members     = (cm_member *)members.data;
        t->u.record.member_count = (uint32_t)members.len;
        t->u.record.is_complete  = true;

        // Trailing attribute-specifier-seq (e.g. `} __attribute__((packed))`).
        cm_ast_node *tail = cm_parse_attributes(p);
        if (tail && !attrs) attrs = tail;
        else if (tail && attrs) {
            // Merge: append tail's children onto a fresh combined list so layout
            // sees packed/aligned regardless of which side spelled it.
            cm_vec all; cm_vec_init(&all, sizeof(cm_ast_node *), p->arena);
            if (attrs->kind == CM_AST_ATTR_LIST)
                for (uint32_t i = 0; i < attrs->kid_count; i++)
                    CM_VEC_PUSH(&all, cm_ast_node *, attrs->kids[i]);
            if (tail->kind == CM_AST_ATTR_LIST)
                for (uint32_t i = 0; i < tail->kid_count; i++)
                    CM_VEC_PUSH(&all, cm_ast_node *, tail->kids[i]);
            cm_ast_set_kids(p->ast, attrs, (cm_ast_node *const *)all.data,
                            (uint32_t)all.len);
        }
        if (entered) cm_p_leave(p);
    }
    // Record the attribute list on the type so sema's layout can honor
    // packed/aligned (docs/04 §6.6, §7.5).
    t->u.record.attrs = attrs;
    return t;
}

// One struct-declaration: specifier-qualifier-list struct-declarator-list ';'
// (or an anonymous struct/union, or a static_assert member).
static void parse_struct_decl_list(cm_parser *p, cm_vec *members) {
    while (!cm_p_at(p, CM_TOK_RBRACE) && !cm_p_at(p, CM_TOK_EOF)) {
        if (cm_p_fatal(p)) break;   // latched nesting overflow: unwind, do not loop
        // member static_assert (C11): consumed but not added as a field.
        if (cm_p_at(p, CM_TOK_KW_STATIC_ASSERT) ||
            cm_p_at(p, CM_TOK_KW_STATIC_ASSERT_)) {
            (void)cm_parse_declaration(p, /*is_external=*/false);
            continue;
        }
        // stray ';'
        if (cm_p_accept(p, CM_TOK_SEMI)) continue;

        cm_type *base = nullptr;
        uint32_t flags = 0;
        if (cm_parse_decl_specifiers(p, &base, &flags, nullptr) != CM_OK) {
            cm_p_error(p, cur_range(p), "expected a member declaration");
            cm_p_recover_to_sync(p);
            continue;
        }

        // struct-declarator-list: declarator? (':' const-expr)? , ...
        bool first = true;
        for (;;) {
            cm_member m = (cm_member){ .type = base };

            bool has_decl =
                !cm_p_at(p, CM_TOK_COLON) && !cm_p_at(p, CM_TOK_SEMI) &&
                !cm_p_at(p, CM_TOK_COMMA);
            if (has_decl) {
                cm_declarator decl;
                (void)cm_parse_declarator(p, base, /*allow_abstract=*/true, &decl);
                m.type = decl.type;
                m.name = decl.name;
                m.attrs = decl.attrs;
            } else if (first) {
                // anonymous struct/union member (C11): the base IS the member.
                m.is_anonymous = (base->kind == CM_TYPE_STRUCT ||
                                  base->kind == CM_TYPE_UNION);
            }

            if (cm_p_accept(p, CM_TOK_COLON)) {
                m.bitwidth = cm_parse_constant_expr(p);
            }
            (void)cm_parse_attributes(p);   // trailing attrs

            CM_VEC_PUSH(members, cm_member, m);
            first = false;
            if (!cm_p_accept(p, CM_TOK_COMMA)) break;
        }
        (void)cm_p_expect(p, CM_TOK_SEMI, nullptr);
    }
}

// ---------------------------------------------------------------------------
// enum specifier (docs/04 §6.3, §7.5) with C23 fixed underlying type:
//   enum attr? ident? (':' type-name)? { enumerator-list ,? }
//   enum ident
// ---------------------------------------------------------------------------
static cm_type *parse_enum_specifier(cm_parser *p) {
    (void)cm_p_advance(p);             // 'enum'
    (void)cm_parse_attributes(p);

    cm_strid tag = CM_STRID_NONE;
    if (cm_p_at(p, CM_TOK_IDENT) || cm_p_at(p, CM_TOK_TYPEDEF_NAME)) {
        tag = cm_p_advance(p).ident;
    }

    // C23 fixed underlying type: `enum E : int { ... }`.
    cm_type *underlying = nullptr;
    if (cm_p_accept(p, CM_TOK_COLON)) {
        cm_type *ut = nullptr;
        uint32_t f = 0;
        if (cm_parse_decl_specifiers(p, &ut, &f, nullptr) == CM_OK) {
            underlying = ut;
        }
    }

    cm_type *t = cm_type_enum(P_TYPES(p), tag, underlying);

    if (cm_p_at(p, CM_TOK_LBRACE)) {
        (void)cm_p_advance(p);
        cm_vec ens;
        cm_vec_init(&ens, sizeof(cm_enumerator), p->arena);
        while (!cm_p_at(p, CM_TOK_RBRACE) && !cm_p_at(p, CM_TOK_EOF)) {
            cm_enumerator e = (cm_enumerator){ 0 };
            cm_token name;
            if (cm_p_at(p, CM_TOK_IDENT) || cm_p_at(p, CM_TOK_TYPEDEF_NAME)) {
                name = cm_p_advance(p);
                e.name = name.ident;
                // an enumerator is an ordinary name; record so a later use is an
                // expression-name (and shadows any typedef of the same spelling).
                cm_scope_declare_kind(p->scope, e.name, CM_SYM_ORDINARY);
            } else {
                cm_p_error(p, cur_range(p), "expected an enumerator name");
                cm_p_recover_to_sync(p);
                break;
            }
            e.attrs = cm_parse_attributes(p);
            if (cm_p_accept(p, CM_TOK_EQ)) {
                e.value = cm_parse_constant_expr(p);
            }
            CM_VEC_PUSH(&ens, cm_enumerator, e);
            if (!cm_p_accept(p, CM_TOK_COMMA)) break;
        }
        (void)cm_p_expect(p, CM_TOK_RBRACE, nullptr);
        t->u.enum_.enumerators     = (cm_enumerator *)ens.data;
        t->u.enum_.enumerator_count = (uint32_t)ens.len;
        t->u.enum_.is_complete      = true;
    }
    return t;
}

// ---------------------------------------------------------------------------
// typeof / typeof_unqual (C23) and GNU __typeof__.
//   typeof '(' (type-name | expression) ')'
// ---------------------------------------------------------------------------
static cm_type *parse_typeof_specifier(cm_parser *p, bool unqual) {
    (void)cm_p_advance(p);                 // 'typeof' / 'typeof_unqual'
    cm_token lp;
    if (!cm_p_expect(p, CM_TOK_LPAREN, &lp)) {
        return cm_type_builtin(P_TYPES(p), CM_TYPE_INT);
    }
    cm_type *t;
    if (cm_parse_at_type_name(p)) {
        cm_type *tn = nullptr;
        cm_range r;
        (void)cm_parse_type_name(p, &tn, &r);
        t = cm_type_typeof(P_TYPES(p), /*expr=*/nullptr, tn, unqual);
    } else {
        cm_ast_node *e = cm_parse_expr(p);
        t = cm_type_typeof(P_TYPES(p), e, /*type=*/nullptr, unqual);
    }
    (void)cm_p_expect(p, CM_TOK_RPAREN, nullptr);
    return t;
}

// ---------------------------------------------------------------------------
// _BitInt(N): the width is a constant-expression. For M2 we fold a plain decimal
// integer literal if present; otherwise record width 0 (sema folds N).
// ---------------------------------------------------------------------------
static cm_type *parse_bitint_specifier(cm_parser *p) {
    (void)cm_p_advance(p);                 // '_BitInt'
    uint32_t width = 0;
    if (cm_p_expect(p, CM_TOK_LPAREN, nullptr)) {
        cm_token w = cm_p_cur(p);
        if (w.kind == CM_TOK_INT_LIT) {
            (void)cm_p_advance(p);
            width = (uint32_t)w.lit.v.u64;
        } else {
            // non-literal width: balance-skip the operand; sema folds later.
            cm_ast_node *e = cm_parse_constant_expr(p);
            (void)e;
        }
        (void)cm_p_expect(p, CM_TOK_RPAREN, nullptr);
    }
    // Signedness combines with signed/unsigned in the multiset; default signed.
    return cm_type_bitint(P_TYPES(p), width, /*is_signed=*/true);
}

// ---------------------------------------------------------------------------
// _Atomic(type-name) atomic type-specifier.
// ---------------------------------------------------------------------------
static cm_type *parse_atomic_type_specifier(cm_parser *p) {
    (void)cm_p_advance(p);                 // '_Atomic'
    cm_type *inner = cm_type_builtin(P_TYPES(p), CM_TYPE_INT);
    if (cm_p_expect(p, CM_TOK_LPAREN, nullptr)) {
        cm_type *tn = nullptr;
        cm_range r;
        if (cm_parse_type_name(p, &tn, &r) == CM_OK && tn != nullptr) {
            inner = tn;
        }
        (void)cm_p_expect(p, CM_TOK_RPAREN, nullptr);
    }
    return cm_type_atomic(P_TYPES(p), inner);
}

// ---------------------------------------------------------------------------
// THE DECLARATOR GRAMMAR (docs/04 §6.3). Built INSIDE-OUT.
//
//   declarator         : pointer? direct-declarator
//   direct-declarator  : ( identifier | '(' declarator ')' )
//                        ( array-suffix | function-suffix )*
//
// We parse the prefix '*' qualifiers, then the direct-declarator core (which may
// be a parenthesized sub-declarator), then the trailing array/function suffixes.
// The type is folded from the innermost suffix outward, with pointers applied
// last — matching C's "inside-out" reading.
//
// Type-qualifier collection between/after pointer stars and inside arrays follows
// §6.3. K&R parameter lists only under <= gnu17 (docs/13 §04-OQ6).
// ---------------------------------------------------------------------------

// Parse pointer qualifiers after a '*': const/volatile/restrict/_Atomic.
static uint8_t parse_pointer_quals(cm_parser *p) {
    uint8_t q = 0;
    for (;;) {
        cm_token t = cm_p_cur(p);
        uint8_t qb = qual_bit(t.kind);
        if (qb != 0) { (void)cm_p_advance(p); q |= qb; continue; }
        if (t.kind == CM_TOK_KW_ATOMIC_ &&
            cm_p_peek(p, 1).kind != CM_TOK_LPAREN) {
            (void)cm_p_advance(p); q |= CM_QUAL_ATOMIC; continue;
        }
        // attribute specifiers may follow a '*' (GNU)
        if (t.kind == CM_TOK_KW_ATTRIBUTE ||
            (t.kind == CM_TOK_LBRACKET &&
             cm_p_peek(p, 1).kind == CM_TOK_LBRACKET)) {
            if (cm_parse_attributes(p) != nullptr) continue;
        }
        break;
    }
    return q;
}

// A type-construction op, captured during the declarator parse and applied to
// the base specifier type in INNERMOST-FIRST order to fold the final type
// (docs/04 §6.3 "inside-out"). The op list is built so that index 0 is applied
// to `base` first (the tightest-binding constructor) and the last op produces
// the full declarator type.
typedef enum : uint8_t { OP_PTR, OP_ARRAY, OP_VLA, OP_FUNC } declop_kind;
typedef struct {
    declop_kind  kind;
    uint8_t      ptr_quals;   // OP_PTR
    // array
    cm_ast_node *array_len;   // OP_ARRAY: null => unsized []
    bool         array_static;
    uint8_t      array_quals;
    // vla
    cm_ast_node *vla_size;    // OP_VLA
    bool         vla_star;
    // function
    cm_param    *params;      // OP_FUNC
    uint32_t     param_count;
    bool         variadic;
    bool         unprototyped;
} declop;

// Parse one function-suffix parameter-type-list into params. Pushes a prototype
// scope so typedef-names introduced earlier remain visible and parameter names
// do not leak. Returns via out-params.
static void parse_param_list(cm_parser *p, cm_param **out_params,
                             uint32_t *out_count, bool *out_variadic,
                             bool *out_unprototyped);

// Parse one trailing array suffix (cursor just past '[') into `out`.
static void parse_array_suffix(cm_parser *p, declop *out) {
    declop s = (declop){ .kind = OP_ARRAY };
    // [ static? qual* (assignment-expr | '*')? ]  (static/quals in either order)
    for (;;) {
        if (cm_p_accept(p, CM_TOK_KW_STATIC)) { s.array_static = true; continue; }
        uint8_t qb = qual_bit(cm_p_cur(p).kind);
        if (qb != 0) { (void)cm_p_advance(p); s.array_quals |= qb; continue; }
        break;
    }
    if (cm_p_at(p, CM_TOK_STAR) && cm_p_peek(p, 1).kind == CM_TOK_RBRACKET) {
        (void)cm_p_advance(p);            // [*] unspecified-size VLA
        s.kind = OP_VLA; s.vla_star = true;
    } else if (!cm_p_at(p, CM_TOK_RBRACKET)) {
        // M2 cannot distinguish constant-size from VLA without folding; record a
        // sized array length. Sema reclassifies true VLAs in M3.
        s.array_len = cm_parse_assignment_expr(p);
    }
    (void)cm_p_expect(p, CM_TOK_RBRACKET, nullptr);
    *out = s;
}

// Parse the trailing suffix sequence (arrays/functions) at the cursor, appending
// each as a declop to `ops` in SOURCE (left-to-right) order. The caller reverses
// the freshly-added suffix range so they apply innermost-first.
static void parse_suffixes(cm_parser *p, cm_vec *ops) {
    size_t first = ops->len;
    for (;;) {
        if (cm_p_at(p, CM_TOK_LBRACKET)) {
            // `[[` is a C23 attribute-specifier, not an array suffix. Stop here
            // so the trailing attribute-specifier-seq is consumed by the
            // declarator-level cm_parse_attributes (docs/04 §6.6).
            if (cm_p_peek(p, 1).kind == CM_TOK_LBRACKET) break;
            (void)cm_p_advance(p);
            declop s;
            parse_array_suffix(p, &s);
            CM_VEC_PUSH(ops, declop, s);
            continue;
        }
        if (cm_p_at(p, CM_TOK_LPAREN)) {
            (void)cm_p_advance(p);
            declop s = (declop){ .kind = OP_FUNC };
            parse_param_list(p, &s.params, &s.param_count, &s.variadic,
                             &s.unprototyped);
            (void)cm_p_expect(p, CM_TOK_RPAREN, nullptr);
            CM_VEC_PUSH(ops, declop, s);
            continue;
        }
        break;
    }
    // Reverse [first, len): leftmost suffix is the OUTERMOST constructor, so it
    // must be applied LAST. e.g. `a[3][4]` => array[3] of array[4]: apply [4]
    // (innermost) first. Stored source-order is [3],[4]; reverse to [4],[3].
    size_t lo = first, hi = ops->len;
    while (lo + 1 < hi) {
        declop tmp = CM_VEC_AT(ops, declop, lo);
        CM_VEC_AT(ops, declop, lo) = CM_VEC_AT(ops, declop, hi - 1);
        CM_VEC_AT(ops, declop, hi - 1) = tmp;
        lo++; hi--;
    }
}

// The declarator core. Appends type-construction ops to `ops` (innermost-first)
// and writes the declared name into *out_name / *out_name_range. Returns CM_OK
// or CM_ERR_PARSE on a recovered error.
//
// Grammar:  declarator : pointer? direct-declarator
//           direct     : ( identifier | '(' declarator ')' ) ( suffix )*
//
// Folding order at one level (innermost first, i.e. applied to `base` first):
// this level's prefix POINTERS, THEN this level's own SUFFIXES, THEN the inner
// parenthesized declarator's ops. This is the cdecl "go right then left, pop
// out" rule and yields, e.g., `int (*p)[10]` => pointer-to-array-of-10-int,
// `int *f(void)` => function-returning-pointer-to-int, and
// `int *(*p)(void)` => pointer-to-function-returning-pointer-to-int.
static cm_status parse_declarator_ops(cm_parser *p, bool allow_abstract,
                                      cm_vec *ops, cm_strid *out_name,
                                      cm_range *out_name_range,
                                      cm_ast_node **out_attrs) {
    cm_range start = cur_range(p);
    if (out_attrs != nullptr) *out_attrs = nullptr;

    // Recursion-depth guard: `(*(*(*...` parenthesized declarators recurse here;
    // bound the nesting so 10^6-deep inputs fail cleanly (docs/04 §6.9).
    if (!cm_p_enter(p, start)) {
        if (out_name != nullptr)       *out_name = CM_STRID_NONE;
        if (out_name_range != nullptr) *out_name_range = start;
        return CM_ERR_PARSE;
    }

    // --- prefix pointers (collected; applied LAST at this level) ---
    // The `*` run is iterative (no C-stack recursion), but a 10^4+-deep pointer
    // type would later overflow the recursive type walkers in sema/codegen. Bound
    // it with the same nesting cap so absurd `int **...** x;` fails cleanly here.
    cm_vec ptr_quals;
    cm_vec_init(&ptr_quals, sizeof(uint8_t), p->arena);
    while (cm_p_at(p, CM_TOK_STAR)) {
        if (ptr_quals.len >= CM_PARSE_MAX_DEPTH) {
            cm_p_depth_overflow(p, cur_range(p));   // latch + one fatal diagnostic
            cm_p_leave(p);   // balance the guard entry from this function
            return CM_ERR_PARSE;
        }
        (void)cm_p_advance(p);
        uint8_t q = parse_pointer_quals(p);
        CM_VEC_PUSH(&ptr_quals, uint8_t, q);
    }

    (void)cm_parse_attributes(p);   // attributes before the direct-declarator

    // --- direct-declarator core: name | '(' declarator ')' | (abstract) ---
    cm_strid name = CM_STRID_NONE;
    cm_range name_range = start;
    bool have_inner = false;
    cm_vec inner_ops;
    cm_vec_init(&inner_ops, sizeof(declop), p->arena);
    cm_strid inner_name = CM_STRID_NONE;
    cm_range inner_name_range = start;

    if (cm_p_at(p, CM_TOK_LPAREN)) {
        // '(' begins a parenthesized declarator iff the next token can begin a
        // declarator (`*`, `(`, `[`, or a non-typedef identifier). Otherwise it is
        // a function-suffix on an abstract declarator (handled by the suffix loop).
        cm_token n1 = cm_p_peek(p, 1);
        bool looks_like_inner =
            n1.kind == CM_TOK_STAR || n1.kind == CM_TOK_LPAREN ||
            n1.kind == CM_TOK_LBRACKET || n1.kind == CM_TOK_KW_ATTRIBUTE ||
            (n1.kind == CM_TOK_IDENT && !cm_p_ident_is_typedef(p, n1));
        if (looks_like_inner) {
            (void)cm_p_advance(p);            // '('
            have_inner = true;
            cm_status st = parse_declarator_ops(p, allow_abstract, &inner_ops,
                                                &inner_name, &inner_name_range,
                                                nullptr);
            (void)cm_p_expect(p, CM_TOK_RPAREN, nullptr);
            if (st != CM_OK) {
                if (out_name != nullptr) *out_name = CM_STRID_NONE;
                if (out_name_range != nullptr) *out_name_range = start;
                cm_p_leave(p);
                return CM_ERR_PARSE;
            }
            name = inner_name;
            name_range = inner_name_range;
        }
    } else if (cm_p_at(p, CM_TOK_IDENT) || cm_p_at(p, CM_TOK_TYPEDEF_NAME)) {
        cm_token id = cm_p_advance(p);
        name = id.ident;
        name_range = id.range;
    } else if (!allow_abstract) {
        cm_p_error(p, cur_range(p), "expected a declarator name");
        if (out_name != nullptr) *out_name = CM_STRID_NONE;
        if (out_name_range != nullptr) *out_name_range = start;
        cm_p_leave(p);
        return CM_ERR_PARSE;
    }

    // --- 1) prefix pointers (innermost at this level). For a `*` run the
    // LEFTMOST '*' (adjacent to the type specifier) is the INNERMOST pointer
    // (closest to the base type); the rightmost '*' (adjacent to the
    // direct-declarator) is the outermost. Each '*' carries the qualifiers
    // parsed immediately after it (parse_pointer_quals). ops[0] is applied to
    // base first (innermost), so push the source-order list as-is:
    //   `int * const * p` => the leftmost '*'+const is the innermost (a const
    //   pointer to int), the rightmost '*' is the outer pointer:
    //     p : int * const *   (p is a pointer to a const pointer to int)
    //   `int ** const p`     => leftmost '*' (no qual) innermost, rightmost
    //     '*'+const outermost:  p : int ** const  (a const pointer to int*). ---
    for (size_t i = 0; i < ptr_quals.len; i++) {
        declop op = (declop){ .kind = OP_PTR,
                              .ptr_quals = CM_VEC_AT(&ptr_quals, uint8_t, i) };
        CM_VEC_PUSH(ops, declop, op);
    }

    // --- 2) trailing suffixes (arrays/functions), innermost-first ---
    parse_suffixes(p, ops);

    // --- 3) inner parenthesized declarator's ops wrap outermost at this level ---
    if (have_inner) {
        for (size_t i = 0; i < inner_ops.len; i++) {
            CM_VEC_PUSH(ops, declop, CM_VEC_AT(&inner_ops, declop, i));
        }
    }

    cm_ast_node *trailing = cm_parse_attributes(p);  // trailing declarator attrs
    if (out_attrs != nullptr && trailing != nullptr) *out_attrs = trailing;

    if (out_name != nullptr)       *out_name = name;
    if (out_name_range != nullptr) *out_name_range = name_range;
    cm_p_leave(p);
    return CM_OK;
}

cm_status cm_parse_declarator(cm_parser *p, cm_type *base, bool allow_abstract,
                              cm_declarator *out) {
    cm_range start = cur_range(p);
    cm_vec ops;
    cm_vec_init(&ops, sizeof(declop), p->arena);
    cm_strid name = CM_STRID_NONE;
    cm_range name_range = start;
    cm_ast_node *dattrs = nullptr;
    cm_status st = parse_declarator_ops(p, allow_abstract, &ops, &name,
                                        &name_range, &dattrs);

    // Fold the ops onto base in application order (index 0 = innermost/tightest).
    cm_type *t = base;
    for (size_t i = 0; i < ops.len; i++) {
        declop *op = (declop *)cm_vec_at(&ops, i);
        switch (op->kind) {
            case OP_PTR:
                t = cm_type_pointer(P_TYPES(p), t, op->ptr_quals);
                break;
            case OP_ARRAY:
                t = cm_type_array(P_TYPES(p), t, op->array_len, op->array_static,
                                  op->array_quals);
                break;
            case OP_VLA:
                t = cm_type_vla(P_TYPES(p), t, op->vla_size, op->vla_star);
                break;
            case OP_FUNC:
                t = cm_type_function(P_TYPES(p), t, op->params, op->param_count,
                                     op->variadic, op->unprototyped);
                break;
        }
    }

    if (out != nullptr) {
        *out = (cm_declarator){ .type = t, .name = name, .name_range = name_range,
                                .attrs = dattrs, .ok = (st == CM_OK) };
    }
    return st;
}

// ---------------------------------------------------------------------------
// parameter-type-list (docs/04 §6.3, §7.7).
//   '(' ')'                                          -> unprototyped (pre-C23) or void
//   '(' 'void' ')'                                   -> prototyped, zero params
//   '(' parameter-declaration (',' parameter-declaration)* (',' '...')? ')'
//   '(' identifier-list ')'                          -> K&R (only <= gnu17)
// ---------------------------------------------------------------------------
static bool std_le_gnu17(const cm_langopts *lo) {
    return lo->std <= CM_STD_C17;
}

static void parse_param_list(cm_parser *p, cm_param **out_params,
                             uint32_t *out_count, bool *out_variadic,
                             bool *out_unprototyped) {
    *out_params = nullptr;
    *out_count = 0;
    *out_variadic = false;
    *out_unprototyped = false;

    // Empty `()`: unprototyped function (K&R-style) under <= gnu17; under C23 it
    // means `(void)`. Either way M2 records an empty, complete prototype unless
    // pre-C23, where it is unprototyped.
    if (cm_p_at(p, CM_TOK_RPAREN)) {
        *out_unprototyped = std_le_gnu17(p->lo);
        return;
    }

    // `(void)` : explicit zero-parameter prototype.
    if (cm_p_at(p, CM_TOK_KW_VOID) &&
        cm_p_peek(p, 1).kind == CM_TOK_RPAREN) {
        (void)cm_p_advance(p);   // 'void'
        return;                  // zero params, prototyped
    }

    // K&R identifier-list: a '(' followed by a plain identifier that is NOT a
    // type-name and NOT a declaration-specifier. Allowed only <= gnu17.
    if (cm_p_at(p, CM_TOK_IDENT) && !cur_is_typedef_name(p) &&
        !cm_parse_at_decl_specifier(p)) {
        if (!std_le_gnu17(p->lo)) {
            cm_p_error(p, cur_range(p),
                       "K&R (identifier-list) parameters are not allowed in C23");
        }
        // consume the identifier-list; names are recorded as unnamed-typed params.
        cm_vec params;
        cm_vec_init(&params, sizeof(cm_param), p->arena);
        for (;;) {
            if (cm_p_at(p, CM_TOK_IDENT) || cm_p_at(p, CM_TOK_TYPEDEF_NAME)) {
                cm_token id = cm_p_advance(p);
                cm_param prm = (cm_param){ .name = id.ident, .type = nullptr };
                CM_VEC_PUSH(&params, cm_param, prm);
            } else {
                break;
            }
            if (!cm_p_accept(p, CM_TOK_COMMA)) break;
        }
        *out_params = (cm_param *)params.data;
        *out_count = (uint32_t)params.len;
        *out_unprototyped = true;   // K&R lists are unprototyped (types via decls)
        return;
    }

    // Prototyped parameter-declaration list. Each parameter is its own prototype
    // scope binding (so a typedef-name parameter name does not leak).
    cm_scope_push(p->scope);
    cm_vec params;
    cm_vec_init(&params, sizeof(cm_param), p->arena);
    for (;;) {
        if (cm_p_at(p, CM_TOK_ELLIPSIS)) {
            (void)cm_p_advance(p);
            *out_variadic = true;
            break;
        }
        cm_ast_node *attrs = cm_parse_attributes(p);
        cm_type *base = nullptr;
        uint32_t flags = 0;
        if (cm_parse_decl_specifiers(p, &base, &flags, nullptr) != CM_OK) {
            cm_p_error(p, cur_range(p), "expected a parameter declaration");
            // Localized recovery: skip the malformed parameter up to the next
            // ',' or the closing ')' (or EOF / '{') so the bad slot does not
            // leak past the parameter list and cascade into the enclosing
            // declaration (docs/04 §6.9 bounded recovery).
            for (;;) {
                cm_tokkind k = cm_p_cur(p).kind;
                if (k == CM_TOK_COMMA || k == CM_TOK_RPAREN ||
                    k == CM_TOK_EOF || k == CM_TOK_LBRACE) {
                    break;
                }
                (void)cm_p_advance(p);
            }
            if (cm_p_accept(p, CM_TOK_COMMA)) {
                continue;
            }
            break;
        }
        cm_declarator decl;
        (void)cm_parse_declarator(p, base, /*allow_abstract=*/true, &decl);
        cm_param prm = (cm_param){ .name = decl.name, .type = decl.type,
                                   .attrs = attrs };
        // A parameter name is an ordinary name in the prototype scope.
        if (decl.name != CM_STRID_NONE) {
            cm_scope_declare_kind(p->scope, decl.name, CM_SYM_ORDINARY);
        }
        CM_VEC_PUSH(&params, cm_param, prm);
        if (!cm_p_accept(p, CM_TOK_COMMA)) break;
    }
    cm_scope_pop(p->scope);

    *out_params = (cm_param *)params.data;
    *out_count = (uint32_t)params.len;
}

// ---------------------------------------------------------------------------
// type-name (docs/04 §6.8): specifier-qualifier-list abstract-declarator?
// Used by casts, sizeof(type), _Generic associations, va_arg, _Atomic(T), etc.
// ---------------------------------------------------------------------------
cm_status cm_parse_type_name(cm_parser *p, cm_type **out_type,
                             cm_range *out_range) {
    cm_range start = cur_range(p);
    cm_type *base = nullptr;
    uint32_t flags = 0;
    if (cm_parse_decl_specifiers(p, &base, &flags, nullptr) != CM_OK) {
        if (out_type != nullptr)  *out_type = nullptr;
        if (out_range != nullptr) *out_range = start;
        return CM_ERR_PARSE;
    }
    cm_declarator decl;
    cm_status st = cm_parse_declarator(p, base, /*allow_abstract=*/true, &decl);
    cm_type *t = (st == CM_OK) ? decl.type : base;
    if (out_type != nullptr)  *out_type = t;
    if (out_range != nullptr) *out_range = cm_range_hull(start, cur_range(p));
    return CM_OK;
}

// True if the tokens at the cursor begin a parenthesized `(type-name)` — used for
// cast-vs-paren and compound-literal disambiguation (docs/04 §6.8). The cursor is
// AT the '(' . We peek one token in: if it begins a declaration-specifier (incl.
// a typedef-name), it is a type-name.
// True if a token KIND can begin a type-name (a type-specifier or type-qualifier
// at the head of an abstract declarator). `is_typedef_kind` distinguishes a
// resolved typedef-name token; plain IDENT is handled by the caller via §6.2.
static bool tokkind_begins_type_name(cm_tokkind k) {
    switch (k) {
        case CM_TOK_KW_VOID: case CM_TOK_KW_BOOL: case CM_TOK_KW_BOOL_:
        case CM_TOK_KW_CHAR: case CM_TOK_KW_INT: case CM_TOK_KW_SHORT:
        case CM_TOK_KW_LONG: case CM_TOK_KW_SIGNED: case CM_TOK_KW_UNSIGNED:
        case CM_TOK_KW_FLOAT: case CM_TOK_KW_DOUBLE:
        case CM_TOK_KW_COMPLEX_: case CM_TOK_KW_IMAGINARY_:
        case CM_TOK_KW_INT128:
        case CM_TOK_KW_DECIMAL32_: case CM_TOK_KW_DECIMAL64_:
        case CM_TOK_KW_DECIMAL128_:
        case CM_TOK_KW_STRUCT: case CM_TOK_KW_UNION: case CM_TOK_KW_ENUM:
        case CM_TOK_KW_CONST: case CM_TOK_KW_VOLATILE: case CM_TOK_KW_RESTRICT:
        case CM_TOK_KW_ATOMIC_:
        case CM_TOK_KW_BITINT_:
        case CM_TOK_KW_TYPEOF: case CM_TOK_KW_TYPEOF_UNQUAL:
        case CM_TOK_KW_TYPEOF_GNU:
        case CM_TOK_KW_BUILTIN_VA_LIST:
        case CM_TOK_TYPEDEF_NAME:
            return true;
        default:
            return false;
    }
}

bool cm_parse_at_type_name(cm_parser *p) {
    cm_token t = cm_p_cur(p);
    // Paren-prefixed: the cast / compound-literal / sizeof(...) callers leave the
    // cursor ON the '(', so peek one token past it (docs/04 §6.8 cast-vs-paren).
    // `( ident` is a type-name only when `ident` is a typedef-name (§6.2).
    if (t.kind == CM_TOK_LPAREN) {
        cm_token nx = cm_p_peek(p, 1);
        if (nx.kind == CM_TOK_IDENT) {
            return cm_p_ident_is_typedef(p, nx);
        }
        return tokkind_begins_type_name(nx.kind);
    }
    // direct: cursor already at a specifier (operand of sizeof/_Atomic/typeof).
    switch (t.kind) {
        case CM_TOK_KW_VOID: case CM_TOK_KW_BOOL: case CM_TOK_KW_BOOL_:
        case CM_TOK_KW_CHAR: case CM_TOK_KW_INT: case CM_TOK_KW_SHORT:
        case CM_TOK_KW_LONG: case CM_TOK_KW_SIGNED: case CM_TOK_KW_UNSIGNED:
        case CM_TOK_KW_FLOAT: case CM_TOK_KW_DOUBLE:
        case CM_TOK_KW_COMPLEX_: case CM_TOK_KW_IMAGINARY_:
        case CM_TOK_KW_INT128:
        case CM_TOK_KW_DECIMAL32_: case CM_TOK_KW_DECIMAL64_:
        case CM_TOK_KW_DECIMAL128_:
        case CM_TOK_KW_STRUCT: case CM_TOK_KW_UNION: case CM_TOK_KW_ENUM:
        case CM_TOK_KW_CONST: case CM_TOK_KW_VOLATILE: case CM_TOK_KW_RESTRICT:
        case CM_TOK_KW_ATOMIC_:
        case CM_TOK_KW_BITINT_:
        case CM_TOK_KW_TYPEOF: case CM_TOK_KW_TYPEOF_UNQUAL:
        case CM_TOK_KW_TYPEOF_GNU:
        case CM_TOK_KW_BUILTIN_VA_LIST:
        case CM_TOK_TYPEDEF_NAME:
            return true;
        case CM_TOK_IDENT:
            return cur_is_typedef_name(p);
        default:
            break;
    }
    return false;
}

// ---------------------------------------------------------------------------
// declaration (docs/04 §6.3).
//   declaration : declaration-specifiers init-declarator-list? ';'
//               | static_assert-declaration
//               | attribute-declaration  ( [[...]] ; )
//               | ';'                     (empty)
//   function-definition : declaration-specifiers declarator
//                         declaration-list?  compound-statement
//
// At file scope (`is_external`) a declarator followed by '{' (or, <= gnu17, a K&R
// declaration-list then '{') is a function definition.
// ---------------------------------------------------------------------------

// Register a declared name into the current scope for §6.2: typedef-name vs
// ordinary. Called per init-declarator as it is parsed (so a later declarator in
// the SAME declaration already sees the binding, matching C).
static void register_decl_name(cm_parser *p, cm_strid name, uint32_t flags) {
    if (name == CM_STRID_NONE) return;
    bool is_typedef = (flags & CM_DECLF_TYPEDEF) != 0;
    cm_scope_declare(p->scope, name, is_typedef);
}

// Pick the AST decl kind from the flags + folded type.
static cm_ast_kind decl_kind_for(uint32_t flags, const cm_type *t) {
    if (flags & CM_DECLF_TYPEDEF) return CM_AST_TYPEDEF_DECL;
    if (t != nullptr && t->kind == CM_TYPE_FUNCTION) return CM_AST_FUNC_DECL;
    return CM_AST_VAR_DECL;
}

// Merge two (possibly null) attribute-spec nodes into a single CM_AST_ATTR_LIST.
// Either argument may itself be a CM_AST_ATTR_LIST (flattened) or a single
// CM_AST_ATTR leaf. Returns null when both are null. (slice 3b — used to gather
// leading/specifier/declarator attributes onto a decl node so the lowerer can
// apply section/weak/visibility/used/noreturn.)
static cm_ast_node *attr_merge(cm_parser *p, cm_ast_node *a, cm_ast_node *b) {
    if (a == nullptr) return b;
    if (b == nullptr) return a;
    cm_vec all;
    cm_vec_init(&all, sizeof(cm_ast_node *), p->arena);
    cm_ast_node *src[2] = { a, b };
    for (int i = 0; i < 2; i++) {
        cm_ast_node *s = src[i];
        if (s->kind == CM_AST_ATTR_LIST) {
            for (uint32_t k = 0; k < s->kid_count; k++)
                CM_VEC_PUSH(&all, cm_ast_node *, s->kids[k]);
        } else {
            CM_VEC_PUSH(&all, cm_ast_node *, s);
        }
    }
    cm_ast_node *list = cm_ast_new(P_AST(p), CM_AST_ATTR_LIST, a->range);
    cm_ast_set_kids(P_AST(p), list, (cm_ast_node *const *)all.data,
                    (uint32_t)all.len);
    return list;
}

static cm_ast_node *make_decl_node(cm_parser *p, cm_ast_kind kind, cm_range r,
                                   const cm_declarator *decl, uint32_t flags,
                                   cm_ast_node **kids, uint32_t kid_count,
                                   cm_ast_node *attrs) {
    cm_ast_node *n = cm_ast_new(P_AST(p), kind, r);
    n->u.decl.name      = decl->name;
    n->u.decl.decl_type = decl->type;
    n->u.decl.flags     = flags;
    n->u.decl.align_bytes = 0;
    n->type = decl->type;
    // Gather body/initializer kids plus (if present) a single trailing
    // CM_AST_ATTR_LIST kid carrying the declaration's applied attributes. The
    // attr-list always goes LAST so existing kid scans (body = COMPOUND kid,
    // init = kid[0]) are unaffected.
    cm_ast_node *merged = attr_merge(p, decl->attrs, attrs);
    if (merged != nullptr) {
        cm_vec kv;
        cm_vec_init(&kv, sizeof(cm_ast_node *), p->arena);
        for (uint32_t i = 0; i < kid_count; i++)
            CM_VEC_PUSH(&kv, cm_ast_node *, kids[i]);
        CM_VEC_PUSH(&kv, cm_ast_node *, merged);
        cm_ast_set_kids(P_AST(p), n, (cm_ast_node *const *)kv.data,
                        (uint32_t)kv.len);
    } else if (kid_count != 0) {
        cm_ast_set_kids(P_AST(p), n, kids, kid_count);
    }
    return n;
}

// static_assert-declaration: static_assert '(' const-expr (',' string-lit)? ')' ';'
static cm_ast_node *parse_static_assert(cm_parser *p) {
    cm_range start = cur_range(p);
    (void)cm_p_advance(p);                 // static_assert / _Static_assert
    cm_vec kids;
    cm_vec_init(&kids, sizeof(cm_ast_node *), p->arena);
    if (cm_p_expect(p, CM_TOK_LPAREN, nullptr)) {
        cm_ast_node *cond = cm_parse_constant_expr(p);
        CM_VEC_PUSH(&kids, cm_ast_node *, cond);
        if (cm_p_accept(p, CM_TOK_COMMA)) {
            cm_ast_node *msg = cm_parse_assignment_expr(p);
            CM_VEC_PUSH(&kids, cm_ast_node *, msg);
        }
        (void)cm_p_expect(p, CM_TOK_RPAREN, nullptr);
    }
    (void)cm_p_expect(p, CM_TOK_SEMI, nullptr);
    cm_range r = cm_range_hull(start, cur_range(p));
    return cm_ast_new_n(P_AST(p), CM_AST_STATIC_ASSERT, r,
                        (cm_ast_node *const *)kids.data, (uint32_t)kids.len);
}

cm_ast_node *cm_parse_declaration(cm_parser *p, bool is_external) {
    cm_range start = cur_range(p);

    // Leading [[..]] attribute-declaration or stray ';'.
    if (cm_p_at(p, CM_TOK_SEMI)) {
        (void)cm_p_advance(p);
        return cm_ast_new(P_AST(p), CM_AST_EMPTY_DECL, start);
    }
    // static_assert as a declaration.
    if (cm_p_at(p, CM_TOK_KW_STATIC_ASSERT) ||
        cm_p_at(p, CM_TOK_KW_STATIC_ASSERT_)) {
        return parse_static_assert(p);
    }

    // A leading attribute-specifier-seq: either attribute-declaration `[[..]];`
    // or attributes prefixing a declaration. parse_decl_specifiers also handles
    // attributes interleaved with specifiers, so we let it run and check for a
    // bare `;` after.
    cm_ast_node *lead_attrs = nullptr;
    if (cm_p_at(p, CM_TOK_LBRACKET) &&
        cm_p_peek(p, 1).kind == CM_TOK_LBRACKET) {
        lead_attrs = cm_parse_attributes(p);
        if (cm_p_at(p, CM_TOK_SEMI)) {
            (void)cm_p_advance(p);
            cm_ast_node *e = cm_ast_new(P_AST(p), CM_AST_EMPTY_DECL, start);
            if (lead_attrs != nullptr) {
                cm_ast_node *kids[1] = { lead_attrs };
                cm_ast_set_kids(P_AST(p), e, kids, 1);
            }
            return e;
        }
    }
    cm_type *base = nullptr;
    uint32_t flags = 0;
    cm_ast_node *spec_attrs = nullptr;
    if (cm_parse_decl_specifiers(p, &base, &flags, &spec_attrs) != CM_OK) {
        // Implicit int (C89/C90/K&R): a declaration with no type-specifier whose
        // declarator nonetheless begins here (an identifier, '*', or '('). Only
        // <= gnu17; under C23 this is an error. This lets `main() {...}` and
        // `foo();` parse as `int`-returning, matching old kernel/Unix code.
        bool declarator_starts = cm_p_at(p, CM_TOK_IDENT) ||
                                 cm_p_at(p, CM_TOK_STAR) ||
                                 cm_p_at(p, CM_TOK_LPAREN);
        if (std_le_gnu17(p->lo) && declarator_starts) {
            base = cm_type_builtin(P_TYPES(p), CM_TYPE_INT);
            flags = 0;
            cm_p_warn_group(p, cur_range(p), CM_WG_IMPLICIT_INT,
                            "type defaults to 'int' (implicit int)");
        } else {
            cm_p_error(p, cur_range(p), "expected a declaration");
            cm_p_recover_to_sync(p);
            return cm_ast_error(P_AST(p), cm_range_hull(start, cur_range(p)));
        }
    }

    // Declaration-level attributes (leading [[..]] + specifier __attribute__),
    // shared by every init-declarator in this declaration. (slice 3b)
    cm_ast_node *decl_attrs = attr_merge(p, lead_attrs, spec_attrs);

    // A declaration with NO declarators (a bare struct/union/enum definition or a
    // forward tag): `struct S { ... };`.
    if (cm_p_at(p, CM_TOK_SEMI)) {
        (void)cm_p_advance(p);
        cm_ast_kind k = CM_AST_VAR_DECL;
        if (base != nullptr &&
            (base->kind == CM_TYPE_STRUCT || base->kind == CM_TYPE_UNION)) {
            k = CM_AST_RECORD_DECL;
        } else if (base != nullptr && base->kind == CM_TYPE_ENUM) {
            k = CM_AST_ENUM_DECL;
        }
        cm_ast_node *n = cm_ast_new(P_AST(p), k, cm_range_hull(start, cur_range(p)));
        n->type = base;
        if (base != nullptr) {
            n->u.tag.tag = (base->kind == CM_TYPE_ENUM) ? base->u.enum_.tag
                                                        : base->u.record.tag;
            n->u.tag.su_kind = base->kind;
        }
        return n;
    }

    // init-declarator-list. Parse the FIRST declarator; if it is a function type
    // and the next token is '{' (or a K&R decl-list at file scope), it is a
    // function definition.
    cm_declarator first;
    (void)cm_parse_declarator(p, base, /*allow_abstract=*/false, &first);
    register_decl_name(p, first.name, flags);

    bool is_func = first.type != nullptr && first.type->kind == CM_TYPE_FUNCTION;

    // Function definition?  At external scope, or — as a GNU extension — a
    // nested function definition at block scope (docs/13 §04: gnu mode). The K&R
    // declaration-list form is external-only (it never nests).
    bool def_here = is_func &&
        ((is_external && (cm_p_at(p, CM_TOK_LBRACE) ||
                          (std_le_gnu17(p->lo) && cm_parse_at_decl_specifier(p)))) ||
         (!is_external && p->lo->gnu && cm_p_at(p, CM_TOK_LBRACE)));
    if (def_here) {
        // Optional K&R declaration-list (parameter declarations) <= gnu17.
        cm_vec krdecls;
        cm_vec_init(&krdecls, sizeof(cm_ast_node *), p->arena);
        if (std_le_gnu17(p->lo)) {
            while (cm_parse_at_decl_specifier(p) && !cm_p_at(p, CM_TOK_LBRACE) &&
                   !cm_p_at(p, CM_TOK_EOF)) {
                cm_ast_node *kd = cm_parse_declaration(p, /*is_external=*/false);
                CM_VEC_PUSH(&krdecls, cm_ast_node *, kd);
            }
        } else if (!cm_p_at(p, CM_TOK_LBRACE)) {
            cm_p_error(p, cur_range(p),
                       "K&R function definitions are not allowed in C23");
        }

        // Push a function scope and parse the body. Parameter names are ordinary.
        cm_scope_push(p->scope);
        cm_type *ft = first.type;
        for (uint32_t i = 0; i < ft->u.func.param_count; i++) {
            cm_strid pn = ft->u.func.params[i].name;
            if (pn != CM_STRID_NONE) {
                cm_scope_declare_kind(p->scope, pn, CM_SYM_ORDINARY);
            }
        }
        cm_ast_node *body = cm_parse_compound(p);
        cm_scope_pop(p->scope);

        // children: [krdecls...] [body]
        cm_vec kids;
        cm_vec_init(&kids, sizeof(cm_ast_node *), p->arena);
        for (size_t i = 0; i < krdecls.len; i++) {
            CM_VEC_PUSH(&kids, cm_ast_node *,
                        CM_VEC_AT(&krdecls, cm_ast_node *, i));
        }
        CM_VEC_PUSH(&kids, cm_ast_node *, body);
        cm_range r = cm_range_hull(start, body->range);
        return make_decl_node(p, CM_AST_FUNC_DECL, r, &first, flags,
                              (cm_ast_node **)kids.data, (uint32_t)kids.len,
                              decl_attrs);
    }

    // Otherwise: a (possibly comma-separated) init-declarator-list.
    cm_vec decls;
    cm_vec_init(&decls, sizeof(cm_ast_node *), p->arena);

    cm_declarator cur = first;
    for (;;) {
        cm_ast_kind k = decl_kind_for(flags, cur.type);
        cm_ast_node *initializer = nullptr;
        if (cm_p_accept(p, CM_TOK_EQ)) {
            initializer = cm_parse_initializer(p);
        }
        // C23 attribute / GNU __asm__("name") on a declarator: consume if present.
        if (cm_p_at(p, CM_TOK_KW_ASM)) {
            (void)cm_p_advance(p);
            if (cm_p_expect(p, CM_TOK_LPAREN, nullptr)) {
                int depth = 1;
                while (depth > 0 && !cm_p_at(p, CM_TOK_EOF)) {
                    cm_token x = cm_p_advance(p);
                    if (x.kind == CM_TOK_LPAREN) depth++;
                    else if (x.kind == CM_TOK_RPAREN) depth--;
                }
            }
        }
        cm_ast_node *post_attrs = cm_parse_attributes(p);

        cm_ast_node *kids[1];
        uint32_t kc = 0;
        if (initializer != nullptr) { kids[0] = initializer; kc = 1; }
        cm_range r = cm_range_hull(start, cur_range(p));
        // Per-declarator applied attributes = declaration-level (shared) +
        // trailing declarator attrs + post-initializer attrs. (slice 3b)
        cm_ast_node *applied = attr_merge(p, decl_attrs,
                                          attr_merge(p, cur.attrs, post_attrs));
        cm_declarator cur_noattr = cur;
        cur_noattr.attrs = nullptr;  // already folded into `applied`
        cm_ast_node *dn = make_decl_node(p, k, r, &cur_noattr, flags, kids, kc,
                                         applied);
        CM_VEC_PUSH(&decls, cm_ast_node *, dn);

        if (!cm_p_accept(p, CM_TOK_COMMA)) break;
        (void)cm_parse_declarator(p, base, /*allow_abstract=*/false, &cur);
        register_decl_name(p, cur.name, flags);
    }
    (void)cm_p_expect(p, CM_TOK_SEMI, nullptr);

    // Single declarator => return the decl node directly; multiple => wrap them in
    // a DECL_STMT-like grouping is NOT a declaration node, so we return the first
    // when there is exactly one, else a synthetic grouping via the TU/compound
    // caller. To keep a single return type, when there are multiple we return a
    // CM_AST_DECL_STMT carrying them as kids (valid as a declaration grouping).
    if (decls.len == 1) {
        return CM_VEC_AT(&decls, cm_ast_node *, 0);
    }
    cm_range r = cm_range_hull(start, cur_range(p));
    return cm_ast_new_n(P_AST(p), CM_AST_DECL_STMT, r,
                        (cm_ast_node *const *)decls.data, (uint32_t)decls.len);
}
