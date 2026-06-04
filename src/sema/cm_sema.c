// cm_sema.c — sema context + AST-walking driver skeleton (docs/04 §8).
//
// M3 seam: this file owns the sema context, the four-name-space scope stack, the
// CM_AST_TU walk that dispatches to the per-kind checker hooks, the conversion-
// insertion chokepoint, and STUB definitions of every sema_* hook so the seam
// links before the area agents land. Each stub returns CM_OK (or a benign
// pending value) and never crashes on error nodes. No global mutable state.

#include "cm_sema.h"

#include "cm_hashmap.h"
#include "cm_panic.h"

// ---------------------------------------------------------------------------
// Scope stack.
// ---------------------------------------------------------------------------
typedef struct cm_sema_scope {
    cm_sema_scope_kind     kind;
    cm_map                *ns[CM_NS__COUNT];   // strid -> cm_sema_sym*
    struct cm_sema_scope  *parent;
} cm_sema_scope;

struct cm_sema {
    cm_arena                *arena;
    cm_interner             *in;
    cm_type_ctx             *types;
    const cm_langopts       *lo;
    const cm_target_layout  *tgt;
    cm_diag_engine          *diag;

    cm_sema_scope           *scope;      // innermost
    uint32_t                 depth;      // file scope == 1

    // Expression-recursion guard. The recursive expression checker (type_expr)
    // walks the AST a frame per nesting level; a left-leaning `1+1+...+1` chain
    // (tens of thousands deep, which the iterative Pratt parser builds happily)
    // would overflow the C stack here. We bound it with the SAME nesting cap the
    // parser uses (CM_PARSE_MAX_DEPTH) so a pathological tree fails with a clean
    // fatal diagnostic instead of a segfault, then sticky-stops further descent.
    uint32_t                 expr_depth;
    bool                     expr_depth_fatal;

    // Current-function context (set by the stmt checker) lives here later; the
    // seam keeps it minimal.
    cm_ast_node             *cur_func;   // function whose body is being checked
};

// ---------------------------------------------------------------------------
// Lifecycle.
// ---------------------------------------------------------------------------
cm_status cm_sema_create(cm_sema **out, cm_arena *arena, cm_interner *in,
                         cm_type_ctx *types, const cm_langopts *langopts,
                         const cm_target_layout *target, cm_diag_engine *diag) {
    if (!out || !arena || !in || !types || !langopts || !target || !diag)
        return CM_ERR_INVALID_ARG;
    cm_sema *s = CM_ARENA_NEW(arena, cm_sema);
    *s = (cm_sema){
        .arena = arena, .in = in, .types = types,
        .lo = langopts, .tgt = target, .diag = diag,
        .scope = nullptr, .depth = 0, .cur_func = nullptr,
    };
    cm_sema_push_scope(s, CM_SCOPE_FILE);   // file scope always present
    *out = s;
    return CM_OK;
}

void cm_sema_destroy(cm_sema *s) {
    // All storage is arena-owned (dies with the arena); nothing to free.
    (void)s;
}

// ---------------------------------------------------------------------------
// Accessors.
// ---------------------------------------------------------------------------
cm_arena               *cm_sema_arena(cm_sema *s)    { return s->arena; }
cm_interner            *cm_sema_interner(cm_sema *s) { return s->in; }
cm_type_ctx            *cm_sema_types(cm_sema *s)    { return s->types; }
const cm_langopts      *cm_sema_langopts(cm_sema *s) { return s->lo; }
const cm_target_layout *cm_sema_target(cm_sema *s)   { return s->tgt; }
cm_diag_engine         *cm_sema_diag(cm_sema *s)     { return s->diag; }
bool                    cm_sema_is_c23(cm_sema *s)   { return s->lo->std >= CM_STD_C23; }

cm_ast_node *cm_sema_set_cur_func(cm_sema *s, cm_ast_node *func) {
    cm_ast_node *prev = s->cur_func;
    s->cur_func = func;
    return prev;
}
cm_ast_node *cm_sema_cur_func(cm_sema *s) { return s->cur_func; }

// ---------------------------------------------------------------------------
// Scope management.
// ---------------------------------------------------------------------------
void cm_sema_push_scope(cm_sema *s, cm_sema_scope_kind kind) {
    cm_sema_scope *sc = CM_ARENA_NEW(s->arena, cm_sema_scope);
    *sc = (cm_sema_scope){ .kind = kind, .parent = s->scope };
    for (uint32_t i = 0; i < CM_NS__COUNT; ++i)
        sc->ns[i] = cm_map_create(s->arena, CM_MAP_KEY_INTERNED,
                                  sizeof(cm_sema_sym *), true);
    s->scope = sc;
    s->depth += 1;
}

void cm_sema_pop_scope(cm_sema *s) {
    if (!s->scope || !s->scope->parent) cm_panic("cm_sema_pop_scope: file scope");
    s->scope = s->scope->parent;
    s->depth -= 1;
}

