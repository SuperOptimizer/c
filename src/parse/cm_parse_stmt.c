// cm_parse_stmt.c — the statement parser (docs/04 §6.7) plus the brace-delimited
// compound statement. Implements cm_parse_statement and cm_parse_compound.
//
// Covers: compound; if/else; switch + case (incl. GNU case lo ... hi ranges) +
// default; while; do/while; for (C99 decl-in-init and the comma/expr forms);
// goto + GNU computed goto (goto *expr); continue; break; return; labeled
// statements; expression statements; the null statement; declaration statements
// (via cm_parse_declaration); C23 [[attr]] statement attributes; GNU/MS asm and
// __try/__except/__finally/__leave are recognized at a best-effort level.
//
// M2 is PARSE-ONLY: structure + ranges only; `type` pending; no flow checks.
#include "cm_parser_internal.h"

// ---------------------------------------------------------------------------
// Helpers.
// ---------------------------------------------------------------------------
static cm_ast_node *mk(cm_parser *p, cm_ast_kind k, cm_range r) {
    return cm_ast_new(p->ast, k, r);
}
static cm_ast_node *mk_kids(cm_parser *p, cm_ast_kind k, cm_range r,
                            cm_ast_node *const *kids, uint32_t n) {
    return cm_ast_new_n(p->ast, k, r, kids, n);
}
static cm_range join(cm_range a, cm_range b) { return cm_range_hull(a, b); }

// Parse `( expression )`, returning the inner expr (or an error node). The paren
// span is folded onto the result by the caller's overall range if needed.
static cm_ast_node *parse_paren_expr(cm_parser *p) {
    (void)cm_p_expect(p, CM_TOK_LPAREN, nullptr);
    cm_ast_node *e = cm_parse_expr(p);
    (void)cm_p_expect(p, CM_TOK_RPAREN, nullptr);
    return e;
}

// True if the current token begins a statement-or-declaration that we can parse
// as a block item. (Anything that is not a closer/EOF.)
static bool at_block_item(cm_parser *p) {
    return !cm_p_at(p, CM_TOK_RBRACE) && !cm_p_at(p, CM_TOK_EOF);
}

// ---------------------------------------------------------------------------
// Compound statement: `{ block-item* }`. Pushes/pops a lexical scope (§6.2 so
// nested typedefs disambiguate correctly). Robust to recovery: a block item that
// makes no progress is force-advanced past so we cannot loop forever.
// ---------------------------------------------------------------------------
cm_ast_node *cm_parse_compound(cm_parser *p) {
    cm_token lb = cm_p_cur(p);
    if (!cm_p_expect(p, CM_TOK_LBRACE, nullptr)) {
        return cm_ast_error(p->ast, lb.range);
    }
    cm_scope_push(p->scope);

    cm_vec items;
    cm_vec_init(&items, sizeof(cm_ast_node *), p->arena);

    while (at_block_item(p)) {
        uint64_t before = cm_p_consumed(p);

        cm_ast_node *item;
        // GNU __label__ local-label declaration is a declaration-ish prefix; let
        // the declaration path handle it. Otherwise pick declaration vs statement.
        if (cm_parse_at_decl_specifier(p)) {
            cm_ast_node *d = cm_parse_declaration(p, /*is_external=*/false);
            // Wrap the declaration as a declaration-statement (DECL_STMT) so the
            // block-item list is uniform.
            cm_ast_node *kids[1] = { d };
            item = mk_kids(p, CM_AST_DECL_STMT, d->range, kids, 1);
        } else {
            item = cm_parse_statement(p);
        }
        if (item != nullptr) CM_VEC_PUSH(&items, cm_ast_node *, item);

        // Force progress on a stuck cursor (recovery safety, docs/04 §6.9). Use
        // the monotone consumed-token count, not source-location equality: tokens
        // from a macro expansion share definition locations, so location equality
        // would spuriously fire and drop a token.
        if (cm_p_consumed(p) == before && at_block_item(p)) {
            (void)cm_p_advance(p);
        }
    }

    cm_token rb;
    cm_range end = lb.range;
    if (cm_p_expect(p, CM_TOK_RBRACE, &rb)) end = rb.range;

    cm_scope_pop(p->scope);

    return mk_kids(p, CM_AST_COMPOUND, join(lb.range, end),
                   (cm_ast_node *const *)items.data, (uint32_t)items.len);
}

