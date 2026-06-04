// cm_parse_init.c — initializers (docs/04 §6.4).
//
// AREA C. Implements cm_parse_initializer:
//   * a scalar initializer is an assignment-expression;
//   * a braced initializer is `{ initializer-list ,? }` -> CM_AST_INIT_LIST;
//   * a list element may carry a designation:
//       .field            -> CM_AST_DESIGNATOR_FIELD
//       [ const-expr ]     -> CM_AST_DESIGNATOR_INDEX
//       [ lo ... hi ]      -> CM_AST_DESIGNATOR_INDEX (GNU range; is_range via kids)
//     a designated element is wrapped in CM_AST_DESIGNATED_INIT whose kids are the
//     designator chain followed by the (recursively parsed) initializer.
//
// Compound literals `(type){ ... }` are detected by the cast/primary path in the
// expression area; that path parses the type-name and then calls cm_parse_initializer
// to read the `{ ... }` body, wrapping the pair in CM_AST_COMPOUND_LIT. The braced
// list machinery therefore lives entirely here.
//
// M2 is parse-only: no nesting/type-shape checking, no constant folding of
// indices, no excess-initializer diagnostics — sema (M3) owns all of that.
#include "cm_parser_internal.h"

// Parse one designator (the cursor is at '.' or '['). Returns the designator node,
// or null if the cursor is not at a designator.
static cm_ast_node *parse_designator(cm_parser *p) {
    cm_token start = cm_p_cur(p);

    if (start.kind == CM_TOK_DOT) {
        (void)cm_p_advance(p);
        cm_token name = cm_p_cur(p);
        cm_strid field = CM_STRID_NONE;
        if (name.kind == CM_TOK_IDENT || name.kind == CM_TOK_TYPEDEF_NAME) {
            field = name.ident;
            (void)cm_p_advance(p);
        } else {
            cm_p_error(p, name.range, "expected field name after '.'");
        }
        cm_range r = cm_range_hull(start.range, cm_p_cur(p).range);
        cm_ast_node *d = cm_ast_new(p->ast, CM_AST_DESIGNATOR_FIELD, r);
        d->u.declref.name = field;
        return d;
    }

    if (start.kind == CM_TOK_LBRACKET) {
        (void)cm_p_advance(p);
        cm_ast_node *lo = cm_parse_constant_expr(p);

        bool is_range = false;
        cm_ast_node *hi = nullptr;
        if (cm_p_accept(p, CM_TOK_ELLIPSIS)) {   // GNU array-range designator
            is_range = true;
            hi = cm_parse_constant_expr(p);
        }

        if (!cm_p_expect(p, CM_TOK_RBRACKET, nullptr)) cm_p_recover_to_sync(p);

        cm_range r = cm_range_hull(start.range, cm_p_cur(p).range);
        cm_ast_node *d = cm_ast_new(p->ast, CM_AST_DESIGNATOR_INDEX, r);
        d->u.case_.is_range = is_range;
        if (is_range) {
            cm_ast_node *kids[2] = { lo, hi };
            cm_ast_set_kids(p->ast, d, kids, 2);
        } else {
            cm_ast_node *kids[1] = { lo };
            cm_ast_set_kids(p->ast, d, kids, 1);
        }
        return d;
    }

    return nullptr;
}

// Parse one initializer-list element, which may begin with a designation.
static cm_ast_node *parse_init_element(cm_parser *p) {
    // A designation is a run of designators terminated by '='.
    if (cm_p_at(p, CM_TOK_DOT) || cm_p_at(p, CM_TOK_LBRACKET)) {
        cm_token start = cm_p_cur(p);
        cm_vec desigs;
        cm_vec_init(&desigs, sizeof(cm_ast_node *), p->arena);

        while (cm_p_at(p, CM_TOK_DOT) || cm_p_at(p, CM_TOK_LBRACKET)) {
            cm_ast_node *d = parse_designator(p);
            if (d == nullptr) break;
            CM_VEC_PUSH(&desigs, cm_ast_node *, d);
        }

        // C and GNU both require '=' after the designator chain (GNU also allows
        // the obsolete `.field value` / `[i] value` form without '=', which we
        // accept by treating a missing '=' as optional).
        (void)cm_p_accept(p, CM_TOK_EQ);

        cm_ast_node *init = cm_parse_initializer(p);
        CM_VEC_PUSH(&desigs, cm_ast_node *, init);

        cm_range r = cm_range_hull(start.range, init->range);
        cm_ast_node *di = cm_ast_new(p->ast, CM_AST_DESIGNATED_INIT, r);
        cm_ast_set_kids(p->ast, di, (cm_ast_node *const *)desigs.data,
                        (uint32_t)desigs.len);
        return di;
    }

    return cm_parse_initializer(p);
}

cm_ast_node *cm_parse_initializer(cm_parser *p) {
    if (!cm_p_at(p, CM_TOK_LBRACE)) {
        // Scalar initializer: a single assignment-expression.
        return cm_parse_assignment_expr(p);
    }

    cm_token open = cm_p_cur(p);
    // Recursion-depth guard: nested brace-initializers `{{{...}}}` recurse here.
    // On overflow, skip the body best-effort instead of descending (docs/04 §6.9).
    bool entered = cm_p_enter(p, open.range);
    (void)cm_p_advance(p);  // '{'

    cm_vec elems;
    cm_vec_init(&elems, sizeof(cm_ast_node *), p->arena);

    while (entered && !cm_p_at(p, CM_TOK_RBRACE) && !cm_p_at(p, CM_TOK_EOF)) {
        uint64_t before = cm_p_consumed(p);

        cm_ast_node *e = parse_init_element(p);
        CM_VEC_PUSH(&elems, cm_ast_node *, e);

        if (!cm_p_accept(p, CM_TOK_COMMA)) break;  // no comma => list ends

        // Guard against a non-consuming element (recovery) spinning forever. Use
        // the monotone consumed-token count, not source-location equality (macro
        // expansion tokens share definition locations).
        if (cm_p_consumed(p) == before &&
            !cm_p_at(p, CM_TOK_RBRACE) && !cm_p_at(p, CM_TOK_EOF)) {
            (void)cm_p_advance(p);
        }
    }

    if (entered) cm_p_leave(p);

    cm_token close = cm_p_cur(p);
    if (!cm_p_expect(p, CM_TOK_RBRACE, nullptr)) cm_p_recover_to_sync(p);

    cm_range r = cm_range_hull(open.range, close.range);
    cm_ast_node *list = cm_ast_new(p->ast, CM_AST_INIT_LIST, r);
    cm_ast_set_kids(p->ast, list, (cm_ast_node *const *)elems.data,
                    (uint32_t)elems.len);
    return list;
}
