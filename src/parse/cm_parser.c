// cm_parser.c — parser context, token cursor, recovery, and Phase-1 area stubs.
//
// Phase 1 (the AST seam): the cursor (peek/advance/expect), recovery hook, scope
// integration, and the public entry point are real and working. The per-area
// `parse_*` functions are STUBS that return an error node (or CM_ERR_UNSUPPORTED)
// so the skeleton compiles and links; the Phase-2 area agents replace them.
#include "cm_parser_internal.h"

#include <string.h>

#include "cm_diag.h"
#include "cm_diag_engine.h"

// Parser diagnostic ids local to the frontend (the global catalog assigns
// canonical numbers later; these only need to be stable for golden tests).
enum {
    CM_DIAG_PARSE_ERROR = 4500,   // generic recovery diagnostic
    CM_DIAG_PARSE_LIMIT,          // "too many errors" summary note
    CM_DIAG_PARSE_WARN,           // generic grouped parser warning
    CM_DIAG_PARSE_NESTING,        // recursion-depth (nesting) fatal
};
enum { CM_PARSE_WGROUP_NONE = 0 };

// ---------------------------------------------------------------------------
// Context lifecycle.
// ---------------------------------------------------------------------------
enum { CM_PARSE_ERROR_CAP_DEFAULT = 64 };

cm_status cm_parse_create(cm_parser **out, cm_arena *arena,
                          const cm_langopts *lo, cm_interner *in,
                          cm_diag_engine *dg, cm_token_next_source src) {
    if (out == nullptr || arena == nullptr || lo == nullptr || in == nullptr ||
        src.next == nullptr) {
        return CM_ERR_INVALID_ARG;
    }
    cm_parser *p = CM_ARENA_NEW(arena, cm_parser);
    *p = (cm_parser){
        .arena = arena, .lo = lo, .in = in, .dg = dg, .src = src,
        .error_cap = CM_PARSE_ERROR_CAP_DEFAULT,
    };
    CM_TRY(cm_ast_ctx_create(&p->ast, arena, in));
    CM_TRY(cm_scope_create(&p->scope, arena, in));
    *out = p;
    return CM_OK;
}

cm_ast_ctx *cm_parser_ast_ctx(cm_parser *p) { return p->ast; }

// ---------------------------------------------------------------------------
// Token cursor: a small ring buffer filled lazily from the source.
// ---------------------------------------------------------------------------
static void ring_fill_to(cm_parser *p, uint32_t n) {
    // Ensure at least n+1 tokens are buffered from head.
    while (p->ring_fill <= n) {
        uint32_t slot = (p->ring_head + p->ring_fill) % CM_PARSE_LOOKAHEAD;
        p->ring[slot] = p->src.next(p->src.ctx);
        p->ring_fill++;
    }
}

cm_token cm_p_peek(cm_parser *p, uint32_t n) {
    if (n >= CM_PARSE_LOOKAHEAD) {
        // Beyond the window: return EOF as a safe sentinel (callers must respect
        // CM_PARSE_LOOKAHEAD; this keeps recovery robust rather than UB).
        return (cm_token){ .kind = CM_TOK_EOF };
    }
    ring_fill_to(p, n);
    return p->ring[(p->ring_head + n) % CM_PARSE_LOOKAHEAD];
}

cm_token cm_p_cur(cm_parser *p) { return cm_p_peek(p, 0); }

uint64_t cm_p_consumed(const cm_parser *p) { return p->consumed; }

bool cm_p_at(cm_parser *p, cm_tokkind k) { return cm_p_cur(p).kind == k; }

cm_token cm_p_advance(cm_parser *p) {
    ring_fill_to(p, 0);
    cm_token t = p->ring[p->ring_head];
    if (t.kind != CM_TOK_EOF) {
        p->ring_head = (p->ring_head + 1) % CM_PARSE_LOOKAHEAD;
        p->ring_fill--;
        p->consumed++;
    }
    return t;
}

bool cm_p_accept(cm_parser *p, cm_tokkind k) {
    if (cm_p_at(p, k)) { (void)cm_p_advance(p); return true; }
    return false;
}

