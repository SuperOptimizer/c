// cm_sema_decl.c — M3 Area A: declaration semantics (docs/04 §8.1).
//
// Implements sema_check_decl: the §8.1 machinery for the verified-typed-AST.
// Responsibilities (post-parse AST walk, no CMIR):
//   * storage class + function-specifier validation, linkage (external/internal/
//     none) and storage-duration computation;
//   * redeclaration: name-space lookup, compatibility + composite-type merge,
//     tentative-definition / multiple-definition diagnostics;
//   * tag handling: struct/union/enum declaration + completion, member layout via
//     cm_target_layout, enum-constant value assignment with cm_apint and C23
//     fixed-underlying-type;
//   * typedef redefinition rules (C11+ identical-type redef allowed);
//   * C23 'auto' object type inference from the initializer, and 'constexpr'
//     objects requiring a constant initializer;
//   * _Static_assert evaluation;
//   * alignment specifiers (alignas);
//   * attribute SEMANTICS via a small registry (applicability + a handful of real
//     ones; unknown attribute -> -Wattributes warning, not error);
//   * -std lineage gating of declaration features, with -pedantic-errors turning
//     the relevant extension diagnostics into errors.
//
// All diagnostics route through the M0 engine; every checked node keeps its
// cm_srcrange. No global mutable state; all storage arena-owned.

#include "cm_sema.h"

#include <stdint.h>
#include <string.h>

#include "cm_arena.h"
#include "cm_sema_const.h"
#include "cm_diag.h"
#include "cm_diag_engine.h"
#include "cm_panic.h"

// ---------------------------------------------------------------------------
// Diagnostic ids + groups local to the sema decl checker. The global catalog
// assigns canonical numbers later; these only need to be stable for goldens.
// ---------------------------------------------------------------------------
enum {
    CM_DIAG_SEMA_DECL_BASE = 5000,
    CM_DIAG_REDECL_INCOMPAT,        // conflicting redeclaration (type mismatch)
    CM_DIAG_REDECL_LINKAGE,         // static after non-static / vice versa
    CM_DIAG_REDEFINITION,           // two definitions of the same object/function
    CM_DIAG_TYPEDEF_REDEF,          // incompatible typedef redefinition
    CM_DIAG_TAG_REDEFINED,          // struct/union/enum tag defined twice
    CM_DIAG_TAG_KIND_MISMATCH,      // 'struct X' then 'union X'
    CM_DIAG_STATIC_ASSERT_FAIL,     // _Static_assert failed
    CM_DIAG_STATIC_ASSERT_NONCONST, // _Static_assert operand not an iconst expr
    CM_DIAG_CONSTEXPR_NONCONST,     // constexpr object without constant init
    CM_DIAG_CONSTEXPR_NOINIT,       // constexpr object missing initializer
    CM_DIAG_AUTO_NOINIT,            // C23 'auto' object without initializer
    CM_DIAG_AUTO_MULTI,             // 'auto' with extra declarators (not allowed)
    CM_DIAG_ENUM_VALUE_NONCONST,    // enumerator value not an iconst expr
    CM_DIAG_ENUM_VALUE_OVERFLOW,    // enumerator value not representable
    CM_DIAG_DUP_MEMBER,             // duplicate struct/union member name
    CM_DIAG_BAD_STORAGE,            // invalid storage class in this context
    CM_DIAG_BAD_ALIGNAS,            // bad alignment specifier
    CM_DIAG_INIT_BAD_LINKAGE,       // initializer on extern/block-extern decl
    CM_DIAG_VOID_OBJECT,            // object declared with (incomplete) void type
    CM_DIAG_ATTR_UNKNOWN,           // unknown attribute -> -Wattributes
    CM_DIAG_ATTR_NOT_APPLICABLE,    // attribute on wrong entity
    CM_DIAG_ATTR_DEPRECATED_USE,    // use of a deprecated entity
    CM_DIAG_EXT_FEATURE,            // a feature beyond the selected -std (extension)
    CM_DIAG_SEMA_NEG_SIZE,          // negative / zero / non-constant array size
    CM_DIAG_CONSTEXPR_NARROW,       // constexpr initializer narrows the value
};

// Warning groups (catalog assigns canonical ids; stable here for goldens).
enum {
    CM_SEMA_WGROUP_NONE = 0,
    CM_SEMA_WGROUP_ATTRIBUTES,      // -Wattributes
    CM_SEMA_WGROUP_DEPRECATED,      // -Wdeprecated-declarations
};

// ---------------------------------------------------------------------------
// Small diagnostic helpers (all route through the M0 engine).
// ---------------------------------------------------------------------------
static cm_strview sv_cstr(const char *s) {
    return (cm_strview){ .ptr = s, .len = s ? strlen(s) : 0 };
}

// The diag engine + collect sink store the message cm_strview by reference (no
// deep copy of the bytes). Formatted messages must therefore live in the sema
// arena, not on the stack. Returns an arena-owned NUL-terminated copy.
static const char *fmt_arena(cm_sema *s, const char *prefix,
                             const char *name, size_t nlen, const char *suffix) {
    cm_arena *a = cm_sema_arena(s);
    size_t plen = prefix ? strlen(prefix) : 0;
    size_t slen = suffix ? strlen(suffix) : 0;
    size_t total = plen + nlen + slen + 1;
    char *buf = CM_ARENA_NEW_N(a, char, total);
    size_t o = 0;
    if (plen) { memcpy(buf + o, prefix, plen); o += plen; }
    if (nlen) { memcpy(buf + o, name, nlen); o += nlen; }
    if (slen) { memcpy(buf + o, suffix, slen); o += slen; }
    buf[o] = '\0';
    return buf;
}

static void sema_emit(cm_sema *s, cm_severity sev, uint32_t diag_id,
                      uint32_t group, bool is_ext, cm_range r, const char *msg) {
    cm_diag_engine *dg = cm_sema_diag(s);
    cm_diag_builder b = cm_diag_engine_begin(dg, sev, diag_id, group, is_ext,
                                             r.begin, sv_cstr(msg));
    cm_diag_span_primary(&b, r, CM_SV(""));
    (void)cm_diag_engine_emit(dg, &b);
}

static void sema_error(cm_sema *s, uint32_t diag_id, cm_range r, const char *msg) {
    sema_emit(s, CM_SEV_ERROR, diag_id, CM_SEMA_WGROUP_NONE, false, r, msg);
}

// An extension diagnostic: a warning normally, promoted to error under
// -pedantic-errors (the engine handles the escalation via is_extension).
static void sema_ext(cm_sema *s, uint32_t diag_id, cm_range r, const char *msg) {
    const cm_langopts *lo = cm_sema_langopts(s);
    if (!lo->pedantic && !lo->pedantic_errors) return;  // silent without -pedantic
    sema_emit(s, CM_SEV_WARNING, diag_id, CM_SEMA_WGROUP_NONE, /*is_ext=*/true,
              r, msg);
}

static void sema_warn(cm_sema *s, uint32_t diag_id, uint32_t group, cm_range r,
                      const char *msg) {
    sema_emit(s, CM_SEV_WARNING, diag_id, group, false, r, msg);
}

static void sema_note_at(cm_sema *s, cm_range r, const char *msg) {
    sema_emit(s, CM_SEV_NOTE, CM_DIAG_SEMA_DECL_BASE, CM_SEMA_WGROUP_NONE, false,
              r, msg);
}

// ---------------------------------------------------------------------------
// std-lineage helpers.
// ---------------------------------------------------------------------------
static bool std_ge(cm_sema *s, cm_std v) { return cm_sema_langopts(s)->std >= v; }

// ---------------------------------------------------------------------------
// Type classification helpers built on cm_type_rules.
// ---------------------------------------------------------------------------
static cm_type *desugar(cm_sema *s, cm_type *t) {
    if (!t) return nullptr;
    return cm_type_canonical(cm_sema_types(s), t);
}

// ---------------------------------------------------------------------------
// Typedef-name / tag resolution (docs/04 §7-8). The parser is single-pass and
// emits every typedef-name use as a CM_TYPE_TYPEDEF node with aliased==null,
// and every by-name struct/union/enum use as an incomplete tag node. Sema must
// fill these in before any type query (desugar/canonical) runs, otherwise an
// unresolved typedef desugars to itself and downstream code mistypes it.
//
// sema_resolve_type walks a declarator type in place, filling
//   * CM_TYPE_TYPEDEF.aliased  via the ordinary-namespace typedef symbol;
//   * CM_TYPE_TYPEOF.type       (left null by the parser) is handled elsewhere;
//   * incomplete struct/union/enum tag refs are linked to the completed tag.
// It recurses through pointer/array/vla/function(params+ret)/atomic/complex and
// struct/union/enum member + underlying types. Idempotent and cycle-safe: a
// typedef whose aliased is already set is not re-resolved, and records are
// guarded by a small visited stack so recursive/self-referential types stop.
// ---------------------------------------------------------------------------
typedef struct {
    cm_type *seen[256];
    uint32_t count;
} resolve_guard;

static bool guard_enter(resolve_guard *g, cm_type *t) {
    for (uint32_t i = 0; i < g->count; ++i)
        if (g->seen[i] == t) return false;     // already on the path (cycle)
    if (g->count >= 256) return false;         // depth cap: stop recursing
    g->seen[g->count++] = t;
    return true;
}

static void resolve_rec(cm_sema *s, cm_type *t, resolve_guard *g);

