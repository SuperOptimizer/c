// cm_sema_const.c — Area D: the constant-expression evaluator (docs/04 §8.5),
// C23 constexpr support (§8.6 evaluation), and the shared fold core the
// initializer checker reuses (§8.7).
//
// Implements the sema_eval_iconst / sema_eval_const hooks plus cm_sema_fold().
// The evaluator is a recursive AST walk producing a tagged cm_const_value: an
// integer (cm_apint, width/sign-tracked), an arithmetic float (cm_apfloat), or
// an address constant (base designator + byte offset). Integer-constant-
// expression contexts (case/array-size/_Alignas/static_assert/_BitInt-width/enum)
// demand CM_CV_INT and treat overflow / divide-by-zero as a hard error; other
// contexts surface non-constant by returning false without an error so the caller
// can decide (a runtime initializer is fine outside static storage).
//
// DETERMINISM (docs/13 §00-OQ4): all integer math is cm_apint; all float math is
// cm_apfloat; no host long double / strtod / printf reaches any value or
// diagnostic. Diagnostics route through the M0 engine; every one carries a range.
#include "cm_sema_const.h"

#include "cm_panic.h"

#include <string.h>

// ---------------------------------------------------------------------------
// Diagnostic ids for this area (docs/03 §4 stable enum ids). Area-local range so
// it cannot collide with the parser's 4500 band; sema owns 5000+.
// ---------------------------------------------------------------------------
enum {
    CM_DIAG_SEMA_NOT_ICE       = 5000, // not an integer constant expression
    CM_DIAG_SEMA_NOT_CONST     = 5001, // not a constant expression
    CM_DIAG_SEMA_ICE_OVERFLOW  = 5002, // overflow in constant expression
    CM_DIAG_SEMA_DIV_ZERO      = 5003, // division by zero in constant expression
    CM_DIAG_SEMA_SHIFT_RANGE   = 5004, // shift count out of range
    CM_DIAG_SEMA_NEG_SIZE      = 5005, // negative / zero array size etc.
};
enum { CM_SEMA_WGROUP_NONE = 0 };

// ---------------------------------------------------------------------------
// Diagnostic helper.
// ---------------------------------------------------------------------------
static void cdiag(cm_sema *s, cm_ast_node *at, uint32_t id, const char *msg) {
    cm_diag_engine *dg = cm_sema_diag(s);
    cm_range r = at ? at->range : (cm_range){ 0 };
    cm_strview m = { .ptr = msg, .len = msg ? strlen(msg) : 0 };
    cm_diag_builder b = cm_diag_engine_begin(dg, CM_SEV_ERROR, id,
                                             CM_SEMA_WGROUP_NONE, false,
                                             r.begin, m);
    cm_diag_span_primary(&b, r, CM_SV(""));
    (void)cm_diag_engine_emit(dg, &b);
}

// ---------------------------------------------------------------------------
// Target representation helpers.
// ---------------------------------------------------------------------------
bool cm_sema_int_repr(cm_sema *s, cm_type *t, uint16_t *width_out,
                      bool *signed_out) {
    cm_type_ctx *tc = cm_sema_types(s);
    const cm_target_layout *tl = cm_sema_target(s);
    cm_type *d = cm_type_desugar(tc, t);
    if (!d) return false;
    if (!cm_type_is_integer(d) && d->kind != CM_TYPE_BOOL && d->kind != CM_TYPE_ENUM)
        return false;
    bool is_signed = cm_type_int_is_signed(tc, tl, d);
    uint16_t width;
    if (d->kind == CM_TYPE_BITINT) {
        width = (uint16_t)d->u.bitint.width;
    } else if (d->kind == CM_TYPE_ENUM) {
        // Enum evaluates at its underlying integer type (int when unfixed).
        cm_type *u = d->u.enum_.underlying;
        cm_type_kind uk = u ? cm_type_desugar(tc, u)->kind : CM_TYPE_INT;
        width = (uint16_t)(cm_target_size_of(tl, uk) * 8u);
    } else {
        width = (uint16_t)(cm_target_size_of(tl, d->kind) * 8u);
    }
    if (width == 0) width = 32;
    if (width_out) *width_out = width;
    if (signed_out) *signed_out = is_signed;
    return true;
}