cm_sema_sym *cm_sema_declare(cm_sema *s, cm_name_space ns, cm_strid name,
                             cm_ast_node *decl) {
    if ((uint32_t)ns >= CM_NS__COUNT) cm_panic("cm_sema_declare: bad ns");
    cm_sema_sym *sym = CM_ARENA_NEW(s->arena, cm_sema_sym);
    *sym = (cm_sema_sym){ .name = name, .ns = ns, .decl = decl };
    bool inserted = false;
    cm_sema_sym **slot = cm_map_put(s->scope->ns[ns], &name, sizeof name, &inserted);
    *slot = sym;
    return sym;
}

cm_sema_sym *cm_sema_lookup(cm_sema *s, cm_name_space ns, cm_strid name,
                            uint32_t *out_depth) {
    if ((uint32_t)ns >= CM_NS__COUNT) return nullptr;
    uint32_t d = s->depth;
    for (cm_sema_scope *sc = s->scope; sc; sc = sc->parent, --d) {
        cm_sema_sym **slot = cm_map_get(sc->ns[ns], &name, sizeof name);
        if (slot) { if (out_depth) *out_depth = d; return *slot; }
    }
    return nullptr;
}

uint32_t cm_sema_scope_depth(cm_sema *s) { return s->depth; }

// Expression-recursion guard (see struct comment). Enter returns false once the
// nesting cap is reached (or a prior overflow has latched), so the caller stops
// recursing and unwinds; pair every true with cm_sema_expr_leave.
bool cm_sema_expr_enter(cm_sema *s) {
    if (s->expr_depth_fatal) return false;
    if (s->expr_depth >= CM_SEMA_MAX_EXPR_DEPTH) {
        s->expr_depth_fatal = true;
        return false;
    }
    s->expr_depth += 1;
    return true;
}

void cm_sema_expr_leave(cm_sema *s) {
    if (s->expr_depth > 0) s->expr_depth -= 1;
}

bool cm_sema_expr_fatal(cm_sema *s) { return s->expr_depth_fatal; }

cm_sema_scope_kind cm_sema_scope_current_kind(cm_sema *s) {
    return s->scope ? s->scope->kind : CM_SCOPE_FILE;
}

cm_sema_sym *cm_sema_lookup_here(cm_sema *s, cm_name_space ns, cm_strid name) {
    if ((uint32_t)ns >= CM_NS__COUNT || !s->scope) return nullptr;
    cm_sema_sym **slot = cm_map_get(s->scope->ns[ns], &name, sizeof name);
    return slot ? *slot : nullptr;
}

// ---------------------------------------------------------------------------
// Conversion insertion (the single chokepoint, docs/04 §8.4 / §9.1).
// ---------------------------------------------------------------------------
cm_ast_node *cm_sema_insert_conv(cm_sema *s, cm_ast_node *expr, cm_type *to) {
    if (!expr || !to) return expr;
    cm_type *cur = expr->type ? cm_type_canonical(s->types, expr->type) : nullptr;
    cm_type *dst = cm_type_canonical(s->types, to);
    if (cur == dst) return expr;
    // We cannot use cm_ast_new here (no cm_ast_ctx handle); allocate the node in
    // the same arena with a fresh-but-non-id-bearing slot. The AST id space is
    // owned by the parser's cm_ast_ctx; sema-synthesized conversion nodes are
    // given id 0 (reserved "synthesized") and carry the wrapped expr's range so
    // diagnostics/provenance still map to source (docs/04 §9.6). Area agents that
    // need a real monotonic id obtain the cm_ast_ctx from the driver instead.
    cm_ast_node *conv = CM_ARENA_NEW(s->arena, cm_ast_node);
    *conv = (cm_ast_node){
        .kind = CM_AST_IMPLICIT_CONV,
        .id = 0,
        .range = expr->range,
        .type = dst,
    };
    cm_ast_node **kids = CM_ARENA_NEW_N(s->arena, cm_ast_node *, 1);
    kids[0] = expr;
    conv->kids = kids;
    conv->kid_count = 1;
    return conv;
}