static void resolve_rec(cm_sema *s, cm_type *t, resolve_guard *g) {
    if (!t) return;
    switch (t->kind) {
        case CM_TYPE_TYPEDEF: {
            if (!t->u.typedef_.aliased) {
                cm_sema_sym *sym =
                    cm_sema_lookup(s, CM_NS_ORDINARY, t->u.typedef_.name, nullptr);
                if (sym && sym->is_typedef && sym->type) {
                    // sym->type is the (already-resolved, canonicalized) alias.
                    t->u.typedef_.aliased = sym->type;
                }
            }
            // The aliased type is a (potentially cyclic) definitional link: gate it
            // with the cycle guard so self-referential typedefs terminate.
            if (t->u.typedef_.aliased && guard_enter(g, t->u.typedef_.aliased))
                resolve_rec(s, t->u.typedef_.aliased, g);
            break;
        }
        // Structural spine of a declarator type (pointee/elem/params/ret) is a
        // FINITE tree — always recurse so every leaf typedef/tag is resolved. The
        // cycle guard must NOT gate these edges: a guard trip earlier in the walk
        // (e.g. while expanding a recursive struct's members) would otherwise
        // starve a later sibling's resolution and leave it dangling, which makes
        // two structurally-identical declarations compare as incompatible.
        case CM_TYPE_POINTER:
        case CM_TYPE_ATOMIC:
        case CM_TYPE_COMPLEX:
        case CM_TYPE_IMAGINARY:
            resolve_rec(s, t->u.ptr.pointee, g);
            break;
        case CM_TYPE_ARRAY:
            resolve_rec(s, t->u.array.elem, g);
            break;
        case CM_TYPE_VLA:
            resolve_rec(s, t->u.vla.elem, g);
            break;
        case CM_TYPE_FUNCTION:
            resolve_rec(s, t->u.func.ret, g);
            for (uint32_t i = 0; i < t->u.func.param_count; ++i)
                resolve_rec(s, t->u.func.params[i].type, g);
            break;
        case CM_TYPE_STRUCT:
        case CM_TYPE_UNION: {
            // Link an incomplete by-name reference to the completed tag, so a
            // `S s;` parameter/field sees the members defined elsewhere.
            if (!t->u.record.is_complete && t->u.record.tag != CM_STRID_NONE) {
                cm_sema_sym *tsym =
                    cm_sema_lookup(s, CM_NS_TAG, t->u.record.tag, nullptr);
                if (tsym && tsym->type && tsym->type->kind == t->kind &&
                    tsym->type->u.record.is_complete) {
                    cm_type *def = tsym->type;
                    t->u.record.members      = def->u.record.members;
                    t->u.record.member_count = def->u.record.member_count;
                    t->u.record.is_complete  = true;
                    if (!t->u.record.attrs) t->u.record.attrs = def->u.record.attrs;
                }
            }
            for (uint32_t i = 0; i < t->u.record.member_count; ++i) {
                cm_type *mt = t->u.record.members[i].type;
                if (mt && guard_enter(g, mt)) resolve_rec(s, mt, g);
            }
            break;
        }
        case CM_TYPE_ENUM: {
            if (!t->u.enum_.is_complete && t->u.enum_.tag != CM_STRID_NONE) {
                cm_sema_sym *tsym =
                    cm_sema_lookup(s, CM_NS_TAG, t->u.enum_.tag, nullptr);
                if (tsym && tsym->type && tsym->type->kind == CM_TYPE_ENUM &&
                    tsym->type->u.enum_.is_complete) {
                    cm_type *def = tsym->type;
                    t->u.enum_.enumerators      = def->u.enum_.enumerators;
                    t->u.enum_.enumerator_count = def->u.enum_.enumerator_count;
                    t->u.enum_.underlying       = def->u.enum_.underlying;
                    t->u.enum_.is_complete      = true;
                    if (!t->u.enum_.attrs) t->u.enum_.attrs = def->u.enum_.attrs;
                }
            }
            if (t->u.enum_.underlying && guard_enter(g, t->u.enum_.underlying))
                resolve_rec(s, t->u.enum_.underlying, g);
            break;
        }
        case CM_TYPE_TYPEOF:
            // typeof(expr): the parser records the operand expression but leaves
            // the resolved type null. Type the operand now and adopt its type
            // (typeof_unqual strips top-level qualifiers — handled at desugar by
            // the unqual flag; here we just record the operand type). typeof of a
            // type-name already has u.typeof_.type set by the parser.
            if (!t->u.typeof_.type && t->u.typeof_.expr) {
                cm_ast_node *e = t->u.typeof_.expr;
                cm_ast_node *out = e;
                (void)sema_type_expr(s, e, &out);
                t->u.typeof_.expr = out;
                if (out && out->type)
                    t->u.typeof_.type =
                        cm_type_canonical(cm_sema_types(s), out->type);
            }
            if (t->u.typeof_.type && guard_enter(g, t->u.typeof_.type))
                resolve_rec(s, t->u.typeof_.type, g);
            break;
        default:
            break;
    }
}

// Resolve a declarator/type-name type in place (declared in cm_sema.h). Cheap
// to call repeatedly (already-resolved nodes short-circuit). Returns `t`.
cm_type *sema_resolve_type(cm_sema *s, cm_type *t) {
    if (!s || !t) return t;
    resolve_guard g = {.count = 0};
    (void)guard_enter(&g, t);
    resolve_rec(s, t, &g);
    return t;
}

static bool type_is_void(cm_sema *s, cm_type *t) {
    cm_type *c = desugar(s, t);
    return c && c->kind == CM_TYPE_VOID;
}

static bool type_is_function(cm_sema *s, cm_type *t) {
    cm_type *c = desugar(s, t);
    return c && c->kind == CM_TYPE_FUNCTION;
}

// ---------------------------------------------------------------------------
// Attribute registry (docs/04 §8.x). Each known attribute carries which entity
// kinds it applies to + a semantic hook. Unknown attributes -> -Wattributes.
// ---------------------------------------------------------------------------
typedef enum : uint8_t {
    CM_ENT_VAR     = 1u << 0,
    CM_ENT_FUNC    = 1u << 1,
    CM_ENT_TYPE    = 1u << 2,   // struct/union/enum/typedef
    CM_ENT_FIELD   = 1u << 3,
    CM_ENT_ENUMTOR = 1u << 4,
    CM_ENT_LABEL   = 1u << 5,
    CM_ENT_STMT    = 1u << 6,
    CM_ENT_ANY     = 0x7Fu,
} cm_ent_mask;

typedef struct {
    const char *name;       // attribute spelling (no namespace)
    uint8_t     applies;    // cm_ent_mask bitset
} cm_attr_info;

// The recognized standard/common attributes. (Namespaced gnu:: attributes are
// treated as known-but-best-effort; unknown bare names warn under -Wattributes.)
static const cm_attr_info CM_ATTR_TABLE[] = {
    { "deprecated",     CM_ENT_VAR | CM_ENT_FUNC | CM_ENT_TYPE | CM_ENT_FIELD |
                        CM_ENT_ENUMTOR },
    { "noreturn",       CM_ENT_FUNC },
    { "_Noreturn",      CM_ENT_FUNC },
    { "maybe_unused",   CM_ENT_VAR | CM_ENT_FUNC | CM_ENT_TYPE | CM_ENT_FIELD |
                        CM_ENT_ENUMTOR | CM_ENT_LABEL },
    { "unused",         CM_ENT_VAR | CM_ENT_FUNC | CM_ENT_TYPE | CM_ENT_FIELD |
                        CM_ENT_ENUMTOR | CM_ENT_LABEL },
    { "fallthrough",    CM_ENT_STMT },
    { "nodiscard",      CM_ENT_FUNC | CM_ENT_TYPE },
    { "aligned",        CM_ENT_VAR | CM_ENT_FIELD | CM_ENT_TYPE },
    { "packed",         CM_ENT_TYPE | CM_ENT_FIELD },
    { "always_inline",  CM_ENT_FUNC },
    { "const",          CM_ENT_FUNC },
    { "pure",           CM_ENT_FUNC },
};

static const cm_attr_info *attr_lookup(const char *name, size_t len) {
    for (size_t i = 0; i < sizeof(CM_ATTR_TABLE) / sizeof(CM_ATTR_TABLE[0]); ++i) {
        const char *n = CM_ATTR_TABLE[i].name;
        if (strlen(n) == len && memcmp(n, name, len) == 0)
            return &CM_ATTR_TABLE[i];
    }
    return nullptr;
}

// Resolve an attribute's name string from its interned id.
static const char *attr_name_str(cm_sema *s, cm_strid id, size_t *len_out) {
    if (id == CM_STRID_NONE) { if (len_out) *len_out = 0; return ""; }
    return cm_intern_str(cm_sema_interner(s), id, len_out);
}

// Check one CM_AST_ATTR node against the entity mask. Returns true if the
// attribute is "deprecated" (so the caller can record deprecation on the symbol).
static bool check_one_attr(cm_sema *s, cm_ast_node *attr, cm_ent_mask ent) {
    if (!attr || attr->kind != CM_AST_ATTR) return false;
    size_t nlen = 0;
    const char *nm = attr_name_str(s, attr->u.attr.name, &nlen);

    // Namespaced attributes (gnu::, clang::, etc.) are accepted best-effort and
    // never warned about as "unknown" (docs/04 §8.x): an implementation may have
    // them. Only bare unknown names warn under -Wattributes.
    bool has_ns = (attr->u.attr.ns != CM_STRID_NONE);

    const cm_attr_info *info = attr_lookup(nm, nlen);
    if (!info) {
        if (!has_ns) {
            const char *m = fmt_arena(s, "unknown attribute '", nm, nlen,
                                      "' ignored");
            sema_warn(s, CM_DIAG_ATTR_UNKNOWN, CM_SEMA_WGROUP_ATTRIBUTES,
                      attr->range, m);
        }
        return false;
    }

    if ((info->applies & ent) == 0) {
        const char *m = fmt_arena(s, "attribute '", nm, nlen,
                                  "' cannot be applied to this declaration");
        sema_warn(s, CM_DIAG_ATTR_NOT_APPLICABLE, CM_SEMA_WGROUP_ATTRIBUTES,
                  attr->range, m);
        return false;
    }

    if (nlen == strlen("deprecated") && memcmp(nm, "deprecated", nlen) == 0)
        return true;
    return false;
}

// Walk an attribute list (CM_AST_ATTR_LIST) applying registry checks. Sets
// *out_deprecated if any 'deprecated' attribute is present + applicable.
static void check_attr_list(cm_sema *s, cm_ast_node *list, cm_ent_mask ent,
                            bool *out_deprecated) {
    if (!list) return;
    if (list->kind == CM_AST_ATTR) {
        if (check_one_attr(s, list, ent) && out_deprecated) *out_deprecated = true;
        return;
    }
    if (list->kind != CM_AST_ATTR_LIST) return;
    for (uint32_t i = 0; i < list->kid_count; ++i) {
        if (check_one_attr(s, list->kids[i], ent) && out_deprecated)
            *out_deprecated = true;
    }
}