cm_apfloat_format cm_sema_float_format(cm_sema *s, cm_type *t) {
    cm_type_ctx *tc = cm_sema_types(s);
    const cm_target_layout *tl = cm_sema_target(s);
    cm_type *d = cm_type_desugar(tc, t);
    switch (d ? d->kind : CM_TYPE_DOUBLE) {
        case CM_TYPE_FLOAT:  return CM_APFLOAT_BINARY32;
        case CM_TYPE_DOUBLE: return CM_APFLOAT_BINARY64;
        case CM_TYPE_LDOUBLE:
            // x86-64: x87 80-bit; arm64: IEEE binary128 (docs/04 §7.9).
            return tl->id == CM_TARGET_X86_64_LINUX ? CM_APFLOAT_X87_F80
                                                    : CM_APFLOAT_BINARY128;
        default:             return CM_APFLOAT_BINARY64;
    }
}

// ---------------------------------------------------------------------------
// Small value constructors.
// ---------------------------------------------------------------------------
static cm_const_value cv_int(cm_apint v) {
    return (cm_const_value){ .kind = CM_CV_INT, .i = v };
}
static cm_const_value cv_float(cm_apfloat v) {
    return (cm_const_value){ .kind = CM_CV_FLOAT, .f = v };
}

// True if `cv` is a numeric zero (for ?: / && / || / cast-to-bool).
static bool cv_is_zero(const cm_const_value *cv) {
    if (cv->kind == CM_CV_INT)   return cm_apint_is_zero(cv->i);
    if (cv->kind == CM_CV_FLOAT) return cm_apfloat_is_zero(cv->f);
    return false; // an address constant is never a null constant here
}

// ---------------------------------------------------------------------------
// Literal typing: derive the (width, signedness) of an integer literal from its
// suffix/base flags, matching the C rules for the smallest type in the candidate
// list that holds the value (docs/04 §5.3). We do not need the exact named type
// for folding — only width+signedness for the apint datum.
// ---------------------------------------------------------------------------
static bool int_lit_repr(cm_sema *s, const cm_literal *lit, uint64_t value,
                         uint16_t *width_out, bool *signed_out) {
    const cm_target_layout *tl = cm_sema_target(s);
    bool is_u   = (lit->flags & CM_LITF_U)  != 0;
    bool is_l   = (lit->flags & CM_LITF_L)  != 0;
    bool is_ll  = (lit->flags & CM_LITF_LL) != 0;
    bool is_wb  = (lit->flags & CM_LITF_WB) != 0;
    bool decimal = (lit->flags & (CM_LITF_HEX | CM_LITF_OCTAL | CM_LITF_BINARY)) == 0;

    if (is_wb) {
        // _BitInt literal: minimal width hint from the lexer; +1 sign bit if signed.
        uint16_t w = (uint16_t)(lit->bitint_width ? lit->bitint_width : 1);
        *width_out = is_u ? w : (uint16_t)(w + 1u);
        *signed_out = !is_u;
        return true;
    }

    uint16_t int_w  = (uint16_t)(cm_target_size_of(tl, CM_TYPE_INT)  * 8u);
    uint16_t long_w = (uint16_t)(cm_target_size_of(tl, CM_TYPE_LONG) * 8u);
    uint16_t ll_w   = (uint16_t)(cm_target_size_of(tl, CM_TYPE_LLONG)* 8u);

    // Candidate rank floor from suffix.
    uint16_t floor_w = int_w;
    if (is_ll) floor_w = ll_w;
    else if (is_l) floor_w = long_w;

    // Walk the candidate list (smallest first) and pick the first that fits.
    // For decimal without 'u', candidates are signed-only (then unsigned in C99+
    // only if it doesn't fit signed at max rank — handled by the final fallback).
    uint16_t cand[3] = { int_w, long_w, ll_w };
    for (uint32_t ci = 0; ci < 3; ++ci) {
        uint16_t w = cand[ci];
        if (w < floor_w) continue;
        // try signed (unless 'u')
        if (!is_u) {
            bool ovf = false;
            cm_apint t = cm_apint_from_u64(value, w, true);
            (void)cm_apint_cast(t, w, true, &ovf);
            // signed fits if the top bit is clear at width w.
            if (!cm_apint_is_negative(cm_apint_from_u64(value, w, true)) &&
                cm_apint_fits_i64(cm_apint_from_u64(value, w, false)) &&
                (value >> (w - 1)) == 0) {
                *width_out = w; *signed_out = true; return true;
            }
            (void)t; (void)ovf;
        }
        // try unsigned (always allowed for hex/octal/binary or 'u')
        if (is_u || !decimal) {
            if (w >= 64 || (value >> w) == 0) {
                *width_out = w; *signed_out = false; return true;
            }
        }
    }
    // Fallback: widest, unsigned for non-decimal / 'u', else signed long long.
    *width_out = ll_w;
    *signed_out = !(is_u || !decimal);
    return true;
}

