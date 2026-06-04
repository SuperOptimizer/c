// cm_parse_expr.c — the Pratt (precedence-climbing) expression parser (docs/04
// §6.8). Implements cm_parse_expr / cm_parse_assignment_expr /
// cm_parse_constant_expr / cm_parse_expr_bp plus the unary, postfix and primary
// machinery, and the GNU statement-expression / _Generic / va_arg primaries.
//
// M2 is PARSE-ONLY: nodes get correct kinds/structure/ranges; `type` stays
// pending (null). No constant folding, no usual-arithmetic-conversions, no
// undeclared-identifier diagnostics — those are M3 (sema).
#include "cm_parser_internal.h"

// ---------------------------------------------------------------------------
// Binding powers (docs/04 §6.8). Each binary level is (left_bp, right_bp); a
// left-associative operator has left_bp < right_bp so a same-precedence operator
// to the right does not re-bind. Assignment and the conditional are
// right-associative. The numbers only need to be monotonic; gaps are cosmetic.
// ---------------------------------------------------------------------------
enum {
    BP_NONE      = 0,
    BP_COMMA     = 2,    // ,            (handled at the top level explicitly)
    BP_ASSIGN    = 4,    // = += ...     right-assoc
    BP_COND      = 6,    // ?:           right-assoc
    BP_LOGOR     = 8,    // ||
    BP_LOGAND    = 10,   // &&
    BP_BITOR     = 12,   // |
    BP_BITXOR    = 14,   // ^
    BP_BITAND    = 16,   // &
    BP_EQ        = 18,   // == !=
    BP_REL       = 20,   // < > <= >=
    BP_SHIFT     = 22,   // << >>
    BP_ADD       = 24,   // + -
    BP_MUL       = 26,   // * / %
    // unary/cast/postfix bind tighter than any binary level.
    BP_UNARY     = 30,
    BP_POSTFIX   = 32,
};

// Left binding power of a binary/ternary/assignment operator, or BP_NONE if `k`
// is not an infix operator. Assignment and comma are handled specially in the
// loop, so they return their level here only for completeness.
static int infix_lbp(cm_tokkind k) {
    switch (k) {
        case CM_TOK_STAR: case CM_TOK_SLASH: case CM_TOK_PERCENT: return BP_MUL;
        case CM_TOK_PLUS: case CM_TOK_MINUS:                      return BP_ADD;
        case CM_TOK_LSHIFT: case CM_TOK_RSHIFT:                   return BP_SHIFT;
        case CM_TOK_LT: case CM_TOK_GT: case CM_TOK_LE: case CM_TOK_GE:
            return BP_REL;
        case CM_TOK_EQEQ: case CM_TOK_NE:                         return BP_EQ;
        case CM_TOK_AMP:                                          return BP_BITAND;
        case CM_TOK_CARET:                                        return BP_BITXOR;
        case CM_TOK_PIPE:                                         return BP_BITOR;
        case CM_TOK_AMPAMP:                                       return BP_LOGAND;
        case CM_TOK_PIPEPIPE:                                     return BP_LOGOR;
        case CM_TOK_QUESTION:                                     return BP_COND;
        case CM_TOK_EQ: case CM_TOK_PLUSEQ: case CM_TOK_MINUSEQ:
        case CM_TOK_STAREQ: case CM_TOK_SLASHEQ: case CM_TOK_PERCENTEQ:
        case CM_TOK_AMPEQ: case CM_TOK_PIPEEQ: case CM_TOK_CARETEQ:
        case CM_TOK_LSHIFTEQ: case CM_TOK_RSHIFTEQ:               return BP_ASSIGN;
        default:                                                  return BP_NONE;
    }
}

static bool is_assign_op(cm_tokkind k) {
    switch (k) {
        case CM_TOK_EQ: case CM_TOK_PLUSEQ: case CM_TOK_MINUSEQ:
        case CM_TOK_STAREQ: case CM_TOK_SLASHEQ: case CM_TOK_PERCENTEQ:
        case CM_TOK_AMPEQ: case CM_TOK_PIPEEQ: case CM_TOK_CARETEQ:
        case CM_TOK_LSHIFTEQ: case CM_TOK_RSHIFTEQ: return true;
        default: return false;
    }
}