// ---------------------------------------------------------------------------
// Storage class / linkage / duration (docs/04 §8.1).
// ---------------------------------------------------------------------------
static bool at_file_scope(cm_sema *s) {
    // file scope is depth 1 (cm_sema pushes FILE in create).
    return cm_sema_scope_depth(s) == 1;
}

// Compute linkage + storage duration for an object/function declaration.
static void compute_linkage_duration(uint32_t flags, bool is_func,
                                     bool file_scope, cm_sema_sym *prev,
                                     cm_linkage *out_link,
                                     cm_storage_duration *out_dur) {
    bool has_extern = (flags & CM_DECLF_EXTERN) != 0;
    bool has_static = (flags & CM_DECLF_STATIC) != 0;
    bool has_tls    = (flags & CM_DECLF_THREAD_LOCAL) != 0;

    cm_linkage link;
    if (file_scope) {
        if (has_static)      link = CM_LINK_INTERNAL;
        else if (has_extern) link = prev ? prev->linkage : CM_LINK_EXTERNAL;
        else                 link = CM_LINK_EXTERNAL;   // incl. plain functions
    } else {
        if (is_func || has_extern) {
            // block-scope function or `extern` object: links to a prior file-scope
            // decl's linkage, else external (docs/04 §8.1 / C23 6.2.2p4).
            link = prev ? prev->linkage : CM_LINK_EXTERNAL;
        } else {
            link = CM_LINK_NONE;
        }
    }

    cm_storage_duration dur;
    if (is_func) {
        dur = CM_SD_STATIC;          // functions: not objects; treat as static-ish
    } else if (has_tls) {
        dur = CM_SD_THREAD;
    } else if (file_scope || has_static || has_extern) {
        dur = CM_SD_STATIC;
    } else {
        dur = CM_SD_AUTOMATIC;
    }

    *out_link = link;
    *out_dur  = dur;
}

// ---------------------------------------------------------------------------
// Forward decls of the per-kind decl handlers.
// ---------------------------------------------------------------------------
static cm_status check_object_or_func(cm_sema *s, cm_ast_node *decl);
static cm_status check_typedef(cm_sema *s, cm_ast_node *decl);
static cm_status check_tag(cm_sema *s, cm_ast_node *decl);
static cm_status check_static_assert(cm_sema *s, cm_ast_node *decl);
static cm_status check_enum_constants(cm_sema *s, cm_type *en);
static cm_status complete_record(cm_sema *s, cm_type *rec, cm_range r);

// ---------------------------------------------------------------------------
// The entry hook: classify and dispatch.
// ---------------------------------------------------------------------------
cm_status sema_check_decl(cm_sema *s, cm_ast_node *decl) {
    if (!s || !decl) return CM_OK;
    switch (decl->kind) {
        case CM_AST_ERROR:
        case CM_AST_NONE:
            return CM_OK;

        case CM_AST_EMPTY_DECL: {
            // Attribute-declaration `[[..]];` — validate its attributes but they
            // apply to nothing in particular (statement/decl context).
            for (uint32_t i = 0; i < decl->kid_count; ++i)
                check_attr_list(s, decl->kids[i], CM_ENT_ANY, nullptr);
            return CM_OK;
        }

        case CM_AST_STATIC_ASSERT:
            return check_static_assert(s, decl);

        case CM_AST_TYPEDEF_DECL:
            return check_typedef(s, decl);

        case CM_AST_RECORD_DECL:
        case CM_AST_ENUM_DECL:
            return check_tag(s, decl);

        case CM_AST_VAR_DECL:
        case CM_AST_FUNC_DECL:
            return check_object_or_func(s, decl);

        case CM_AST_DECL_STMT: {
            // A multi-declarator declaration grouping (parser wraps comma lists).
            cm_status worst = CM_OK;
            for (uint32_t i = 0; i < decl->kid_count; ++i) {
                cm_status st = sema_check_decl(s, decl->kids[i]);
                if (st == CM_ERR_VERIFY) worst = CM_ERR_VERIFY;
                else if (st != CM_OK && worst == CM_OK) worst = st;
            }
            return worst;
        }

        default:
            // Unknown decl kind in this context: nothing to check (recovery-safe).
            return CM_OK;
    }
}

// ---------------------------------------------------------------------------
// _Static_assert (docs/04 §8.1). kids: [0]=cond (iconst), [1]?=message string.
// ---------------------------------------------------------------------------
static cm_status check_static_assert(cm_sema *s, cm_ast_node *decl) {
    if (decl->kid_count == 0) return CM_OK;   // recovery (parse already erred)
    cm_ast_node *cond = decl->kids[0];
    if (!cond || cond->kind == CM_AST_ERROR) return CM_OK;

    cm_apint v;
    if (!sema_eval_iconst(s, cond, &v)) {
        sema_error(s, CM_DIAG_STATIC_ASSERT_NONCONST, cond->range,
                   "static assertion expression is not an integer constant "
                   "expression");
        return CM_ERR_VERIFY;
    }
    if (cm_apint_is_zero(v)) {
        const char *msg = "static assertion failed";
        // If a message string literal is present, surface it.
        if (decl->kid_count >= 2 && decl->kids[1] &&
            decl->kids[1]->kind == CM_AST_STRING_LIT) {
            sema_error(s, CM_DIAG_STATIC_ASSERT_FAIL, decl->range,
                       "static assertion failed");
        } else {
            sema_error(s, CM_DIAG_STATIC_ASSERT_FAIL, decl->range, msg);
        }
        return CM_ERR_VERIFY;
    }
    return CM_OK;
}

static void complete_through_indirection(cm_sema *s, cm_type *t, cm_range r);

// In-progress sentinel for the record-layout re-entrancy guard (see
// complete_record). Distinct from CM_SIZE_UNKNOWN (=UINT32_MAX) and from any
// real record size; only ever transiently present on a STRUCT/UNION node while
// its layout is being computed, and cleared before complete_record returns.
#define CM_SIZE_INPROGRESS (CM_SIZE_UNKNOWN - 1u)

// ---------------------------------------------------------------------------
// typedef (docs/04 §8.1). C11+ allows redefinition to an *identical* type.
// ---------------------------------------------------------------------------
static cm_status check_typedef(cm_sema *s, cm_ast_node *decl) {
    cm_strid name = decl->u.decl.name;
    cm_type *ty = decl->u.decl.decl_type ? decl->u.decl.decl_type : decl->type;
    ty = sema_resolve_type(s, ty);

    // Complete an inline tag definition that the typedef's base type defines.
    if (ty) {
        cm_type *c = desugar(s, ty);
        if (c && (c->kind == CM_TYPE_STRUCT || c->kind == CM_TYPE_UNION) &&
            c->u.record.is_complete)
            (void)complete_record(s, c, decl->range);
        if (c && c->kind == CM_TYPE_ENUM && c->u.enum_.is_complete)
            (void)check_enum_constants(s, c);
        complete_through_indirection(s, ty, decl->range);
    }

    if (name == CM_STRID_NONE) return CM_OK;

    cm_sema_sym *prev = cm_sema_lookup_here(s, CM_NS_ORDINARY, name);
    if (prev) {
        if (!prev->is_typedef) {
            sema_error(s, CM_DIAG_REDECL_INCOMPAT, decl->range,
                       "redefinition of a non-typedef name as a typedef");
            if (prev->decl)
                sema_note_at(s, prev->decl->range, "previous declaration is here");
            return CM_ERR_VERIFY;
        }
        // typedef-of-typedef: allowed iff identical type (C11+); pre-C11 it is an
        // extension we accept but flag under -pedantic.
        bool identical = prev->type && ty &&
            cm_type_same(cm_sema_types(s), prev->type, ty);
        // Two `typedef struct T T;` forward declarations in separately-included
        // headers each mint a distinct incomplete `struct T` node (tags are not
        // globally interned), so cm_type_same() is conservatively false even
        // though the types are compatible. Accept same-kind/same-tag records and
        // enums as identical here (C 6.7.3: same tag => compatible).
        if (!identical && prev->type && ty) {
            cm_type *a = desugar(s, prev->type), *b = desugar(s, ty);
            if (a && b && a->kind == b->kind) {
                if ((a->kind == CM_TYPE_STRUCT || a->kind == CM_TYPE_UNION) &&
                    a->u.record.tag != CM_STRID_NONE &&
                    a->u.record.tag == b->u.record.tag)
                    identical = true;
                else if (a->kind == CM_TYPE_ENUM &&
                         a->u.enum_.tag != CM_STRID_NONE &&
                         a->u.enum_.tag == b->u.enum_.tag)
                    identical = true;
            }
        }
        if (!identical) {
            sema_error(s, CM_DIAG_TYPEDEF_REDEF, decl->range,
                       "typedef redefinition with a different type");
            if (prev->decl)
                sema_note_at(s, prev->decl->range, "previous definition is here");
            return CM_ERR_VERIFY;
        }
        if (!std_ge(s, CM_STD_C11))
            sema_ext(s, CM_DIAG_EXT_FEATURE, decl->range,
                     "redefinition of typedef is a C11 feature");
        return CM_OK;
    }

    cm_sema_sym *sym = cm_sema_declare(s, CM_NS_ORDINARY, name, decl);
    sym->is_typedef = true;
    sym->type = ty ? cm_type_canonical(cm_sema_types(s), ty) : nullptr;
    sym->linkage = CM_LINK_NONE;
    sym->duration = CM_SD_STATIC;

    bool deprecated = false;
    // typedef attribute list is folded away at M2 for the var path; nothing to
    // walk here generically, but record/enum attrs are checked in check_tag.
    (void)deprecated;
    return CM_OK;
}

// ---------------------------------------------------------------------------
// struct/union/enum tag declaration (docs/04 §8.1). Handles forward decls,
// definition + completion, kind-mismatch and redefinition diagnostics, member
// layout via cm_target_layout, and enum-constant value assignment.
// ---------------------------------------------------------------------------
static cm_type_kind tag_kind_of(cm_ast_node *decl) {
    return decl->u.tag.su_kind;  // CM_TYPE_STRUCT/UNION/ENUM
}