// ---------------------------------------------------------------------------
// The core recursive fold.
// ---------------------------------------------------------------------------
static bool fold(cm_sema *s, cm_ast_node *e, bool emit, cm_const_value *out);

// Coerce a folded value to floating (for mixed int/float arithmetic).
static cm_apfloat to_float(cm_sema *s, const cm_const_value *cv,
                           cm_apfloat_format fmt) {
    (void)s;
    if (cv->kind == CM_CV_FLOAT) return cm_apfloat_convert(cv->f, fmt, CM_RM_NEAREST_EVEN);
    // integer -> float
    if (cm_apint_fits_i64(cv->i)) {
        int64_t v = (int64_t)cm_apint_to_u64(cv->i);
        if (!cv->i.is_signed) {
            // unsigned: build from magnitude
            uint64_t u = cm_apint_to_u64(cv->i);
            // represent via two halves to avoid sign issues for top bit
            if (u <= (uint64_t)INT64_MAX)
                return cm_apfloat_from_i64((int64_t)u, fmt);
            cm_apfloat hi = cm_apfloat_from_i64((int64_t)(u >> 1), fmt);
            cm_apfloat two = cm_apfloat_from_i64(2, fmt);
            cm_apfloat lo = cm_apfloat_from_i64((int64_t)(u & 1u), fmt);
            return cm_apfloat_add(cm_apfloat_mul(hi, two, CM_RM_NEAREST_EVEN),
                                  lo, CM_RM_NEAREST_EVEN);
        }
        return cm_apfloat_from_i64(v, fmt);
    }
    return cm_apfloat_from_i64((int64_t)cm_apint_to_u64(cv->i), fmt);
}

// Compute the common UAC width/signedness for two integer values.
static void int_common(const cm_const_value *a, const cm_const_value *b,
                       uint16_t *w_out, bool *sgn_out) {
    uint16_t wa = a->i.width, wb = b->i.width;
    uint16_t w = wa > wb ? wa : wb;
    if (w < 32) w = 32; // both already promoted to >= int by callers in most cases
    bool sa = a->i.is_signed, sb = b->i.is_signed;
    bool sgn;
    if (sa == sb) sgn = sa;
    else {
        // mixed sign at equal width => unsigned; the wider's signedness if it is
        // strictly wider.
        if (wa == wb) sgn = false;
        else sgn = (wa > wb) ? sa : sb;
    }
    *w_out = w; *sgn_out = sgn;
}

static cm_apint fit(cm_apint v, uint16_t w, bool sgn) {
    bool ovf = false;
    return cm_apint_cast(v, w, sgn, &ovf);
}