// ---------------------------------------------------------------------------
// Small node helpers.
// ---------------------------------------------------------------------------
static cm_ast_node *mk(cm_parser *p, cm_ast_kind k, cm_range r) {
    return cm_ast_new(p->ast, k, r);
}

static cm_ast_node *mk_kids(cm_parser *p, cm_ast_kind k, cm_range r,
                            cm_ast_node *const *kids, uint32_t n) {
    return cm_ast_new_n(p->ast, k, r, kids, n);
}

static cm_range join(cm_range a, cm_range b) { return cm_range_hull(a, b); }

// ---------------------------------------------------------------------------
// Forward decls (file-local).
// ---------------------------------------------------------------------------
static cm_ast_node *parse_unary(cm_parser *p);
static cm_ast_node *parse_postfix(cm_parser *p, cm_ast_node *prim);
static cm_ast_node *parse_primary(cm_parser *p);

// ---------------------------------------------------------------------------
// GNU builtins whose argument grammar is NOT the ordinary expression-list: they
// take type-names (which the expression parser cannot accept positionally).
// These are spelled as plain identifiers (not keywords), so we detect them by
// name at primary-expression position when followed by '('. Returns nullptr if
// `name` is not one of these special forms (caller falls back to a DECLREF).
//
//   __builtin_offsetof(T, member-designator)
//       -> ((unsigned long)&((T*)0)->member-designator)  [reuses member-offset]
//   __builtin_types_compatible_p(T1, T2)  -> CM_AST_CALL carrying two TYPE_EXPR
//   __builtin_choose_expr(ICE, a, b)      -> CM_AST_CALL of three exprs (the
//       unchosen arm is parsed but sema does not type it)
// ---------------------------------------------------------------------------
static bool name_is(cm_parser *p, cm_strid id, const char *lit) {
    // Compare interned ids (cm_intern_cstr returns the canonical id for `lit`).
    return id != CM_STRID_NONE && id == cm_intern_cstr(p->in, lit);
}

// Parse the offsetof member-designator chain (.a, .a.b, .a[3].c) as a postfix
// chain hung off `base` (which is the synthesized lvalue ((T*)0)->FIRST). The
// leading member is required; subsequent `.` and `[]` are optional.
static cm_ast_node *parse_offsetof_designator(cm_parser *p, cm_ast_node *base) {
    // First designator member is mandatory and uses '->' semantics via `base`,
    // which is already the deref of the null T*; we model it as a '.' member.
    for (;;) {
        cm_token t = cm_p_cur(p);
        if (t.kind == CM_TOK_DOT || t.kind == CM_TOK_IDENT ||
            t.kind == CM_TOK_TYPEDEF_NAME) {
            // Accept an optional leading '.' (designators after the first), then
            // the member name.
            (void)cm_p_accept(p, CM_TOK_DOT);
            cm_token nm = cm_p_cur(p);
            cm_range end = nm.range;
            cm_strid member = CM_STRID_NONE;
            if (nm.kind == CM_TOK_IDENT || nm.kind == CM_TOK_TYPEDEF_NAME) {
                member = nm.ident; (void)cm_p_advance(p);
            } else { cm_p_error(p, nm.range, "expected a member name"); }
            cm_ast_node *kids[1] = { base };
            cm_ast_node *n = mk_kids(p, CM_AST_MEMBER, join(base->range, end),
                                     kids, 1);
            n->u.member.member = member; n->u.member.arrow = false;
            base = n;
        } else if (t.kind == CM_TOK_LBRACKET) {
            (void)cm_p_advance(p);
            cm_ast_node *idx = cm_parse_expr(p);
            cm_token rb; cm_range end = idx->range;
            if (cm_p_expect(p, CM_TOK_RBRACKET, &rb)) end = rb.range;
            cm_ast_node *kids[2] = { base, idx };
            base = mk_kids(p, CM_AST_ARRAY_SUB, join(base->range, end), kids, 2);
        } else {
            break;
        }
    }
    return base;
}

