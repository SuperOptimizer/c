// cm_ppexpr.c — #if / #elif controlling-expression evaluator (docs/04 §4.7).
// See cm_ppexpr.h. A precedence-climbing parser over a prepared pp-token run,
// computing in 64-bit (u)intmax with the standard's signedness rules.

#include "cm_ppexpr.h"

#include "cm_panic.h"

// ---------------------------------------------------------------------------
// Diagnostic ids (local; the global catalog assigns canonical numbers later).
// ---------------------------------------------------------------------------
enum {
    CM_DIAG_PP_EXPR_EMPTY = 4200,
    CM_DIAG_PP_EXPR_BAD_TOKEN,
    CM_DIAG_PP_EXPR_EXPECTED_RPAREN,
    CM_DIAG_PP_EXPR_DIV_ZERO,
    CM_DIAG_PP_EXPR_BAD_NUMBER,
    CM_DIAG_PP_EXPR_FLOAT,
    CM_DIAG_PP_EXPR_TRAILING,
    CM_DIAG_PP_EXPR_BAD_CHAR,
    CM_DIAG_PP_EXPR_COLON,
};
enum { CM_WGROUP_NONE = 0 };

// ---------------------------------------------------------------------------
// Parser state over the prepared token run.
// ---------------------------------------------------------------------------
typedef struct {
    const cm_pptok *t;
    size_t          n;
    size_t          i;
    const cm_langopts *lo;
    cm_interner    *in;
    cm_diag_engine *dg;
    cm_loc          at;       // directive loc for run-level diagnostics
    bool            error;    // a diagnostic was emitted; recover to false
} cm_pp_parser;

static void cm__err(cm_pp_parser *p, uint32_t id, cm_loc at, cm_strview msg) {
    if (p->error) return;     // one diagnostic per malformed expression (dedup)
    p->error = true;
    cm_diag_builder b = cm_diag_engine_begin(p->dg, CM_SEV_ERROR, id,
                                             CM_WGROUP_NONE, false, at, msg);
    cm_diag_span_primary(&b, cm_range_point(at), CM_SV(""));
    (void)cm_diag_engine_emit(p->dg, &b);
}

// Location of the current token (or the directive loc at end of run).
static cm_loc cm__cur_loc(const cm_pp_parser *p) {
    if (p->i < p->n) return p->t[p->i].range.begin;
    return p->at;
}

static const cm_pptok *cm__peek(const cm_pp_parser *p) {
    return (p->i < p->n) ? &p->t[p->i] : nullptr;
}

static bool cm__at_punct(const cm_pp_parser *p, cm_punct_id id) {
    const cm_pptok *t = cm__peek(p);
    return t && t->kind == CM_PPTOK_PUNCT && t->punct == id;
}