// ---------------------------------------------------------------------------
// if / switch.
// ---------------------------------------------------------------------------
static cm_ast_node *parse_if(cm_parser *p) {
    cm_token kw = cm_p_advance(p);  // if
    cm_ast_node *cond = parse_paren_expr(p);
    cm_ast_node *then_s = cm_parse_statement(p);
    cm_ast_node *else_s = nullptr;
    cm_range end = then_s->range;
    if (cm_p_accept(p, CM_TOK_KW_ELSE)) {
        else_s = cm_parse_statement(p);
        end = else_s->range;
    }
    cm_ast_node *kids[3];
    uint32_t nk = 0;
    kids[nk++] = cond;
    kids[nk++] = then_s;
    if (else_s != nullptr) kids[nk++] = else_s;
    return mk_kids(p, CM_AST_IF, join(kw.range, end), kids, nk);
}

static cm_ast_node *parse_switch(cm_parser *p) {
    cm_token kw = cm_p_advance(p);  // switch
    cm_ast_node *cond = parse_paren_expr(p);
    cm_ast_node *body = cm_parse_statement(p);
    cm_ast_node *kids[2] = { cond, body };
    return mk_kids(p, CM_AST_SWITCH, join(kw.range, body->range), kids, 2);
}

// case const-expr :   (and GNU case lo ... hi :)
static cm_ast_node *parse_case(cm_parser *p) {
    cm_token kw = cm_p_advance(p);  // case
    cm_ast_node *lo = cm_parse_constant_expr(p);
    cm_ast_node *hi = nullptr;
    bool is_range = false;
    if (cm_p_accept(p, CM_TOK_ELLIPSIS)) {  // GNU case range
        is_range = true;
        hi = cm_parse_constant_expr(p);
    }
    (void)cm_p_expect(p, CM_TOK_COLON, nullptr);
    cm_ast_node *body = cm_parse_statement(p);
    cm_ast_node *kids[3];
    uint32_t nk = 0;
    kids[nk++] = lo;
    if (hi != nullptr) kids[nk++] = hi;
    kids[nk++] = body;
    cm_ast_node *n = mk_kids(p, CM_AST_CASE, join(kw.range, body->range),
                             kids, nk);
    n->u.case_.is_range = is_range;
    return n;
}

static cm_ast_node *parse_default(cm_parser *p) {
    cm_token kw = cm_p_advance(p);  // default
    (void)cm_p_expect(p, CM_TOK_COLON, nullptr);
    cm_ast_node *body = cm_parse_statement(p);
    cm_ast_node *kids[1] = { body };
    return mk_kids(p, CM_AST_DEFAULT, join(kw.range, body->range), kids, 1);
}

// ---------------------------------------------------------------------------
// Iteration: while / do-while / for.
// ---------------------------------------------------------------------------
static cm_ast_node *parse_while(cm_parser *p) {
    cm_token kw = cm_p_advance(p);  // while
    cm_ast_node *cond = parse_paren_expr(p);
    cm_ast_node *body = cm_parse_statement(p);
    cm_ast_node *kids[2] = { cond, body };
    return mk_kids(p, CM_AST_WHILE, join(kw.range, body->range), kids, 2);
}

static cm_ast_node *parse_do(cm_parser *p) {
    cm_token kw = cm_p_advance(p);  // do
    cm_ast_node *body = cm_parse_statement(p);
    (void)cm_p_expect(p, CM_TOK_KW_WHILE, nullptr);
    cm_ast_node *cond = parse_paren_expr(p);
    cm_token semi;
    cm_range end = cond->range;
    if (cm_p_expect(p, CM_TOK_SEMI, &semi)) end = semi.range;
    cm_ast_node *kids[2] = { body, cond };
    return mk_kids(p, CM_AST_DO, join(kw.range, end), kids, 2);
}