static cm_ast_node *parse_builtin_typearg_form(cm_parser *p, cm_strid name) {
    bool is_offsetof  = name_is(p, name, "__builtin_offsetof");
    bool is_typecompat = name_is(p, name, "__builtin_types_compatible_p");
    bool is_choose    = name_is(p, name, "__builtin_choose_expr");
    if (!is_offsetof && !is_typecompat && !is_choose) return nullptr;
    if (cm_p_peek(p, 1).kind != CM_TOK_LPAREN) return nullptr;

    cm_range start = cm_p_cur(p).range;
    (void)cm_p_advance(p);                       // consume the builtin identifier
    if (!cm_p_expect(p, CM_TOK_LPAREN, nullptr))
        return cm_ast_error(p->ast, start);

    if (is_offsetof) {
        // __builtin_offsetof(T, designator): a CM_AST_OFFSETOF carrying the
        // record TYPE_EXPR (kid 0) and a member-designator chain (kid 1) built as
        // an ordinary MEMBER/ARRAY_SUB tree rooted at the TYPE_EXPR. Sema computes
        // the constant byte offset from the record layout (reusing find_member).
        cm_type *ty = nullptr; cm_range tyr = cm_p_cur(p).range;
        (void)cm_parse_type_name(p, &ty, &tyr);
        (void)cm_p_expect(p, CM_TOK_COMMA, nullptr);
        cm_ast_node *texpr = mk(p, CM_AST_TYPE_EXPR, tyr); texpr->type = ty;
        // The designator chain is an ordinary MEMBER/ARRAY_SUB tree whose
        // innermost base is `texpr`; OFFSETOF carries that single chain as kid 0.
        cm_ast_node *desig = parse_offsetof_designator(p, texpr);
        cm_token rp; cm_range end = desig->range;
        if (cm_p_expect(p, CM_TOK_RPAREN, &rp)) end = rp.range;
        return mk_kids(p, CM_AST_OFFSETOF, join(start, end),
                       (cm_ast_node *const[]){ desig }, 1);
    }

    // types_compatible_p / choose_expr share the call-shape; build a CALL whose
    // callee is a DECLREF to the builtin name so sema's builtin dispatch fires.
    cm_ast_node *callee = mk(p, CM_AST_DECLREF, start);
    callee->u.declref.name = name;
    cm_vec args; cm_vec_init(&args, sizeof(cm_ast_node *), p->arena);
    CM_VEC_PUSH(&args, cm_ast_node *, callee);

    if (is_typecompat) {
        for (int i = 0; i < 2; i++) {
            cm_type *ty = nullptr; cm_range tyr = cm_p_cur(p).range;
            (void)cm_parse_type_name(p, &ty, &tyr);
            cm_ast_node *te = mk(p, CM_AST_TYPE_EXPR, tyr); te->type = ty;
            CM_VEC_PUSH(&args, cm_ast_node *, te);
            if (i == 0) (void)cm_p_expect(p, CM_TOK_COMMA, nullptr);
        }
    } else { // choose_expr(ICE, a, b)
        for (int i = 0; i < 3; i++) {
            cm_ast_node *a = cm_parse_assignment_expr(p);
            CM_VEC_PUSH(&args, cm_ast_node *, a);
            if (i < 2) (void)cm_p_expect(p, CM_TOK_COMMA, nullptr);
        }
    }
    cm_token rp; cm_range end = start;
    if (cm_p_expect(p, CM_TOK_RPAREN, &rp)) end = rp.range;
    return mk_kids(p, CM_AST_CALL, join(start, end),
                   (cm_ast_node *const *)args.data, (uint32_t)args.len);
}
static cm_ast_node *parse_stmt_expr(cm_parser *p);

// ---------------------------------------------------------------------------
// Argument lists / initializer-friendly assignment sequences.
// ---------------------------------------------------------------------------
// Parse a (possibly empty) comma-separated assignment-expr list up to (but not
// consuming) RPAREN. Results pushed onto `out`.
static void parse_arg_list(cm_parser *p, cm_vec *out) {
    if (cm_p_at(p, CM_TOK_RPAREN)) return;
    for (;;) {
        cm_ast_node *a = cm_parse_assignment_expr(p);
        CM_VEC_PUSH(out, cm_ast_node *, a);
        if (!cm_p_accept(p, CM_TOK_COMMA)) break;
        // A trailing comma before ')' is malformed; stop to let the caller report
        // the missing ')'. (Permissive recovery: don't loop forever.)
        if (cm_p_at(p, CM_TOK_RPAREN)) break;
    }
}

