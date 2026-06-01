// cm_parse_generic.c — `_Generic` primary expression (docs/04 §6.5).
//
// AREA C. Parses `_Generic( assignment-expr , generic-assoc-list )` into a
// CM_AST_GENERIC node. The first kid is the controlling expression; each
// remaining kid is a CM_AST_GENERIC_ASSOC.
//
// M2 is parse-only: we build the association nodes but perform NO type
// compatibility resolution and select NO branch — that is sema (M3).
//
// Association encoding (deterministic, by kid_count):
//   typed assoc `T : expr`     -> kids = [ TYPE_EXPR(T), result-expr ]
//   `default : expr`           -> kids = [ result-expr ]
// so a 2-kid assoc is type-qualified and a 1-kid assoc is the default.
#include "cm_parser_internal.h"

cm_ast_node *cm_parse_generic(cm_parser *p) {
    cm_token kw = cm_p_cur(p);
    // Caller guarantees the current token is _Generic; consume it.
    (void)cm_p_advance(p);

    if (!cm_p_expect(p, CM_TOK_LPAREN, nullptr)) {
        return cm_ast_error(p->ast, kw.range);
    }

    cm_vec kids;
    cm_vec_init(&kids, sizeof(cm_ast_node *), p->arena);

    // Controlling expression (assignment-expr; the comma is the assoc separator).
    cm_ast_node *ctrl = cm_parse_assignment_expr(p);
    CM_VEC_PUSH(&kids, cm_ast_node *, ctrl);

    if (!cm_p_expect(p, CM_TOK_COMMA, nullptr)) {
        cm_p_recover_to_sync(p);
        cm_range er = cm_range_hull(kw.range, cm_p_cur(p).range);
        cm_ast_node *g = cm_ast_new(p->ast, CM_AST_GENERIC, er);
        cm_ast_set_kids(p->ast, g, (cm_ast_node *const *)kids.data,
                        (uint32_t)kids.len);
        return g;
    }

    // generic-assoc-list: one or more, comma-separated.
    for (;;) {
        cm_token astart = cm_p_cur(p);
        cm_ast_node *assoc = nullptr;

        if (cm_p_accept(p, CM_TOK_KW_DEFAULT)) {
            if (!cm_p_expect(p, CM_TOK_COLON, nullptr)) cm_p_recover_to_sync(p);
            cm_ast_node *res = cm_parse_assignment_expr(p);
            cm_range ar = cm_range_hull(astart.range, res->range);
            assoc = cm_ast_new(p->ast, CM_AST_GENERIC_ASSOC, ar);
            cm_ast_node *one[1] = { res };
            cm_ast_set_kids(p->ast, assoc, one, 1);
        } else {
            cm_type *ty = nullptr;
            cm_range tr = astart.range;
            cm_status st = cm_parse_type_name(p, &ty, &tr);
            cm_ast_node *texpr = cm_ast_new(p->ast, CM_AST_TYPE_EXPR, tr);
            if (st == CM_OK) texpr->type = ty;

            if (!cm_p_expect(p, CM_TOK_COLON, nullptr)) cm_p_recover_to_sync(p);
            cm_ast_node *res = cm_parse_assignment_expr(p);
            cm_range ar = cm_range_hull(astart.range, res->range);
            assoc = cm_ast_new(p->ast, CM_AST_GENERIC_ASSOC, ar);
            cm_ast_node *two[2] = { texpr, res };
            cm_ast_set_kids(p->ast, assoc, two, 2);
        }

        CM_VEC_PUSH(&kids, cm_ast_node *, assoc);

        if (!cm_p_accept(p, CM_TOK_COMMA)) break;
        // Tolerate a trailing comma before ')'.
        if (cm_p_at(p, CM_TOK_RPAREN)) break;
    }

    cm_token close = cm_p_cur(p);
    if (!cm_p_expect(p, CM_TOK_RPAREN, nullptr)) cm_p_recover_to_sync(p);

    cm_range gr = cm_range_hull(kw.range, close.range);
    cm_ast_node *g = cm_ast_new(p->ast, CM_AST_GENERIC, gr);
    cm_ast_set_kids(p->ast, g, (cm_ast_node *const *)kids.data,
                    (uint32_t)kids.len);
    return g;
}
