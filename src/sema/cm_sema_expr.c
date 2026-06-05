// cm_sema_expr.c — M3 Area B: expression typing, constraints, conversions.
//
// Implements sema_type_expr: the post-parse AST-walking pass that fills each
// expression node's canonical cm_type, applies the integer promotions + usual
// arithmetic conversions (cm_type_uac) by INSERTING CM_AST_IMPLICIT_CONV nodes
// at the single chokepoint (cm_sema_insert_conv), performs the standard decays
// (lvalue-to-rvalue, array-to-pointer, function-to-pointer), null-pointer-
// constant + bool conversions, and constraint-checks every operator with
// gcc/clang-parity wording (and fix-its where natural).
//
// docs/04 §8.2, §8.3, §8.4, §7.2. NO CMIR: output is a verified typed AST.
//
// Determinism (docs/02 §7, docs/13 §00-OQ4): canonical-type interning by
// pointer-equality via cm_type_canonical; every diagnostic carries the node's
// cm_srcrange; constant folds (only used here for null-pointer-constant testing)
// route through cm_apint. No host long double / printf reaches output.

#include "cm_sema.h"

#include <string.h>

#include "cm_sema_const.h"
#include "cm_panic.h"
#include "cm_wgroups.h"

// ===========================================================================
// Small helpers.
// ===========================================================================

// Resolve a node's already-computed type to its canonical form (or null).
static cm_type *node_canon(cm_sema *s, cm_ast_node *n) {
    if (!n || !n->type) return nullptr;
    // Defensive: a typedef-name / tag reference reaching expression typing may
    // still be unresolved (the parser mints fresh, scope-unaware nodes per use,
    // and not every type position was funneled through sema_resolve_type). Fill
    // typedef.aliased / tag bodies in place before canonicalizing so member
    // access and conversions see the real underlying type (docs/04 §7-8).
    sema_resolve_type(s, n->type);
    return cm_type_canonical(cm_sema_types(s), n->type);
}

static cm_type *builtin(cm_sema *s, cm_type_kind k) {
    return cm_type_builtin(cm_sema_types(s), k);
}

static cm_type *type_int(cm_sema *s)   { return builtin(s, CM_TYPE_INT); }
static cm_type *type_bool(cm_sema *s)  { return builtin(s, CM_TYPE_BOOL); }

// A canonical type with sugar stripped (typedef/typeof) for kind inspection.
static cm_type *desugar(cm_sema *s, cm_type *t) {
    return t ? cm_type_canonical(cm_sema_types(s), t) : nullptr;
}

// C11 6.5.9p2 / 6.5.8p2: relational and equality pointer comparisons are
// permitted when "both operands are pointers to qualified or unqualified
// versions of compatible types". The pointee compatibility test must therefore
// ignore top-level qualifier differences (e.g. `const int *` == `int *` is
// well-formed and accepted silently by gcc/clang). Mirrors the
// pointees_compat_unqual rule used for assignment in cm_sema_stmt.c.
static bool pointees_comparable_unqual(cm_sema *s, cm_type *a, cm_type *b) {
    cm_type_ctx *tc = cm_sema_types(s);
    cm_type *da = cm_type_desugar(tc, a);
    cm_type *db = cm_type_desugar(tc, b);
    if (!da || !db) return true;  // permissive on incomplete info
    if (da->quals == db->quals)
        return cm_type_compatible(tc, da, db, cm_sema_is_c23(s));
    uint8_t q = (uint8_t)(da->quals | db->quals);
    return cm_type_compatible(tc, cm_type_qualify(tc, da, q),
                              cm_type_qualify(tc, db, q), cm_sema_is_c23(s));
}

static bool is_pointer(cm_type *t)  { return t && t->kind == CM_TYPE_POINTER; }
static bool is_void(cm_type *t)     { return t && t->kind == CM_TYPE_VOID; }
static bool is_function(cm_type *t)  { return t && t->kind == CM_TYPE_FUNCTION; }
static bool is_array(cm_type *t)     { return t && (t->kind == CM_TYPE_ARRAY ||
                                                    t->kind == CM_TYPE_VLA); }
static bool is_record(cm_type *t)    { return t && (t->kind == CM_TYPE_STRUCT ||
                                                    t->kind == CM_TYPE_UNION); }
static bool is_nullptr_t(cm_type *t) { return t && t->kind == CM_TYPE_NULLPTR_T; }

// Two records are assignment-compatible when they are the same struct/union
// type ignoring top-level qualifiers — `s.m = *p` is legal where m is `H` and
// *p is `const H` (the value is copied; the source's const-ness is irrelevant).
// Named tags intern to one canonical node, so comparing the desugared records by
// tag (or node identity for anonymous tags) is qualifier-insensitive.
static bool records_assignment_compatible(cm_sema *s, cm_type *lt, cm_type *rt) {
    cm_type_ctx *tc = cm_sema_types(s);
    cm_type *da = cm_type_desugar(tc, lt);
    cm_type *db = cm_type_desugar(tc, rt);
    if (!da || !db || da->kind != db->kind) return false;
    if (da == db) return true;
    cm_strid ta = da->u.record.tag, tb = db->u.record.tag;
    if (ta != CM_STRID_NONE && ta == tb) return true;   // same named tag
    // Anonymous records: a qualified reference (`const H`) is a distinct node
    // from the unqualified one but shares the same member array (qualify copies
    // the node, not the body). Same members <=> the same record type.
    return da->u.record.members != nullptr &&
           da->u.record.members == db->u.record.members;
}

static bool is_void_ptr(cm_sema *s, cm_type *t) {
    if (!is_pointer(t)) return false;
    return is_void(desugar(s, t->u.ptr.pointee));
}

// ===========================================================================
// Diagnostics. A small group-less error helper at a node's range. We mirror the
// parser's de-dup style implicitly by relying on the engine's error limit.
// ===========================================================================
enum {
    // Sema expression diagnostic ids (stable; sema band starts at 5000).
    CM_DIAG_SEMA_EXPR = 5000,
    CM_SEMA_WGROUP_NONE = 0,
};

static void sema_err(cm_sema *s, cm_range r, cm_strview msg) {
    cm_diag_engine *dg = cm_sema_diag(s);
    cm_diag_builder b = cm_diag_engine_begin(dg, CM_SEV_ERROR, CM_DIAG_SEMA_EXPR,
                                             CM_SEMA_WGROUP_NONE, false,
                                             r.begin, msg);
    cm_diag_span_primary(&b, r, CM_SV(""));
    (void)cm_diag_engine_emit(dg, &b);
}

static void sema_warn(cm_sema *s, cm_range r, cm_strview msg) {
    cm_diag_engine *dg = cm_sema_diag(s);
    cm_diag_builder b = cm_diag_engine_begin(dg, CM_SEV_WARNING, CM_DIAG_SEMA_EXPR,
                                             CM_SEMA_WGROUP_NONE, false,
                                             r.begin, msg);
    cm_diag_span_primary(&b, r, CM_SV(""));
    (void)cm_diag_engine_emit(dg, &b);
}

// A type-named error: appends the pretty type spelling as a typed arg so the
// renderer can show it. Message text already contains a human phrase; the type
// arg is supplied for machine output faithfulness (docs/03 §4.2).
static void sema_err_type(cm_sema *s, cm_range r, cm_strview msg, cm_type *t) {
    cm_diag_engine *dg = cm_sema_diag(s);
    cm_diag_builder b = cm_diag_engine_begin(dg, CM_SEV_ERROR, CM_DIAG_SEMA_EXPR,
                                             CM_SEMA_WGROUP_NONE, false,
                                             r.begin, msg);
    cm_diag_span_primary(&b, r, CM_SV(""));
    cm_type *dt = t ? desugar(s, t) : nullptr;
    const char *kn = dt ? cm_type_kind_name(dt->kind) : "<unknown>";
    cm_diag_arg_type(&b, (cm_strview){ .ptr = kn, .len = strlen(kn) });
    (void)cm_diag_engine_emit(dg, &b);
}

// ===========================================================================
// Conversion insertion wrappers. The single chokepoint is cm_sema_insert_conv;
// these record the WHY for readability and keep the kid-rewrite uniform.
// ===========================================================================

// Replace kid[i] of `parent` with `repl` (used after typing/converting a kid).
static void set_kid(cm_ast_node *parent, uint32_t i, cm_ast_node *repl) {
    if (parent && i < parent->kid_count && parent->kids)
        parent->kids[i] = repl;
}

// Decay rules (docs/04 §8.4): array-to-pointer, function-to-pointer, and the
// lvalue-to-rvalue qualifier strip for arithmetic/pointer operands. Returns a
// (possibly conv-wrapped) node whose type is the decayed type.
static cm_ast_node *decay(cm_sema *s, cm_ast_node *e) {
    if (!e || !e->type) return e;
    cm_type *t = desugar(s, e->type);
    cm_type_ctx *tc = cm_sema_types(s);
    if (is_array(t)) {
        cm_type *elem = (t->kind == CM_TYPE_ARRAY) ? t->u.array.elem
                                                   : t->u.vla.elem;
        cm_type *ptr = cm_type_pointer(tc, elem, 0);
        return cm_sema_insert_conv(s, e, ptr);
    }
    if (is_function(t)) {
        cm_type *ptr = cm_type_pointer(tc, t, 0);
        return cm_sema_insert_conv(s, e, ptr);
    }
    return e;
}

// Convert `e` to the (canonical) arithmetic/scalar type `to`, inserting a node.
static cm_ast_node *convert_to(cm_sema *s, cm_ast_node *e, cm_type *to) {
    return cm_sema_insert_conv(s, e, to);
}

// ===========================================================================
// Null-pointer-constant test (docs/04 §8.4): an integer constant expression with
// value 0, or such cast to void*, or the C23 nullptr. We use the eval hook for
// the integer-constant-zero case; nullptr literals are recognized structurally.
// ===========================================================================
static bool is_null_pointer_constant(cm_sema *s, cm_ast_node *e) {
    if (!e) return false;
    // Peel an implicit conversion wrapper.
    cm_ast_node *core = e;
    while (core->kind == CM_AST_IMPLICIT_CONV && core->kid_count == 1)
        core = core->kids[0];
    if (core->kind == CM_AST_NULLPTR) return true;
    cm_type *t = desugar(s, e->type);
    if (!t || !cm_type_is_integer(t)) {
        // void* with a 0 value also qualifies; conservatively only handle the
        // integer-constant case + nullptr here.
        return false;
    }
    // Fold silently (emit=false): a null-pointer-constant test must never emit a
    // "not an integer constant expression" diagnostic when the operand is simply
    // a non-constant integer (that case is handled by the surrounding check).
    cm_const_value cv;
    if (!cm_sema_fold(s, core, /*require_int=*/true, /*emit=*/false, &cv))
        return false;
    return cm_apint_is_zero(cv.i);
}