// for ( init ; cond ; iter ) body
// The init clause is either a declaration (C99) or an expression-statement; cond
// and iter are optional expressions. Children carry nulls as omitted via the
// fixed 4-slot layout [init, cond, iter, body] using an EMPTY_DECL/NULL_STMT
// placeholder so positions stay stable for sema. We use NULL_STMT placeholders.
static cm_ast_node *parse_for(cm_parser *p) {
    cm_token kw = cm_p_advance(p);  // for
    (void)cm_p_expect(p, CM_TOK_LPAREN, nullptr);

    // for introduces its own scope (C99) for a declaration in the init clause.
    cm_scope_push(p->scope);

    cm_ast_node *init = nullptr;
    if (cm_p_accept(p, CM_TOK_SEMI)) {
        init = nullptr;  // empty init
    } else if (cm_parse_at_decl_specifier(p)) {
        init = cm_parse_declaration(p, /*is_external=*/false);  // consumes ';'
    } else {
        cm_ast_node *e = cm_parse_expr(p);
        cm_token semi;
        cm_range er = e->range;
        if (cm_p_expect(p, CM_TOK_SEMI, &semi)) er = semi.range;
        cm_ast_node *kids[1] = { e };
        init = mk_kids(p, CM_AST_EXPR_STMT, er, kids, 1);
    }

    cm_ast_node *cond = nullptr;
    if (!cm_p_at(p, CM_TOK_SEMI)) cond = cm_parse_expr(p);
    (void)cm_p_expect(p, CM_TOK_SEMI, nullptr);

    cm_ast_node *iter = nullptr;
    if (!cm_p_at(p, CM_TOK_RPAREN)) iter = cm_parse_expr(p);
    (void)cm_p_expect(p, CM_TOK_RPAREN, nullptr);

    cm_ast_node *body = cm_parse_statement(p);

    cm_scope_pop(p->scope);

    // Stable 4-slot layout: [init, cond, iter, body]. Use NULL_STMT placeholders
    // for omitted init/cond/iter so the child positions are fixed for sema.
    cm_range kwr = kw.range;
    cm_ast_node *init_n = init ? init : mk(p, CM_AST_NULL_STMT, kwr);
    cm_ast_node *cond_n = cond ? cond : mk(p, CM_AST_NULL_STMT, kwr);
    cm_ast_node *iter_n = iter ? iter : mk(p, CM_AST_NULL_STMT, kwr);
    cm_ast_node *kids[4] = { init_n, cond_n, iter_n, body };
    return mk_kids(p, CM_AST_FOR, join(kw.range, body->range), kids, 4);
}

// ---------------------------------------------------------------------------
// Jumps: goto (incl. GNU computed goto), continue, break, return.
// ---------------------------------------------------------------------------
static cm_ast_node *parse_goto(cm_parser *p) {
    cm_token kw = cm_p_advance(p);  // goto
    if (cm_p_at(p, CM_TOK_STAR)) {
        // GNU computed goto: goto *expr;
        (void)cm_p_advance(p);
        cm_ast_node *e = cm_parse_expr(p);
        cm_token semi;
        cm_range end = e->range;
        if (cm_p_expect(p, CM_TOK_SEMI, &semi)) end = semi.range;
        cm_ast_node *kids[1] = { e };
        return mk_kids(p, CM_AST_INDIRECT_GOTO, join(kw.range, end), kids, 1);
    }
    cm_token lbl = cm_p_cur(p);
    cm_strid name = CM_STRID_NONE;
    cm_range end = kw.range;
    if (lbl.kind == CM_TOK_IDENT || lbl.kind == CM_TOK_TYPEDEF_NAME) {
        name = lbl.ident;
        end = lbl.range;
        (void)cm_p_advance(p);
    } else {
        cm_p_error(p, lbl.range, "expected a label name after 'goto'");
    }
    cm_token semi;
    if (cm_p_expect(p, CM_TOK_SEMI, &semi)) end = semi.range;
    cm_ast_node *n = mk(p, CM_AST_GOTO, join(kw.range, end));
    n->u.declref.name = name;
    return n;
}