// Fold a binary arithmetic/relational/logical operator over two folded operands.
static bool fold_binop(cm_sema *s, cm_ast_node *e, cm_tokkind op,
                       cm_const_value a, cm_const_value b, bool emit,
                       cm_const_value *out) {
    // Logical && / || short-circuit; result is int 0/1.
    if (op == CM_TOK_AMPAMP || op == CM_TOK_PIPEPIPE) {
        bool av = !cv_is_zero(&a), bv = !cv_is_zero(&b);
        bool r = (op == CM_TOK_AMPAMP) ? (av && bv) : (av || bv);
        *out = cv_int(cm_apint_from_u64(r ? 1u : 0u, 32, true));
        return true;
    }

    bool any_float = (a.kind == CM_CV_FLOAT) || (b.kind == CM_CV_FLOAT);
    bool is_rel = (op == CM_TOK_LT || op == CM_TOK_GT || op == CM_TOK_LE ||
                   op == CM_TOK_GE || op == CM_TOK_EQEQ || op == CM_TOK_NE);

    if (any_float) {
        // Bitwise/shift/% are not valid on floats — caller's type check handles
        // that; here we only see arithmetic + relational.
        cm_apfloat_format fmt = CM_APFLOAT_BINARY64;
        if (a.kind == CM_CV_FLOAT) fmt = a.f.format;
        else if (b.kind == CM_CV_FLOAT) fmt = b.f.format;
        cm_apfloat fa = to_float(s, &a, fmt);
        cm_apfloat fb = to_float(s, &b, fmt);
        if (is_rel) {
            int c = cm_apfloat_cmp(fa, fb);
            bool r;
            if (c == 2) r = (op == CM_TOK_NE); // unordered: only != true
            else switch (op) {
                case CM_TOK_LT: r = c < 0; break;
                case CM_TOK_GT: r = c > 0; break;
                case CM_TOK_LE: r = c <= 0; break;
                case CM_TOK_GE: r = c >= 0; break;
                case CM_TOK_EQEQ: r = c == 0; break;
                default:          r = c != 0; break;
            }
            *out = cv_int(cm_apint_from_u64(r ? 1u : 0u, 32, true));
            return true;
        }
        cm_apfloat r;
        switch (op) {
            case CM_TOK_PLUS:  r = cm_apfloat_add(fa, fb, CM_RM_NEAREST_EVEN); break;
            case CM_TOK_MINUS: r = cm_apfloat_sub(fa, fb, CM_RM_NEAREST_EVEN); break;
            case CM_TOK_STAR:  r = cm_apfloat_mul(fa, fb, CM_RM_NEAREST_EVEN); break;
            case CM_TOK_SLASH: r = cm_apfloat_div(fa, fb, CM_RM_NEAREST_EVEN); break;
            default: return false;
        }
        *out = cv_float(r);
        return true;
    }

    // Both integer (or address; address arithmetic handled separately by caller).
    if (a.kind != CM_CV_INT || b.kind != CM_CV_INT) return false;

    // Shifts: result takes the (promoted) type of the LEFT operand; count is the
    // right operand's value.
    if (op == CM_TOK_LSHIFT || op == CM_TOK_RSHIFT) {
        uint16_t w = a.i.width < 32 ? 32 : a.i.width;
        cm_apint lhs = fit(a.i, w, a.i.is_signed);
        if (cm_apint_is_negative(b.i) || !cm_apint_fits_u64(b.i) ||
            cm_apint_to_u64(b.i) >= w) {
            if (emit) cdiag(s, e, CM_DIAG_SEMA_SHIFT_RANGE,
                            "shift count out of range in constant expression");
            // Classified UB: still produce a value (0-fill) so probing continues.
        }
        uint64_t cnt = cm_apint_fits_u64(b.i) ? cm_apint_to_u64(b.i) : 0;
        if (cnt >= w) cnt = 0;
        bool ovf = false;
        cm_apint r = (op == CM_TOK_LSHIFT) ? cm_apint_shl(lhs, cnt, &ovf)
                                           : cm_apint_shr(lhs, cnt);
        *out = cv_int(r);
        return true;
    }

    uint16_t w; bool sgn;
    int_common(&a, &b, &w, &sgn);
    cm_apint x = fit(a.i, w, sgn);
    cm_apint y = fit(b.i, w, sgn);

    if (is_rel) {
        int c = cm_apint_cmp(x, y);
        bool r;
        switch (op) {
            case CM_TOK_LT: r = c < 0; break;
            case CM_TOK_GT: r = c > 0; break;
            case CM_TOK_LE: r = c <= 0; break;
            case CM_TOK_GE: r = c >= 0; break;
            case CM_TOK_EQEQ: r = c == 0; break;
            default:          r = c != 0; break;
        }
        *out = cv_int(cm_apint_from_u64(r ? 1u : 0u, 32, true));
        return true;
    }

    bool ovf = false;
    cm_apint r;
    switch (op) {
        case CM_TOK_PLUS:    r = cm_apint_add(x, y, &ovf); break;
        case CM_TOK_MINUS:   r = cm_apint_sub(x, y, &ovf); break;
        case CM_TOK_STAR:    r = cm_apint_mul(x, y, &ovf); break;
        case CM_TOK_AMP:     r = cm_apint_and(x, y); break;
        case CM_TOK_PIPE:    r = cm_apint_or(x, y); break;
        case CM_TOK_CARET:   r = cm_apint_xor(x, y); break;
        case CM_TOK_SLASH:
        case CM_TOK_PERCENT: {
            if (cm_apint_is_zero(y)) {
                if (emit) cdiag(s, e, CM_DIAG_SEMA_DIV_ZERO,
                                "division by zero in constant expression");
                return false;
            }
            bool dz = false;
            cm_apint q;
            bool ok = (op == CM_TOK_SLASH) ? cm_apint_div(x, y, &q, &dz)
                                           : cm_apint_rem(x, y, &q, &dz);
            if (!ok) {
                if (emit) cdiag(s, e, CM_DIAG_SEMA_DIV_ZERO,
                                "division by zero in constant expression");
                return false;
            }
            r = q;
            break;
        }
        default: return false;
    }
    if (ovf && sgn && emit) {
        // Signed overflow in a constant expression is reportable (we classify the
        // UB and surface it where it would corrupt a required-ICE value).
        cdiag(s, e, CM_DIAG_SEMA_ICE_OVERFLOW,
              "overflow in constant expression");
    }
    *out = cv_int(r);
    return true;
}