// ===========================================================================
// Forward decl: type one expression (recursive). The OUT node may replace the
// node passed in (when a decay/conversion wraps it).
// ===========================================================================
static cm_status type_expr(cm_sema *s, cm_ast_node *expr, cm_ast_node **out);
static cm_status type_expr_body(cm_sema *s, cm_ast_node *expr, cm_ast_node **out);
static bool sema_try_builtin(cm_sema *s, cm_ast_node *expr, cm_status *out);

// Type a child in place: type kid[i], then store the (possibly wrapped) result
// back into the parent's kid slot. Returns the typed child node.
static cm_ast_node *type_child(cm_sema *s, cm_ast_node *parent, uint32_t i) {
    if (!parent || i >= parent->kid_count || !parent->kids) return nullptr;
    cm_ast_node *kid = parent->kids[i];
    cm_ast_node *out = kid;
    (void)type_expr(s, kid, &out);
    set_kid(parent, i, out);
    return out;
}

// Type a child and additionally apply the standard decays + lvalue-to-rvalue.
static cm_ast_node *type_child_rvalue(cm_sema *s, cm_ast_node *parent,
                                      uint32_t i) {
    cm_ast_node *c = type_child(s, parent, i);
    if (!c) return nullptr;
    cm_ast_node *d = decay(s, c);
    if (d != c) set_kid(parent, i, d);
    return d;
}

// ===========================================================================
// Literal typing (docs/04 §8.2 / §5.3). The phase-7a converter recorded the
// suffix/base/form flags; sema finalizes the cm_type.
// ===========================================================================
static cm_type *int_lit_type(cm_sema *s, const cm_literal *lit) {
    cm_litflags f = lit->flags;
    bool u = (f & CM_LITF_U) != 0;
    // _BitInt literal (wb/WB): width hint from the converter.
    if (f & CM_LITF_WB) {
        uint32_t w = lit->bitint_width ? lit->bitint_width : 1;
        return cm_type_bitint(cm_sema_types(s), w, !u);
    }
    // An integer constant takes the first type in a candidate list (determined
    // by suffix and base) that can represent its value (C23 6.4.4.1 p5/Table).
    // We must consult the decoded value, not just the suffix: e.g. the hex
    // constant 0xffffffffffffffffu does not fit in `unsigned int`, so it must
    // widen to `unsigned long`/`unsigned long long`. Failing to do so truncated
    // such masks to 32 bits (a fatal self-host miscompile of ~(uintptr_t)x).
    const cm_target_layout *tl = cm_sema_target(s);
    bool decimal = (f & (CM_LITF_HEX | CM_LITF_OCTAL | CM_LITF_BINARY)) == 0;
    uint64_t value = lit->v.u64;

    uint16_t int_w  = (uint16_t)(cm_target_size_of(tl, CM_TYPE_INT)   * 8u);
    uint16_t long_w = (uint16_t)(cm_target_size_of(tl, CM_TYPE_LONG)  * 8u);
    uint16_t ll_w   = (uint16_t)(cm_target_size_of(tl, CM_TYPE_LLONG) * 8u);

    // Candidate rank floor from the size suffix.
    uint16_t floor_w = int_w;
    if (f & CM_LITF_LL) floor_w = ll_w;
    else if (f & CM_LITF_L) floor_w = long_w;

    cm_type_kind signed_kind[3] = { CM_TYPE_INT, CM_TYPE_LONG, CM_TYPE_LLONG };
    cm_type_kind uns_kind[3]    = { CM_TYPE_UINT, CM_TYPE_ULONG, CM_TYPE_ULLONG };
    uint16_t cand[3] = { int_w, long_w, ll_w };
    for (uint32_t ci = 0; ci < 3; ++ci) {
        uint16_t w = cand[ci];
        if (w < floor_w) continue;
        // Try signed (unless the 'u' suffix forces unsigned): fits if the value
        // has the top bit clear at this width.  NOTE: the sign-bit test must run
        // even at w==64 — a value with bit 63 set (e.g. 0xD624...LL) exceeds
        // LLONG_MAX and is NOT representable as signed long long, so it must fall
        // through to the unsigned candidate.  (`w - 1u` is 63 here, a well-defined
        // 64-bit shift; only the *unsigned* `value >> w` below needs the w>=64
        // guard to avoid a shift-by-64.)
        if (!u) {
            if ((value >> (w - 1u)) == 0)
                return builtin(s, signed_kind[ci]);
        }
        // Try unsigned (always a candidate for hex/octal/binary, or with 'u').
        if (u || !decimal) {
            if (w >= 64 || (value >> w) == 0)
                return builtin(s, uns_kind[ci]);
        }
    }
    // Fallback: widest rank. Unsigned for hex/octal/binary or 'u'; else signed.
    return builtin(s, (u || !decimal) ? CM_TYPE_ULLONG : CM_TYPE_LLONG);
}

static cm_type *float_lit_type(cm_sema *s, const cm_literal *lit) {
    cm_litflags f = lit->flags;
    if (f & CM_LITF_F)  return builtin(s, CM_TYPE_FLOAT);
    if (f & CM_LITF_L)  return builtin(s, CM_TYPE_LDOUBLE);
    if (f & CM_LITF_DF) return builtin(s, CM_TYPE_DECIMAL32);
    if (f & CM_LITF_DD) return builtin(s, CM_TYPE_DECIMAL64);
    if (f & CM_LITF_DL) return builtin(s, CM_TYPE_DECIMAL128);
    return builtin(s, CM_TYPE_DOUBLE);
}

static cm_type *char_lit_type(cm_sema *s, const cm_literal *lit) {
    switch (lit->enc) {
        case CM_ENC_U8:   return builtin(s, CM_TYPE_UCHAR);   // char8_t == uchar
        case CM_ENC_U16:  return builtin(s, CM_TYPE_USHORT);  // char16_t
        case CM_ENC_U32:  return builtin(s, CM_TYPE_UINT);    // char32_t
        case CM_ENC_WIDE: return builtin(s, CM_TYPE_INT);     // wchar_t == int
        case CM_ENC_NONE:
        default:
            // A plain character constant has type int in C (docs/04 §5.3).
            return type_int(s);
    }
}

static cm_type *string_lit_type(cm_sema *s, const cm_literal *lit) {
    cm_type_ctx *tc = cm_sema_types(s);
    cm_type_kind elem;
    switch (lit->enc) {
        case CM_ENC_U8:   elem = CM_TYPE_UCHAR;  break; // char8_t
        case CM_ENC_U16:  elem = CM_TYPE_USHORT; break; // char16_t
        case CM_ENC_U32:  elem = CM_TYPE_UINT;   break; // char32_t
        case CM_ENC_WIDE: elem = CM_TYPE_INT;    break; // wchar_t
        case CM_ENC_NONE:
        default:          elem = CM_TYPE_CHAR;   break;
    }
    // A string literal is an array of `unit_count` (incl NUL) elements. We model
    // it as an unsized array of the element type (length folding is the eval/decl
    // area's job; for typing array-to-pointer decay only needs the element type).
    return cm_type_array(tc, cm_type_builtin(tc, elem), nullptr, false, 0);
}

// ===========================================================================
// Operator typing.
// ===========================================================================

// Usual arithmetic conversions over two already-typed (rvalue) operands. Inserts
// conversions into the parent's kid slots [li], [ri]. Returns the common type, or
// null if either operand is non-arithmetic (the caller has already diagnosed).
static cm_type *apply_uac(cm_sema *s, cm_ast_node *parent, uint32_t li,
                          uint32_t ri) {
    cm_ast_node *l = parent->kids[li];
    cm_ast_node *r = parent->kids[ri];
    cm_type *lt = node_canon(s, l);
    cm_type *rt = node_canon(s, r);
    if (!lt || !rt || !cm_type_is_arithmetic(lt) || !cm_type_is_arithmetic(rt))
        return nullptr;
    cm_type *common = cm_type_uac(cm_sema_types(s), cm_sema_target(s), lt, rt);
    if (!common) return nullptr;
    set_kid(parent, li, convert_to(s, l, common));
    set_kid(parent, ri, convert_to(s, r, common));
    return common;
}

// Promote a single operand (integer promotions) in place. Returns promoted type.
static cm_type *apply_promote(cm_sema *s, cm_ast_node *parent, uint32_t i) {
    cm_ast_node *e = parent->kids[i];
    cm_type *t = node_canon(s, e);
    if (!t) return nullptr;
    cm_type *p = cm_type_promote(cm_sema_types(s), cm_sema_target(s), t);
    if (p != t) set_kid(parent, i, convert_to(s, e, p));
    return p;
}

static bool tok_is_additive(cm_tokkind op) {
    return op == CM_TOK_PLUS || op == CM_TOK_MINUS;
}
static bool tok_is_relational(cm_tokkind op) {
    return op == CM_TOK_LT || op == CM_TOK_GT ||
           op == CM_TOK_LE || op == CM_TOK_GE;
}
static bool tok_is_equality(cm_tokkind op) {
    return op == CM_TOK_EQEQ || op == CM_TOK_NE;
}
static bool tok_is_bitwise(cm_tokkind op) {
    return op == CM_TOK_AMP || op == CM_TOK_PIPE || op == CM_TOK_CARET;
}
static bool tok_is_shift(cm_tokkind op) {
    return op == CM_TOK_LSHIFT || op == CM_TOK_RSHIFT;
}
static bool tok_is_logical(cm_tokkind op) {
    return op == CM_TOK_AMPAMP || op == CM_TOK_PIPEPIPE;
}
static bool tok_is_mult(cm_tokkind op) {
    return op == CM_TOK_STAR || op == CM_TOK_SLASH || op == CM_TOK_PERCENT;
}

