// cm_parse_attr.c — attribute parsing (docs/04 §6.6).
//
// AREA C. Implements cm_parse_attributes: a run of attribute-specifiers in
// BOTH syntaxes — C23 `[[ns::name(args)]]` and GNU
// `__attribute__((name(args)))` (and the MS `__declspec(...)` spelling) — folded
// into ONE unified CM_AST_ATTR_LIST whose kids are CM_AST_ATTR nodes.
//
// M2 is parse-only: we BALANCE the bracketing, record each attribute's
// (namespace, name, raw-arg-token-slice) WITHOUT interpreting the arguments, and
// do not enforce applicability — the registry below is an inert stub. Sema (M3)
// owns meaning.
#include "cm_parser_internal.h"

#include "cm_bytesink.h"
#include "cm_textout.h"

// ---------------------------------------------------------------------------
// Attribute registry stub (docs/04 §6.6): name -> where-it-may-appear. M2 stores
// attributes verbatim and never enforces this; it exists so M3 has a single seam
// to grow. Intentionally tiny and side-effect free.
// ---------------------------------------------------------------------------
typedef enum : uint8_t {
    CM_ATTR_APPLY_UNKNOWN = 0,  // not in the table: keep, defer to sema
    CM_ATTR_APPLY_DECL    = 1u << 0,
    CM_ATTR_APPLY_TYPE    = 1u << 1,
    CM_ATTR_APPLY_STMT    = 1u << 2,
    CM_ATTR_APPLY_LABEL   = 1u << 3,
} cm_attr_applicability;

// Look up an attribute's applicability mask. Pure; returns UNKNOWN for anything
// not recognized (the common M2 case). Kept as a stub: no enforcement here.
[[maybe_unused]] static cm_attr_applicability
cm_attr_lookup(const char *ns, const char *name) {
    (void)ns;
    (void)name;
    return CM_ATTR_APPLY_UNKNOWN;
}

// ---------------------------------------------------------------------------
// Raw-argument capture. We have only tokens (not source bytes), so the "raw arg
// slice" is reconstructed deterministically from token spellings into an interned
// string. This is faithful enough for diagnostics/round-trip and is byte-stable.
// ---------------------------------------------------------------------------
static void append_token_text(cm_parser *p, cm_bytes *to, cm_token t,
                              bool first) {
    if (!first && t.has_leading_space) {
        cm_text_putc(to, ' ');
    }
    switch (t.kind) {
        case CM_TOK_IDENT:
        case CM_TOK_TYPEDEF_NAME: {
            size_t len = 0;
            const char *s = cm_intern_str(p->in, t.ident, &len);
            if (s != nullptr) cm_text_write(to, s, len);
            break;
        }
        case CM_TOK_INT_LIT:
        case CM_TOK_FLOAT_LIT:
        case CM_TOK_CHAR_LIT:
        case CM_TOK_STRING_LIT: {
            size_t len = 0;
            const char *s = cm_intern_str(p->in, t.lit.raw, &len);
            if (s != nullptr) {
                cm_text_write(to, s, len);
            } else {
                cm_text_puts(to, cm_tokkind_name(t.kind));
            }
            break;
        }
        default:
            // Keywords and punctuators: their stable spelling name is adequate
            // for an opaque, deterministic capture.
            cm_text_puts(to, cm_tokkind_name(t.kind));
            break;
    }
}

// Consume a balanced `( ... )` argument list starting at the current token (which
// must be '('), interning the reconstructed inner-token text into *out_args. The
// outer parens are consumed but not included in the captured text.
static void capture_balanced_args(cm_parser *p, cm_strid *out_args) {
    *out_args = CM_STRID_NONE;
    if (!cm_p_accept(p, CM_TOK_LPAREN)) return;

    cm_bytes to;
    cm_bytes_init(&to, p->arena);

    uint32_t depth = 1;
    bool first = true;
    while (depth > 0) {
        cm_token t = cm_p_cur(p);
        if (t.kind == CM_TOK_EOF) break;
        if (t.kind == CM_TOK_LPAREN) {
            depth++;
        } else if (t.kind == CM_TOK_RPAREN) {
            depth--;
            if (depth == 0) { (void)cm_p_advance(p); break; }
        }
        append_token_text(p, &to, t, first);
        first = false;
        (void)cm_p_advance(p);
    }

    if (to.len > 0) *out_args = cm_intern(p->in, (const char *)to.data, to.len);
}