bool cm_p_expect(cm_parser *p, cm_tokkind k, cm_token *out) {
    cm_token cur = cm_p_cur(p);
    if (cur.kind == k) {
        cm_token t = cm_p_advance(p);
        if (out != nullptr) *out = t;
        return true;
    }
    // A token-specific message keeps the diagnostic useful. The message must
    // outlive the diag record (the engine stores it by reference, not copy), so
    // we map the wanted kind to a STATIC string literal — never a stack buffer.
    const char *msg;
    switch (k) {
        case CM_TOK_SEMI:     msg = "expected ';'";              break;
        case CM_TOK_RPAREN:   msg = "expected ')'";              break;
        case CM_TOK_LPAREN:   msg = "expected '('";              break;
        case CM_TOK_RBRACE:   msg = "expected '}'";              break;
        case CM_TOK_LBRACE:   msg = "expected '{'";              break;
        case CM_TOK_RBRACKET: msg = "expected ']'";              break;
        case CM_TOK_LBRACKET: msg = "expected '['";              break;
        case CM_TOK_COLON:    msg = "expected ':'";              break;
        case CM_TOK_COMMA:    msg = "expected ','";              break;
        case CM_TOK_IDENT:    msg = "expected an identifier";    break;
        case CM_TOK_KW_WHILE: msg = "expected 'while'";          break;
        default:              msg = "expected a different token"; break;
    }
    cm_p_error(p, cur.range, msg);
    return false;
}

void cm_p_recover_to_sync(cm_parser *p) {
    for (;;) {
        cm_token cur = cm_p_cur(p);
        if (cur.kind == CM_TOK_EOF) return;
        if (cur.kind == CM_TOK_SEMI) { (void)cm_p_advance(p); return; }
        if (cur.kind == CM_TOK_RBRACE) return;   // leave the closer for the caller
        (void)cm_p_advance(p);
    }
}

void cm_p_error(cm_parser *p, cm_range range, const char *msg) {
    p->had_error = true;

    // De-dup: suppress a second diagnostic at the SAME source location, which is
    // the classic cascade after one bad token gets re-examined by several rules
    // (docs/04 §6.9). The first error at a location wins; later ones are dropped.
    if (p->error_count > 0 && cm_loc_eq(range.begin, p->last_error_loc)) return;
    p->last_error_loc = range.begin;

    // Cascading cap: once we have emitted error_cap distinct errors, go quiet and
    // emit a single summary note exactly once, so a pathological input cannot
    // produce unbounded output (docs/04 §6.9, docs/03 §5.5).
    if (p->error_count >= p->error_cap) {
        if (p->error_count == p->error_cap && p->dg != nullptr) {
            cm_diag_builder nb = cm_diag_engine_begin(
                p->dg, CM_SEV_NOTE, CM_DIAG_PARSE_LIMIT, CM_PARSE_WGROUP_NONE,
                false, range.begin,
                CM_SV("too many parse errors; remaining diagnostics suppressed"));
            (void)cm_diag_engine_emit(p->dg, &nb);
        }
        p->error_count++;
        return;
    }
    p->error_count++;

    if (p->dg == nullptr) return;   // accounting-only mode (no engine bound)

    cm_strview m = { .ptr = msg, .len = msg ? strlen(msg) : 0 };
    cm_diag_builder b = cm_diag_engine_begin(p->dg, CM_SEV_ERROR,
                                             CM_DIAG_PARSE_ERROR,
                                             CM_PARSE_WGROUP_NONE, false,
                                             range.begin, m);
    cm_diag_span_primary(&b, range, CM_SV(""));
    (void)cm_diag_engine_emit(p->dg, &b);
}

void cm_p_warn_group(cm_parser *p, cm_range range, uint32_t group, const char *msg) {
    if (p->dg == nullptr) return;   // accounting-only mode
    cm_strview m = { .ptr = msg, .len = msg ? strlen(msg) : 0 };
    cm_diag_builder b = cm_diag_engine_begin(p->dg, CM_SEV_WARNING,
                                             CM_DIAG_PARSE_WARN,
                                             group, false, range.begin, m);
    cm_diag_span_primary(&b, range, CM_SV(""));
    (void)cm_diag_engine_emit(p->dg, &b);
}