// Type a binary operator node (CM_AST_BINARY). Operands already need typing.
static cm_status type_binary(cm_sema *s, cm_ast_node *n) {
    cm_tokkind op = n->u.binop.op;
    cm_ast_node *l = type_child_rvalue(s, n, 0);
    cm_ast_node *r = type_child_rvalue(s, n, 1);
    cm_type *lt = node_canon(s, l);
    cm_type *rt = node_canon(s, r);

    if (tok_is_logical(op)) {
        // && || : each operand must be scalar; result is int.
        if (lt && !cm_type_is_scalar(lt))
            sema_err(s, l->range, CM_SV("logical operand is not a scalar type"));
        if (rt && !cm_type_is_scalar(rt))
            sema_err(s, r->range, CM_SV("logical operand is not a scalar type"));
        // operands are contextually converted to bool.
        if (lt && cm_type_is_scalar(lt)) set_kid(n, 0, convert_to(s, l, type_bool(s)));
        if (rt && cm_type_is_scalar(rt)) set_kid(n, 1, convert_to(s, r, type_bool(s)));
        n->type = type_int(s);
        return CM_OK;
    }

    if (tok_is_shift(op)) {
        // Each operand integer; integer promotions applied SEPARATELY (no UAC).
        if (lt && !cm_type_is_integer(lt))
            sema_err(s, l->range, CM_SV("left shift operand is not an integer"));
        if (rt && !cm_type_is_integer(rt))
            sema_err(s, r->range, CM_SV("right shift operand is not an integer"));
        cm_type *pl = (lt && cm_type_is_integer(lt)) ? apply_promote(s, n, 0) : lt;
        if (rt && cm_type_is_integer(rt)) (void)apply_promote(s, n, 1);
        n->type = pl ? pl : type_int(s);
        return CM_OK;
    }

    if (tok_is_bitwise(op)) {
        if (lt && rt && cm_type_is_integer(lt) && cm_type_is_integer(rt)) {
            cm_type *c = apply_uac(s, n, 0, 1);
            n->type = c ? c : type_int(s);
        } else {
            if (lt && !cm_type_is_integer(lt))
                sema_err(s, l->range, CM_SV("bitwise operand is not an integer"));
            if (rt && !cm_type_is_integer(rt))
                sema_err(s, r->range, CM_SV("bitwise operand is not an integer"));
            n->type = type_int(s);
        }
        return CM_OK;
    }

    if (tok_is_mult(op)) {
        bool modulo = (op == CM_TOK_PERCENT);
        if (modulo) {
            if (lt && !cm_type_is_integer(lt))
                sema_err(s, l->range, CM_SV("'%' operand is not an integer"));
            if (rt && !cm_type_is_integer(rt))
                sema_err(s, r->range, CM_SV("'%' operand is not an integer"));
        } else {
            if (lt && !cm_type_is_arithmetic(lt))
                sema_err(s, l->range, CM_SV("operand is not an arithmetic type"));
            if (rt && !cm_type_is_arithmetic(rt))
                sema_err(s, r->range, CM_SV("operand is not an arithmetic type"));
        }
        cm_type *c = apply_uac(s, n, 0, 1);
        n->type = c ? c : type_int(s);
        return CM_OK;
    }

    if (tok_is_additive(op)) {
        bool l_arith = lt && cm_type_is_arithmetic(lt);
        bool r_arith = rt && cm_type_is_arithmetic(rt);
        bool l_ptr = is_pointer(lt);
        bool r_ptr = is_pointer(rt);
        if (l_arith && r_arith) {
            cm_type *c = apply_uac(s, n, 0, 1);
            n->type = c ? c : type_int(s);
            return CM_OK;
        }
        if (op == CM_TOK_PLUS) {
            // pointer + integer  /  integer + pointer
            if (l_ptr && r_arith && cm_type_is_integer(rt)) {
                if (is_void(desugar(s, lt->u.ptr.pointee)) ||
                    is_function(desugar(s, lt->u.ptr.pointee)))
                    sema_err(s, n->range,
                             CM_SV("arithmetic on a pointer to an incomplete type"));
                n->type = l->type;
                return CM_OK;
            }
            if (r_ptr && l_arith && cm_type_is_integer(lt)) {
                if (is_void(desugar(s, rt->u.ptr.pointee)) ||
                    is_function(desugar(s, rt->u.ptr.pointee)))
                    sema_err(s, n->range,
                             CM_SV("arithmetic on a pointer to an incomplete type"));
                n->type = r->type;
                return CM_OK;
            }
        } else { // minus
            if (l_ptr && r_arith && cm_type_is_integer(rt)) {
                n->type = l->type;
                return CM_OK;
            }
            if (l_ptr && r_ptr) {
                // pointer - pointer : compatible pointee types => ptrdiff_t.
                if (!cm_type_compatible(cm_sema_types(s),
                                        lt->u.ptr.pointee, rt->u.ptr.pointee,
                                        cm_sema_is_c23(s)))
                    sema_err(s, n->range,
                             CM_SV("subtraction of incompatible pointer types"));
                n->type = builtin(s, cm_sema_target(s)->ptrdiff_t_kind);
                return CM_OK;
            }
        }
        sema_err(s, n->range,
                 CM_SV("invalid operands to a binary additive operator"));
        n->type = type_int(s);
        return CM_OK;
    }

    if (tok_is_relational(op) || tok_is_equality(op)) {
        bool l_arith = lt && cm_type_is_arithmetic(lt);
        bool r_arith = rt && cm_type_is_arithmetic(rt);
        if (l_arith && r_arith) {
            // -Wsign-compare (-Wextra): comparing a signed and an unsigned
            // integer is a classic kernel-class bug (the signed side converts to
            // unsigned, so a negative value compares large). Warn when the two
            // operands differ in signedness and neither is a constant that fits
            // the other's range (we keep it simple: any signed/unsigned mix).
            uint16_t lw, rw; bool lsgn, rsgn;
            if (cm_sema_int_repr(s, lt, &lw, &lsgn) &&
                cm_sema_int_repr(s, rt, &rw, &rsgn) && lsgn != rsgn) {
                cm_diag_engine *dg = cm_sema_diag(s);
                cm_diag_builder b = cm_diag_engine_begin(
                    dg, CM_SEV_WARNING, CM_DIAG_SEMA_EXPR,
                    CM_WG_SIGN_COMPARE, false, n->range.begin,
                    CM_SV("comparison of integers of different signedness"));
                cm_diag_span_primary(&b, n->range, CM_SV(""));
                (void)cm_diag_engine_emit(dg, &b);
            }
            (void)apply_uac(s, n, 0, 1);
            n->type = type_int(s);
            return CM_OK;
        }
        bool l_ptr = is_pointer(lt);
        bool r_ptr = is_pointer(rt);
        if (l_ptr && r_ptr) {
            bool ok = pointees_comparable_unqual(s, lt->u.ptr.pointee,
                                                 rt->u.ptr.pointee) ||
                      is_void_ptr(s, lt) || is_void_ptr(s, rt);
            // C11 6.5.8p2 / 6.5.9p2: comparing pointers to non-compatible
            // (non-void) types is a constraint violation, but gcc and clang
            // accept it by default as a -Wcompare-distinct-pointer-types
            // warning (csmith leans on this). Match that default so the
            // program still compiles; -Werror=compare-distinct-pointer-types
            // (or -pedantic-errors) promotes it back to an error.
            if (!ok) {
                cm_diag_engine *dg = cm_sema_diag(s);
                cm_diag_builder b = cm_diag_engine_begin(
                    dg, CM_SEV_WARNING, CM_DIAG_SEMA_EXPR,
                    CM_WG_COMPARE_DISTINCT_POINTER_TYPES, false, n->range.begin,
                    CM_SV("comparison of distinct pointer types lacks a cast"));
                cm_diag_span_primary(&b, n->range, CM_SV(""));
                (void)cm_diag_engine_emit(dg, &b);
            }
            n->type = type_int(s);
            return CM_OK;
        }
        if (tok_is_equality(op)) {
            // pointer vs null-pointer-constant / nullptr_t.
            if (l_ptr && (is_null_pointer_constant(s, r) || is_nullptr_t(rt))) {
                set_kid(n, 1, convert_to(s, r, l->type));
                n->type = type_int(s);
                return CM_OK;
            }
            if (r_ptr && (is_null_pointer_constant(s, l) || is_nullptr_t(lt))) {
                set_kid(n, 0, convert_to(s, l, r->type));
                n->type = type_int(s);
                return CM_OK;
            }
            if (is_nullptr_t(lt) && is_nullptr_t(rt)) {
                n->type = type_int(s);
                return CM_OK;
            }
        }
        // pointer vs integer (relational/equality): a constraint violation
        // unless integer is a null pointer constant in an equality.
        sema_err(s, n->range,
                 CM_SV("comparison between pointer and integer"));
        n->type = type_int(s);
        return CM_OK;
    }

    // Unknown binary operator (should not happen): give it int and move on.
    n->type = type_int(s);
    return CM_OK;
}

// Type a unary operator node (CM_AST_UNARY).
static cm_status type_unary(cm_sema *s, cm_ast_node *n) {
    cm_tokkind op = n->u.unary.op;

    switch (op) {
        case CM_TOK_AMP: {
            // address-of: operand is an lvalue/function; do NOT decay it.
            cm_ast_node *o = type_child(s, n, 0);
            cm_type *t = o ? o->type : nullptr;  // keep the un-decayed type
            if (!t) { n->type = cm_type_pointer(cm_sema_types(s), type_int(s), 0);
                      return CM_OK; }
            n->type = cm_type_pointer(cm_sema_types(s), t, 0);
            return CM_OK;
        }
        case CM_TOK_STAR: {
            // dereference: operand must be a pointer (after decay).
            cm_ast_node *o = type_child_rvalue(s, n, 0);
            cm_type *t = node_canon(s, o);
            if (is_pointer(t)) {
                n->type = t->u.ptr.pointee;
                if (is_void(desugar(s, n->type)))
                    sema_err(s, n->range,
                             CM_SV("dereference of a 'void *' pointer"));
            } else {
                if (t)
                    sema_err(s, n->range,
                             CM_SV("indirection requires a pointer operand"));
                n->type = type_int(s);
            }
            return CM_OK;
        }
        case CM_TOK_PLUS:
        case CM_TOK_MINUS: {
            cm_ast_node *o = type_child_rvalue(s, n, 0);
            cm_type *t = node_canon(s, o);
            if (t && cm_type_is_arithmetic(t)) {
                n->type = apply_promote(s, n, 0);
            } else {
                if (t) sema_err(s, n->range,
                                CM_SV("unary operand is not an arithmetic type"));
                n->type = type_int(s);
            }
            return CM_OK;
        }
        case CM_TOK_TILDE: {
            cm_ast_node *o = type_child_rvalue(s, n, 0);
            cm_type *t = node_canon(s, o);
            if (t && cm_type_is_integer(t)) {
                n->type = apply_promote(s, n, 0);
            } else {
                if (t) sema_err(s, n->range,
                                CM_SV("'~' operand is not an integer type"));
                n->type = type_int(s);
            }
            return CM_OK;
        }
        case CM_TOK_BANG: {
            cm_ast_node *o = type_child_rvalue(s, n, 0);
            cm_type *t = node_canon(s, o);
            if (t && !cm_type_is_scalar(t))
                sema_err(s, n->range,
                         CM_SV("'!' operand is not a scalar type"));
            if (t && cm_type_is_scalar(t))
                set_kid(n, 0, convert_to(s, o, type_bool(s)));
            n->type = type_int(s);
            return CM_OK;
        }
        case CM_TOK_PLUSPLUS:
        case CM_TOK_MINUSMINUS: {
            // ++/-- (prefix or postfix): operand must be a modifiable lvalue of
            // scalar type. Type is the operand's type (no decay).
            cm_ast_node *o = type_child(s, n, 0);
            cm_type *t = o ? node_canon(s, o) : nullptr;
            if (t && !cm_type_is_scalar(t))
                sema_err(s, n->range,
                         CM_SV("operand of increment/decrement is not scalar"));
            n->type = o ? o->type : type_int(s);
            return CM_OK;
        }
        case CM_TOK_KW_REAL_GNU:
        case CM_TOK_KW_IMAG_GNU: {
            cm_ast_node *o = type_child_rvalue(s, n, 0);
            cm_type *t = node_canon(s, o);
            // __real__/__imag__ of a complex yields the real part type; of a real
            // yields the same type (gnu). Conservative: pass the operand type.
            n->type = t ? o->type : type_int(s);
            return CM_OK;
        }
        default:
            (void)type_child_rvalue(s, n, 0);
            n->type = type_int(s);
            return CM_OK;
    }
}

