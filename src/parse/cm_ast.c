// cm_ast.c — AST node construction with stable monotonic ids (docs/04 §9.7).
#include "cm_ast.h"

#include <string.h>

struct cm_ast_ctx {
    cm_arena    *arena;
    cm_interner *in;
    cm_type_ctx *types;
    uint32_t     next_id;   // monotonic; assigned in construction order
};

cm_status cm_ast_ctx_create(cm_ast_ctx **out, cm_arena *arena, cm_interner *in) {
    if (out == nullptr || arena == nullptr || in == nullptr) {
        return CM_ERR_INVALID_ARG;
    }
    cm_ast_ctx *ac = CM_ARENA_NEW(arena, cm_ast_ctx);
    *ac = (cm_ast_ctx){ .arena = arena, .in = in, .next_id = 1 };
    cm_type_ctx *tc = nullptr;
    CM_TRY(cm_type_ctx_create(&tc, arena));
    ac->types = tc;
    *out = ac;
    return CM_OK;
}

cm_arena    *cm_ast_ctx_arena(cm_ast_ctx *ac)     { return ac->arena; }
cm_type_ctx *cm_ast_ctx_types(cm_ast_ctx *ac)     { return ac->types; }
cm_interner *cm_ast_ctx_interner(cm_ast_ctx *ac)  { return ac->in; }

cm_ast_node *cm_ast_new(cm_ast_ctx *ac, cm_ast_kind kind, cm_range range) {
    cm_ast_node *n = CM_ARENA_NEW(ac->arena, cm_ast_node);
    *n = (cm_ast_node){ .kind = kind, .id = ac->next_id++, .range = range };
    return n;
}

void cm_ast_set_kids(cm_ast_ctx *ac, cm_ast_node *n,
                     cm_ast_node *const *kids, uint32_t count) {
    if (count == 0) {
        n->kids = nullptr;
        n->kid_count = 0;
        return;
    }
    cm_ast_node **buf = CM_ARENA_NEW_N(ac->arena, cm_ast_node *, count);
    memcpy(buf, kids, (size_t)count * sizeof(cm_ast_node *));
    n->kids = buf;
    n->kid_count = count;
}

cm_ast_node *cm_ast_new_n(cm_ast_ctx *ac, cm_ast_kind kind, cm_range range,
                          cm_ast_node *const *kids, uint32_t count) {
    cm_ast_node *n = cm_ast_new(ac, kind, range);
    cm_ast_set_kids(ac, n, kids, count);
    return n;
}

cm_ast_node *cm_ast_error(cm_ast_ctx *ac, cm_range range) {
    return cm_ast_new(ac, CM_AST_ERROR, range);
}

uint32_t cm_ast_node_count(const cm_ast_ctx *ac) {
    return ac->next_id - 1;
}

const char *cm_ast_kind_name(cm_ast_kind k) {
    switch (k) {
        case CM_AST_NONE:             return "none";
        case CM_AST_TU:               return "translation-unit";
        case CM_AST_VAR_DECL:         return "var-decl";
        case CM_AST_FUNC_DECL:        return "func-decl";
        case CM_AST_PARAM_DECL:       return "param-decl";
        case CM_AST_TYPEDEF_DECL:     return "typedef-decl";
        case CM_AST_RECORD_DECL:      return "record-decl";
        case CM_AST_FIELD_DECL:       return "field-decl";
        case CM_AST_ENUM_DECL:        return "enum-decl";
        case CM_AST_ENUMERATOR:       return "enumerator";
        case CM_AST_STATIC_ASSERT:    return "static-assert";
        case CM_AST_EMPTY_DECL:       return "empty-decl";
        case CM_AST_ASM_DECL:         return "asm-decl";
        case CM_AST_COMPOUND:         return "compound";
        case CM_AST_IF:               return "if";
        case CM_AST_SWITCH:           return "switch";
        case CM_AST_CASE:             return "case";
        case CM_AST_DEFAULT:          return "default";
        case CM_AST_WHILE:            return "while";
        case CM_AST_DO:               return "do";
        case CM_AST_FOR:              return "for";
        case CM_AST_GOTO:             return "goto";
        case CM_AST_INDIRECT_GOTO:    return "indirect-goto";
        case CM_AST_LABEL:            return "label";
        case CM_AST_RETURN:           return "return";
        case CM_AST_BREAK:            return "break";
        case CM_AST_CONTINUE:         return "continue";
        case CM_AST_EXPR_STMT:        return "expr-stmt";
        case CM_AST_DECL_STMT:        return "decl-stmt";
        case CM_AST_ASM_STMT:         return "asm-stmt";
        case CM_AST_SEH_TRY:          return "seh-try";
        case CM_AST_SEH_LEAVE:        return "seh-leave";
        case CM_AST_NULL_STMT:        return "null-stmt";
        case CM_AST_INT_LIT:          return "int-lit";
        case CM_AST_FLOAT_LIT:        return "float-lit";
        case CM_AST_STRING_LIT:       return "string-lit";
        case CM_AST_CHAR_LIT:         return "char-lit";
        case CM_AST_NULLPTR:          return "nullptr";
        case CM_AST_BOOL_LIT:         return "bool-lit";
        case CM_AST_DECLREF:          return "declref";
        case CM_AST_MEMBER:           return "member";
        case CM_AST_ARRAY_SUB:        return "array-sub";
        case CM_AST_CALL:             return "call";
        case CM_AST_UNARY:            return "unary";
        case CM_AST_BINARY:           return "binary";
        case CM_AST_ASSIGN:           return "assign";
        case CM_AST_COND:             return "cond";
        case CM_AST_COMMA:            return "comma";
        case CM_AST_CAST:             return "cast";
        case CM_AST_IMPLICIT_CONV:    return "implicit-conv";
        case CM_AST_SIZEOF:           return "sizeof";
        case CM_AST_ALIGNOF:          return "alignof";
        case CM_AST_OFFSETOF:         return "offsetof";
        case CM_AST_COMPOUND_LIT:     return "compound-lit";
        case CM_AST_GENERIC:          return "generic";
        case CM_AST_GENERIC_ASSOC:    return "generic-assoc";
        case CM_AST_STMT_EXPR:        return "stmt-expr";
        case CM_AST_INIT_LIST:        return "init-list";
        case CM_AST_DESIGNATED_INIT:  return "designated-init";
        case CM_AST_DESIGNATOR_FIELD: return "designator-field";
        case CM_AST_DESIGNATOR_INDEX: return "designator-index";
        case CM_AST_LABEL_ADDR:       return "label-addr";
        case CM_AST_VA_ARG:           return "va-arg";
        case CM_AST_TYPE_EXPR:        return "type-expr";
        case CM_AST_ATTR_LIST:        return "attr-list";
        case CM_AST_ATTR:             return "attr";
        case CM_AST_ERROR:            return "error";
        case CM_AST__COUNT:           break;
    }
    return "<bad-ast-kind>";
}