static cm_status check_tag(cm_sema *s, cm_ast_node *decl) {
    cm_type *ty = decl->type;
    if (!ty) return CM_OK;
    cm_strid tag = decl->u.tag.tag;
    cm_type_kind kind = tag_kind_of(decl);

    // Whether THIS syntactic declaration carries a body, read from the parser's
    // node BEFORE sema_resolve_type / interning. Both of those can fold a prior
    // completing definition's body into this (possibly shared) node in place, so
    // its is_complete bit afterwards reflects ANY definition of the tag, not this
    // declaration. A bare re-declaration `struct S;` after a definition (or before
    // one) must read incomplete here — it is a re-mention, not a (re)definition.
    bool is_complete = (kind == CM_TYPE_ENUM)
        ? ty->u.enum_.is_complete
        : ((kind == CM_TYPE_STRUCT || kind == CM_TYPE_UNION) &&
           ty->u.record.is_complete);

    ty = sema_resolve_type(s, ty);

    // Intern this tag node so completion folds into the single canonical (kind,
    // tag) representative shared by all references (docs/04 §7.5). For a complete
    // definition the representative adopts the body in place; subsequent layout
    // and tag-symbol bookkeeping operate on the canonical node so every prior
    // reference observes the members.
    if (tag != CM_STRID_NONE) {
        cm_type *canon = cm_type_ctx_intern_tag(cm_sema_types(s), ty);
        if (canon) ty = canon;
        decl->type = ty;
    }

    // Tag attributes (on the type node) — applies to a TYPE entity.
    cm_ast_node *tag_attrs = (kind == CM_TYPE_ENUM) ? ty->u.enum_.attrs
                                                    : ty->u.record.attrs;
    check_attr_list(s, tag_attrs, CM_ENT_TYPE, nullptr);

    if (tag != CM_STRID_NONE) {
        cm_sema_sym *prev = cm_sema_lookup_here(s, CM_NS_TAG, tag);
        if (prev) {
            cm_type *pc = prev->type;
            cm_type_kind pkind = pc ? pc->kind : CM_TYPE_NONE;
            if (pkind != kind) {
                sema_error(s, CM_DIAG_TAG_KIND_MISMATCH, decl->range,
                           "use of tag with a different kind "
                           "(struct/union/enum mismatch)");
                if (prev->decl)
                    sema_note_at(s, prev->decl->range,
                                 "previous use is here");
                return CM_ERR_VERIFY;
            }
            // Use the per-declaration `is_defined` flag, NOT the type node's
            // is_complete bit: tag interning shares ONE canonical node across the
            // forward decl and this definition, and intern_tag above may have
            // already folded this definition's body into that shared node (so its
            // is_complete now reads true even though the prior *declaration* was a
            // forward decl). is_defined is set only when a definition is seen.
            bool prev_complete = prev->is_defined;
            if (is_complete && prev_complete) {
                sema_error(s, CM_DIAG_TAG_REDEFINED, decl->range,
                           "redefinition of tag");
                if (prev->decl)
                    sema_note_at(s, prev->decl->range,
                                 "previous definition is here");
                return CM_ERR_VERIFY;
            }
            // A definition completing a prior forward decl: adopt the complete
            // type as the tag's symbol type so later uses see members.
            if (is_complete && !prev_complete) {
                prev->type = ty;
                prev->is_defined = true;
                prev->decl = decl;
            }
        } else {
            cm_sema_sym *sym = cm_sema_declare(s, CM_NS_TAG, tag, decl);
            sym->type = ty;
            sym->linkage = CM_LINK_NONE;
            sym->is_defined = is_complete;
        }
    }

    if (!is_complete) return CM_OK;   // forward declaration only

    if (kind == CM_TYPE_ENUM)
        return check_enum_constants(s, ty);
    return complete_record(s, ty, decl->range);
}

// Round `v` up to a multiple of `a` (a is a power of two >= 1).
static uint32_t align_up(uint32_t v, uint32_t a) {
    if (a <= 1) return v;
    return (v + (a - 1u)) & ~(a - 1u);
}

// Compute the byte size and alignment of an arbitrary (already type-resolved)
// type `t`, folding constant array lengths via the sema constant evaluator and
// reading already-laid-out record/enum types. Returns true and writes *out_size
// / *out_align on success; returns false for types whose size is not statically
// known here (VLA, incomplete tag, function, error). On success the size/align
// are also cached into the (canonical) type node so sizeof/_Alignof can answer.
//
// Standard C layout only: explicit alignas/aligned overrides on members and
// real bit-field bit-packing are not yet modeled (see complete_record notes).
static bool type_size_align(cm_sema *s, cm_type *t, uint32_t *out_size,
                            uint32_t *out_align) {
    if (!t) return false;
    cm_type *d = desugar(s, t);
    if (!d) return false;
    const cm_target_layout *tl = cm_sema_target(s);

    switch (d->kind) {
        case CM_TYPE_POINTER:
        case CM_TYPE_NULLPTR_T:
            *out_size = tl->pointer_size;
            *out_align = tl->pointer_align;
            break;

        case CM_TYPE_BITINT: {
            // _BitInt(N) is laid out in a container sized/aligned like the
            // smallest standard unsigned integer that holds N bits (psABI/AAPCS
            // both: 1/2/4/8/16-byte buckets up to __int128). Conservative.
            uint32_t w = d->u.bitint.width;
            uint32_t by = (w + 7u) / 8u;
            uint32_t bucket = 1u;
            while (bucket < by) bucket <<= 1;
            if (bucket > 16u) bucket = 16u;
            *out_size = bucket;
            *out_align = bucket;
            break;
        }

        case CM_TYPE_ENUM: {
            if (d->size == CM_SIZE_UNKNOWN) {
                (void)check_enum_constants(s, d);
            }
            uint32_t sz = (d->size != CM_SIZE_UNKNOWN) ? d->size : 4u;
            *out_size = sz;
            *out_align = sz ? sz : 1u;
            break;
        }

        case CM_TYPE_STRUCT:
        case CM_TYPE_UNION: {
            if (!d->u.record.is_complete) return false;
            if (d->size == CM_SIZE_UNKNOWN) {
                if (complete_record(s, d, (cm_range){ 0 }) != CM_OK)
                    return false;
            }
            if (d->size == CM_SIZE_UNKNOWN) return false;
            *out_size = d->size;
            *out_align = d->align ? d->align : 1u;
            break;
        }

        case CM_TYPE_ARRAY: {
            // Unsized ([]) arrays have no size; flexible array members are
            // handled by the caller. Fold the length and multiply by elem size.
            if (!d->u.array.length) {
                // Even with no length, lay out the ELEMENT type now: an unsized
                // array's bound is deduced from its initializer (cm_sema_init),
                // and that deduction needs the element's size — which for an
                // anonymous-struct element is only known once it is laid out.
                uint32_t esz0, eal0;
                (void)type_size_align(s, d->u.array.elem, &esz0, &eal0);
                return false;
            }
            cm_apint v;
            if (!sema_eval_iconst(s, d->u.array.length, &v)) return false;
            if (!cm_apint_fits_u64(v)) return false;
            uint64_t n = cm_apint_to_u64(v);
            uint32_t esz, eal;
            if (!type_size_align(s, d->u.array.elem, &esz, &eal)) return false;
            uint64_t total = (uint64_t)esz * n;
            if (total > CM_SIZE_UNKNOWN) return false;   // overflow guard
            *out_size = (uint32_t)total;
            *out_align = eal;
            break;
        }

        case CM_TYPE_COMPLEX:
        case CM_TYPE_IMAGINARY: {
            // _Complex/_Imaginary T: 2x the real type's size, real type's align.
            uint32_t esz, eal;
            if (!type_size_align(s, d->u.ptr.pointee, &esz, &eal)) return false;
            *out_size = esz * 2u;
            *out_align = eal;
            break;
        }

        case CM_TYPE_VLA:
        case CM_TYPE_FUNCTION:
        case CM_TYPE_VOID:
        case CM_TYPE_NONE:
            return false;

        default: {
            // Builtin scalar: read the target size/align table.
            if ((uint32_t)d->kind >= CM_TYPE__BUILTIN_COUNT) return false;
            uint16_t sz = cm_target_size_of(tl, d->kind);
            if (sz == 0) return false;
            *out_size = sz;
            *out_align = cm_target_align_of(tl, d->kind);
            break;
        }
    }

    // Cache onto the canonical node (idempotent; cheap).
    if (*out_align == 0) *out_align = 1u;
    d->size = *out_size;
    d->align = *out_align;
    return true;
}

static cm_status complete_record(cm_sema *s, cm_type *rec, cm_range r);

// Scan an attribute list for a bare attribute named `want` (matching either the
// plain spelling or the __want__ GNU alternate). Returns true if present.
static bool attr_list_has(cm_sema *s, cm_ast_node *list, const char *want) {
    if (!list) return false;
    if (list->kind != CM_AST_ATTR && list->kind != CM_AST_ATTR_LIST) return false;
    size_t wl = strlen(want);
    bool is_list = (list->kind == CM_AST_ATTR_LIST);
    uint32_t nk = is_list ? list->kid_count : 1u;
    for (uint32_t i = 0; i < nk; i++) {
        cm_ast_node *a = is_list ? list->kids[i] : list;
        if (!a || a->kind != CM_AST_ATTR) continue;
        size_t nlen = 0;
        const char *nm = attr_name_str(s, a->u.attr.name, &nlen);
        if (nlen == wl && memcmp(nm, want, wl) == 0) return true;
        // GNU double-underscore alternate spelling __want__.
        if (nlen == wl + 4 && nm[0] == '_' && nm[1] == '_' &&
            memcmp(nm + 2, want, wl) == 0 &&
            nm[nlen - 2] == '_' && nm[nlen - 1] == '_') return true;
    }
    return false;
}

// Scan an attribute list for aligned(N); returns N (>0) if present, else 0. The
// argument is captured as interned decimal text in args_raw.
static uint32_t attr_list_aligned(cm_sema *s, cm_ast_node *list) {
    if (!list) return 0;
    if (list->kind != CM_AST_ATTR && list->kind != CM_AST_ATTR_LIST) return 0;
    bool is_list = (list->kind == CM_AST_ATTR_LIST);
    uint32_t nk = is_list ? list->kid_count : 1u;
    for (uint32_t i = 0; i < nk; i++) {
        cm_ast_node *a = is_list ? list->kids[i] : list;
        if (!a || a->kind != CM_AST_ATTR) continue;
        size_t nlen = 0;
        const char *nm = attr_name_str(s, a->u.attr.name, &nlen);
        bool is_aligned = (nlen == 7 && memcmp(nm, "aligned", 7) == 0) ||
                          (nlen == 11 && memcmp(nm, "__aligned__", 11) == 0);
        if (!is_aligned || a->u.attr.args_raw == CM_STRID_NONE) continue;
        size_t al = 0;
        const char *as = cm_intern_str(cm_sema_interner(s), a->u.attr.args_raw, &al);
        uint32_t v = 0;
        for (size_t k = 0; k < al && as[k] >= '0' && as[k] <= '9'; k++)
            v = v * 10u + (uint32_t)(as[k] - '0');
        if (v && (v & (v - 1)) == 0) return v;   // power of two only
    }
    return 0;
}