// Fold sizeof / _Alignof of a type or an expression's type.
static bool fold_sizeof(cm_sema *s, cm_ast_node *e, bool is_alignof,
                        cm_const_value *out) {
    cm_type_ctx *tc = cm_sema_types(s);
    const cm_target_layout *tl = cm_sema_target(s);
    if (e->kid_count < 1 || !e->kids[0]) return false;
    cm_ast_node *op = e->kids[0];
    cm_type *t = op->type;
    if (op->kind == CM_AST_TYPE_EXPR) t = op->type;
    if (!t) return false;            // operand type not yet known: non-constant here
    // Resolve typedef-name / tag references so a `sizeof(Typedef)` /
    // `sizeof(struct Tag)` operand routes to the interned, laid-out node (the
    // parser leaves typedef-name uses with aliased==null; without this the
    // canonical query below returns the unresolved typedef node, size UNKNOWN).
    t = sema_resolve_type(s, t);
    cm_type *d = cm_type_desugar(tc, t);
    if (!d) return false;
    // Only builtin scalar sizes are known at this layer (record/array layout is
    // owned by the record-layout area). For builtins we can answer.
    uint32_t bytes;
    if (d->kind == CM_TYPE_POINTER || d->kind == CM_TYPE_NULLPTR_T)
        bytes = is_alignof ? tl->pointer_align : tl->pointer_size;
    else if (d->kind == CM_TYPE_BITINT) {
        uint32_t w = d->u.bitint.width;
        uint32_t by = (w + 7u) / 8u;
        // round up to a power-of-two-ish container (>=1)
        bytes = by ? by : 1u;
    } else if ((uint32_t)d->kind < CM_TYPE__BUILTIN_COUNT &&
               cm_target_size_of(tl, d->kind) != 0) {
        bytes = is_alignof ? cm_target_align_of(tl, d->kind)
                           : cm_target_size_of(tl, d->kind);
    } else {
        // Aggregate / array: size is filled by sema record layout. Route through
        // cm_type_canonical so a by-name `struct X` reference resolves to the
        // interned representative node (the one layout wrote size/align onto);
        // plain desugar does NOT intern tags, so its size can read UNKNOWN.
        cm_type *c = cm_type_canonical(tc, t);
        if (c && c->size != CM_SIZE_UNKNOWN)
            bytes = is_alignof ? (c->align ? c->align : 1u) : c->size;
        else if (d->size != CM_SIZE_UNKNOWN)
            bytes = is_alignof ? (d->align ? d->align : 1u) : d->size;
        else return false;
    }
    uint16_t szw = (uint16_t)(cm_target_size_of(tl, tl->size_t_kind) * 8u);
    if (szw == 0) szw = 64;
    *out = cv_int(cm_apint_from_u64(bytes, szw, false));
    return true;
}