static cm_ast_node *parse_simple_jump(cm_parser *p, cm_ast_kind kind) {
    cm_token kw = cm_p_advance(p);  // break / continue
    cm_token semi;
    cm_range end = kw.range;
    if (cm_p_expect(p, CM_TOK_SEMI, &semi)) end = semi.range;
    return mk(p, kind, join(kw.range, end));
}

static cm_ast_node *parse_return(cm_parser *p) {
    cm_token kw = cm_p_advance(p);  // return
    cm_ast_node *e = nullptr;
    cm_range end = kw.range;
    if (!cm_p_at(p, CM_TOK_SEMI)) {
        e = cm_parse_expr(p);
        end = e->range;
    }
    cm_token semi;
    if (cm_p_expect(p, CM_TOK_SEMI, &semi)) end = semi.range;
    if (e != nullptr) {
        cm_ast_node *kids[1] = { e };
        return mk_kids(p, CM_AST_RETURN, join(kw.range, end), kids, 1);
    }
    return mk(p, CM_AST_RETURN, join(kw.range, end));
}

// ---------------------------------------------------------------------------
// GNU/MS extensions: asm statement and SEH (__try/__except/__finally/__leave).
// Best-effort parse: consume the balanced parenthesized/braced bodies so the
// surrounding statement stream stays in sync. (Full operand modeling is deferred;
// M2 records the node and spans.)
// ---------------------------------------------------------------------------
static void skip_balanced_parens(cm_parser *p) {
    if (!cm_p_at(p, CM_TOK_LPAREN)) return;
    int depth = 0;
    for (;;) {
        cm_token t = cm_p_cur(p);
        if (t.kind == CM_TOK_EOF) return;
        if (t.kind == CM_TOK_LPAREN) depth++;
        else if (t.kind == CM_TOK_RPAREN) {
            (void)cm_p_advance(p);
            if (--depth == 0) return;
            continue;
        }
        (void)cm_p_advance(p);
    }
}

static cm_ast_node *parse_asm_stmt(cm_parser *p) {
    cm_token kw = cm_p_advance(p);  // asm / __asm__
    cm_ast_node *n = mk(p, CM_AST_ASM_STMT, kw.range);
    // Optional qualifiers: volatile / inline / goto.
    for (;;) {
        if (cm_p_accept(p, CM_TOK_KW_VOLATILE)) { n->u.asm_.is_volatile = true; continue; }
        if (cm_p_accept(p, CM_TOK_KW_INLINE))   { n->u.asm_.is_inline = true;  continue; }
        if (cm_p_accept(p, CM_TOK_KW_GOTO))     { n->u.asm_.is_goto = true;    continue; }
        break;
    }
    cm_range end = kw.range;
    if (cm_p_at(p, CM_TOK_LPAREN)) {
        end = cm_p_cur(p).range;
        skip_balanced_parens(p);
    }
    cm_token semi;
    if (cm_p_expect(p, CM_TOK_SEMI, &semi)) end = semi.range;
    n->range = join(kw.range, end);
    return n;
}

static cm_ast_node *parse_seh_try(cm_parser *p) {
    cm_token kw = cm_p_advance(p);  // __try
    cm_ast_node *body = cm_parse_compound(p);
    cm_vec kids;
    cm_vec_init(&kids, sizeof(cm_ast_node *), p->arena);
    CM_VEC_PUSH(&kids, cm_ast_node *, body);
    cm_range end = body->range;
    if (cm_p_accept(p, CM_TOK_KW_EXCEPT)) {
        cm_ast_node *filt = parse_paren_expr(p);
        cm_ast_node *handler = cm_parse_compound(p);
        CM_VEC_PUSH(&kids, cm_ast_node *, filt);
        CM_VEC_PUSH(&kids, cm_ast_node *, handler);
        end = handler->range;
    } else if (cm_p_accept(p, CM_TOK_KW_FINALLY)) {
        cm_ast_node *fin = cm_parse_compound(p);
        CM_VEC_PUSH(&kids, cm_ast_node *, fin);
        end = fin->range;
    } else {
        cm_p_error(p, cm_p_cur(p).range, "expected __except or __finally");
    }
    return mk_kids(p, CM_AST_SEH_TRY, join(kw.range, end),
                   (cm_ast_node *const *)kids.data, (uint32_t)kids.len);
}

