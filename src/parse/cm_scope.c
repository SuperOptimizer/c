// cm_scope.c — lexical scope stack for typedef-name disambiguation (§6.2).
#include "cm_scope.h"

#include "cm_panic.h"

// One scope: a map from cm_strid -> cm_sym_kind. We store the kind directly in
// the value slot (one byte). Never iterated into output.
typedef struct cm_scope {
    cm_map        *names;   // CM_MAP_KEY_INTERNED -> uint8_t (cm_sym_kind)
    struct cm_scope *parent;
} cm_scope;

struct cm_scope_stack {
    cm_arena    *arena;
    cm_interner *in;
    cm_scope    *top;       // innermost
    uint32_t     depth;
};

static cm_scope *scope_alloc(cm_scope_stack *ss, cm_scope *parent) {
    cm_scope *s = CM_ARENA_NEW(ss->arena, cm_scope);
    s->parent = parent;
    s->names = cm_map_create(ss->arena, CM_MAP_KEY_INTERNED,
                             sizeof(uint8_t), false);
    return s;
}

cm_status cm_scope_create(cm_scope_stack **out, cm_arena *arena,
                          cm_interner *in) {
    if (out == nullptr || arena == nullptr || in == nullptr) {
        return CM_ERR_INVALID_ARG;
    }
    cm_scope_stack *ss = CM_ARENA_NEW(arena, cm_scope_stack);
    *ss = (cm_scope_stack){ .arena = arena, .in = in };
    ss->top = scope_alloc(ss, nullptr);   // file scope
    ss->depth = 1;
    *out = ss;
    return CM_OK;
}

void cm_scope_push(cm_scope_stack *ss) {
    ss->top = scope_alloc(ss, ss->top);
    ss->depth++;
}

void cm_scope_pop(cm_scope_stack *ss) {
    if (ss->top->parent == nullptr) {
        cm_panic("cm_scope_pop: cannot pop the file scope");
    }
    ss->top = ss->top->parent;
    ss->depth--;
}

uint32_t cm_scope_depth(const cm_scope_stack *ss) {
    return ss->depth;
}

void cm_scope_declare_kind(cm_scope_stack *ss, cm_strid name, cm_sym_kind kind) {
    if (name == CM_STRID_NONE) return;
    bool inserted = false;
    uint8_t *slot = cm_map_put(ss->top->names, &name, sizeof name, &inserted);
    *slot = (uint8_t)kind;   // overwrite latest binding (M2 does not diag redecl)
}

void cm_scope_declare(cm_scope_stack *ss, cm_strid name, bool is_typedef) {
    cm_scope_declare_kind(ss, name,
                          is_typedef ? CM_SYM_TYPEDEF : CM_SYM_ORDINARY);
}

cm_sym_kind cm_scope_lookup(const cm_scope_stack *ss, cm_strid name,
                            uint32_t *out_depth) {
    if (name == CM_STRID_NONE) return CM_SYM_NONE;
    uint32_t d = ss->depth;
    for (const cm_scope *s = ss->top; s != nullptr; s = s->parent, d--) {
        const uint8_t *slot = cm_map_get(s->names, &name, sizeof name);
        if (slot != nullptr) {
            if (out_depth != nullptr) *out_depth = d;
            return (cm_sym_kind)*slot;
        }
    }
    return CM_SYM_NONE;
}

bool cm_scope_is_typedef_name(const cm_scope_stack *ss, cm_strid name) {
    return cm_scope_lookup(ss, name, nullptr) == CM_SYM_TYPEDEF;
}

bool cm_scope_declared_here(const cm_scope_stack *ss, cm_strid name) {
    if (name == CM_STRID_NONE) return false;
    return cm_map_get(ss->top->names, &name, sizeof name) != nullptr;
}