// ---------------------------------------------------------------------------
// C23 `[[ ... ]]`: a bracket-pair holding a comma-separated attribute list. Each
// entry is `name` or `ns :: name`, optionally followed by `( balanced-args )`.
// An empty `[[ ]]` is legal. Designed to never spin: it always makes progress.
// ---------------------------------------------------------------------------
// Consume one attribute-name token at the cursor and return its interned
// spelling, or CM_STRID_NONE if the cursor is not on a usable name token (a
// separator / bracket / EOF). Identifiers carry their strid; keywords (e.g.
// `const`, `noreturn`) are interned by their canonical spelling. Advances the
// cursor exactly when it returns a name.
static cm_strid attr_token_name(cm_parser *p) {
    cm_token t = cm_p_cur(p);
    if (t.kind == CM_TOK_IDENT || t.kind == CM_TOK_TYPEDEF_NAME) {
        (void)cm_p_advance(p);
        return t.ident;
    }
    // Keyword spellings are valid attribute tokens; reject only structural
    // punctuation so we never swallow a ']', ',', '(' or run off at EOF.
    if (t.kind != CM_TOK_RBRACKET && t.kind != CM_TOK_LBRACKET &&
        t.kind != CM_TOK_COMMA && t.kind != CM_TOK_LPAREN &&
        t.kind != CM_TOK_RPAREN && t.kind != CM_TOK_COLONCOLON &&
        t.kind != CM_TOK_EOF) {
        const char *kw = cm_tokkind_name(t.kind);
        (void)cm_p_advance(p);
        return cm_intern_cstr(p->in, kw);
    }
    return CM_STRID_NONE;
}

static void parse_c23_attr_seq(cm_parser *p, cm_vec *attrs) {
    // Two '[' tokens already confirmed by the caller; consume both.
    (void)cm_p_advance(p);  // '['
    (void)cm_p_advance(p);  // '['

    while (!cm_p_at(p, CM_TOK_RBRACKET) && !cm_p_at(p, CM_TOK_EOF)) {
        if (cm_p_accept(p, CM_TOK_COMMA)) continue;  // empty entry / separators

        cm_token start = cm_p_cur(p);
        cm_strid ns = CM_STRID_NONE;
        cm_strid name = CM_STRID_NONE;

        // An attribute token is an identifier OR a keyword spelling: C23 allows
        // names like `[[gnu::const]]` / `[[noreturn]]` where `const`/`noreturn`
        // lex as keywords. Record the spelling opaquely (M2 does not interpret).
        cm_strid first = attr_token_name(p);
        if (first != CM_STRID_NONE) {
            name = first;
            if (cm_p_accept(p, CM_TOK_COLONCOLON)) {
                ns = name;
                name = attr_token_name(p);
            }
        } else {
            // Not an attribute name; force progress and resync at ',' or ']'.
            (void)cm_p_advance(p);
        }

        cm_strid args = CM_STRID_NONE;
        if (cm_p_at(p, CM_TOK_LPAREN)) capture_balanced_args(p, &args);

        // GNU `[[ ... ]]` allows a trailing `...` pack-ellipsis; consume it.
        (void)cm_p_accept(p, CM_TOK_ELLIPSIS);

        cm_range r = cm_range_hull(start.range, cm_p_cur(p).range);
        cm_ast_node *a = cm_ast_new(p->ast, CM_AST_ATTR, r);
        a->u.attr.ns = ns;
        a->u.attr.name = name;
        a->u.attr.args_raw = args;
        CM_VEC_PUSH(attrs, cm_ast_node *, a);

        if (!cm_p_accept(p, CM_TOK_COMMA)) break;
    }

    if (!cm_p_expect(p, CM_TOK_RBRACKET, nullptr)) cm_p_recover_to_sync(p);
    (void)cm_p_accept(p, CM_TOK_RBRACKET);  // the second ']'
}