// Resolve an incomplete tagged record/enum reference to the completed type the
// decl checker recorded in the TAG namespace. The M2 parser builds a FRESH
// (incomplete) cm_type for each `struct T` reference rather than interning by
// tag, so a variable's `struct T` is a distinct, member-less object from the
// `struct T { ... }` definition. Sema bridges this via tag lookup so member
// access / initializers see the real members. Returns the completed type when
// found, else the input unchanged.
static cm_type *resolve_record(cm_sema *s, cm_type *rec) {
    if (!rec || !is_record(rec)) return rec;
    if (rec->u.record.is_complete) return rec;
    cm_strid tag = rec->u.record.tag;
    if (tag == CM_STRID_NONE) return rec;
    cm_sema_sym *sym = cm_sema_lookup(s, CM_NS_TAG, tag, nullptr);
    if (!sym || !sym->type) return rec;
    cm_type *def = cm_type_canonical(cm_sema_types(s), sym->type);
    if (def && is_record(def) && def->u.record.is_complete) return def;
    return rec;
}

// Find a member by name in a (possibly anonymous-flattened) record. Conservative
// flat search of the directly-declared members. Resolves an incomplete tag
// reference to its completed definition first.
static cm_type *find_member_full(cm_sema *s, cm_type *rec, cm_strid name,
                                 cm_member **out_mem);

// Like find_member but also yields the cm_member* (for bit-field width / the
// integer-promotion rule on a bit-field rvalue). Mirrors find_member's
// anonymous-member transparency.
static cm_type *find_member_full(cm_sema *s, cm_type *rec, cm_strid name,
                                 cm_member **out_mem) {
    rec = resolve_record(s, rec);
    if (!rec || !is_record(rec)) return nullptr;
    for (uint32_t i = 0; i < rec->u.record.member_count; ++i) {
        cm_member *m = &rec->u.record.members[i];
        if (m->name == name) { if (out_mem) *out_mem = m; return m->type; }
    }
    for (uint32_t i = 0; i < rec->u.record.member_count; ++i) {
        cm_member *m = &rec->u.record.members[i];
        if (m->is_anonymous) {
            cm_type *t = find_member_full(s, m->type, name, out_mem);
            if (t) return t;
        }
    }
    return nullptr;
}

// Best-effort byte size of a (resolved) type for offsetof array indexing.
static uint64_t sema_size_of(cm_sema *s, cm_type *t) {
    cm_type_ctx *tc = cm_sema_types(s);
    const cm_target_layout *tl = cm_sema_target(s);
    cm_type *d = cm_type_desugar(tc, t);
    if (!d) return 0;
    if (d->kind == CM_TYPE_POINTER || d->kind == CM_TYPE_NULLPTR_T)
        return tl->pointer_size;
    if ((uint32_t)d->kind < CM_TYPE__BUILTIN_COUNT &&
        cm_target_size_of(tl, d->kind) != 0)
        return cm_target_size_of(tl, d->kind);
    cm_type *c = cm_type_canonical(tc, t);
    if (c && c->size != CM_SIZE_UNKNOWN) return c->size;
    if (d->size != CM_SIZE_UNKNOWN) return d->size;
    return 0;
}

// Like find_member, but also accumulates the member's byte offset (descending
// transparently through anonymous members). Returns the member type or null.
static cm_type *find_member_off(cm_sema *s, cm_type *rec, cm_strid name,
                                uint64_t *acc_off) {
    rec = resolve_record(s, rec);
    if (!rec || !is_record(rec)) return nullptr;
    for (uint32_t i = 0; i < rec->u.record.member_count; ++i) {
        cm_member *m = &rec->u.record.members[i];
        if (m->name == name) {
            if (m->offset != CM_SIZE_UNKNOWN) *acc_off += m->offset;
            return m->type;
        }
    }
    for (uint32_t i = 0; i < rec->u.record.member_count; ++i) {
        cm_member *m = &rec->u.record.members[i];
        if (m->is_anonymous) {
            uint64_t inner = (m->offset != CM_SIZE_UNKNOWN) ? m->offset : 0u;
            cm_type *t = find_member_off(s, m->type, name, &inner);
            if (t) { *acc_off += inner; return t; }
        }
    }
    return nullptr;
}

// Walk an __builtin_offsetof designator chain (MEMBER/ARRAY_SUB tree rooted at a
// TYPE_EXPR), summing the constant byte offset. Returns false on a bad member.
static bool offsetof_walk(cm_sema *s, cm_ast_node *node, uint64_t *off,
                          cm_type **cur_type) {
    if (!node) return false;
    if (node->kind == CM_AST_TYPE_EXPR) {
        *cur_type = sema_resolve_type(s, node->type);
        return *cur_type != nullptr;
    }
    if (node->kind == CM_AST_MEMBER) {
        if (!offsetof_walk(s, node->kids[0], off, cur_type)) return false;
        cm_type *mt = find_member_off(s, *cur_type, node->u.member.member, off);
        if (!mt) return false;
        *cur_type = mt;
        return true;
    }
    if (node->kind == CM_AST_ARRAY_SUB) {
        if (!offsetof_walk(s, node->kids[0], off, cur_type)) return false;
        cm_type *at = desugar(s, *cur_type);
        cm_type *elem = at && at->kind == CM_TYPE_ARRAY ? at->u.array.elem
                      : at && at->kind == CM_TYPE_POINTER ? at->u.ptr.pointee
                      : nullptr;
        if (!elem) return false;
        cm_const_value cv;
        uint64_t idx = 0;
        if (node->kid_count > 1 && cm_sema_fold(s, node->kids[1],
                /*require_int=*/true, /*emit=*/false, &cv) && cv.kind == CM_CV_INT)
            idx = cm_apint_to_u64(cv.i);
        uint64_t esz = sema_size_of(s, elem);
        *off += idx * esz;
        *cur_type = elem;
        return true;
    }
    return false;
}

// ===========================================================================
// GNU __builtin_* handling (docs/04). Called from the CM_AST_CALL case when the
// callee is a bare identifier spelled __builtin_*. Returns true if `expr` was a
// recognized builtin (writing the resulting cm_status into *out); false to fall
// through to ordinary call typing (covers __builtin names cm models as real libc
// functions, e.g. __builtin_strlen, and any unknown __builtin_*).
//
// Two flavors:
//   * fold-in-sema: the node is rewritten in place (to an int/operand) and needs
//     no codegen support (expect/constant_p/types_compatible_p/choose_expr/
//     offsetof reuse).
//   * intrinsic: the call keeps its __builtin_ name and is given a result type;
//     cm_lower.c recognizes the name and emits the operation
//     (clz/ctz/popcount/ffs/bswap*/unreachable/trap/memcpy/memset/...).
// ===========================================================================

// Rewrite `expr` in place into an int-typed integer literal with value `v`.
static void rewrite_to_int(cm_sema *s, cm_ast_node *expr, uint64_t v) {
    expr->kind = CM_AST_INT_LIT;
    expr->kids = nullptr;
    expr->kid_count = 0;
    expr->u.lit = (cm_literal){ 0 };
    expr->u.lit.v.u64 = v;
    expr->type = type_int(s);
}

// Synthesize a function type `ret (params...)` in the type-context arena and set
// it on the callee declref so the call types/lowers as a direct intrinsic call.
static void set_callee_fnty(cm_sema *s, cm_ast_node *expr, cm_type *ret,
                            cm_type **params, uint32_t nparams, bool variadic) {
    cm_type_ctx *tc = cm_sema_types(s);
    cm_param *fp = nullptr;
    if (nparams) {
        fp = cm_arena_alloc(cm_type_ctx_arena(tc), nparams * sizeof *fp,
                            alignof(cm_param));
        for (uint32_t i = 0; i < nparams; i++)
            fp[i] = (cm_param){ .name = CM_STRID_NONE, .type = params[i],
                                .attrs = nullptr };
    }
    cm_type *fnty = cm_type_function(tc, ret, fp, nparams, variadic,
                                     /*unprototyped=*/false);
    expr->kids[0]->type = fnty;
}