// ---------------------------------------------------------------------------
// Recursion-depth guard (cm_parser_internal.h): bound the nesting of the
// recursive grammar productions so pathological inputs (10^6-deep `(*` or `(((`)
// fail with a clean fatal diagnostic instead of a C-stack overflow.
// ---------------------------------------------------------------------------
void cm_p_depth_overflow(cm_parser *p, cm_range range) {
    if (p->depth_fatal) return;                 // already latched (idempotent)
    p->depth_fatal = true;
    p->had_error = true;
    if (p->dg != nullptr) {
        cm_diag_builder b = cm_diag_engine_begin(
            p->dg, CM_SEV_FATAL, CM_DIAG_PARSE_NESTING, CM_PARSE_WGROUP_NONE,
            false, range.begin,
            CM_SV("expression/declarator nesting too deep"));
        cm_diag_span_primary(&b, range, CM_SV(""));
        (void)cm_diag_engine_emit(p->dg, &b);
    }
}

bool cm_p_enter(cm_parser *p, cm_range range) {
    if (p->depth_fatal) return false;           // already unwinding
    if (p->depth >= CM_PARSE_MAX_DEPTH) {
        cm_p_depth_overflow(p, range);          // latch + one fatal diagnostic
        return false;
    }
    p->depth++;
    return true;
}

void cm_p_leave(cm_parser *p) {
    if (p->depth > 0) p->depth--;
}

bool cm_p_fatal(const cm_parser *p) { return p->depth_fatal; }

bool cm_p_ident_is_typedef(cm_parser *p, cm_token tok) {
    if (tok.kind != CM_TOK_IDENT) return false;
    return cm_scope_is_typedef_name(p->scope, tok.ident);
}

// ---------------------------------------------------------------------------
// Public entry point.
// ---------------------------------------------------------------------------
cm_status cm_parse_translation_unit(cm_parser *p, cm_ast_node **out_tu) {
    if (p == nullptr || out_tu == nullptr) return CM_ERR_INVALID_ARG;

    cm_range start = cm_p_cur(p).range;
    cm_vec decls;
    cm_vec_init(&decls, sizeof(cm_ast_node *), p->arena);

    while (!cm_p_at(p, CM_TOK_EOF)) {
        // A latched recursion-depth overflow is unrecoverable: stop parsing the TU
        // rather than grind token-by-token through the (huge) remaining input.
        if (p->depth_fatal) break;
        uint64_t before = p->consumed;
        cm_ast_node *d = cm_parse_declaration(p, /*is_external=*/true);
        if (d != nullptr) {
            CM_VEC_PUSH(&decls, cm_ast_node *, d);
        }
        // Forward-progress guard: only force recovery if the declaration parser
        // consumed NO tokens (e.g. an unconsumed sentinel), so a well-formed parse
        // is not eaten. We track progress by the monotone consumed-token count, not
        // source-location equality: adjacent function-like macro expansions emit
        // tokens that share the macro's definition locations, so location equality
        // would spuriously fire here and eat the next declaration. Deterministic.
        if (!cm_p_at(p, CM_TOK_EOF) && p->consumed == before) {
            cm_p_recover_to_sync(p);
            if (p->consumed == before && !cm_p_at(p, CM_TOK_EOF)) {
                (void)cm_p_advance(p);  // force progress
            }
        }
    }

    cm_ast_node *tu = cm_ast_new(p->ast, CM_AST_TU, start);
    cm_ast_set_kids(p->ast, tu, (cm_ast_node *const *)decls.data,
                    (uint32_t)decls.len);
    *out_tu = tu;
    return p->had_error ? CM_ERR_PARSE : CM_OK;
}

// ---------------------------------------------------------------------------
// AREA STUBS (Phase 1). Each returns an error node / CM_ERR_UNSUPPORTED so the
// skeleton links. The Phase-2 agents replace these bodies wholesale.
// ---------------------------------------------------------------------------
// NOTE: cm_parse_declaration, cm_parse_declarator, cm_parse_decl_specifiers,
// cm_parse_at_decl_specifier, cm_parse_type_name, and cm_parse_at_type_name are
// implemented by Area A in cm_parse_decl.c.

// NOTE: cm_parse_statement, cm_parse_compound, cm_parse_expr,
// cm_parse_assignment_expr, cm_parse_constant_expr, and cm_parse_expr_bp are
// implemented by Area B in cm_parse_stmt.c / cm_parse_expr.c.

// cm_parse_initializer, cm_parse_generic, and cm_parse_attributes are
// implemented by Area C in cm_parse_init.c / cm_parse_generic.c / cm_parse_attr.c.