// ---------------------------------------------------------------------------
// Primary expressions (docs/04 §6.8): identifiers, literals, parenthesized
// expressions, casts/compound-literals, GNU statement-expressions, _Generic,
// __builtin_va_arg, __real__/__imag__ are handled in unary.
// ---------------------------------------------------------------------------
static cm_ast_node *parse_primary(cm_parser *p) {
    cm_token t = cm_p_cur(p);
    switch (t.kind) {
        case CM_TOK_INT_LIT: {
            (void)cm_p_advance(p);
            cm_ast_node *n = mk(p, CM_AST_INT_LIT, t.range);
            n->u.lit = t.lit;
            return n;
        }
        case CM_TOK_FLOAT_LIT: {
            (void)cm_p_advance(p);
            cm_ast_node *n = mk(p, CM_AST_FLOAT_LIT, t.range);
            n->u.lit = t.lit;
            return n;
        }
        case CM_TOK_CHAR_LIT: {
            (void)cm_p_advance(p);
            cm_ast_node *n = mk(p, CM_AST_CHAR_LIT, t.range);
            n->u.lit = t.lit;
            return n;
        }
        case CM_TOK_STRING_LIT: {
            (void)cm_p_advance(p);
            cm_ast_node *n = mk(p, CM_AST_STRING_LIT, t.range);
            n->u.lit = t.lit;
            return n;
        }
        case CM_TOK_KW_TRUE:
        case CM_TOK_KW_FALSE: {
            (void)cm_p_advance(p);
            cm_ast_node *n = mk(p, CM_AST_BOOL_LIT, t.range);
            n->u.bool_value = (t.kind == CM_TOK_KW_TRUE);
            return n;
        }
        case CM_TOK_KW_NULLPTR: {
            (void)cm_p_advance(p);
            return mk(p, CM_AST_NULLPTR, t.range);
        }
        case CM_TOK_IDENT:
        case CM_TOK_TYPEDEF_NAME: {
            // GNU builtins with a type-name argument grammar (offsetof /
            // types_compatible_p / choose_expr) are spelled as plain identifiers;
            // intercept them here before the ordinary expression-list call parse.
            if (t.kind == CM_TOK_IDENT) {
                cm_ast_node *bi = parse_builtin_typearg_form(p, t.ident);
                if (bi) return bi;
            }
            // A typedef-name used in expression position is still a (mis)use of a
            // name; record a DECLREF and let sema decide. (Parse-only.)
            (void)cm_p_advance(p);
            cm_ast_node *n = mk(p, CM_AST_DECLREF, t.range);
            n->u.declref.name = t.ident;
            return n;
        }
        case CM_TOK_KW_GENERIC_:
            return cm_parse_generic(p);
        case CM_TOK_KW_BUILTIN_VA_ARG: {
            // __builtin_va_arg ( assignment-expr , type-name )
            cm_range start = t.range;
            (void)cm_p_advance(p);
            if (!cm_p_expect(p, CM_TOK_LPAREN, nullptr))
                return cm_ast_error(p->ast, start);
            cm_ast_node *ap = cm_parse_assignment_expr(p);
            (void)cm_p_expect(p, CM_TOK_COMMA, nullptr);
            cm_type *ty = nullptr;
            cm_range tyr = cm_p_cur(p).range;
            (void)cm_parse_type_name(p, &ty, &tyr);
            cm_token rp;
            cm_range end = tyr;
            if (cm_p_expect(p, CM_TOK_RPAREN, &rp)) end = rp.range;
            cm_ast_node *texpr = mk(p, CM_AST_TYPE_EXPR, tyr);
            texpr->type = ty;
            cm_ast_node *kids[2] = { ap, texpr };
            return mk_kids(p, CM_AST_VA_ARG, join(start, end), kids, 2);
        }
        case CM_TOK_LPAREN: {
            // Could be: ( expr )  |  ( type-name ) cast/compound-literal  |
            // ( { ... } ) statement-expression.
            if (cm_p_peek(p, 1).kind == CM_TOK_LBRACE) {
                // GNU statement-expression as a primary.
                return parse_stmt_expr(p);
            }
            if (cm_parse_at_type_name(p)) {
                // Handled in parse_unary's cast path; reaching here means a
                // compound literal: ( type-name ) { init-list }.
                cm_range start = t.range;
                (void)cm_p_advance(p);  // '('
                cm_type *ty = nullptr;
                cm_range tyr = cm_p_cur(p).range;
                (void)cm_parse_type_name(p, &ty, &tyr);
                (void)cm_p_expect(p, CM_TOK_RPAREN, nullptr);
                cm_ast_node *init = cm_parse_initializer(p);  // expects '{'
                cm_ast_node *texpr = mk(p, CM_AST_TYPE_EXPR, tyr);
                texpr->type = ty;
                cm_ast_node *kids[2] = { texpr, init };
                cm_ast_node *n = mk_kids(p, CM_AST_COMPOUND_LIT,
                                         join(start, init->range), kids, 2);
                return n;
            }
            // Plain parenthesized expression. Span includes the parens.
            cm_range start = t.range;
            (void)cm_p_advance(p);
            cm_ast_node *inner = cm_parse_expr(p);
            cm_token rp;
            cm_range end = inner->range;
            if (cm_p_expect(p, CM_TOK_RPAREN, &rp)) end = rp.range;
            // Keep the node but widen its range to the parens for diagnostics.
            inner->range = join(start, end);
            return inner;
        }
        default:
            break;
    }
    cm_p_error(p, t.range, "expected an expression");
    // Do not consume: let the caller's recovery decide. Returning an error node
    // with the current span lets postfix/binary loops terminate.
    return cm_ast_error(p->ast, t.range);
}