// Peel pointer/array layers off a member type and, if the innermost desugared
// type is a complete record/union that is not yet laid out (commonly an
// anonymous tagless struct reachable only through a pointer or array, which has
// no standalone definition site), lay it out here. Without this, such a record
// keeps its members at offset CM_SIZE_UNKNOWN and downstream offset arithmetic
// silently resolves members to offset 0 (a miscompile). Also handles a reached
// complete enum so its constants are processed.
static void complete_through_indirection(cm_sema *s, cm_type *t, cm_range r) {
    for (int guard = 0; guard < 64; ++guard) {
        cm_type *d = desugar(s, t);
        if (!d) return;
        if (d->kind == CM_TYPE_POINTER || d->kind == CM_TYPE_ATOMIC ||
            d->kind == CM_TYPE_COMPLEX || d->kind == CM_TYPE_IMAGINARY) {
            t = d->u.ptr.pointee;
            continue;
        }
        if (d->kind == CM_TYPE_ARRAY) { t = d->u.array.elem; continue; }
        if (d->kind == CM_TYPE_VLA)   { t = d->u.vla.elem;   continue; }
        if ((d->kind == CM_TYPE_STRUCT || d->kind == CM_TYPE_UNION) &&
            d->u.record.is_complete && d->size == CM_SIZE_UNKNOWN)
            (void)complete_record(s, d, r);
        else if (d->kind == CM_TYPE_ENUM && d->u.enum_.is_complete)
            (void)check_enum_constants(s, d);
        return;
    }
}

// Complete a struct/union: check member names (duplicates), recurse into nested
// tag/member types, then call the target's record-layout chokepoint.
static cm_status complete_record(cm_sema *s, cm_type *rec, cm_range r) {
    if (!rec || (rec->kind != CM_TYPE_STRUCT && rec->kind != CM_TYPE_UNION))
        return CM_OK;
    if (!rec->u.record.is_complete) return CM_OK;
    if (rec->size != CM_SIZE_UNKNOWN) return CM_OK;   // already laid out / in progress

    // Re-entrancy guard. complete_through_indirection() peels pointer/array
    // layers to lay out anonymous records reachable only through indirection;
    // a self- or mutually-referential record (e.g. `struct{ self *p; }`) would
    // otherwise recurse forever, since rec->size is not finalized until the end
    // of this function. Mark layout as "in progress" with a sentinel that is
    // distinct from CM_SIZE_UNKNOWN so a re-entrant call returns early above.
    // A pointer's size never depends on its pointee's layout, so returning
    // early on the indirection path is correct; the outer call finalizes size.
    // Restored to UNKNOWN on every early-out so a later retry can complete it.
    rec->size = CM_SIZE_INPROGRESS;

    cm_status worst = CM_OK;
    uint32_t n = rec->u.record.member_count;
    cm_member *members = rec->u.record.members;
    for (uint32_t i = 0; i < n; ++i) {
        cm_member *m = &members[i];

        // Resolve typedef-name / tag references in the member type before any
        // layout/desugar query reads it.
        m->type = sema_resolve_type(s, m->type);

        // member attributes -> FIELD entity.
        check_attr_list(s, m->attrs, CM_ENT_FIELD, nullptr);

        // bit-field width must be an integer constant expression when present.
        if (m->bitwidth && m->bitwidth->kind != CM_AST_ERROR) {
            cm_apint w;
            if (!sema_eval_iconst(s, m->bitwidth, &w)) {
                sema_error(s, CM_DIAG_ENUM_VALUE_NONCONST, m->bitwidth->range,
                           "bit-field width is not an integer constant "
                           "expression");
                worst = CM_ERR_VERIFY;
            }
        }

        // duplicate named members (anonymous members may repeat CM_STRID_NONE).
        if (m->name != CM_STRID_NONE) {
            for (uint32_t j = 0; j < i; ++j) {
                if (members[j].name == m->name) {
                    sema_error(s, CM_DIAG_DUP_MEMBER, r,
                               "duplicate member name");
                    worst = CM_ERR_VERIFY;
                    break;
                }
            }
        }

        // Recurse into a nested complete record/enum member type so its layout
        // and enum constants are processed before we lay this record out.
        cm_type *mc = desugar(s, m->type);
        if (mc && (mc->kind == CM_TYPE_STRUCT || mc->kind == CM_TYPE_UNION) &&
            mc->u.record.is_complete)
            (void)complete_record(s, mc, r);
        else if (mc && mc->kind == CM_TYPE_ENUM && mc->u.enum_.is_complete)
            (void)check_enum_constants(s, mc);
        else
            // Anonymous/incomplete-layout record reachable through a pointer or
            // array layer: lay it out so its members get real offsets.
            complete_through_indirection(s, m->type, r);
    }

    // Standard C record layout (docs/04 §7.5). Members are placed in source
    // order; each at the next offset rounded up to the member's alignment. The
    // record's alignment is the max of its members' alignments (>=1); its size
    // is the running offset rounded up to that alignment. For a union every
    // member starts at offset 0 and the size is the max member size (rounded to
    // align). A trailing flexible array member ([] with no length) contributes
    // alignment but zero size. Empty struct -> size 0 (gnu), align 1.
    //
    // Bit-fields: not yet bit-packed. Each named bit-field currently occupies a
    // full member of its declared (allocation-unit) type at a fresh aligned
    // offset. This over-allocates for packed bit-fields and is INTENTIONALLY
    // conservative; no toolchain source relies on bit-field bit positions for
    // by-value passing. Documented deferral (Phase 1).
    bool is_union = (rec->kind == CM_TYPE_UNION);
    uint32_t offset = 0;       // running offset (struct) / unused (union)
    uint32_t max_size = 0;     // union: largest member
    uint32_t rec_align = 1;

    // Bit-field packing cursor (struct only; little-endian SysV/GCC model).
    // `bit_used` = bits already consumed in the current allocation unit, which
    // begins at byte `offset`; `unit_size` = the size (bytes) of that unit's
    // declared type. A run of consecutive bit-fields that fit are packed into
    // the same unit; a non-bit-field, a width-0 field, or a field that does not
    // fit starts a fresh unit. For a union each bit-field sits at bit 0.
    uint32_t bit_used = 0;
    uint32_t unit_size = 0;

    // GNU __attribute__((packed)): no inter-member padding and a record alignment
    // of 1 (unless an explicit aligned(N) raises it). __attribute__((aligned(N)))
    // on the record raises its alignment to at least N.
    bool rec_packed = attr_list_has(s, rec->u.record.attrs, "packed");
    uint32_t rec_force_align = attr_list_aligned(s, rec->u.record.attrs);

    for (uint32_t i = 0; i < n; ++i) {
        cm_member *m = &members[i];
        m->offset = CM_SIZE_UNKNOWN;
        m->bit_offset = 0;
        m->bit_width = 0;
        bool m_packed = rec_packed || attr_list_has(s, m->attrs, "packed");
        uint32_t m_force_align = attr_list_aligned(s, m->attrs);

        // ------------------------------------------------------------------
        // Bit-field member (little-endian SysV/GCC packing).
        // ------------------------------------------------------------------
        if (m->bitwidth && m->bitwidth->kind != CM_AST_ERROR) {
            cm_apint wv;
            uint32_t bw = 0;
            if (sema_eval_iconst(s, m->bitwidth, &wv) && cm_apint_fits_u64(wv))
                bw = (uint32_t)cm_apint_to_u64(wv);
            uint32_t usz = 0, ual = 1;
            (void)type_size_align(s, m->type, &usz, &ual);
            if (usz == 0) usz = 4;
            uint32_t unit_bits = usz * 8u;
            if (bw > unit_bits) bw = unit_bits;   // already diagnosed if invalid
            // The declared type's alignment still constrains the record.
            uint32_t mal = ual;
            if (m_packed) mal = 1;
            if (m_force_align > mal) mal = m_force_align;
            if (mal > rec_align) rec_align = mal;

            if (is_union) {
                m->offset = 0;
                m->bit_offset = 0;
                m->bit_width = bw;
                if (usz > max_size) max_size = usz;
                continue;
            }

            if (bw == 0) {
                // Zero-width bit-field: terminate the current unit; the next
                // bit-field starts on a fresh (type-aligned, packed=>byte)
                // boundary. Carries no storage, no name.
                if (bit_used > 0) {
                    offset += unit_size;
                    bit_used = 0; unit_size = 0;
                }
                if (!m_packed) offset = align_up(offset, ual);
                m->bit_width = 0;
                continue;
            }

            // Continue the current unit if the field fits and the unit's type
            // matches in size (GCC coalesces same-size adjacent units); else
            // open a new unit at the next aligned offset.
            bool fits = (unit_size == usz) && (bit_used + bw <= unit_bits);
            if (!fits) {
                if (bit_used > 0) offset += unit_size;   // close previous unit
                offset = align_up(offset, m_packed ? 1u : ual);
                bit_used = 0; unit_size = usz;
            }
            m->offset = offset;
            m->bit_offset = bit_used;
            m->bit_width = bw;
            bit_used += bw;
            continue;
        }

        // A non-bit-field member terminates any open bit-field unit.
        if (!is_union && bit_used > 0) {
            offset += unit_size;
            bit_used = 0; unit_size = 0;
        }

        // Flexible array member: trailing unsized array contributes 0 size but
        // its element alignment still constrains the record.
        cm_type *md = desugar(s, m->type);
        bool is_flex = md && md->kind == CM_TYPE_ARRAY && !md->u.array.length;

        uint32_t msz = 0, mal = 1;
        if (is_flex) {
            uint32_t esz, eal;
            if (type_size_align(s, md->u.array.elem, &esz, &eal)) mal = eal;
            msz = 0;
        } else if (!type_size_align(s, m->type, &msz, &mal)) {
            // Size not statically known (e.g. incomplete/VLA member): we cannot
            // lay this record out. Leave it UNKNOWN; downstream sizeof reports
            // non-constant. Already diagnosed elsewhere for true errors.
            rec->size = CM_SIZE_UNKNOWN;   // undo the in-progress sentinel
            return worst;
        }
        if (mal == 0) mal = 1;
        // packed collapses the member's alignment requirement to 1; a per-member
        // aligned(N) raises it back up.
        if (m_packed) mal = 1;
        if (m_force_align > mal) mal = m_force_align;
        if (mal > rec_align) rec_align = mal;

        if (is_union) {
            m->offset = 0;
            if (msz > max_size) max_size = msz;
        } else {
            offset = align_up(offset, mal);
            m->offset = offset;
            offset += msz;
        }
    }

    // Close a trailing open bit-field unit.
    if (!is_union && bit_used > 0) offset += unit_size;

    if (rec_force_align > rec_align) rec_align = rec_force_align;
    uint32_t total = is_union ? max_size : offset;
    total = align_up(total, rec_align);

    rec->align = rec_align;
    rec->size = total;   // set LAST: doubles as the "already laid out" guard.
    return worst;
}