// ---------------------------------------------------------------------------
// GNU `__attribute__(( list ))` / MS `__declspec( list )`: the keyword followed
// by a (doubly, for GNU) parenthesized comma list of `name` or `name(args)`.
// ---------------------------------------------------------------------------
static void parse_gnu_attr_seq(cm_parser *p, cm_vec *attrs, bool declspec) {
    (void)cm_p_advance(p);  // __attribute__ / __declspec

    if (!cm_p_expect(p, CM_TOK_LPAREN, nullptr)) return;
    if (!declspec) {
        if (!cm_p_expect(p, CM_TOK_LPAREN, nullptr)) return;  // GNU's inner '('
    }

    while (!cm_p_at(p, CM_TOK_RPAREN) && !cm_p_at(p, CM_TOK_EOF)) {
        if (cm_p_accept(p, CM_TOK_COMMA)) continue;

        cm_token start = cm_p_cur(p);
        cm_strid name = CM_STRID_NONE;

        // GNU attribute names may be identifiers OR certain keywords (e.g.
        // `const`, `__const__`). For M2 we record the spelling opaquely: an
        // identifier carries its strid; a keyword is interned by its name.
        cm_token nm = cm_p_cur(p);
        if (nm.kind == CM_TOK_IDENT || nm.kind == CM_TOK_TYPEDEF_NAME) {
            name = nm.ident;
            (void)cm_p_advance(p);
        } else if (nm.kind != CM_TOK_LPAREN && nm.kind != CM_TOK_RPAREN &&
                   nm.kind != CM_TOK_COMMA && nm.kind != CM_TOK_EOF) {
            const char *kw = cm_tokkind_name(nm.kind);
            name = cm_intern_cstr(p->in, kw);
            (void)cm_p_advance(p);
        } else {
            (void)cm_p_advance(p);  // force progress
        }

        cm_strid args = CM_STRID_NONE;
        if (cm_p_at(p, CM_TOK_LPAREN)) capture_balanced_args(p, &args);

        cm_range r = cm_range_hull(start.range, cm_p_cur(p).range);
        cm_ast_node *a = cm_ast_new(p->ast, CM_AST_ATTR, r);
        a->u.attr.ns = CM_STRID_NONE;
        a->u.attr.name = name;
        a->u.attr.args_raw = args;
        CM_VEC_PUSH(attrs, cm_ast_node *, a);

        if (!cm_p_accept(p, CM_TOK_COMMA)) break;
    }

    if (!cm_p_expect(p, CM_TOK_RPAREN, nullptr)) { cm_p_recover_to_sync(p); return; }
    if (!declspec) (void)cm_p_accept(p, CM_TOK_RPAREN);  // GNU's outer ')'
}

// True if the cursor is at the start of an attribute-specifier of either syntax.
static bool at_attribute(cm_parser *p) {
    cm_token t = cm_p_cur(p);
    if (t.kind == CM_TOK_KW_ATTRIBUTE || t.kind == CM_TOK_KW_DECLSPEC) return true;
    // C23 `[[`: two adjacent '[' tokens (a single '[' is a subscript).
    if (t.kind == CM_TOK_LBRACKET && cm_p_peek(p, 1).kind == CM_TOK_LBRACKET) {
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Public entry point: parse a (possibly empty) run of attribute-specifiers.
// Returns null when there is no attribute at the cursor.
// ---------------------------------------------------------------------------
cm_ast_node *cm_parse_attributes(cm_parser *p) {
    if (!at_attribute(p)) return nullptr;

    cm_range start = cm_p_cur(p).range;
    cm_vec attrs;
    cm_vec_init(&attrs, sizeof(cm_ast_node *), p->arena);

    while (at_attribute(p)) {
        cm_token t = cm_p_cur(p);
        if (t.kind == CM_TOK_KW_ATTRIBUTE) {
            parse_gnu_attr_seq(p, &attrs, /*declspec=*/false);
        } else if (t.kind == CM_TOK_KW_DECLSPEC) {
            parse_gnu_attr_seq(p, &attrs, /*declspec=*/true);
        } else {
            parse_c23_attr_seq(p, &attrs);
        }
    }

    cm_range r = cm_range_hull(start, cm_p_cur(p).range);
    cm_ast_node *list = cm_ast_new(p->ast, CM_AST_ATTR_LIST, r);
    cm_ast_set_kids(p->ast, list, (cm_ast_node *const *)attrs.data,
                    (uint32_t)attrs.len);
    return list;
}