// ---------------------------------------------------------------------------
// Postfix: f(args)  a[i]  a.b  a->b  a++  a--
// ---------------------------------------------------------------------------
static cm_ast_node *parse_postfix(cm_parser *p, cm_ast_node *e) {
    for (;;) {
        cm_token t = cm_p_cur(p);
        switch (t.kind) {
            case CM_TOK_LPAREN: {
                (void)cm_p_advance(p);
                cm_vec args;
                cm_vec_init(&args, sizeof(cm_ast_node *), p->arena);
                CM_VEC_PUSH(&args, cm_ast_node *, e);  // callee is kid 0
                parse_arg_list(p, &args);
                cm_token rp;
                cm_range end = t.range;
                if (cm_p_expect(p, CM_TOK_RPAREN, &rp)) end = rp.range;
                e = mk_kids(p, CM_AST_CALL, join(e->range, end),
                            (cm_ast_node *const *)args.data, (uint32_t)args.len);
                break;
            }
            case CM_TOK_LBRACKET: {
                (void)cm_p_advance(p);
                cm_ast_node *idx = cm_parse_expr(p);
                cm_token rb;
                cm_range end = idx->range;
                if (cm_p_expect(p, CM_TOK_RBRACKET, &rb)) end = rb.range;
                cm_ast_node *kids[2] = { e, idx };
                e = mk_kids(p, CM_AST_ARRAY_SUB, join(e->range, end), kids, 2);
                break;
            }
            case CM_TOK_DOT:
            case CM_TOK_ARROW: {
                bool arrow = (t.kind == CM_TOK_ARROW);
                (void)cm_p_advance(p);
                cm_token nm = cm_p_cur(p);
                cm_range end = t.range;
                cm_strid member = CM_STRID_NONE;
                if (nm.kind == CM_TOK_IDENT || nm.kind == CM_TOK_TYPEDEF_NAME) {
                    member = nm.ident;
                    end = nm.range;
                    (void)cm_p_advance(p);
                } else {
                    cm_p_error(p, nm.range, "expected a member name after '.'/'->'");
                }
                cm_ast_node *kids[1] = { e };
                cm_ast_node *n = mk_kids(p, CM_AST_MEMBER, join(e->range, end),
                                         kids, 1);
                n->u.member.member = member;
                n->u.member.arrow = arrow;
                e = n;
                break;
            }
            case CM_TOK_PLUSPLUS:
            case CM_TOK_MINUSMINUS: {
                (void)cm_p_advance(p);
                cm_ast_node *kids[1] = { e };
                cm_ast_node *n = mk_kids(p, CM_AST_UNARY, join(e->range, t.range),
                                         kids, 1);
                n->u.unary.op = t.kind;
                n->u.unary.is_postfix = true;
                e = n;
                break;
            }
            default:
                return e;
        }
    }
}