// ---------------------------------------------------------------------------
// GCC/Clang atomic builtins: __atomic_* (C11 memory model) and the legacy
// __sync_* (full-barrier) forms. cm models them as named intrinsic calls: sema
// types the operands and assigns the result type derived from the first
// argument's pointee; cm_lower.c recognizes the name and emits real atomic
// machine instructions (x86 lock-prefixed; aarch64 LL/SC or LSE) honoring the
// requested ordering. The name is preserved (not folded) so lowering sees it.
//
// Returns true and writes *out if `expr` named one of these; false otherwise.
static bool sema_try_atomic(cm_sema *s, cm_ast_node *expr, const char *nm,
                            size_t nlen, cm_status *out) {
    uint32_t nargs = expr->kid_count > 0 ? expr->kid_count - 1 : 0;
    bool is_atomic = nlen > 9  && memcmp(nm, "__atomic_", 9) == 0;
    bool is_sync   = nlen > 7  && memcmp(nm, "__sync_", 7) == 0;
    if (!is_atomic && !is_sync) return false;
    const char *b = is_atomic ? nm + 9 : nm + 7;
    size_t blen = is_atomic ? nlen - 9 : nlen - 7;
    #define AEQ(lit) (blen == sizeof(lit) - 1 && memcmp(b, lit, blen) == 0)

    // Standalone full barrier: no pointer operand.
    if (is_sync && AEQ("synchronize")) {
        set_callee_fnty(s, expr, builtin(s, CM_TYPE_VOID), nullptr, 0, false);
        expr->type = builtin(s, CM_TYPE_VOID);
        *out = CM_OK; return true;
    }

    // Type every argument (rvalue, with decay) up front.
    for (uint32_t a = 0; a < nargs; a++) (void)type_child_rvalue(s, expr, a + 1);
    if (nargs < 1) return false;       // every other form takes a pointer first.

    // Derive the accessed object type T from arg0's pointee. Atomics operate on
    // integer/pointer scalars; the value type is the *unqualified* pointee.
    cm_type *p0 = node_canon(s, expr->kids[1]);
    cm_type *vt = (p0 && is_pointer(p0)) ? desugar(s, p0->u.ptr.pointee) : nullptr;
    if (!vt || !(cm_type_is_integer(vt) || vt->kind == CM_TYPE_POINTER ||
                 vt->kind == CM_TYPE_BOOL))
        vt = builtin(s, CM_TYPE_INT);  // best-effort: model as int-width access.

    // Classify and assign the result type; coerce value args to the access type.
    cm_type *rt = vt;            // default: returns the (old/new) value
    bool ret_bool = false, ret_void = false;
    if (AEQ("store") || AEQ("store_n")) ret_void = true;
    else if (is_atomic && (AEQ("compare_exchange") ||
                           AEQ("compare_exchange_n"))) ret_bool = true;
    else if (is_sync && AEQ("bool_compare_and_swap")) ret_bool = true;
    else if (is_sync && AEQ("lock_release")) ret_void = true;
    else if (is_atomic && AEQ("thread_fence")) ret_void = true;
    else if (is_atomic && AEQ("signal_fence")) ret_void = true;
    if (ret_void) rt = builtin(s, CM_TYPE_VOID);
    if (ret_bool) rt = builtin(s, CM_TYPE_BOOL);

    // Coerce a "value" argument (the one carrying the operand value, if any) to
    // the access type so the lowerer sees a width-matched operand. For the *_n
    // and __sync arithmetic/exchange forms the value is arg index 1; ordinary
    // (non-_n) __atomic_{load,store,exchange} pass values by pointer (untouched).
    bool val_is_arg1 =
        (is_sync && (AEQ("fetch_and_add") || AEQ("fetch_and_sub") ||
                     AEQ("fetch_and_or")  || AEQ("fetch_and_and") ||
                     AEQ("fetch_and_xor") || AEQ("fetch_and_nand") ||
                     AEQ("add_and_fetch") || AEQ("sub_and_fetch") ||
                     AEQ("or_and_fetch")  || AEQ("and_and_fetch") ||
                     AEQ("xor_and_fetch") || AEQ("nand_and_fetch") ||
                     AEQ("lock_test_and_set"))) ||
        (is_atomic && (AEQ("store_n") || AEQ("exchange_n") ||
                       AEQ("fetch_add") || AEQ("fetch_sub") ||
                       AEQ("fetch_and") || AEQ("fetch_or")  ||
                       AEQ("fetch_xor") || AEQ("fetch_nand") ||
                       AEQ("add_fetch") || AEQ("sub_fetch") ||
                       AEQ("and_fetch") || AEQ("or_fetch")  ||
                       AEQ("xor_fetch") || AEQ("nand_fetch")));
    if (val_is_arg1 && nargs >= 2 && expr->kids[2]) {
        cm_ast_node *arg = type_child_rvalue(s, expr, 2);
        if (arg) set_kid(expr, 2, convert_to(s, arg, vt));
    }

    // Build a permissive variadic prototype: ptr first, result `rt`. Remaining
    // operands (values, orderings) are accepted positionally by the lowerer.
    cm_type *pp = cm_type_pointer(cm_sema_types(s), vt, 0);
    set_callee_fnty(s, expr, rt, &pp, 1, /*variadic=*/true);
    expr->type = rt;
    #undef AEQ
    *out = CM_OK; return true;
}

static bool sema_try_builtin(cm_sema *s, cm_ast_node *expr, cm_status *out) {
    cm_ast_node *callee = expr->kids[0];
    size_t nlen = 0;
    const char *nm = cm_intern_str(cm_sema_interner(s), callee->u.declref.name,
                                   &nlen);
    // Atomic builtins (__atomic_* / __sync_*) are a distinct family, not spelled
    // __builtin_*; handle them first.
    if (sema_try_atomic(s, expr, nm, nlen, out)) return true;
    if (!nm || nlen < 10 || memcmp(nm, "__builtin_", 10) != 0) return false;
    const char *b = nm + 10;            // the part after __builtin_
    size_t blen = nlen - 10;
    uint32_t nargs = expr->kid_count > 0 ? expr->kid_count - 1 : 0;

    #define BNAME(lit) (blen == sizeof(lit) - 1 && memcmp(b, lit, blen) == 0)

    cm_type_ctx *tc = cm_sema_types(s);

    // --- __builtin_expect(exp, c): value is `exp` (long). Type the args, then
    //     replace the call subtree with its first argument (no runtime cost). ---
    if (BNAME("expect") || BNAME("expect_with_probability")) {
        for (uint32_t a = 0; a < nargs; a++) (void)type_child_rvalue(s, expr, a + 1);
        cm_ast_node *arg0 = nargs >= 1 ? expr->kids[1] : nullptr;
        if (arg0) { *expr = *arg0; }      // become the first argument expression
        else { rewrite_to_int(s, expr, 0); }
        *out = CM_OK; return true;
    }

    // --- __builtin_constant_p(x): conservatively 0 (valid: a non-constant). ---
    if (BNAME("constant_p")) {
        for (uint32_t a = 0; a < nargs; a++) (void)type_child_rvalue(s, expr, a + 1);
        uint64_t v = 0;
        if (nargs >= 1 && expr->kids[1]) {
            cm_const_value cv;
            if (cm_sema_fold(s, expr->kids[1], /*require_int=*/false,
                             /*emit=*/false, &cv) && cv.kind == CM_CV_INT)
                v = 1;
        }
        rewrite_to_int(s, expr, v);
        *out = CM_OK; return true;
    }

    // --- __builtin_types_compatible_p(t1, t2): a constant 0/1. The arguments are
    //     type-names parsed as expressions carrying a type. ---
    if (BNAME("types_compatible_p")) {
        cm_type *t1 = nargs >= 1 && expr->kids[1]
                      ? sema_resolve_type(s, expr->kids[1]->type) : nullptr;
        cm_type *t2 = nargs >= 2 && expr->kids[2]
                      ? sema_resolve_type(s, expr->kids[2]->type) : nullptr;
        bool compat = t1 && t2 &&
            cm_type_compatible(tc, t1, t2, cm_sema_is_c23(s));
        rewrite_to_int(s, expr, compat ? 1u : 0u);
        *out = CM_OK; return true;
    }

    // --- __builtin_choose_expr(c, a, b): a compile-time selection; c is an ICE.
    //     The unchosen arm is not evaluated/typed. ---
    if (BNAME("choose_expr")) {
        bool pick_a = false;
        if (nargs >= 1 && expr->kids[1]) {
            cm_const_value cv;
            if (cm_sema_fold(s, expr->kids[1], /*require_int=*/true,
                             /*emit=*/false, &cv) && cv.kind == CM_CV_INT)
                pick_a = cm_apint_to_u64(cv.i) != 0;
        }
        cm_ast_node *chosen = pick_a ? (nargs >= 2 ? expr->kids[2] : nullptr)
                                     : (nargs >= 3 ? expr->kids[3] : nullptr);
        if (chosen) {
            cm_ast_node *o = chosen;
            (void)type_expr(s, chosen, &o);
            *expr = *o;
        } else {
            rewrite_to_int(s, expr, 0);
        }
        *out = CM_OK; return true;
    }

    // --- __builtin_unreachable() / __builtin_trap(): void; lowered as intrinsic.
    if (BNAME("unreachable") || BNAME("trap")) {
        set_callee_fnty(s, expr, builtin(s, CM_TYPE_VOID), nullptr, 0, false);
        expr->type = builtin(s, CM_TYPE_VOID);
        *out = CM_OK; return true;
    }

    // --- bit builtins: clz/ctz/popcount/ffs (int family) -> int;
    //     bswap16/32/64 -> the matching unsigned width. Lowered as intrinsics. ---
    {
        struct { const char *nm; cm_type_kind argk; cm_type_kind retk; } bt[] = {
            { "clz",   CM_TYPE_UINT,   CM_TYPE_INT },
            { "clzl",  CM_TYPE_ULONG,  CM_TYPE_INT },
            { "clzll", CM_TYPE_ULLONG, CM_TYPE_INT },
            { "ctz",   CM_TYPE_UINT,   CM_TYPE_INT },
            { "ctzl",  CM_TYPE_ULONG,  CM_TYPE_INT },
            { "ctzll", CM_TYPE_ULLONG, CM_TYPE_INT },
            { "popcount",   CM_TYPE_UINT,   CM_TYPE_INT },
            { "popcountl",  CM_TYPE_ULONG,  CM_TYPE_INT },
            { "popcountll", CM_TYPE_ULLONG, CM_TYPE_INT },
            { "ffs",   CM_TYPE_INT,    CM_TYPE_INT },
            { "ffsl",  CM_TYPE_LONG,   CM_TYPE_INT },
            { "ffsll", CM_TYPE_LLONG,  CM_TYPE_INT },
            { "bswap16", CM_TYPE_USHORT, CM_TYPE_USHORT },
            { "bswap32", CM_TYPE_UINT,   CM_TYPE_UINT },
            { "bswap64", CM_TYPE_ULLONG, CM_TYPE_ULLONG },
        };
        for (size_t i = 0; i < sizeof bt / sizeof bt[0]; i++) {
            size_t l = strlen(bt[i].nm);
            if (blen == l && memcmp(b, bt[i].nm, l) == 0) {
                cm_type *at = builtin(s, bt[i].argk);
                cm_type *rt = builtin(s, bt[i].retk);
                for (uint32_t a = 0; a < nargs; a++) {
                    cm_ast_node *arg = type_child_rvalue(s, expr, a + 1);
                    if (arg) set_kid(expr, a + 1, convert_to(s, arg, at));
                }
                cm_type *p1 = at;
                set_callee_fnty(s, expr, rt, &p1, 1, false);
                expr->type = rt;
                *out = CM_OK; return true;
            }
        }
    }

    // --- __builtin_return_address(n)/__builtin_frame_address(n) -> void*. ---
    if (BNAME("return_address") || BNAME("frame_address")) {
        for (uint32_t a = 0; a < nargs; a++) (void)type_child_rvalue(s, expr, a + 1);
        cm_type *vp = cm_type_pointer(tc, builtin(s, CM_TYPE_VOID), 0);
        cm_type *p1 = builtin(s, CM_TYPE_INT);
        set_callee_fnty(s, expr, vp, &p1, 1, false);
        expr->type = vp;
        *out = CM_OK; return true;
    }

    // --- __builtin_alloca(size): a real dynamic stack allocation returning void*.
    if (BNAME("alloca")) {
        cm_ast_node *a0 = nargs >= 1 ? type_child_rvalue(s, expr, 1) : nullptr;
        cm_type *szt = builtin(s, cm_sema_target(s)->size_t_kind);
        if (a0) set_kid(expr, 1, convert_to(s, a0, szt));
        cm_type *vp = cm_type_pointer(tc, builtin(s, CM_TYPE_VOID), 0);
        cm_type *p1 = szt;
        set_callee_fnty(s, expr, vp, &p1, 1, false);
        expr->type = vp;
        *out = CM_OK; return true;        // lowered as CM_OP_ALLOCA (dynamic)
    }

    // --- mem/str builtins: alias to the libc function (the kernel/runtime
    //     provides them). Rename the callee to the bare symbol and synthesize a
    //     prototype so the call types/lowers as an ordinary direct call. This
    //     mirrors how GCC lowers __builtin_memcpy etc. when not folded. ---
    {
        struct { const char *bn; const char *libc; int kind; } memfn[] = {
            // kind: 0 = (void*,const void*,size_t)->void*  [memcpy/memmove]
            //       1 = (void*,int,size_t)->void*          [memset]
            //       2 = (const char*)->size_t              [strlen]
            { "memcpy",  "memcpy",  0 }, { "memmove", "memmove", 0 },
            { "memset",  "memset",  1 }, { "strlen",  "strlen",  2 },
        };
        for (size_t i = 0; i < sizeof memfn / sizeof memfn[0]; i++) {
            size_t l = strlen(memfn[i].bn);
            if (blen != l || memcmp(b, memfn[i].bn, l) != 0) continue;
            cm_type *vp  = cm_type_pointer(tc, builtin(s, CM_TYPE_VOID), 0);
            cm_type *ccp = cm_type_pointer(tc, builtin(s, CM_TYPE_CHAR), 0);
            cm_type *szt = builtin(s, cm_sema_target(s)->size_t_kind);
            // Rename callee to the libc symbol so codegen emits a direct call.
            callee->u.declref.name = cm_intern_cstr(cm_sema_interner(s),
                                                    memfn[i].libc);
            cm_type *params[3]; uint32_t np; cm_type *ret;
            if (memfn[i].kind == 0) {
                params[0] = vp; params[1] = vp; params[2] = szt; np = 3; ret = vp;
            } else if (memfn[i].kind == 1) {
                params[0] = vp; params[1] = builtin(s, CM_TYPE_INT);
                params[2] = szt; np = 3; ret = vp;
            } else {
                params[0] = ccp; np = 1; ret = szt;
            }
            for (uint32_t a = 0; a < nargs && a < np; a++) {
                cm_ast_node *arg = type_child_rvalue(s, expr, a + 1);
                if (arg) set_kid(expr, a + 1, convert_to(s, arg, params[a]));
            }
            for (uint32_t a = np; a < nargs; a++)
                (void)type_child_rvalue(s, expr, a + 1);
            set_callee_fnty(s, expr, ret, params, np, false);
            expr->type = ret;
            *out = CM_OK; return true;
        }
    }

    #undef BNAME
    // Not a builtin we special-case: defer to ordinary call typing (this covers
    // any __builtin the platform headers alias to a libc fn).
    return false;
}