// Assign values to an enum's constants (docs/04 §8.1). Sequential from 0 unless
// an explicit `= iconst` overrides; each becomes an ordinary-namespace symbol.
static cm_status check_enum_constants(cm_sema *s, cm_type *en) {
    if (!en || en->kind != CM_TYPE_ENUM || !en->u.enum_.is_complete)
        return CM_OK;
    // Idempotency guard: enum constants are declared exactly once per enum type.
    // The same complete enum type can be reached more than once (e.g. via its
    // typedef as a struct-member type AND its own declaration); declaring the
    // enumerators twice would spuriously diagnose "redeclaration of enumerator".
    // We use the layout `size` field (left UNKNOWN by the no-op enum layout) as
    // the marker — set to a sentinel below once processed.
    if (en->size != CM_SIZE_UNKNOWN) return CM_OK;

    const cm_target_layout *tl = cm_sema_target(s);

    // Underlying type: C23 fixed type if present, else int (the layout area may
    // refine narrow underlying types; for value assignment we use a wide signed
    // accumulator and validate fit against int unless fixed-typed).
    cm_type *fixed = en->u.enum_.underlying;
    bool have_fixed = (fixed != nullptr);

    cm_status worst = CM_OK;
    // Running counter; default underlying is int (32-bit signed here).
    int64_t next = 0;
    bool have_next = true;

    uint32_t n = en->u.enum_.enumerator_count;
    cm_enumerator *ens = en->u.enum_.enumerators;
    for (uint32_t i = 0; i < n; ++i) {
        cm_enumerator *e = &ens[i];
        check_attr_list(s, e->attrs, CM_ENT_ENUMTOR, nullptr);

        int64_t val = 0;
        if (e->value && e->value->kind != CM_AST_ERROR) {
            cm_apint v;
            if (!sema_eval_iconst(s, e->value, &v)) {
                sema_error(s, CM_DIAG_ENUM_VALUE_NONCONST, e->value->range,
                           "enumerator value is not an integer constant "
                           "expression");
                worst = CM_ERR_VERIFY;
                have_next = false;
            } else if (!cm_apint_fits_i64(v) && !cm_apint_fits_u64(v)) {
                sema_error(s, CM_DIAG_ENUM_VALUE_OVERFLOW, e->value->range,
                           "enumerator value is out of range");
                worst = CM_ERR_VERIFY;
                have_next = false;
            } else {
                val = cm_apint_fits_i64(v)
                    ? (int64_t)cm_apint_to_u64(v)
                    : (int64_t)cm_apint_to_u64(v);
                next = val;
                have_next = true;
            }
        } else {
            if (!have_next) {
                // Could not derive a successor after a bad explicit value: skip
                // value assignment but keep declaring the name for recovery.
                val = 0;
            } else {
                val = next;
            }
        }

        // Without a fixed underlying type, plain enum constants have type int and
        // must be representable in int (C23 6.7.2.2). Flag overflow as extension.
        if (!have_fixed && have_next) {
            if (val < INT32_MIN || val > INT32_MAX)
                sema_ext(s, CM_DIAG_ENUM_VALUE_OVERFLOW,
                         e->value ? e->value->range : (cm_range){ 0 },
                         "enumerator value exceeds range of 'int'");
        }

        // Declare the enumerator in the ordinary name space with its folded value.
        if (e->name != CM_STRID_NONE) {
            cm_sema_sym *prev = cm_sema_lookup_here(s, CM_NS_ORDINARY, e->name);
            if (prev) {
                sema_error(s, CM_DIAG_REDECL_INCOMPAT,
                           e->value ? e->value->range : (cm_range){ 0 },
                           "redeclaration of enumerator");
                worst = CM_ERR_VERIFY;
            } else {
                cm_sema_sym *sym = cm_sema_declare(s, CM_NS_ORDINARY, e->name,
                                                   nullptr);
                sym->type = have_fixed ? fixed
                                       : cm_type_builtin(cm_sema_types(s),
                                                         CM_TYPE_INT);
                sym->linkage = CM_LINK_NONE;
                sym->duration = CM_SD_STATIC;
                sym->has_value = have_next;
                sym->value_is_float = false;
                if (have_next)
                    sym->ival = cm_apint_from_i64(val, 64, true);
            }
        }

        if (have_next) next = next + 1;
    }

    if (tl->layout_enum) tl->layout_enum(tl, en);
    // Mark processed (idempotency). If the layout backend did not assign a size
    // (the sema-default enum layout is a no-op), fall back to the underlying
    // type's size/align (C23 fixed underlying type, e.g. `enum : unsigned char`)
    // or to int — so the marker is non-UNKNOWN and the enum is not re-checked.
    // Compute the underlying size via the target layout table (type_size_align),
    // NOT the raw type-node `->size` field, which is left UNKNOWN for freshly
    // created builtin underlying-type nodes (the layout table is the source of
    // truth). Set `align` too: without it the enum would carry align 0 and
    // mis-pad any aggregate that embeds it.
    if (en->size == CM_SIZE_UNKNOWN) {
        cm_type *u = en->u.enum_.underlying;
        uint32_t usz = 0, ual = 0;
        if (u && type_size_align(s, u, &usz, &ual) && usz != 0) {
            en->size  = usz;
            en->align = (ual != 0) ? ual : usz;
        } else {
            en->size  = 4u;
            en->align = 4u;
        }
    }
    return worst;
}

// ---------------------------------------------------------------------------
// Objects and functions (docs/04 §8.1). Linkage/duration, redeclaration merge,
// tentative defs / multiple defs, C23 auto + constexpr, alignas, initializer,
// and attribute semantics.
// ---------------------------------------------------------------------------
static bool decl_has_initializer(cm_ast_node *decl, cm_ast_node **out_init) {
    // For VAR_DECL the initializer (if any) is kids[0]; for FUNC_DECL the body is
    // kids[last] (a CM_AST_COMPOUND). We only treat an initializer for VAR_DECL.
    if (decl->kind != CM_AST_VAR_DECL) { if (out_init) *out_init = nullptr; return false; }
    if (decl->kid_count >= 1 && decl->kids[0] &&
        decl->kids[0]->kind != CM_AST_ERROR) {
        if (out_init) *out_init = decl->kids[0];
        return true;
    }
    if (out_init) *out_init = nullptr;
    return false;
}

static bool func_has_body(cm_ast_node *decl) {
    if (decl->kind != CM_AST_FUNC_DECL) return false;
    for (uint32_t i = 0; i < decl->kid_count; ++i) {
        if (decl->kids[i] && decl->kids[i]->kind == CM_AST_COMPOUND)
            return true;
    }
    return false;
}

// Validate array bounds embedded in a declared type (docs/04 §8.1, C23 6.7.6.2).
// A sized array's length must be an integer constant expression that is > 0; a
// non-constant length at non-block scope (or for a type that cannot be a VLA) is
// a constraint violation. The parser models a bracketed constant-expr as an
// ARRAY whose `length` is the unfolded expr; a clearly runtime length is a VLA.
// We recurse through array/pointer element types so `int a[-1][2]` etc. are
// caught. Returns CM_OK or CM_ERR_VERIFY (recovery-safe; never crashes).
static cm_status check_array_bounds(cm_sema *s, cm_type *t, cm_range r,
                                    bool block_scope) {
    cm_type *d = t ? desugar(s, t) : nullptr;
    if (!d) return CM_OK;
    switch (d->kind) {
        case CM_TYPE_ARRAY: {
            cm_status worst = CM_OK;
            cm_ast_node *len = d->u.array.length;
            if (len && len->kind != CM_AST_ERROR) {
                // At block scope a non-constant length is a legal VLA, so fold
                // silently (emit=false) and accept a non-constant result. At
                // file scope (no VLA) emit the underlying reason then our note.
                cm_const_value cv;
                bool is_const = cm_sema_fold(s, len, /*require_int=*/true,
                                             /*emit=*/!block_scope, &cv);
                if (!is_const) {
                    if (!block_scope) {
                        sema_error(s, CM_DIAG_SEMA_NEG_SIZE, len->range,
                                   "size of array at file scope must be an "
                                   "integer constant expression");
                        worst = CM_ERR_VERIFY;
                    }
                } else if (cm_apint_is_negative(cv.i)) {
                    sema_error(s, CM_DIAG_SEMA_NEG_SIZE, len->range,
                               "array size is negative");
                    worst = CM_ERR_VERIFY;
                } else if (cm_apint_is_zero(cv.i)) {
                    sema_error(s, CM_DIAG_SEMA_NEG_SIZE, len->range,
                               "array size must be greater than zero");
                    worst = CM_ERR_VERIFY;
                }
            }
            cm_status est = check_array_bounds(s, d->u.array.elem, r,
                                               block_scope);
            if (est == CM_ERR_VERIFY) worst = CM_ERR_VERIFY;
            return worst;
        }
        case CM_TYPE_POINTER:
        case CM_TYPE_ATOMIC:
            return check_array_bounds(s, d->u.ptr.pointee, r, block_scope);
        default:
            return CM_OK;
    }
}