// ---------------------------------------------------------------------------
// sizeof / _Alignof operand: either ( type-name ) or a unary-expression.
// ---------------------------------------------------------------------------
static cm_ast_node *parse_sizeof_alignof(cm_parser *p, bool is_alignof) {
    cm_token kw = cm_p_advance(p);  // sizeof / _Alignof / alignof
    cm_ast_kind kind = is_alignof ? CM_AST_ALIGNOF : CM_AST_SIZEOF;

    // _Alignof always takes a parenthesized type-name. sizeof can take either an
    // expression or a parenthesized type-name; the type-name form needs lookahead.
    if (cm_p_at(p, CM_TOK_LPAREN) && cm_parse_at_type_name(p)) {
        (void)cm_p_advance(p);  // '('
        cm_type *ty = nullptr;
        cm_range tyr = cm_p_cur(p).range;
        (void)cm_parse_type_name(p, &ty, &tyr);
        cm_token rp;
        cm_range end = tyr;
        if (cm_p_expect(p, CM_TOK_RPAREN, &rp)) end = rp.range;
        // GNU: sizeof(type){...} compound-literal is actually a sizeof of an
        // expression; but standard sizeof(type) takes the type. We treat a brace
        // immediately after as a compound-literal operand (sizeof expr).
        if (!is_alignof && cm_p_at(p, CM_TOK_LBRACE)) {
            cm_ast_node *init = cm_parse_initializer(p);
            cm_ast_node *texpr = mk(p, CM_AST_TYPE_EXPR, tyr);
            texpr->type = ty;
            cm_ast_node *clkids[2] = { texpr, init };
            cm_ast_node *cl = mk_kids(p, CM_AST_COMPOUND_LIT,
                                      join(tyr, init->range), clkids, 2);
            cm_ast_node *op = parse_postfix(p, cl);
            cm_ast_node *kids[1] = { op };
            return mk_kids(p, kind, join(kw.range, op->range), kids, 1);
        }
        cm_ast_node *texpr = mk(p, CM_AST_TYPE_EXPR, tyr);
        texpr->type = ty;
        cm_ast_node *kids[1] = { texpr };
        return mk_kids(p, kind, join(kw.range, end), kids, 1);
    }
    // sizeof unary-expression.
    cm_ast_node *operand = parse_unary(p);
    cm_ast_node *kids[1] = { operand };
    return mk_kids(p, kind, join(kw.range, operand->range), kids, 1);
}

// ---------------------------------------------------------------------------
// Unary (docs/04 §6.8): prefix ++/--, & * + - ~ !, sizeof, _Alignof, casts,
// GNU &&label, __real__/__imag__, __extension__.
// ---------------------------------------------------------------------------
static cm_ast_node *parse_unary_inner(cm_parser *p);

// Recursion-depth guard wrapper: `*****x`, `----x`, casts and __extension__ all
// re-enter parse_unary, so bound the chain here (docs/04 §6.9).
static cm_ast_node *parse_unary(cm_parser *p) {
    if (!cm_p_enter(p, cm_p_cur(p).range)) {
        return cm_ast_error(p->ast, cm_p_cur(p).range);
    }
    cm_ast_node *n = parse_unary_inner(p);
    cm_p_leave(p);
    return n;
}