// Resolve a DECLREF to a folded value (enum constant or constexpr object).
static bool fold_declref(cm_sema *s, cm_ast_node *e, cm_const_value *out) {
    cm_strid name = e->u.declref.name;
    if (name == CM_STRID_NONE) return false;
    cm_sema_sym *sym = cm_sema_lookup(s, CM_NS_ORDINARY, name, nullptr);
    if (!sym || !sym->has_value) return false;
    if (sym->value_is_float) *out = cv_float(sym->fval);
    else                     *out = cv_int(sym->ival);
    return true;
}

static bool fold(cm_sema *s, cm_ast_node *e, bool emit, cm_const_value *out) {
    if (!e || e->kind == CM_AST_ERROR) return false;
    cm_type_ctx *tc = cm_sema_types(s);

    switch (e->kind) {
        case CM_AST_INT_LIT: {
            const cm_literal *lit = &e->u.lit;
            uint64_t v = lit->v.u64;
            uint16_t w; bool sgn;
            if (!int_lit_repr(s, lit, v, &w, &sgn)) return false;
            *out = cv_int(cm_apint_from_u64(v, w, sgn));
            return true;
        }
        case CM_AST_CHAR_LIT: {
            const cm_literal *lit = &e->u.lit;
            // Plain char-constant has type int (signed) in C.
            uint16_t w = 32; bool sgn = true;
            if (lit->enc == CM_ENC_U16 || lit->enc == CM_ENC_U32 ||
                lit->enc == CM_ENC_WIDE) {
                (void)cm_sema_int_repr(s, e->type ? e->type
                        : cm_type_builtin(tc, CM_TYPE_INT), &w, &sgn);
            }
            *out = cv_int(cm_apint_from_u64(lit->v.u64, w, sgn));
            return true;
        }
        case CM_AST_BOOL_LIT:
            *out = cv_int(cm_apint_from_u64(e->u.bool_value ? 1u : 0u, 32, true));
            return true;
        case CM_AST_FLOAT_LIT: {
            const cm_literal *lit = &e->u.lit;
            cm_apfloat_format fmt = (lit->flags & CM_LITF_F) ? CM_APFLOAT_BINARY32
                                                            : CM_APFLOAT_BINARY64;
            if (e->type) fmt = cm_sema_float_format(s, e->type);
            const char *raw = nullptr; size_t rlen = 0;
            raw = cm_intern_str(cm_sema_interner(s), lit->raw, &rlen);
            cm_apfloat f;
            cm_status st;
            // Strip a trailing float suffix the lexer kept in the raw spelling.
            size_t scan = rlen;
            while (scan > 0) {
                char c = raw[scan - 1];
                if (c == 'f' || c == 'F' || c == 'l' || c == 'L' ||
                    c == 'd' || c == 'D')
                    scan--;
                else break;
            }
            if (lit->flags & CM_LITF_HEX)
                st = cm_apfloat_from_hex(raw, scan, fmt, CM_RM_NEAREST_EVEN, &f);
            else
                st = cm_apfloat_from_decimal(raw, scan, fmt, CM_RM_NEAREST_EVEN, &f);
            if (st != CM_OK) return false;
            *out = cv_float(f);
            return true;
        }
        case CM_AST_NULLPTR:
            // A null pointer constant; model as integer 0 of pointer width.
            *out = cv_int(cm_apint_zero(64, false));
            return true;

        case CM_AST_DECLREF:
            return fold_declref(s, e, out);

        case CM_AST_IMPLICIT_CONV:
        case CM_AST_CAST: {
            // CAST: kid[0]=TYPE_EXPR, kid[1]=operand. IMPLICIT_CONV: kid[0]=operand,
            // target type on the node.
            cm_ast_node *operand;
            cm_type *target;
            if (e->kind == CM_AST_CAST) {
                if (e->kid_count < 2) return false;
                operand = e->kids[1];
                target = e->kids[0]->type;
            } else {
                if (e->kid_count < 1) return false;
                operand = e->kids[0];
                target = e->type;
            }
            cm_const_value v;
            if (!fold(s, operand, emit, &v)) return false;
            if (!target) { *out = v; return true; }
            cm_type *d = cm_type_desugar(tc, target);
            if (!d) { *out = v; return true; }
            if (cm_type_is_floating(d)) {
                cm_apfloat_format fmt = cm_sema_float_format(s, d);
                *out = cv_float(to_float(s, &v, fmt));
                return true;
            }
            uint16_t w; bool sgn;
            if (cm_sema_int_repr(s, d, &w, &sgn) ||
                d->kind == CM_TYPE_POINTER || d->kind == CM_TYPE_NULLPTR_T) {
                if (d->kind == CM_TYPE_POINTER || d->kind == CM_TYPE_NULLPTR_T) {
                    w = 64; sgn = false;
                }
                if (v.kind == CM_CV_FLOAT) {
                    int64_t iv = 0;
                    if (!cm_apfloat_to_i64(v.f, &iv)) {
                        if (emit) cdiag(s, e, CM_DIAG_SEMA_ICE_OVERFLOW,
                                        "floating value out of range in constant cast");
                        return false;
                    }
                    *out = cv_int(cm_apint_from_i64(iv, w, sgn));
                    return true;
                }
                if (v.kind == CM_CV_ADDRESS) {
                    // (int)&x is not an integer constant expression.
                    return false;
                }
                *out = cv_int(fit(v.i, w, sgn));
                return true;
            }
            *out = v;
            return true;
        }

        case CM_AST_UNARY: {
            cm_tokkind op = e->u.unary.op;
            if (op == CM_TOK_PLUSPLUS || op == CM_TOK_MINUSMINUS)
                return false; // not a constant expression
            if (op == CM_TOK_AMP) {
                // Address-of: produces an address constant (valid in static init,
                // never an integer constant expression).
                if (e->kid_count < 1) return false;
                *out = (cm_const_value){ .kind = CM_CV_ADDRESS,
                                         .base = e->kids[0],
                                         .i = cm_apint_zero(64, false) };
                return true;
            }
            if (op == CM_TOK_STAR) return false; // dereference: not constant
            cm_const_value v;
            if (e->kid_count < 1 || !fold(s, e->kids[0], emit, &v)) return false;
            switch (op) {
                case CM_TOK_PLUS:
                    *out = v; return true;
                case CM_TOK_MINUS:
                    if (v.kind == CM_CV_FLOAT) { *out = cv_float(cm_apfloat_neg(v.f)); return true; }
                    if (v.kind != CM_CV_INT) return false;
                    { bool ovf=false; uint16_t w=v.i.width<32?32:v.i.width;
                      cm_apint x=fit(v.i,w,v.i.is_signed);
                      *out = cv_int(cm_apint_neg(x,&ovf)); return true; }
                case CM_TOK_TILDE:
                    if (v.kind != CM_CV_INT) return false;
                    { uint16_t w=v.i.width<32?32:v.i.width;
                      cm_apint x=fit(v.i,w,v.i.is_signed);
                      *out = cv_int(cm_apint_not(x)); return true; }
                case CM_TOK_BANG:
                    *out = cv_int(cm_apint_from_u64(cv_is_zero(&v)?1u:0u, 32, true));
                    return true;
                default:
                    return false;
            }
        }

        case CM_AST_BINARY: {
            if (e->kid_count < 2) return false;
            cm_const_value a, b;
            if (!fold(s, e->kids[0], emit, &a)) return false;
            // && / || short-circuit: only fold rhs if needed (but still require it
            // be a constant expression — C requires the whole thing constant).
            if (!fold(s, e->kids[1], emit, &b)) return false;
            return fold_binop(s, e, e->u.binop.op, a, b, emit, out);
        }

        case CM_AST_COND: {
            // a ? b : c  (kid count 3) or GNU a ?: c (kid count 2).
            if (e->kid_count < 2) return false;
            cm_const_value c;
            if (!fold(s, e->kids[0], emit, &c)) return false;
            bool take_then = !cv_is_zero(&c);
            if (e->kid_count == 2) {
                // GNU ?: — value is `a` if nonzero else `c`.
                if (take_then) { *out = c; return true; }
                return fold(s, e->kids[1], emit, out);
            }
            return fold(s, e->kids[take_then ? 1 : 2], emit, out);
        }

        case CM_AST_COMMA:
            // A comma operator is NOT allowed in a constant expression (except in
            // unevaluated contexts) — reject.
            return false;

        case CM_AST_SIZEOF:
            return fold_sizeof(s, e, /*is_alignof=*/false, out);
        case CM_AST_ALIGNOF:
            return fold_sizeof(s, e, /*is_alignof=*/true, out);

        case CM_AST_STRING_LIT:
            // A string literal is an address constant (lvalue decaying to a
            // pointer); valid in static init, not an integer constant expression.
            *out = (cm_const_value){ .kind = CM_CV_ADDRESS, .base = e,
                                     .i = cm_apint_zero(64, false) };
            return true;

        case CM_AST_GENERIC: {
            // _Generic selects an association; in a constant context the selected
            // expression's constancy decides. The selection is sema_type_expr's
            // job; here, if exactly one non-default assoc plus default exist we
            // cannot pick without the controlling type. Defer: fold the selected
            // kid if the type-checker already pruned to one. Conservatively, if
            // there is a single association child, fold it.
            for (uint32_t i = 1; i < e->kid_count; ++i) {
                cm_ast_node *assoc = e->kids[i];
                if (assoc && assoc->kind == CM_AST_GENERIC_ASSOC &&
                    assoc->type && e->type &&
                    cm_type_same(tc, assoc->type, e->type)) {
                    if (assoc->kid_count >= 1)
                        return fold(s, assoc->kids[assoc->kid_count - 1], emit, out);
                }
            }
            return false;
        }

        default:
            return false;
    }
}