// Upper bound on VLA-bound parameter size expressions we evaluate at entry for a
// single function. Practically tiny (a parameter list rarely has more than a
// handful of array params); a list longer than this simply does not get the
// extra entry-time evaluations, which is conservative (never miscompiles a
// constant-bound param, only risks dropping a side effect in pathological cases).
#define CM_SEMA_MAX_VLA_PARAM_SIZES 64

// Prepend `n` VLA-bound size expressions (in declaration order) to function
// `decl`'s body as expression-statements, so their side effects run at entry.
// Each expr is wrapped in a synthesized CM_AST_EXPR_STMT (arena-allocated, id 0,
// carrying the expr's source range), and the body COMPOUND's kids array is
// rebuilt with the new statements first. The body is later walked by
// cm_sema_check_function_body, so these statements are sema-checked and lowered
// like any user statement — no special-casing in sema or codegen.
static void prepend_vla_param_size_evals(cm_sema *s, cm_ast_node *decl,
                                         cm_ast_node *const *sizes, uint32_t n) {
    if (n == 0) return;
    // Locate the body (last COMPOUND kid), mirroring cm_sema_check_function_body.
    cm_ast_node *body = nullptr;
    for (uint32_t i = decl->kid_count; i-- > 0;) {
        if (decl->kids[i] && decl->kids[i]->kind == CM_AST_COMPOUND) {
            body = decl->kids[i];
            break;
        }
    }
    if (!body) return;

    cm_arena *a = cm_sema_arena(s);
    uint32_t new_count = body->kid_count + n;
    cm_ast_node **kids = CM_ARENA_NEW_N(a, cm_ast_node *, new_count);
    for (uint32_t i = 0; i < n; ++i) {
        cm_ast_node *es = CM_ARENA_NEW(a, cm_ast_node);
        *es = (cm_ast_node){
            .kind = CM_AST_EXPR_STMT,
            .id = 0,
            .range = sizes[i]->range,
        };
        cm_ast_node **child = CM_ARENA_NEW_N(a, cm_ast_node *, 1);
        child[0] = sizes[i];
        es->kids = child;
        es->kid_count = 1;
        kids[i] = es;
    }
    for (uint32_t i = 0; i < body->kid_count; ++i)
        kids[n + i] = body->kids[i];
    body->kids = kids;
    body->kid_count = new_count;
}