static cm_ast_node *parse_unary_inner(cm_parser *p) {
    cm_token t = cm_p_cur(p);
    switch (t.kind) {
        case CM_TOK_PLUSPLUS:
        case CM_TOK_MINUSMINUS: {
            (void)cm_p_advance(p);
            cm_ast_node *operand = parse_unary(p);
            cm_ast_node *kids[1] = { operand };
            cm_ast_node *n = mk_kids(p, CM_AST_UNARY, join(t.range, operand->range),
                                     kids, 1);
            n->u.unary.op = t.kind;
            n->u.unary.is_postfix = false;
            return n;
        }
        case CM_TOK_AMP:
        case CM_TOK_STAR:
        case CM_TOK_PLUS:
        case CM_TOK_MINUS:
        case CM_TOK_TILDE:
        case CM_TOK_BANG: {
            (void)cm_p_advance(p);
            cm_ast_node *operand = parse_unary(p);  // cast-expr; cast is in unary
            cm_ast_node *kids[1] = { operand };
            cm_ast_node *n = mk_kids(p, CM_AST_UNARY, join(t.range, operand->range),
                                     kids, 1);
            n->u.unary.op = t.kind;
            n->u.unary.is_postfix = false;
            return n;
        }
        case CM_TOK_AMPAMP: {
            // GNU computed-goto label address: &&label.
            (void)cm_p_advance(p);
            cm_token lbl = cm_p_cur(p);
            cm_range end = t.range;
            cm_strid name = CM_STRID_NONE;
            if (lbl.kind == CM_TOK_IDENT || lbl.kind == CM_TOK_TYPEDEF_NAME) {
                name = lbl.ident;
                end = lbl.range;
                (void)cm_p_advance(p);
            } else {
                cm_p_error(p, lbl.range, "expected a label name after '&&'");
            }
            cm_ast_node *n = mk(p, CM_AST_LABEL_ADDR, join(t.range, end));
            n->u.declref.name = name;
            return n;
        }
        case CM_TOK_KW_REAL_GNU:
        case CM_TOK_KW_IMAG_GNU: {
            (void)cm_p_advance(p);
            cm_ast_node *operand = parse_unary(p);
            cm_ast_node *kids[1] = { operand };
            cm_ast_node *n = mk_kids(p, CM_AST_UNARY, join(t.range, operand->range),
                                     kids, 1);
            n->u.unary.op = t.kind;
            n->u.unary.is_postfix = false;
            return n;
        }
        case CM_TOK_KW_EXTENSION: {
            // __extension__ just suppresses pedantic diagnostics; pass through.
            (void)cm_p_advance(p);
            return parse_unary(p);
        }
        case CM_TOK_KW_SIZEOF:
            return parse_sizeof_alignof(p, /*is_alignof=*/false);
        case CM_TOK_KW_ALIGNOF_:
        case CM_TOK_KW_ALIGNOF:
            return parse_sizeof_alignof(p, /*is_alignof=*/true);
        case CM_TOK_LPAREN: {
            // Cast vs. parenthesized-expression vs. compound-literal.
            if (cm_p_peek(p, 1).kind != CM_TOK_LBRACE && cm_parse_at_type_name(p)) {
                cm_range start = t.range;
                (void)cm_p_advance(p);  // '('
                cm_type *ty = nullptr;
                cm_range tyr = cm_p_cur(p).range;
                (void)cm_parse_type_name(p, &ty, &tyr);
                (void)cm_p_expect(p, CM_TOK_RPAREN, nullptr);
                if (cm_p_at(p, CM_TOK_LBRACE)) {
                    // Compound literal: (type){init}. Then allow postfix.
                    cm_ast_node *init = cm_parse_initializer(p);
                    cm_ast_node *texpr = mk(p, CM_AST_TYPE_EXPR, tyr);
                    texpr->type = ty;
                    cm_ast_node *clkids[2] = { texpr, init };
                    cm_ast_node *cl = mk_kids(p, CM_AST_COMPOUND_LIT,
                                              join(start, init->range), clkids, 2);
                    return parse_postfix(p, cl);
                }
                // True cast: (type)cast-expr.
                cm_ast_node *operand = parse_unary(p);
                cm_ast_node *texpr = mk(p, CM_AST_TYPE_EXPR, tyr);
                texpr->type = ty;
                cm_ast_node *kids[2] = { texpr, operand };
                cm_ast_node *n = mk_kids(p, CM_AST_CAST,
                                         join(start, operand->range), kids, 2);
                return n;
            }
            // Not a type-name: fall through to primary (parenthesized expr or
            // statement-expression), then postfix.
            break;
        }
        default:
            break;
    }
    cm_ast_node *prim = parse_primary(p);
    return parse_postfix(p, prim);
}