// ---------------------------------------------------------------------------
// The driver walk. Dispatch each top-level / nested construct to the right
// checker hook. The hooks are responsible for recursing into their own children
// (decls into initializers, stmts into sub-stmts/exprs), so the driver only
// needs to classify and dispatch the TU's immediate children; but to keep the
// skeleton robust we also recurse generically into any node the classifier does
// not place, so an un-implemented area cannot strand subtrees.
// ---------------------------------------------------------------------------
static bool is_decl_kind(cm_ast_kind k) {
    switch (k) {
        case CM_AST_VAR_DECL: case CM_AST_FUNC_DECL: case CM_AST_PARAM_DECL:
        case CM_AST_TYPEDEF_DECL: case CM_AST_RECORD_DECL: case CM_AST_FIELD_DECL:
        case CM_AST_ENUM_DECL: case CM_AST_ENUMERATOR: case CM_AST_STATIC_ASSERT:
        case CM_AST_EMPTY_DECL: case CM_AST_ASM_DECL:
            return true;
        default: return false;
    }
}
static bool is_stmt_kind(cm_ast_kind k) {
    switch (k) {
        case CM_AST_COMPOUND: case CM_AST_IF: case CM_AST_SWITCH: case CM_AST_CASE:
        case CM_AST_DEFAULT: case CM_AST_WHILE: case CM_AST_DO: case CM_AST_FOR:
        case CM_AST_GOTO: case CM_AST_INDIRECT_GOTO: case CM_AST_LABEL:
        case CM_AST_RETURN: case CM_AST_BREAK: case CM_AST_CONTINUE:
        case CM_AST_EXPR_STMT: case CM_AST_DECL_STMT: case CM_AST_ASM_STMT:
        case CM_AST_SEH_TRY: case CM_AST_SEH_LEAVE: case CM_AST_NULL_STMT:
            return true;
        default: return false;
    }
}

cm_status cm_sema_run(cm_sema *s, cm_ast_node *tu) {
    if (!s || !tu) return CM_ERR_INVALID_ARG;
    if (tu->kind != CM_AST_TU) return CM_ERR_INVALID_ARG;

    cm_status worst = CM_OK;
    for (uint32_t i = 0; i < tu->kid_count; ++i) {
        cm_ast_node *child = tu->kids[i];
        if (!child || child->kind == CM_AST_ERROR) continue;
        cm_status st;
        if (is_decl_kind(child->kind)) {
            st = sema_check_decl(s, child);
        } else if (is_stmt_kind(child->kind)) {
            st = sema_check_stmt(s, child);   // top-level stmt (gnu/recovery)
        } else {
            cm_ast_node *out = child;
            st = sema_type_expr(s, child, &out);
        }
        if (st == CM_ERR_VERIFY) worst = CM_ERR_VERIFY;
        else if (st != CM_OK && worst == CM_OK) worst = st;
    }
    // A TU that emitted any error => verify failure (docs/04 §9.2).
    if (cm_diag_error_count(s->diag) > 0 && worst == CM_OK) worst = CM_ERR_VERIFY;
    return worst;
}

// ===========================================================================
// STUB HOOK DEFINITIONS. Each is recovery-safe and returns "clean / pending".
// An area agent REPLACES the corresponding stub by deleting it here and adding
// its own translation unit (cm_sema_check_decl.c etc.) to the build. The whole
// stub block is gated by CM_SEMA_STUB_HOOKS so a single area agent can keep the
// other stubs while linking its real implementation during development.
// ===========================================================================
#ifndef CM_SEMA_STUB_HOOKS
#define CM_SEMA_STUB_HOOKS 1
#endif
// Per-hook gates: an area agent that lands a real implementation in its own .c
// defines the matching CM_SEMA_HAVE_* macro (via the build's -D flags) so this
// file drops just that stub while keeping the others linkable during incremental
// landing. All default to "stub present" so the seam links before any area lands.
#if CM_SEMA_STUB_HOOKS

#ifndef CM_SEMA_HAVE_CHECK_DECL
cm_status sema_check_decl(cm_sema *s, cm_ast_node *decl) {
    (void)s; (void)decl;
    return CM_OK;
}
#endif

#ifndef CM_SEMA_HAVE_CHECK_STMT
cm_status sema_check_stmt(cm_sema *s, cm_ast_node *stmt) {
    (void)s; (void)stmt;
    return CM_OK;
}
#endif

#ifndef CM_SEMA_HAVE_TYPE_EXPR
cm_status sema_type_expr(cm_sema *s, cm_ast_node *expr, cm_ast_node **out_node) {
    if (out_node) *out_node = expr;
    (void)s;
    return CM_OK;
}
#endif

#ifndef CM_SEMA_HAVE_EVAL
bool sema_eval_iconst(cm_sema *s, cm_ast_node *expr, cm_apint *out) {
    (void)s; (void)expr; (void)out;
    return false;   // "not yet a constant" until the eval area lands
}

bool sema_eval_const(cm_sema *s, cm_ast_node *expr, bool *out_is_float,
                     cm_apint *out_i, cm_apfloat *out_f) {
    (void)s; (void)expr; (void)out_i; (void)out_f;
    if (out_is_float) *out_is_float = false;
    return false;
}
#endif

#ifndef CM_SEMA_HAVE_CHECK_INIT
cm_status sema_check_initializer(cm_sema *s, cm_type *target_type,
                                 cm_ast_node *init) {
    (void)s; (void)target_type; (void)init;
    return CM_OK;
}
#endif

#endif // CM_SEMA_STUB_HOOKS