// ---------------------------------------------------------------------------
// Public area entry: cm_sema_fold.
// ---------------------------------------------------------------------------
bool cm_sema_fold(cm_sema *s, cm_ast_node *expr, bool require_int, bool emit,
                  cm_const_value *out) {
    if (!s || !expr || !out) return false;
    cm_const_value v;
    if (!fold(s, expr, emit, &v)) {
        if (emit)
            cdiag(s, expr,
                  require_int ? CM_DIAG_SEMA_NOT_ICE : CM_DIAG_SEMA_NOT_CONST,
                  require_int ? "expression is not an integer constant expression"
                              : "expression is not a constant expression");
        return false;
    }
    if (require_int && v.kind != CM_CV_INT) {
        if (emit)
            cdiag(s, expr, CM_DIAG_SEMA_NOT_ICE,
                  "expression is not an integer constant expression");
        return false;
    }
    *out = v;
    return true;
}

// ---------------------------------------------------------------------------
// The seam hooks (replace the cm_sema.c stubs; gated via CM_SEMA_HAVE_EVAL).
// ---------------------------------------------------------------------------
bool sema_eval_iconst(cm_sema *s, cm_ast_node *expr, cm_apint *out) {
    cm_const_value v;
    if (!cm_sema_fold(s, expr, /*require_int=*/true, /*emit=*/true, &v))
        return false;
    if (out) *out = v.i;
    return true;
}

bool sema_eval_const(cm_sema *s, cm_ast_node *expr, bool *out_is_float,
                     cm_apint *out_i, cm_apfloat *out_f) {
    cm_const_value v;
    if (!cm_sema_fold(s, expr, /*require_int=*/false, /*emit=*/true, &v))
        return false;
    if (v.kind == CM_CV_ADDRESS) {
        // An address constant is "constant" but not a scalar arithmetic value;
        // callers that wanted arithmetic treat this as non-constant.
        return false;
    }
    if (out_is_float) *out_is_float = (v.kind == CM_CV_FLOAT);
    if (v.kind == CM_CV_FLOAT) { if (out_f) *out_f = v.f; }
    else                       { if (out_i) *out_i = v.i; }
    return true;
}