// ---------------------------------------------------------------------------
// Labeled statement detection: IDENT ':' (not '::' — that is the C23 attribute
// separator). A label is followed by another statement.
// ---------------------------------------------------------------------------
static cm_ast_node *parse_label(cm_parser *p) {
    cm_token name = cm_p_advance(p);  // identifier
    (void)cm_p_advance(p);            // ':'
    cm_ast_node *body = cm_parse_statement(p);
    cm_ast_node *kids[1] = { body };
    cm_ast_node *n = mk_kids(p, CM_AST_LABEL, join(name.range, body->range),
                             kids, 1);
    n->u.declref.name = name.ident;
    return n;
}

// ---------------------------------------------------------------------------
// The dispatcher.
// ---------------------------------------------------------------------------
cm_ast_node *cm_parse_statement(cm_parser *p) {
    // C23 statement attributes: [[...]] preceding a statement. Parse and attach
    // as a leading kid is out of scope for the seam payload; we parse-and-discard
    // into an ATTR_LIST kid by wrapping. For M2 we attach the attributes to the
    // following statement node's range only (keep structure simple): parse them,
    // then continue. (Other areas own attribute placement on declarations.)
    cm_ast_node *attrs = cm_parse_attributes(p);
    (void)attrs;  // statement-level attributes are recorded by re-spanning below.

    cm_token t = cm_p_cur(p);
    switch (t.kind) {
        case CM_TOK_LBRACE:
            return cm_parse_compound(p);
        case CM_TOK_SEMI: {
            (void)cm_p_advance(p);
            return mk(p, CM_AST_NULL_STMT, t.range);
        }
        case CM_TOK_KW_IF:       return parse_if(p);
        case CM_TOK_KW_SWITCH:   return parse_switch(p);
        case CM_TOK_KW_CASE:     return parse_case(p);
        case CM_TOK_KW_DEFAULT:  return parse_default(p);
        case CM_TOK_KW_WHILE:    return parse_while(p);
        case CM_TOK_KW_DO:       return parse_do(p);
        case CM_TOK_KW_FOR:      return parse_for(p);
        case CM_TOK_KW_GOTO:     return parse_goto(p);
        case CM_TOK_KW_BREAK:    return parse_simple_jump(p, CM_AST_BREAK);
        case CM_TOK_KW_CONTINUE: return parse_simple_jump(p, CM_AST_CONTINUE);
        case CM_TOK_KW_RETURN:   return parse_return(p);
        case CM_TOK_KW_ASM:      return parse_asm_stmt(p);
        case CM_TOK_KW_TRY:      return parse_seh_try(p);
        case CM_TOK_KW_LEAVE: {
            (void)cm_p_advance(p);
            cm_token semi;
            cm_range end = t.range;
            if (cm_p_expect(p, CM_TOK_SEMI, &semi)) end = semi.range;
            return mk(p, CM_AST_SEH_LEAVE, join(t.range, end));
        }
        case CM_TOK_IDENT:
            // Labeled statement: IDENT ':' (but not '::').
            if (cm_p_peek(p, 1).kind == CM_TOK_COLON) {
                return parse_label(p);
            }
            break;
        default:
            break;
    }

    // Expression statement (or a declaration that slipped through — but the
    // declaration-vs-statement fork is decided by the caller / compound loop).
    cm_ast_node *e = cm_parse_expr(p);
    cm_token semi;
    cm_range end = e->range;
    if (cm_p_expect(p, CM_TOK_SEMI, &semi)) end = semi.range;
    cm_ast_node *kids[1] = { e };
    return mk_kids(p, CM_AST_EXPR_STMT, join(e->range, end), kids, 1);
}