// ---------------------------------------------------------------------------
// Integer pp-number parsing (docs/04 §5.3 subset needed by #if).
// A #if operand must be an INTEGER constant; a floating pp-number is an error.
// We accept decimal / octal / hex / C23 binary, digit separators (C23), and the
// integer suffixes u/U l/L ll/LL (combined in any order). wb/WB (_BitInt) is
// accepted as an integer for #if purposes. The value is computed mod 2^64 with
// unsignedness inferred from suffix and (for non-decimal bases) from overflow of
// the signed range, per the standard's #if "largest integer type" rule.
// ---------------------------------------------------------------------------
static bool cm__is_digit(char c) { return c >= '0' && c <= '9'; }
static bool cm__is_hex(char c) {
    return cm__is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
static int cm__hexval(char c) {
    if (cm__is_digit(c)) return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c - 'A' + 10;
}

static cm_status cm__parse_int_spelling(const char *s, size_t len,
                                        cm_pp_parser *p, cm_loc at,
                                        cm_ppexpr_val *out) {
    size_t i = 0;
    unsigned base = 10;
    if (len >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16; i = 2;
    } else if (len >= 2 && s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) {
        base = 2; i = 2;
    } else if (len >= 1 && s[0] == '0') {
        base = 8; i = 1;     // leading 0; lone "0" is octal 0
    }

    uint64_t val = 0;
    bool any_digit = (base == 8 && i == 1);  // the leading '0' counts as a digit
    size_t digit_end = i;
    for (; i < len; i++) {
        char c = s[i];
        if (c == '\'') continue;             // C23 digit separator
        int d;
        if (base == 16) {
            if (!cm__is_hex(c)) break;
            d = cm__hexval(c);
        } else if (base == 2) {
            if (c != '0' && c != '1') break;
            d = c - '0';
        } else if (base == 8) {
            if (c < '0' || c > '7') break;
            d = c - '0';
        } else {
            if (!cm__is_digit(c)) break;
            d = c - '0';
        }
        val = val * base + (uint64_t)d;
        any_digit = true;
        digit_end = i + 1;
    }
    (void)digit_end;

    // The remainder (s[i..len)) must be a valid integer suffix; any '.', 'e'/'p'
    // exponent, or stray char means this was a floating or malformed pp-number.
    bool is_unsigned = false;
    bool bad = false;
    for (; i < len; i++) {
        char c = s[i];
        switch (c) {
            case 'u': case 'U': is_unsigned = true; break;
            case 'l': case 'L': break;
            case 'w': case 'W': break;   // C23 wb/WB _BitInt suffix start
            case 'b': case 'B':
                // only valid as part of wb/WB suffix here (binary base handled above)
                break;
            case '\'': break;            // separator (shouldn't trail, tolerate)
            case '.':
                cm__err(p, CM_DIAG_PP_EXPR_FLOAT, at,
                        CM_SV("floating constant in preprocessor expression"));
                return CM_ERR_PARSE;
            default:
                if ((c == 'e' || c == 'E') && base != 16) {
                    cm__err(p, CM_DIAG_PP_EXPR_FLOAT, at,
                            CM_SV("floating constant in preprocessor expression"));
                    return CM_ERR_PARSE;
                }
                if (c == 'p' || c == 'P') {
                    cm__err(p, CM_DIAG_PP_EXPR_FLOAT, at,
                            CM_SV("floating constant in preprocessor expression"));
                    return CM_ERR_PARSE;
                }
                bad = true;
                break;
        }
        if (bad) break;
    }
    if (bad || !any_digit) {
        cm__err(p, CM_DIAG_PP_EXPR_BAD_NUMBER, at,
                CM_SV("invalid integer constant in preprocessor expression"));
        return CM_ERR_PARSE;
    }

    // For non-decimal bases (and any unsuffixed value), a value exceeding the
    // signed max becomes unsigned in #if's "largest type" rule.
    if (!is_unsigned && (val > (uint64_t)INT64_MAX)) is_unsigned = true;

    out->bits = val;
    out->is_unsigned = is_unsigned;
    return CM_OK;
}

cm_status cm_ppexpr_parse_int(const cm_pptok *tok, cm_interner *in,
                              cm_diag_engine *dg, cm_ppexpr_val *out) {
    if (!tok || !in || !dg || !out) return CM_ERR_INVALID_ARG;
    cm_pp_parser tmp = { .in = in, .dg = dg, .at = tok->range.begin };
    size_t len = 0;
    const char *s = cm_intern_str(in, tok->spelling, &len);
    return cm__parse_int_spelling(s, len, &tmp, tok->range.begin, out);
}

// Evaluate a character-constant pp-token to a numeric value (docs/04 §4.7 needs
// only the integer value). Handles a single ordinary or escaped char; multi-char
// is packed big-endian (gcc convention, docs/13 §04-OQ5) — the engine just needs
// an integer. Prefix L/u/U/u8 only affects the type's signedness/width which for
// the #if engine collapses to a signed int value here.
static cm_status cm__eval_char(cm_pp_parser *p, const cm_pptok *tok,
                               cm_ppexpr_val *out) {
    size_t len = 0;
    const char *s = cm_intern_str(p->in, tok->spelling, &len);
    size_t i = 0;
    // skip encoding prefix
    if (i < len && (s[i] == 'L' || s[i] == 'u' || s[i] == 'U')) {
        if (s[i] == 'u' && i + 1 < len && s[i + 1] == '8') i += 2; else i += 1;
    }
    if (i >= len || s[i] != '\'') {
        cm__err(p, CM_DIAG_PP_EXPR_BAD_CHAR, tok->range.begin,
                CM_SV("invalid character constant in preprocessor expression"));
        return CM_ERR_PARSE;
    }
    i++;  // opening quote
    uint64_t acc = 0;
    int count = 0;
    while (i < len && s[i] != '\'') {
        uint64_t cv;
        if (s[i] == '\\' && i + 1 < len) {
            i++;
            char e = s[i++];
            switch (e) {
                case 'n': cv = '\n'; break;
                case 't': cv = '\t'; break;
                case 'r': cv = '\r'; break;
                case '0': cv = 0; break;
                case 'a': cv = 7; break;
                case 'b': cv = 8; break;
                case 'f': cv = 12; break;
                case 'v': cv = 11; break;
                case '\\': cv = '\\'; break;
                case '\'': cv = '\''; break;
                case '"': cv = '"'; break;
                case '?': cv = '?'; break;
                case 'x': {
                    cv = 0;
                    while (i < len && cm__is_hex(s[i])) {
                        cv = cv * 16 + (uint64_t)cm__hexval(s[i]); i++;
                    }
                    break;
                }
                default:
                    if (e >= '0' && e <= '7') {
                        cv = (uint64_t)(e - '0');
                        int k = 0;
                        while (i < len && k < 2 && s[i] >= '0' && s[i] <= '7') {
                            cv = cv * 8 + (uint64_t)(s[i] - '0'); i++; k++;
                        }
                    } else {
                        cv = (uint64_t)(unsigned char)e;
                    }
                    break;
            }
        } else {
            cv = (uint64_t)(unsigned char)s[i++];
        }
        acc = (acc << 8) | (cv & 0xFF);   // big-endian multi-char packing
        count++;
    }
    if (count == 0) {
        cm__err(p, CM_DIAG_PP_EXPR_BAD_CHAR, tok->range.begin,
                CM_SV("empty character constant in preprocessor expression"));
        return CM_ERR_PARSE;
    }
    // Single ordinary char: value is its (sign-extended) int. We keep it as a
    // signed value fitting int; treat as signed (is_unsigned=false).
    out->bits = (count == 1) ? (acc & 0xFF) : acc;
    out->is_unsigned = false;
    return CM_OK;
}

// ---------------------------------------------------------------------------
// Recursive precedence-climbing evaluator.
// ---------------------------------------------------------------------------
static cm_ppexpr_val cm__eval_cond(cm_pp_parser *p);  // forward (full expr)

static cm_ppexpr_val cm__val_int(uint64_t v, bool u) {
    return (cm_ppexpr_val){ .bits = v, .is_unsigned = u };
}

static cm_ppexpr_val cm__eval_primary(cm_pp_parser *p) {
    const cm_pptok *t = cm__peek(p);
    if (!t) {
        cm__err(p, CM_DIAG_PP_EXPR_EMPTY, p->at,
                CM_SV("expected value in preprocessor expression"));
        return cm__val_int(0, false);
    }
    if (t->kind == CM_PPTOK_PUNCT && t->punct == CM_PUNCT_LPAREN) {
        p->i++;
        cm_ppexpr_val v = cm__eval_cond(p);
        if (!cm__at_punct(p, CM_PUNCT_RPAREN)) {
            cm__err(p, CM_DIAG_PP_EXPR_EXPECTED_RPAREN, cm__cur_loc(p),
                    CM_SV("expected ')' in preprocessor expression"));
            return v;
        }
        p->i++;
        return v;
    }
    if (t->kind == CM_PPTOK_NUMBER) {
        cm_ppexpr_val v = { 0 };
        size_t len = 0;
        const char *s = cm_intern_str(p->in, t->spelling, &len);
        if (!cm_ok(cm__parse_int_spelling(s, len, p, t->range.begin, &v))) {
            p->i++;
            return cm__val_int(0, false);
        }
        p->i++;
        return v;
    }
    if (t->kind == CM_PPTOK_CHARCONST) {
        cm_ppexpr_val v = { 0 };
        (void)cm__eval_char(p, t, &v);
        p->i++;
        return v;
    }
    // Identifiers should have been substituted to 0 by the directive layer; a
    // surviving one (or a string literal / other) is a malformed #if operand.
    cm__err(p, CM_DIAG_PP_EXPR_BAD_TOKEN, t->range.begin,
            CM_SV("token is not valid in a preprocessor expression"));
    p->i++;
    return cm__val_int(0, false);
}

static cm_ppexpr_val cm__eval_unary(cm_pp_parser *p) {
    const cm_pptok *t = cm__peek(p);
    if (t && t->kind == CM_PPTOK_PUNCT) {
        switch (t->punct) {
            case CM_PUNCT_PLUS:  p->i++; return cm__eval_unary(p);
            case CM_PUNCT_MINUS: {
                p->i++;
                cm_ppexpr_val v = cm__eval_unary(p);
                return cm__val_int((uint64_t)(-(int64_t)v.bits) & UINT64_MAX,
                                   v.is_unsigned);
            }
            case CM_PUNCT_TILDE: {
                p->i++;
                cm_ppexpr_val v = cm__eval_unary(p);
                return cm__val_int(~v.bits, v.is_unsigned);
            }
            case CM_PUNCT_BANG: {
                p->i++;
                cm_ppexpr_val v = cm__eval_unary(p);
                return cm__val_int(v.bits == 0 ? 1u : 0u, false);
            }
            default: break;
        }
    }
    return cm__eval_primary(p);
}

// Binary precedence levels (higher binds tighter). 0 means "not a binary op here".
static int cm__binop_prec(cm_punct_id op) {
    switch (op) {
        case CM_PUNCT_STAR: case CM_PUNCT_SLASH: case CM_PUNCT_PERCENT: return 10;
        case CM_PUNCT_PLUS: case CM_PUNCT_MINUS: return 9;
        case CM_PUNCT_LSHIFT: case CM_PUNCT_RSHIFT: return 8;
        case CM_PUNCT_LT: case CM_PUNCT_LE:
        case CM_PUNCT_GT: case CM_PUNCT_GE: return 7;
        case CM_PUNCT_EQEQ: case CM_PUNCT_NE: return 6;
        case CM_PUNCT_AMP: return 5;
        case CM_PUNCT_CARET: return 4;
        case CM_PUNCT_PIPE: return 3;
        case CM_PUNCT_AMPAMP: return 2;
        case CM_PUNCT_PIPEPIPE: return 1;
        default: return 0;
    }
}

// Apply a binary operator with the standard's usual-arithmetic signedness:
// if either operand is unsigned, the operation is unsigned. Comparisons and
// logical operators yield a signed int (0/1).
static cm_ppexpr_val cm__apply(cm_pp_parser *p, cm_punct_id op,
                               cm_ppexpr_val a, cm_ppexpr_val b, cm_loc at) {
    bool u = a.is_unsigned || b.is_unsigned;
    uint64_t x = a.bits, y = b.bits;
    switch (op) {
        case CM_PUNCT_STAR:
            return cm__val_int(u ? x * y
                                 : (uint64_t)((int64_t)x * (int64_t)y), u);
        case CM_PUNCT_SLASH:
            if (y == 0) {
                cm__err(p, CM_DIAG_PP_EXPR_DIV_ZERO, at,
                        CM_SV("division by zero in preprocessor expression"));
                return cm__val_int(0, u);
            }
            return cm__val_int(u ? x / y
                                 : (uint64_t)((int64_t)x / (int64_t)y), u);
        case CM_PUNCT_PERCENT:
            if (y == 0) {
                cm__err(p, CM_DIAG_PP_EXPR_DIV_ZERO, at,
                        CM_SV("division by zero in preprocessor expression"));
                return cm__val_int(0, u);
            }
            return cm__val_int(u ? x % y
                                 : (uint64_t)((int64_t)x % (int64_t)y), u);
        case CM_PUNCT_PLUS:
            return cm__val_int(x + y, u);
        case CM_PUNCT_MINUS:
            return cm__val_int(x - y, u);
        case CM_PUNCT_LSHIFT:
            return cm__val_int(x << (y & 63), u);
        case CM_PUNCT_RSHIFT:
            return cm__val_int(u ? (x >> (y & 63))
                                 : (uint64_t)((int64_t)x >> (y & 63)), u);
        case CM_PUNCT_LT:
            return cm__val_int((u ? x < y : (int64_t)x < (int64_t)y) ? 1u : 0u, false);
        case CM_PUNCT_LE:
            return cm__val_int((u ? x <= y : (int64_t)x <= (int64_t)y) ? 1u : 0u, false);
        case CM_PUNCT_GT:
            return cm__val_int((u ? x > y : (int64_t)x > (int64_t)y) ? 1u : 0u, false);
        case CM_PUNCT_GE:
            return cm__val_int((u ? x >= y : (int64_t)x >= (int64_t)y) ? 1u : 0u, false);
        case CM_PUNCT_EQEQ:
            return cm__val_int(x == y ? 1u : 0u, false);
        case CM_PUNCT_NE:
            return cm__val_int(x != y ? 1u : 0u, false);
        case CM_PUNCT_AMP:
            return cm__val_int(x & y, u);
        case CM_PUNCT_CARET:
            return cm__val_int(x ^ y, u);
        case CM_PUNCT_PIPE:
            return cm__val_int(x | y, u);
        default:
            return cm__val_int(0, false);   // && / || handled in cm__eval_bin
    }
}

// Precedence-climbing over the binary operators (&&/|| short-circuit handled by
// evaluating both sides but with defined results; #if has no side effects so
// short-circuit only matters for divide-by-zero suppression — we honor it).
static cm_ppexpr_val cm__eval_bin(cm_pp_parser *p, int min_prec) {
    cm_ppexpr_val lhs = cm__eval_unary(p);
    for (;;) {
        const cm_pptok *t = cm__peek(p);
        if (!t || t->kind != CM_PPTOK_PUNCT) break;
        int prec = cm__binop_prec(t->punct);
        if (prec == 0 || prec < min_prec) break;
        cm_punct_id op = t->punct;
        cm_loc at = t->range.begin;
        p->i++;

        if (op == CM_PUNCT_AMPAMP) {
            // Short-circuit: if lhs is false, still parse rhs at this precedence
            // but suppress its divide-by-zero by not evaluating? We DO parse to
            // consume tokens; honoring short-circuit means rhs errors are
            // suppressed when lhs==0. Save/restore error flag accordingly.
            bool lhs_true = (lhs.bits != 0);
            bool saved_err = p->error;
            cm_ppexpr_val rhs = cm__eval_bin(p, prec + 1);
            if (!lhs_true) p->error = saved_err;  // suppress rhs-only errors
            lhs = cm__val_int((lhs_true && rhs.bits != 0) ? 1u : 0u, false);
            continue;
        }
        if (op == CM_PUNCT_PIPEPIPE) {
            bool lhs_true = (lhs.bits != 0);
            bool saved_err = p->error;
            cm_ppexpr_val rhs = cm__eval_bin(p, prec + 1);
            if (lhs_true) p->error = saved_err;
            lhs = cm__val_int((lhs_true || rhs.bits != 0) ? 1u : 0u, false);
            continue;
        }

        cm_ppexpr_val rhs = cm__eval_bin(p, prec + 1);
        lhs = cm__apply(p, op, lhs, rhs, at);
    }
    return lhs;
}

// Conditional ?: (right-associative), the top of the expression grammar.
static cm_ppexpr_val cm__eval_cond(cm_pp_parser *p) {
    cm_ppexpr_val c = cm__eval_bin(p, 1);
    if (cm__at_punct(p, CM_PUNCT_QUESTION)) {
        p->i++;
        cm_ppexpr_val a = cm__eval_cond(p);
        if (!cm__at_punct(p, CM_PUNCT_COLON)) {
            cm__err(p, CM_DIAG_PP_EXPR_COLON, cm__cur_loc(p),
                    CM_SV("expected ':' in preprocessor conditional expression"));
            return c.bits ? a : cm__val_int(0, false);
        }
        p->i++;
        cm_ppexpr_val b = cm__eval_cond(p);
        // Result type: usual arithmetic conversions of the two arms.
        bool u = a.is_unsigned || b.is_unsigned;
        cm_ppexpr_val r = c.bits ? a : b;
        r.is_unsigned = u;
        return r;
    }
    return c;
}

// ---------------------------------------------------------------------------
// Public entry.
// ---------------------------------------------------------------------------
cm_status cm_ppexpr_eval(const cm_pptok *toks, size_t n, const cm_langopts *lo,
                         cm_interner *in, cm_diag_engine *dg, cm_loc at,
                         bool *out_true, cm_ppexpr_val *out_val) {
    if (!in || !dg || !out_true) return CM_ERR_INVALID_ARG;

    cm_pp_parser p = {
        .t = toks, .n = n, .i = 0, .lo = lo, .in = in, .dg = dg, .at = at,
        .error = false,
    };

    if (n == 0) {
        cm__err(&p, CM_DIAG_PP_EXPR_EMPTY, at,
                CM_SV("#if with no expression"));
        *out_true = false;
        if (out_val) *out_val = cm__val_int(0, false);
        return CM_ERR_PARSE;
    }

    cm_ppexpr_val v = cm__eval_cond(&p);

    // Any leftover tokens are a trailing-garbage error (e.g. `1 2`).
    if (!p.error && p.i < p.n) {
        cm__err(&p, CM_DIAG_PP_EXPR_TRAILING, cm__cur_loc(&p),
                CM_SV("extra tokens after preprocessor expression"));
    }

    if (p.error) {
        *out_true = false;
        if (out_val) *out_val = cm__val_int(0, false);
        return CM_ERR_PARSE;
    }
    *out_true = (v.bits != 0);
    if (out_val) *out_val = v;
    return CM_OK;
}