static cm_status check_object_or_func(cm_sema *s, cm_ast_node *decl) {
    cm_strid name = decl->u.decl.name;
    uint32_t flags = decl->u.decl.flags;
    cm_type *ty = decl->u.decl.decl_type ? decl->u.decl.decl_type : decl->type;
    ty = sema_resolve_type(s, ty);
    bool file_scope = at_file_scope(s);
    bool is_func = (decl->kind == CM_AST_FUNC_DECL) || type_is_function(s, ty);

    cm_ast_node *init = nullptr;
    bool has_init = decl_has_initializer(decl, &init);
    bool has_body = func_has_body(decl);

    cm_ent_mask ent = is_func ? CM_ENT_FUNC : CM_ENT_VAR;

    // --- storage-class context validation -----------------------------------
    bool has_extern = (flags & CM_DECLF_EXTERN) != 0;
    bool has_static = (flags & CM_DECLF_STATIC) != 0;
    bool has_auto   = (flags & CM_DECLF_AUTO) != 0;
    bool has_register = (flags & CM_DECLF_REGISTER) != 0;
    bool has_constexpr = (flags & CM_DECLF_CONSTEXPR) != 0;

    if (file_scope && (has_register)) {
        sema_error(s, CM_DIAG_BAD_STORAGE, decl->range,
                   "illegal storage class on file-scoped declaration");
        // continue (recovery)
    }
    if (has_extern && has_static) {
        sema_error(s, CM_DIAG_BAD_STORAGE, decl->range,
                   "cannot combine 'extern' and 'static'");
    }

    // --- C23 'auto' object type inference (docs/13) -------------------------
    // In C23, `auto` as a declaration with no other type specifier infers the
    // type from the initializer. The parser leaves CM_DECLF_AUTO set; when the
    // declared type is still pending/none we attempt inference.
    bool auto_infer = has_auto && !is_func &&
                      (ty == nullptr || desugar(s, ty) == nullptr ||
                       desugar(s, ty)->kind == CM_TYPE_NONE);
    if (auto_infer) {
        if (!std_ge(s, CM_STD_C23))
            sema_ext(s, CM_DIAG_EXT_FEATURE, decl->range,
                     "type inference with 'auto' is a C23 feature");
        if (!has_init) {
            sema_error(s, CM_DIAG_AUTO_NOINIT, decl->range,
                       "declaration of 'auto' object requires an initializer");
            return CM_ERR_VERIFY;
        }
        // Infer from the initializer expression's type.
        cm_ast_node *out = init;
        (void)sema_type_expr(s, init, &out);
        if (out) decl->kids[0] = out;
        cm_type *inferred = out ? out->type : nullptr;
        if (inferred) {
            ty = cm_type_canonical(cm_sema_types(s), inferred);
            decl->type = ty;
            decl->u.decl.decl_type = ty;
        }
    }

    // --- constexpr objects (docs/04 §8.1 / C23) -----------------------------
    if (has_constexpr) {
        if (!std_ge(s, CM_STD_C23))
            sema_ext(s, CM_DIAG_EXT_FEATURE, decl->range,
                     "'constexpr' is a C23 feature");
        if (is_func) {
            sema_error(s, CM_DIAG_BAD_STORAGE, decl->range,
                       "'constexpr' cannot be applied to a function");
        } else if (!has_init) {
            sema_error(s, CM_DIAG_CONSTEXPR_NOINIT, decl->range,
                       "'constexpr' object requires an initializer");
            return CM_ERR_VERIFY;
        }
    }

    // --- void object check --------------------------------------------------
    if (!is_func && ty && type_is_void(s, ty)) {
        sema_error(s, CM_DIAG_VOID_OBJECT, decl->range,
                   "variable has incomplete type 'void'");
        return CM_ERR_VERIFY;
    }

    // --- array-bound constraint check (C23 6.7.6.2) -------------------------
    if (!is_func && ty &&
        check_array_bounds(s, ty, decl->range, !file_scope) == CM_ERR_VERIFY)
        return CM_ERR_VERIFY;

    // Cache size/align onto the (canonical) declared type for complete object
    // types. This folds constant array lengths into the type node's `size` so
    // sizeof/_Alignof on the object — and the codegen size queries — get the
    // right answer without re-folding the length expression at every use.
    // Best-effort: types whose size is not statically known here (VLA,
    // incomplete tag, function) are simply skipped.
    if (!is_func && ty) {
        uint32_t osz, oal;
        (void)type_size_align(s, ty, &osz, &oal);
    }

    // --- linkage + duration -------------------------------------------------
    cm_sema_sym *prev = name != CM_STRID_NONE
        ? cm_sema_lookup_here(s, CM_NS_ORDINARY, name) : nullptr;

    cm_linkage link;
    cm_storage_duration dur;
    compute_linkage_duration(flags, is_func, file_scope, prev, &link, &dur);

    // An initializer on a block-scope `extern` declaration is an error
    // (C23 6.7.10p5).
    if (has_init && has_extern && !file_scope) {
        sema_error(s, CM_DIAG_INIT_BAD_LINKAGE, init->range,
                   "'extern' variable cannot have an initializer at block scope");
    }

    // --- redeclaration merge ------------------------------------------------
    if (prev) {
        if (prev->is_typedef) {
            sema_error(s, CM_DIAG_REDECL_INCOMPAT, decl->range,
                       "redefinition of a typedef name as a different kind of "
                       "symbol");
            if (prev->decl)
                sema_note_at(s, prev->decl->range, "previous declaration is here");
            return CM_ERR_VERIFY;
        }

        // Linkage agreement: a `static` redeclaration after a non-static one (or
        // vice versa, excluding the extern-after-static special case) conflicts.
        if (link != prev->linkage &&
            !(has_extern && prev->linkage == CM_LINK_INTERNAL)) {
            sema_error(s, CM_DIAG_REDECL_LINKAGE, decl->range,
                       "conflicting linkage in redeclaration");
            if (prev->decl)
                sema_note_at(s, prev->decl->range, "previous declaration is here");
            return CM_ERR_VERIFY;
        }

        // Type compatibility + composite merge.
        bool std_c23 = cm_sema_is_c23(s);
        if (prev->type && ty &&
            !cm_type_compatible(cm_sema_types(s), prev->type, ty, std_c23)) {
            sema_error(s, CM_DIAG_REDECL_INCOMPAT, decl->range,
                       "conflicting types for redeclaration");
            if (prev->decl)
                sema_note_at(s, prev->decl->range, "previous declaration is here");
            return CM_ERR_VERIFY;
        }
        if (prev->type && ty) {
            cm_type *comp = cm_type_composite(cm_sema_types(s), prev->type, ty,
                                              std_c23);
            if (comp) { prev->type = comp; decl->type = comp; }
        } else if (ty && !prev->type) {
            prev->type = cm_type_canonical(cm_sema_types(s), ty);
        }

        // Multiple definitions: two function bodies, or two initialized objects
        // (a tentative definition + a real one is fine; two reals are not).
        bool this_def = is_func ? has_body : has_init;
        if (this_def && prev->is_defined) {
            sema_error(s, CM_DIAG_REDEFINITION, decl->range,
                       "redefinition");
            if (prev->decl)
                sema_note_at(s, prev->decl->range, "previous definition is here");
            return CM_ERR_VERIFY;
        }
        if (this_def) { prev->is_defined = true; prev->decl = decl; }

        // Attribute checks still apply to the redeclaration.
        bool dep = false;
        for (uint32_t i = 0; i < decl->kid_count; ++i) {
            if (decl->kids[i] && decl->kids[i]->kind == CM_AST_ATTR_LIST)
                check_attr_list(s, decl->kids[i], ent, &dep);
        }
    } else {
        // Fresh declaration: declare the symbol.
        cm_sema_sym *sym = name != CM_STRID_NONE
            ? cm_sema_declare(s, CM_NS_ORDINARY, name, decl) : nullptr;
        if (sym) {
            sym->type = ty ? cm_type_canonical(cm_sema_types(s), ty) : nullptr;
            sym->linkage = link;
            sym->duration = dur;
            sym->is_defined = is_func ? has_body : has_init;

            bool dep = false;
            for (uint32_t i = 0; i < decl->kid_count; ++i) {
                if (decl->kids[i] && decl->kids[i]->kind == CM_AST_ATTR_LIST)
                    check_attr_list(s, decl->kids[i], ent, &dep);
            }
            (void)dep;
        }
    }

    // --- alignas specifier (folded value, if any) ---------------------------
    if (decl->u.decl.align_bytes != 0) {
        uint32_t a = decl->u.decl.align_bytes;
        // alignment must be a power of two.
        if ((a & (a - 1)) != 0) {
            sema_error(s, CM_DIAG_BAD_ALIGNAS, decl->range,
                       "requested alignment is not a power of two");
        }
        if (is_func) {
            sema_error(s, CM_DIAG_BAD_ALIGNAS, decl->range,
                       "'alignas' cannot be applied to a function");
        }
    }

    // --- initializer checking (non-auto path) -------------------------------
    if (has_init && !auto_infer) {
        cm_type *target = ty ? cm_type_canonical(cm_sema_types(s), ty) : nullptr;
        // Type the initializer EXPRESSION subtree (constraint checking +
        // canonical types + implicit-conversion insertion), the same as any
        // other expression. sema_check_initializer only verifies structure /
        // constancy; without this a scalar initializer whose RHS is a computed
        // expression (e.g. `int a = 2*3;`) reaches lowering with a null type
        // and fails as "expression (untyped)". Only for scalar inits — an
        // aggregate initializer is a brace list handled by check_initializer.
        if (init->kind != CM_AST_INIT_LIST) {
            cm_ast_node *tout = init;
            (void)sema_type_expr(s, init, &tout);
            if (tout) { init = tout; decl->kids[0] = tout; }
        }
        if (target)
            (void)sema_check_initializer(s, target, init);
        // constexpr requires a constant initializer.
        if (has_constexpr) {
            bool is_float = false;
            cm_apint iv; cm_apfloat fv;
            if (!sema_eval_const(s, init, &is_float, &iv, &fv)) {
                sema_error(s, CM_DIAG_CONSTEXPR_NONCONST, init->range,
                           "'constexpr' object must have a constant initializer");
                return CM_ERR_VERIFY;
            }
            // A constexpr object is itself a named constant: record its folded
            // value on the symbol so later constant expressions (array bounds,
            // case labels, nested constexpr initializers) can use it. For an
            // integer target, store the value cast to the declared type's
            // representation (which also realizes any well-defined truncation).
            cm_sema_sym *csym = name != CM_STRID_NONE
                ? cm_sema_lookup_here(s, CM_NS_ORDINARY, name) : nullptr;
            if (csym) {
                csym->has_value = true;
                csym->value_is_float = is_float;
                cm_type *cdd = ty ? desugar(s, ty) : nullptr;
                if (is_float) {
                    // A floating constant initializing an integer target loses
                    // the fractional part (and possibly the whole value): a
                    // narrowing the C23 constexpr rule forbids.
                    if (cdd && cm_type_is_integer(cdd)) {
                        sema_error(s, CM_DIAG_CONSTEXPR_NARROW, init->range,
                                   "constexpr initializer narrows to the "
                                   "target type");
                        return CM_ERR_VERIFY;
                    }
                    csym->fval = fv;
                } else {
                    uint16_t w; bool sgn;
                    if (cdd && cm_type_is_integer(cdd) &&
                        cm_sema_int_repr(s, cdd, &w, &sgn)) {
                        bool ovf = false;
                        cm_apint fit = cm_apint_cast(iv, w, sgn, &ovf);
                        // C23: a constexpr initializer must not narrow (lose
                        // value) when converted to the declared type.
                        if (ovf) {
                            sema_error(s, CM_DIAG_CONSTEXPR_NARROW, init->range,
                                       "constexpr initializer narrows to the "
                                       "target type");
                            return CM_ERR_VERIFY;
                        }
                        csym->ival = fit;
                    } else {
                        csym->ival = iv;
                    }
                }
            }
        }
    }

    // --- recurse into a function body --------------------------------------
    if (is_func && has_body) {
        // Push a function scope, declare params as ordinary names, then check the
        // body statement. Parameter types come from the function type.
        cm_sema_push_scope(s, CM_SCOPE_FUNCTION);
        cm_type *ft = desugar(s, ty);
        // K&R (old-style) definitions: the identifier-list params have null types
        // and the parameter types arrive in a trailing declaration-list (the
        // FUNC_DECL's non-body children). Bind each such declaration onto the
        // matching param slot by name BEFORE declaring params, so the body sees
        // the real types and codegen reads them off the function type. Any param
        // not covered by a declaration defaults to int (C 6.9.1p7). [<= gnu17]
        if (ft && ft->kind == CM_TYPE_FUNCTION && ft->u.func.param_count > 0) {
            bool is_kr = false;
            for (uint32_t i = 0; i < ft->u.func.param_count; ++i)
                if (ft->u.func.params[i].type == nullptr) { is_kr = true; break; }
            if (is_kr) {
                for (uint32_t k = 0; k < decl->kid_count; ++k) {
                    cm_ast_node *kd = decl->kids[k];
                    if (!kd || kd->kind != CM_AST_VAR_DECL) continue;
                    cm_strid kn = kd->u.decl.name;
                    cm_type *kt = kd->u.decl.decl_type;
                    if (kn == CM_STRID_NONE || kt == nullptr) continue;
                    for (uint32_t i = 0; i < ft->u.func.param_count; ++i) {
                        if (ft->u.func.params[i].name == kn) {
                            ft->u.func.params[i].type = kt;
                            break;
                        }
                    }
                }
                // Any still-untyped param defaults to int.
                cm_type *it = cm_type_builtin(cm_sema_types(s), CM_TYPE_INT);
                for (uint32_t i = 0; i < ft->u.func.param_count; ++i)
                    if (ft->u.func.params[i].type == nullptr)
                        ft->u.func.params[i].type = it;
                ft->u.func.unprototyped = true;
            }
        }
        if (ft && ft->kind == CM_TYPE_FUNCTION) {
            // A parameter declared as a VLA — `int a[n]`, where the size is not an
            // integer constant expression — adjusts to a pointer, but C11 6.7.6.2p5
            // / 6.9.1 still require the SIZE EXPRESSION to be EVALUATED on every
            // call, in declaration order, at function entry; its side effects are
            // part of the program's observable behavior. The canonical case is
            //   int sub(int i, int a[i++]) { return i; }  // i is 11 in the body
            // We collect each such size expression here and prepend it (as an
            // expression-statement, in order) to the function body below, so the
            // normal body sema + lowering path emits the side effect. (cm does not
            // codegen a runtime-sized array OBJECT — block-scope VLAs are rejected
            // — but the parameter is just a pointer, so only the bound's side
            // effect matters.)
            cm_ast_node *vla_sizes[CM_SEMA_MAX_VLA_PARAM_SIZES];
            uint32_t vla_size_n = 0;
            for (uint32_t i = 0; i < ft->u.func.param_count; ++i) {
                cm_param *pp = &ft->u.func.params[i];
                // Parameter type adjustment (C23 6.7.6.3p7-8): a parameter
                // declared as "array of T" is adjusted to "pointer to T", and
                // "function returning T" to "pointer to function". Without this,
                // the parameter keeps its array type and codegen gives it a LOCAL
                // array object — so `void f(int a[N])`'s writes through `a` hit a
                // stack copy, not the caller's array (the incoming pointer is
                // silently ignored). Adjust the FUNCTION TYPE's param entry in
                // place so EVERY consumer (the param symbol below AND the backend,
                // which reads param types from fn->type->u.fn.params) sees a
                // pointer.
                if (pp->type) {
                    cm_type *pd = desugar(s, pp->type);
                    cm_type_ctx *ptc = cm_sema_types(s);
                    if (pd && pd->kind == CM_TYPE_ARRAY) {
                        // A "constant" array param (`int a[10]`) has a foldable
                        // length with no side effects — nothing to evaluate. A
                        // non-constant length is a VLA bound: preserve it for
                        // entry-time evaluation.
                        cm_ast_node *len = pd->u.array.length;
                        if (len && len->kind != CM_AST_ERROR &&
                            vla_size_n < CM_SEMA_MAX_VLA_PARAM_SIZES) {
                            cm_const_value cv;
                            if (!cm_sema_fold(s, len, /*require_int=*/true,
                                              /*emit=*/false, &cv))
                                vla_sizes[vla_size_n++] = len;
                        }
                        pp->type = cm_type_pointer(ptc, pd->u.array.elem, 0);
                    } else if (pd && pd->kind == CM_TYPE_VLA) {
                        cm_ast_node *len = pd->u.vla.size_expr;
                        if (len && len->kind != CM_AST_ERROR &&
                            vla_size_n < CM_SEMA_MAX_VLA_PARAM_SIZES)
                            vla_sizes[vla_size_n++] = len;
                        pp->type = cm_type_pointer(ptc, pd->u.vla.elem, 0);
                    } else if (pd && pd->kind == CM_TYPE_FUNCTION)
                        pp->type = cm_type_pointer(ptc, pp->type, 0);
                }
                if (pp->name != CM_STRID_NONE) {
                    cm_sema_sym *psym = cm_sema_declare(s, CM_NS_ORDINARY,
                                                        pp->name, decl);
                    psym->type = pp->type
                        ? cm_type_canonical(cm_sema_types(s), pp->type)
                        : nullptr;
                    psym->linkage = CM_LINK_NONE;
                    psym->duration = CM_SD_AUTOMATIC;
                }
            }
            // Prepend the collected VLA-bound expressions to the body so their
            // side effects run at entry, before the user's first statement.
            if (vla_size_n > 0)
                prepend_vla_param_size_evals(s, decl, vla_sizes, vla_size_n);
        }
        // Drive the full function body through the stmt area's entry point: it
        // sets the return-type/cur_func context, walks the body, resolves
        // labels/gotos, and runs flow analysis (missing-return, unreachable).
        // It pushes its own (inner) FUNCTION scope; the params we declared in the
        // outer FUNCTION scope here remain visible to the body.
        (void)cm_sema_check_function_body(s, decl);
        cm_sema_pop_scope(s);
    }

    return CM_OK;
}