// ===========================================================================
// The recursive expression typer.
// ===========================================================================
static cm_status type_expr(cm_sema *s, cm_ast_node *expr, cm_ast_node **out) {
    if (out) *out = expr;
    if (!expr) return CM_OK;
    if (expr->kind == CM_AST_ERROR) { expr->type = type_int(s); return CM_OK; }

    // Recursion-depth guard: bound the walk so a pathological AST (e.g. a 20000-
    // deep `1+1+...` chain) fails with one clean fatal diagnostic instead of
    // overflowing the C stack. On overflow we type the node as int (a safe
    // best-effort) and stop descending; the latch makes further calls cheap.
    bool was_fatal = cm_sema_expr_fatal(s);
    if (!cm_sema_expr_enter(s)) {
        // Emit the fatal exactly once: only on the latching transition (it was not
        // fatal before this call but is now). Every later unwinding frame that
        // re-enters sees the latch already set and stays quiet.
        if (!was_fatal && cm_sema_expr_fatal(s)) {
            cm_diag_engine *dg = cm_sema_diag(s);
            cm_diag_builder b = cm_diag_engine_begin(
                dg, CM_SEV_FATAL, CM_DIAG_SEMA_EXPR, CM_SEMA_WGROUP_NONE, false,
                expr->range.begin, CM_SV("expression nesting too deep"));
            cm_diag_span_primary(&b, expr->range, CM_SV(""));
            (void)cm_diag_engine_emit(dg, &b);
        }
        expr->type = type_int(s);
        return CM_ERR_LIMIT;
    }
    cm_status grd_st = type_expr_body(s, expr, out);
    cm_sema_expr_leave(s);
    return grd_st;
}