// ---------------------------------------------------------------------------
// The Pratt core (docs/04 §6.8). Parses an expression whose operators all bind
// at least `min_bp`. Handles binary, the conditional, and assignment.
// ---------------------------------------------------------------------------
cm_ast_node *cm_parse_expr_bp(cm_parser *p, int min_bp) {
    // Recursion-depth guard: every nested sub-expression (parens, binary, cond,
    // assignment, casts) re-enters here, so this is the chokepoint that bounds
    // pathological `(((...` / deeply nested expression nesting (docs/04 §6.9).
    if (!cm_p_enter(p, cm_p_cur(p).range)) {
        return cm_ast_error(p->ast, cm_p_cur(p).range);
    }
    cm_ast_node *lhs = parse_unary(p);

    for (;;) {
        if (cm_p_fatal(p)) break;
        cm_token op = cm_p_cur(p);
        int lbp = infix_lbp(op.kind);
        if (lbp == BP_NONE || lbp < min_bp) break;

        if (op.kind == CM_TOK_QUESTION) {
            // Conditional (right-assoc). a ? b : c  and GNU a ?: c.
            (void)cm_p_advance(p);
            cm_ast_node *then_e = nullptr;
            if (!cm_p_at(p, CM_TOK_COLON)) {
                then_e = cm_parse_expr(p);  // full expr allowed between ? and :
            }
            (void)cm_p_expect(p, CM_TOK_COLON, nullptr);
            // else branch is a conditional-expr (binds at BP_COND for right-assoc)
            cm_ast_node *else_e = cm_parse_expr_bp(p, BP_COND);
            cm_ast_node *kids[3];
            uint32_t nk = 0;
            kids[nk++] = lhs;
            if (then_e != nullptr) kids[nk++] = then_e;  // omitted => GNU ?:
            kids[nk++] = else_e;
            lhs = mk_kids(p, CM_AST_COND,
                          join(lhs->range, else_e->range), kids, nk);
            continue;
        }

        if (is_assign_op(op.kind)) {
            // Right-associative; only valid at min_bp <= BP_ASSIGN.
            (void)cm_p_advance(p);
            cm_ast_node *rhs = cm_parse_expr_bp(p, BP_ASSIGN);
            cm_ast_node *kids[2] = { lhs, rhs };
            cm_ast_node *n = mk_kids(p, CM_AST_ASSIGN,
                                     join(lhs->range, rhs->range), kids, 2);
            n->u.binop.op = op.kind;
            lhs = n;
            continue;
        }

        // Left-associative binary: parse the rhs at lbp+1.
        (void)cm_p_advance(p);
        cm_ast_node *rhs = cm_parse_expr_bp(p, lbp + 1);
        cm_ast_node *kids[2] = { lhs, rhs };
        cm_ast_node *n = mk_kids(p, CM_AST_BINARY,
                                 join(lhs->range, rhs->range), kids, 2);
        n->u.binop.op = op.kind;
        lhs = n;
    }
    cm_p_leave(p);
    return lhs;
}

// ---------------------------------------------------------------------------
// Public expression entry points.
// ---------------------------------------------------------------------------
cm_ast_node *cm_parse_assignment_expr(cm_parser *p) {
    return cm_parse_expr_bp(p, BP_ASSIGN);
}

cm_ast_node *cm_parse_constant_expr(cm_parser *p) {
    // A constant-expression is a conditional-expression (no comma, no assignment).
    return cm_parse_expr_bp(p, BP_COND);
}

cm_ast_node *cm_parse_expr(cm_parser *p) {
    // Full expression: the comma operator at the top.
    cm_ast_node *e = cm_parse_assignment_expr(p);
    while (cm_p_at(p, CM_TOK_COMMA)) {
        (void)cm_p_advance(p);
        cm_ast_node *rhs = cm_parse_assignment_expr(p);
        cm_ast_node *kids[2] = { e, rhs };
        e = mk_kids(p, CM_AST_COMMA, join(e->range, rhs->range), kids, 2);
    }
    return e;
}

// ---------------------------------------------------------------------------
// GNU statement-expression: ( { declaration-or-statement... } ) as a primary.
// The value is that of the last statement (sema's job). We reuse cm_parse_compound
// for the braces and wrap it in a STMT_EXPR.
// ---------------------------------------------------------------------------
static cm_ast_node *parse_stmt_expr(cm_parser *p) {
    cm_token lp = cm_p_advance(p);  // '('
    cm_ast_node *body = cm_parse_compound(p);  // expects '{'..'}'
    cm_token rp;
    cm_range end = body->range;
    if (cm_p_expect(p, CM_TOK_RPAREN, &rp)) end = rp.range;
    cm_ast_node *kids[1] = { body };
    cm_ast_node *n = mk_kids(p, CM_AST_STMT_EXPR, join(lp.range, end), kids, 1);
    return parse_postfix(p, n);
}