static cm_status type_expr_body(cm_sema *s, cm_ast_node *expr, cm_ast_node **out) {
    if (out) *out = expr;

    switch (expr->kind) {
        // --- literals ---
        case CM_AST_INT_LIT:
            expr->type = int_lit_type(s, &expr->u.lit);
            return CM_OK;
        case CM_AST_FLOAT_LIT: {
            expr->type = float_lit_type(s, &expr->u.lit);
            // Decimal-FP: typecheck OK but evaluation is deferred (docs/13 §04-OQ2).
            cm_type_kind k = expr->type->kind;
            if (k == CM_TYPE_DECIMAL32 || k == CM_TYPE_DECIMAL64 ||
                k == CM_TYPE_DECIMAL128) {
                cm_diag_engine *dg = cm_sema_diag(s);
                cm_diag_builder b = cm_diag_engine_begin(
                    dg, CM_SEV_NOTE, CM_DIAG_SEMA_EXPR, CM_SEMA_WGROUP_NONE,
                    false, expr->range.begin,
                    CM_SV("decimal floating-point evaluation is deferred"));
                (void)cm_diag_engine_emit(dg, &b);
            }
            return CM_OK;
        }
        case CM_AST_CHAR_LIT:
            expr->type = char_lit_type(s, &expr->u.lit);
            return CM_OK;
        case CM_AST_STRING_LIT:
            expr->type = string_lit_type(s, &expr->u.lit);
            return CM_OK;
        case CM_AST_BOOL_LIT:
            expr->type = type_bool(s);
            return CM_OK;
        case CM_AST_NULLPTR:
            expr->type = builtin(s, CM_TYPE_NULLPTR_T);
            return CM_OK;

        // --- identifier reference ---
        case CM_AST_DECLREF: {
            uint32_t depth;
            cm_sema_sym *sym = cm_sema_lookup(s, CM_NS_ORDINARY,
                                              expr->u.declref.name, &depth);
            if (!sym || !sym->type) {
                // Undeclared identifier (docs/04 §8.2). gcc/clang wording.
                size_t nlen = 0;
                const char *nm = cm_intern_str(cm_sema_interner(s),
                                               expr->u.declref.name, &nlen);
                // __builtin_strlen(s): the only call-style GNU builtin cm itself
                // uses. Model it as an external `strlen` of type size_t(const
                // char *): rename the reference and synthesize the function type
                // so the call types/lowers as an ordinary libc call, with no
                // dedicated builtin path needed downstream.
                if (nlen == 16 && memcmp(nm, "__builtin_strlen", 16) == 0) {
                    cm_type_ctx *tc = cm_sema_types(s);
                    cm_type *pchar = cm_type_pointer(tc,
                        builtin(s, CM_TYPE_CHAR), 0);
                    cm_type *rt = builtin(s, cm_sema_target(s)->size_t_kind);
                    // cm_type_function stores the param array by pointer (does
                    // not copy), so it must outlive this call: allocate it in the
                    // type-context arena, not on the stack.
                    cm_param *fp = cm_arena_alloc(cm_type_ctx_arena(tc),
                        sizeof *fp, alignof(cm_param));
                    *fp = (cm_param){ .name = CM_STRID_NONE, .type = pchar,
                                      .attrs = nullptr };
                    cm_type *fnty = cm_type_function(tc, rt, fp, 1,
                                                     /*variadic=*/false,
                                                     /*unprototyped=*/false);
                    expr->u.declref.name = cm_intern_cstr(cm_sema_interner(s),
                                                          "strlen");
                    expr->type = fnty;
                    return CM_OK;
                }
                cm_diag_engine *dg = cm_sema_diag(s);
                cm_diag_builder b = cm_diag_engine_begin(
                    dg, CM_SEV_ERROR, CM_DIAG_SEMA_EXPR, CM_SEMA_WGROUP_NONE,
                    false, expr->range.begin,
                    CM_SV("use of undeclared identifier"));
                cm_diag_span_primary(&b, expr->range, CM_SV(""));
                cm_diag_arg_tok(&b, (cm_strview){ .ptr = nm, .len = nlen });
                (void)cm_diag_engine_emit(dg, &b);
                expr->type = type_int(s);
                return CM_OK;
            }
            // An enum constant (and an integer constexpr object) is a compile-
            // time integer with no storage. Rewrite the reference to an integer
            // literal carrying the folded value so every downstream consumer —
            // constant folding, codegen, static initializers — treats it as the
            // constant it is rather than an undefined object/symbol reference.
            if (sym->has_value && !sym->value_is_float && !sym->is_typedef &&
                sym->linkage == CM_LINK_NONE && sym->type &&
                cm_type_is_integer(cm_type_canonical(cm_sema_types(s), sym->type))) {
                cm_type *ct = sym->type;
                expr->kind = CM_AST_INT_LIT;
                expr->u.lit = (cm_literal){ 0 };
                expr->u.lit.v.u64 = cm_apint_to_u64(sym->ival);
                expr->type = ct;
                return CM_OK;
            }
            expr->type = sym->type;
            return CM_OK;
        }

        // --- compound / grouping operators ---
        case CM_AST_BINARY:
            return type_binary(s, expr);
        case CM_AST_UNARY:
            return type_unary(s, expr);

        case CM_AST_ASSIGN: {
            cm_ast_node *lhs = type_child(s, expr, 0);       // lvalue (no decay)
            cm_ast_node *rhs = type_child_rvalue(s, expr, 1);
            cm_type *lt = lhs ? node_canon(s, lhs) : nullptr;
            cm_type *rt = rhs ? node_canon(s, rhs) : nullptr;
            if (lt && (lt->quals & CM_QUAL_CONST))
                sema_err(s, expr->range,
                         CM_SV("assignment to a 'const'-qualified type"));
            // Pointer arithmetic compound assignment: `p += n` / `p -= n` where
            // p is an object pointer and n is an integer (C23 6.5.16.2). The
            // result keeps p's type; n is not converted to the pointer type.
            bool ptr_arith_compound =
                (expr->u.binop.op == CM_TOK_PLUSEQ ||
                 expr->u.binop.op == CM_TOK_MINUSEQ) &&
                lt && rt && is_pointer(lt) && cm_type_is_integer(rt);
            if (lt && rt && !ptr_arith_compound) {
                bool ok = false;
                if (cm_type_is_arithmetic(lt) && cm_type_is_arithmetic(rt)) ok = true;
                else if (is_pointer(lt) && (is_pointer(rt) ||
                         is_null_pointer_constant(s, rhs) || is_nullptr_t(rt))) ok = true;
                else if (is_record(lt) && is_record(rt) &&
                         records_assignment_compatible(s, lt, rt)) ok = true;
                else if (cm_type_same(cm_sema_types(s), lt, rt)) ok = true;
                if (!ok) {
                    sema_err_type(s, expr->range,
                                  CM_SV("assigning to incompatible type"), lt);
                } else if (is_pointer(lt) && is_pointer(rt) &&
                           !is_void_ptr(s, lt) && !is_void_ptr(s, rt) &&
                           !cm_type_compatible(cm_sema_types(s),
                                               lt->u.ptr.pointee,
                                               rt->u.ptr.pointee,
                                               cm_sema_is_c23(s))) {
                    // gcc parity: a between-object-pointers type mismatch is a
                    // constraint violation diagnosed as a warning by default
                    // (-Wincompatible-pointer-types), not a hard error.
                    sema_warn(s, expr->range,
                              CM_SV("assignment from incompatible pointer type"));
                }
            }
            // The result of assignment is the (unqualified) lhs type, rvalue.
            // Insert the conversion of rhs -> lhs for the simple '=' case.
            if (expr->u.binop.op == CM_TOK_EQ && lt && rhs &&
                !cm_type_same(cm_sema_types(s), lt, node_canon(s, rhs)))
                set_kid(expr, 1, convert_to(s, rhs, lhs->type));
            expr->type = lhs ? lhs->type : type_int(s);
            return CM_OK;
        }

        case CM_AST_COMMA: {
            (void)type_child(s, expr, 0);   // discarded (but still typed)
            cm_ast_node *r = type_child_rvalue(s, expr, 1);
            expr->type = r ? r->type : type_int(s);
            return CM_OK;
        }

        case CM_AST_COND: {
            // a ? b : c   (or GNU a ?: c with 2 kids)
            cm_ast_node *cond = type_child_rvalue(s, expr, 0);
            cm_type *ct = cond ? node_canon(s, cond) : nullptr;
            if (ct && !cm_type_is_scalar(ct))
                sema_err(s, cond->range,
                         CM_SV("condition is not a scalar type"));
            cm_ast_node *thn = (expr->kid_count == 3)
                               ? type_child_rvalue(s, expr, 1) : cond;
            cm_ast_node *els = type_child_rvalue(s, expr,
                                                 expr->kid_count == 3 ? 2u : 1u);
            cm_type *tt = thn ? node_canon(s, thn) : nullptr;
            cm_type *et = els ? node_canon(s, els) : nullptr;
            if (tt && et && cm_type_is_arithmetic(tt) && cm_type_is_arithmetic(et)) {
                cm_type *common = cm_type_uac(cm_sema_types(s), cm_sema_target(s),
                                              tt, et);
                if (common) {
                    if (expr->kid_count == 3)
                        set_kid(expr, 1, convert_to(s, thn, common));
                    set_kid(expr, expr->kid_count == 3 ? 2u : 1u,
                            convert_to(s, els, common));
                    expr->type = common;
                    return CM_OK;
                }
            }
            if (tt && et && is_void(tt) && is_void(et)) {
                expr->type = builtin(s, CM_TYPE_VOID); return CM_OK;
            }
            if (tt && et && is_pointer(tt) && is_pointer(et)) {
                cm_type *comp = cm_type_composite(cm_sema_types(s),
                                                  tt, et, cm_sema_is_c23(s));
                expr->type = comp ? comp : tt;
                return CM_OK;
            }
            if (tt && is_pointer(tt) && et &&
                (is_null_pointer_constant(s, els) || is_nullptr_t(et))) {
                expr->type = tt; return CM_OK;
            }
            if (et && is_pointer(et) && tt &&
                (is_null_pointer_constant(s, thn) || is_nullptr_t(tt))) {
                expr->type = et; return CM_OK;
            }
            if (tt && et && cm_type_same(cm_sema_types(s), tt, et)) {
                expr->type = tt; return CM_OK;
            }
            if (tt || et)
                sema_err(s, expr->range,
                         CM_SV("incompatible operand types in conditional"));
            expr->type = tt ? tt : (et ? et : type_int(s));
            return CM_OK;
        }

        // --- postfix / access ---
        case CM_AST_ARRAY_SUB: {
            cm_ast_node *base = type_child_rvalue(s, expr, 0);
            cm_ast_node *idx  = type_child_rvalue(s, expr, 1);
            cm_type *bt = base ? node_canon(s, base) : nullptr;
            cm_type *it = idx ? node_canon(s, idx) : nullptr;
            // One operand pointer, the other integer (commutative).
            if (is_pointer(bt) && it && cm_type_is_integer(it)) {
                expr->type = bt->u.ptr.pointee;
            } else if (is_pointer(it) && bt && cm_type_is_integer(bt)) {
                expr->type = it->u.ptr.pointee;
            } else {
                if (bt || it)
                    sema_err(s, expr->range,
                             CM_SV("subscripted value is not an array or pointer"));
                expr->type = type_int(s);
            }
            return CM_OK;
        }

        case CM_AST_MEMBER: {
            bool arrow = expr->u.member.arrow;
            // For '->' the base decays/rvalues to a pointer; for '.' keep lvalue.
            cm_ast_node *base = arrow ? type_child_rvalue(s, expr, 0)
                                      : type_child(s, expr, 0);
            cm_type *bt = base ? node_canon(s, base) : nullptr;
            cm_type *rec = nullptr;
            if (arrow) {
                if (is_pointer(bt)) rec = desugar(s, bt->u.ptr.pointee);
                else if (bt) sema_err(s, expr->range,
                            CM_SV("'->' base operand is not a pointer"));
            } else {
                if (is_record(bt)) rec = bt;
                else if (bt) sema_err(s, expr->range,
                            CM_SV("'.' base operand is not a struct or union"));
            }
            cm_member *mem = nullptr;
            cm_type *mt = rec ? find_member_full(s, rec, expr->u.member.member,
                                                 &mem) : nullptr;
            // C integer promotion for a bit-field rvalue (C23 6.3.1.1): a
            // bit-field whose value range fits in `int` promotes to `int`
            // (signed), else to `unsigned int` if it fits, else keeps its
            // declared type. `int` is 32 bits here. This makes `unsigned u:7`
            // read back as a SIGNED int — the classic bitfld-1/bf-sign-2 case.
            if (mt && mem && mem->bit_width > 0) {
                uint32_t intw = cm_target_size_of(cm_sema_target(s),
                                                  CM_TYPE_INT) * 8u;
                cm_type *dmt = desugar(s, mt);
                bool dsigned = dmt && cm_type_is_integer(dmt) &&
                               cm_type_int_is_signed(cm_sema_types(s),
                                                     cm_sema_target(s), dmt);
                if (mem->bit_width < intw ||
                    (mem->bit_width == intw && dsigned))
                    mt = type_int(s);   // fits in (signed) int
                // width == intw && unsigned, or width > intw: keep declared type.
            }
            if (rec && !mt) {
                size_t nlen = 0;
                const char *nm = cm_intern_str(cm_sema_interner(s),
                                               expr->u.member.member, &nlen);
                cm_diag_engine *dg = cm_sema_diag(s);
                cm_diag_builder b = cm_diag_engine_begin(
                    dg, CM_SEV_ERROR, CM_DIAG_SEMA_EXPR, CM_SEMA_WGROUP_NONE,
                    false, expr->range.begin, CM_SV("no member named"));
                cm_diag_span_primary(&b, expr->range, CM_SV(""));
                cm_diag_arg_tok(&b, (cm_strview){ .ptr = nm, .len = nlen });
                (void)cm_diag_engine_emit(dg, &b);
            }
            expr->type = mt ? mt : type_int(s);
            return CM_OK;
        }

        case CM_AST_CALL: {
            // GNU __builtin_* intercept: if the callee is a bare identifier named
            // __builtin_..., try to handle it as a compiler builtin (which may
            // rewrite `expr` in place, fold it, or set a function type so it
            // lowers as an intrinsic). Done BEFORE typing the callee so an
            // unresolved __builtin name does not diagnose "undeclared identifier".
            if (expr->kid_count > 0 && expr->kids[0] &&
                expr->kids[0]->kind == CM_AST_DECLREF) {
                cm_status bst;
                if (sema_try_builtin(s, expr, &bst)) return bst;
            }
            // Implicit function declaration (C89/K&R, <= gnu17): a call to an
            // undeclared bare identifier implicitly declares `extern int id();`
            // (an unprototyped function returning int). Warn under -Wall; error
            // under C23 (where the rule was removed). This is pervasive in old
            // kernel/Unix sources that omit prototypes.
            if (expr->kid_count > 0 && expr->kids[0] &&
                expr->kids[0]->kind == CM_AST_DECLREF) {
                cm_strid cn = expr->kids[0]->u.declref.name;
                uint32_t cdepth;
                cm_sema_sym *csym = cm_sema_lookup(s, CM_NS_ORDINARY, cn, &cdepth);
                const cm_langopts *clo = cm_sema_langopts(s);
                if ((!csym || !csym->type) && clo && clo->std <= CM_STD_C17) {
                    cm_type_ctx *tc = cm_sema_types(s);
                    cm_type *rt = builtin(s, CM_TYPE_INT);
                    cm_type *fnty = cm_type_function(tc, rt, nullptr, 0,
                                                     /*variadic=*/false,
                                                     /*unprototyped=*/true);
                    // Declare it in the current scope with external linkage
                    // (implicit declarations name an extern function; the linker
                    // resolves it, per C89 6.3.2.2 / GNU practice).
                    cm_sema_sym *isym = cm_sema_declare(s, CM_NS_ORDINARY,
                                                        cn, expr->kids[0]);
                    if (isym) {
                        isym->type = fnty;
                        isym->linkage = CM_LINK_EXTERNAL;
                        isym->duration = CM_SD_STATIC;
                    }
                    size_t nlen = 0;
                    const char *nm = cm_intern_str(cm_sema_interner(s), cn, &nlen);
                    cm_diag_engine *dg = cm_sema_diag(s);
                    cm_diag_builder b = cm_diag_engine_begin(
                        dg, CM_SEV_WARNING, CM_DIAG_SEMA_EXPR,
                        CM_WG_IMPLICIT_FUNCTION, false, expr->kids[0]->range.begin,
                        CM_SV("implicit declaration of function"));
                    cm_diag_span_primary(&b, expr->kids[0]->range, CM_SV(""));
                    cm_diag_arg_tok(&b, (cm_strview){ .ptr = nm, .len = nlen });
                    (void)cm_diag_engine_emit(dg, &b);
                    expr->kids[0]->type = fnty;
                }
            }
            // kid[0] is the callee; remaining kids are arguments.
            cm_ast_node *callee = type_child_rvalue(s, expr, 0);
            cm_type *ct = callee ? node_canon(s, callee) : nullptr;
            cm_type *fn = nullptr;
            if (is_pointer(ct)) {
                cm_type *pt = desugar(s, ct->u.ptr.pointee);
                if (is_function(pt)) fn = pt;
            } else if (is_function(ct)) {
                fn = ct;
            }
            if (!fn && ct)
                sema_err(s, expr->range,
                         CM_SV("called object is not a function or function pointer"));
            // Type every argument (with decay). Match against prototype where one
            // exists; default-argument-promote varargs / unprototyped extras.
            uint32_t nargs = expr->kid_count > 0 ? expr->kid_count - 1 : 0;
            uint32_t nparams = fn && !fn->u.func.unprototyped
                               ? fn->u.func.param_count : 0;
            bool proto = fn && !fn->u.func.unprototyped;
            bool variadic = fn && fn->u.func.variadic;
            for (uint32_t a = 0; a < nargs; ++a) {
                cm_ast_node *arg = type_child_rvalue(s, expr, a + 1);
                cm_type *at = arg ? node_canon(s, arg) : nullptr;
                if (proto && a < nparams) {
                    cm_type *pt = cm_type_canonical(cm_sema_types(s),
                                                    fn->u.func.params[a].type);
                    // A parameter declared as array `T[N]` or function `F` is
                    // adjusted to `T*` / `F*` (C23 6.7.6.3p7-8). Decay here so a
                    // pointer argument matches a not-yet-adjusted array/function
                    // parameter type.
                    if (pt && pt->kind == CM_TYPE_ARRAY)
                        pt = cm_type_pointer(cm_sema_types(s), pt->u.array.elem, 0);
                    else if (pt && pt->kind == CM_TYPE_FUNCTION)
                        pt = cm_type_pointer(cm_sema_types(s), pt, 0);
                    if (at && pt &&
                        !cm_type_same(cm_sema_types(s), at, pt)) {
                        bool convertible =
                            (cm_type_is_arithmetic(at) && cm_type_is_arithmetic(pt)) ||
                            (is_pointer(pt) && (is_pointer(at) ||
                             is_null_pointer_constant(s, arg) || is_nullptr_t(at))) ||
                            // by-value struct/union argument, qualifier-insensitive
                            (is_record(pt) && is_record(at) &&
                             records_assignment_compatible(s, pt, at));
                        if (convertible)
                            set_kid(expr, a + 1, convert_to(s, arg, pt));
                        else
                            sema_err_type(s, arg->range,
                                CM_SV("incompatible type passing argument"), pt);
                    }
                } else if (at && cm_type_is_arithmetic(at) &&
                           (!proto || variadic)) {
                    // default argument promotions for varargs / unprototyped.
                    cm_type *pr = cm_type_promote(cm_sema_types(s),
                                                  cm_sema_target(s), at);
                    if (cm_type_is_floating(at) && at->kind == CM_TYPE_FLOAT)
                        pr = builtin(s, CM_TYPE_DOUBLE);
                    if (pr != at) set_kid(expr, a + 1, convert_to(s, arg, pr));
                }
            }
            if (proto && !variadic && nargs != nparams)
                sema_err(s, expr->range,
                         nargs < nparams
                         ? CM_SV("too few arguments to function call")
                         : CM_SV("too many arguments to function call"));
            expr->type = fn ? fn->u.func.ret : type_int(s);
            return CM_OK;
        }

        case CM_AST_CAST: {
            // kid[0] = TYPE_EXPR(target), kid[1] = operand.
            cm_ast_node *operand = type_child_rvalue(s, expr, 1);
            cm_type *target = expr->kid_count > 0 && expr->kids[0]
                              ? sema_resolve_type(s, expr->kids[0]->type) : nullptr;
            cm_type *ot = operand ? node_canon(s, operand) : nullptr;
            cm_type *tt = target ? desugar(s, target) : nullptr;
            if (tt && !is_void(tt) && !cm_type_is_scalar(tt))
                sema_err(s, expr->range,
                         CM_SV("cast to a non-scalar type"));
            if (ot && tt && !is_void(tt) && !cm_type_is_scalar(ot))
                sema_err(s, expr->range,
                         CM_SV("operand of cast is not a scalar type"));
            expr->type = target ? target : type_int(s);
            return CM_OK;
        }

        case CM_AST_SIZEOF:
        case CM_AST_ALIGNOF: {
            // operand is a TYPE_EXPR (type) or an expression.
            cm_ast_node *op = expr->kid_count > 0 ? expr->kids[0] : nullptr;
            if (op && op->kind != CM_AST_TYPE_EXPR) {
                cm_ast_node *o = op;
                (void)type_expr(s, op, &o);
                // sizeof of an expr does NOT decay arrays/functions; but we still
                // store back the typed (un-wrapped) node.
                set_kid(expr, 0, o);
                cm_type *ot = o ? desugar(s, o->type) : nullptr;
                if (expr->kind == CM_AST_SIZEOF && is_function(ot))
                    sema_err(s, expr->range,
                             CM_SV("invalid application of 'sizeof' to a function type"));
            } else if (op) {
                cm_type *ot = desugar(s, sema_resolve_type(s, op->type));
                if (expr->kind == CM_AST_SIZEOF && (is_function(ot) || is_void(ot)))
                    sema_err(s, expr->range,
                             CM_SV("invalid application of 'sizeof' to this type"));
            }
            // result is size_t.
            expr->type = builtin(s, cm_sema_target(s)->size_t_kind);
            return CM_OK;
        }

        case CM_AST_OFFSETOF: {
            // kid 0 is a member-designator chain (MEMBER/ARRAY_SUB) rooted at a
            // TYPE_EXPR. Compute the constant byte offset and rewrite to an
            // unsigned size_t literal (a constant; no codegen needed).
            uint64_t off = 0;
            cm_type *cur = nullptr;
            cm_ast_node *chain = expr->kid_count > 0 ? expr->kids[0] : nullptr;
            if (!chain || !offsetof_walk(s, chain, &off, &cur)) {
                sema_err(s, expr->range,
                         CM_SV("invalid __builtin_offsetof designator"));
                rewrite_to_int(s, expr, 0);
                expr->type = builtin(s, cm_sema_target(s)->size_t_kind);
                return CM_OK;
            }
            cm_type_kind szk = cm_sema_target(s)->size_t_kind;
            rewrite_to_int(s, expr, off);
            expr->type = builtin(s, szk);
            expr->u.lit.v.u64 = off;
            return CM_OK;
        }

        case CM_AST_COMPOUND_LIT: {
            // kid[0] = TYPE_EXPR(type), kid[1] = init-list. Type the init; the
            // value's type is the named type (an lvalue).
            cm_type *ty = expr->kid_count > 0 && expr->kids[0]
                          ? sema_resolve_type(s, expr->kids[0]->type) : nullptr;
            if (expr->kid_count > 1 && ty)
                (void)sema_check_initializer(s, ty, expr->kids[1]);
            expr->type = ty ? ty : type_int(s);
            return CM_OK;
        }

        case CM_AST_GENERIC: {
            // kid[0] = controlling expr; remaining kids = GENERIC_ASSOC.
            cm_ast_node *ctrl = type_child_rvalue(s, expr, 0);
            cm_type *ctype = ctrl ? node_canon(s, ctrl) : nullptr;
            cm_ast_node *chosen = nullptr;
            cm_ast_node *deflt = nullptr;
            uint32_t matches = 0;
            for (uint32_t i = 1; i < expr->kid_count; ++i) {
                cm_ast_node *assoc = expr->kids[i];
                if (!assoc) continue;
                if (assoc->kid_count == 1) {       // default : expr
                    deflt = assoc->kids[0];
                } else if (assoc->kid_count == 2) { // T : expr
                    cm_type *at = assoc->kids[0]
                        ? sema_resolve_type(s, assoc->kids[0]->type) : nullptr;
                    if (at && ctype &&
                        cm_type_compatible(cm_sema_types(s), at, ctype,
                                           cm_sema_is_c23(s))) {
                        chosen = assoc->kids[1];
                        matches++;
                    }
                }
            }
            cm_ast_node *result = chosen ? chosen : deflt;
            if (matches > 1)
                sema_err(s, expr->range,
                         CM_SV("controlling expression matches multiple associations"));
            if (!result) {
                sema_err(s, expr->range,
                         CM_SV("controlling expression type not compatible with any association"));
                expr->type = type_int(s);
                return CM_OK;
            }
            cm_ast_node *r = result;
            (void)type_expr(s, result, &r);
            expr->type = r && r->type ? r->type : type_int(s);
            return CM_OK;
        }

        case CM_AST_VA_ARG: {
            // kid[0] = ap expression; kid[1] = TYPE_EXPR(type). Value is the type.
            (void)type_child_rvalue(s, expr, 0);
            cm_type *ty = expr->kid_count > 1 && expr->kids[1]
                          ? sema_resolve_type(s, expr->kids[1]->type) : nullptr;
            expr->type = ty ? ty : type_int(s);
            return CM_OK;
        }

        case CM_AST_STMT_EXPR: {
            // GNU ({ ... }): value/type is that of the last statement. The stmt
            // checker owns the body; here we just route it and leave type pending
            // -> int if unknown. We do not re-walk to avoid double-checking; the
            // driver/stmt area types the body.
            cm_ast_node *body = expr->kid_count > 0 ? expr->kids[0] : nullptr;
            (void)sema_check_stmt(s, body);
            // The value/type of ({ ... }) is that of the last block-item if it is
            // an expression-statement; otherwise the construct has type void.
            if (body && body->kind == CM_AST_COMPOUND && body->kid_count > 0) {
                cm_ast_node *last = body->kids[body->kid_count - 1];
                if (last && last->kind == CM_AST_EXPR_STMT &&
                    last->kid_count > 0 && last->kids[0] && last->kids[0]->type)
                    expr->type = last->kids[0]->type;
            }
            if (!expr->type) expr->type = builtin(s, CM_TYPE_VOID);
            return CM_OK;
        }

        case CM_AST_TYPE_EXPR:
            // Bare type carrier; already carries its type. No value.
            if (!expr->type) expr->type = builtin(s, CM_TYPE_VOID);
            return CM_OK;

        case CM_AST_LABEL_ADDR:
            // &&label (GNU computed goto): type is void*.
            expr->type = cm_type_pointer(cm_sema_types(s),
                                         builtin(s, CM_TYPE_VOID), 0);
            return CM_OK;

        case CM_AST_IMPLICIT_CONV:
            // Already a sema-synthesized conversion; its type is set. Ensure the
            // wrapped child is typed.
            if (expr->kid_count == 1) {
                cm_ast_node *c = expr->kids[0];
                (void)type_expr(s, c, &c);
                set_kid(expr, 0, c);
            }
            return CM_OK;

        default:
            // Unknown / non-expression node: type its kids generically so no
            // subtree is stranded, and give it a benign void type.
            for (uint32_t i = 0; i < expr->kid_count; ++i) {
                cm_ast_node *c = expr->kids[i];
                if (c) { cm_ast_node *o = c; (void)type_expr(s, c, &o);
                         set_kid(expr, i, o); }
            }
            if (!expr->type) expr->type = builtin(s, CM_TYPE_VOID);
            return CM_OK;
    }
}

// The public hook (docs/04 §8.10). Types `expr`, returning the possibly-wrapped
// node via *out_node so callers splice the conversion in.
cm_status sema_type_expr(cm_sema *s, cm_ast_node *expr, cm_ast_node **out_node) {
    if (!s) return CM_ERR_INVALID_ARG;
    cm_ast_node *out = expr;
    cm_status st = type_expr(s, expr, &out);
    if (out_node) *out_node = out;
    return st;
}
