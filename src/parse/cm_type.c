// cm_type.c — structural type model (docs/04 §7.1). Minimal interning for M2.
#include "cm_type.h"

#include "cm_panic.h"

// Tag-interning table (docs/04 §7.5): one canonical cm_type node per
// (kind, tag) so that every `struct X` / `union X` / `enum X` reference within
// the translation unit shares a single node. The parser still mints fresh
// reference/definition nodes (it is scope-unaware and single-pass); sema funnels
// them through cm_type_ctx_intern_tag so canonical equality (pointer identity)
// holds for same-tag records/enums and completion of one node is observed by all
// references. A flat append array keyed by interned (kind, tag); lookup is linear
// over the (small) set of distinct tags, deterministic by insertion order.
typedef struct {
    cm_type_kind kind;     // STRUCT / UNION / ENUM
    cm_strid     tag;      // never CM_STRID_NONE (anonymous tags are not interned)
    cm_type     *canon;    // the single canonical node for this (kind, tag)
} cm_tag_entry;

struct cm_type_ctx {
    cm_arena *arena;
    // Shared singletons for the unqualified builtin scalar kinds (index by kind).
    cm_type  *builtins[CM_TYPE__BUILTIN_COUNT];
    // Tag interning table (named struct/union/enum).
    cm_tag_entry *tags;
    uint32_t      tag_count;
    uint32_t      tag_cap;
};

cm_status cm_type_ctx_create(cm_type_ctx **out, cm_arena *arena) {
    if (out == nullptr || arena == nullptr) return CM_ERR_INVALID_ARG;
    cm_type_ctx *tc = CM_ARENA_NEW(arena, cm_type_ctx);
    *tc = (cm_type_ctx){ .arena = arena };
    *out = tc;
    return CM_OK;
}

cm_type *cm_type_ctx_intern_tag(cm_type_ctx *tc, cm_type *t) {
    if (tc == nullptr || t == nullptr) return t;
    cm_type_kind k = t->kind;
    if (k != CM_TYPE_STRUCT && k != CM_TYPE_UNION && k != CM_TYPE_ENUM)
        return t;
    cm_strid tag = (k == CM_TYPE_ENUM) ? t->u.enum_.tag : t->u.record.tag;
    if (tag == CM_STRID_NONE) return t;   // anonymous: never interned

    // Find an existing canonical node for this (kind, tag).
    cm_tag_entry *e = nullptr;
    for (uint32_t i = 0; i < tc->tag_count; ++i) {
        if (tc->tags[i].kind == k && tc->tags[i].tag == tag) {
            e = &tc->tags[i];
            break;
        }
    }
    if (e == nullptr) {
        if (tc->tag_count == tc->tag_cap) {
            uint32_t ncap = tc->tag_cap ? tc->tag_cap * 2 : 16;
            cm_tag_entry *nt = CM_ARENA_NEW_N(tc->arena, cm_tag_entry, ncap);
            for (uint32_t i = 0; i < tc->tag_count; ++i) nt[i] = tc->tags[i];
            tc->tags = nt;
            tc->tag_cap = ncap;
        }
        tc->tags[tc->tag_count] = (cm_tag_entry){ .kind = k, .tag = tag,
                                                  .canon = t };
        tc->tag_count++;
        return t;
    }

    // Adopt completeness into the canonical node so later references that were
    // interned while the tag was still incomplete observe the members. The
    // canonical node is the single representative for this (kind, tag).
    cm_type *c = e->canon;
    if (c == t) return c;
    bool c_complete = (k == CM_TYPE_ENUM) ? c->u.enum_.is_complete
                                          : c->u.record.is_complete;
    bool t_complete = (k == CM_TYPE_ENUM) ? t->u.enum_.is_complete
                                          : t->u.record.is_complete;
    if (t_complete && !c_complete) {
        // Copy the body of the freshly-completed definition into the canonical
        // node in place (its address is shared by earlier references).
        if (k == CM_TYPE_ENUM) {
            c->u.enum_.enumerators      = t->u.enum_.enumerators;
            c->u.enum_.enumerator_count = t->u.enum_.enumerator_count;
            if (t->u.enum_.underlying) c->u.enum_.underlying = t->u.enum_.underlying;
            c->u.enum_.is_complete      = true;
            if (!c->u.enum_.attrs) c->u.enum_.attrs = t->u.enum_.attrs;
        } else {
            c->u.record.members      = t->u.record.members;
            c->u.record.member_count = t->u.record.member_count;
            c->u.record.is_complete  = true;
            if (!c->u.record.attrs) c->u.record.attrs = t->u.record.attrs;
        }
        c->size  = t->size;
        c->align = t->align;
    }
    return c;
}

cm_arena *cm_type_ctx_arena(cm_type_ctx *tc) {
    return tc ? tc->arena : nullptr;
}

static bool is_builtin_scalar(cm_type_kind k) {
    return k >= CM_TYPE_VOID && k < CM_TYPE__BUILTIN_COUNT;
}

static cm_type *fresh(cm_type_ctx *tc, cm_type_kind kind) {
    cm_type *t = CM_ARENA_NEW(tc->arena, cm_type);
    *t = (cm_type){ .kind = kind, .size = CM_SIZE_UNKNOWN, .align = 0 };
    return t;
}

cm_type *cm_type_builtin(cm_type_ctx *tc, cm_type_kind kind) {
    if (!is_builtin_scalar(kind)) {
        cm_panic("cm_type_builtin: kind is not a builtin scalar");
    }
    if (tc->builtins[kind] == nullptr) {
        tc->builtins[kind] = fresh(tc, kind);
    }
    return tc->builtins[kind];
}

cm_type *cm_type_pointer(cm_type_ctx *tc, cm_type *pointee, uint8_t quals) {
    cm_type *t = fresh(tc, CM_TYPE_POINTER);
    t->quals = quals;
    t->u.ptr.pointee = pointee;
    return t;
}

cm_type *cm_type_array(cm_type_ctx *tc, cm_type *elem, cm_ast_node *length,
                       bool is_static, uint8_t inner_quals) {
    cm_type *t = fresh(tc, CM_TYPE_ARRAY);
    t->u.array.elem = elem;
    t->u.array.length = length;
    t->u.array.is_static = is_static;
    t->u.array.quals = inner_quals;
    return t;
}

cm_type *cm_type_vla(cm_type_ctx *tc, cm_type *elem, cm_ast_node *size_expr,
                     bool is_star) {
    cm_type *t = fresh(tc, CM_TYPE_VLA);
    t->u.vla.elem = elem;
    t->u.vla.size_expr = size_expr;
    t->u.vla.is_star = is_star;
    return t;
}

cm_type *cm_type_function(cm_type_ctx *tc, cm_type *ret, cm_param *params,
                          uint32_t param_count, bool variadic,
                          bool unprototyped) {
    cm_type *t = fresh(tc, CM_TYPE_FUNCTION);
    t->u.func.ret = ret;
    t->u.func.params = params;
    t->u.func.param_count = param_count;
    t->u.func.variadic = variadic;
    t->u.func.unprototyped = unprototyped;
    return t;
}

cm_type *cm_type_record(cm_type_ctx *tc, cm_type_kind su_kind, cm_strid tag) {
    if (su_kind != CM_TYPE_STRUCT && su_kind != CM_TYPE_UNION) {
        cm_panic("cm_type_record: kind is not struct/union");
    }
    cm_type *t = fresh(tc, su_kind);
    t->u.record.tag = tag;
    t->u.record.is_complete = false;
    return t;
}

cm_type *cm_type_enum(cm_type_ctx *tc, cm_strid tag, cm_type *underlying) {
    cm_type *t = fresh(tc, CM_TYPE_ENUM);
    t->u.enum_.tag = tag;
    t->u.enum_.underlying = underlying;
    t->u.enum_.is_complete = false;
    return t;
}

cm_type *cm_type_bitint(cm_type_ctx *tc, uint32_t width, bool is_signed) {
    cm_type *t = fresh(tc, CM_TYPE_BITINT);
    t->u.bitint.width = width;
    t->u.bitint.is_signed = is_signed;
    return t;
}

cm_type *cm_type_atomic(cm_type_ctx *tc, cm_type *inner) {
    cm_type *t = fresh(tc, CM_TYPE_ATOMIC);
    t->u.ptr.pointee = inner;
    return t;
}

cm_type *cm_type_typedef(cm_type_ctx *tc, cm_strid name, cm_type *aliased) {
    cm_type *t = fresh(tc, CM_TYPE_TYPEDEF);
    t->u.typedef_.name = name;
    t->u.typedef_.aliased = aliased;
    return t;
}

cm_type *cm_type_typeof(cm_type_ctx *tc, cm_ast_node *expr, cm_type *type,
                        bool unqual) {
    cm_type *t = fresh(tc, CM_TYPE_TYPEOF);
    t->u.typeof_.expr = expr;
    t->u.typeof_.type = type;
    t->u.typeof_.unqual = unqual;
    return t;
}

cm_type *cm_type_qualify(cm_type_ctx *tc, cm_type *t, uint8_t add_quals) {
    if (t == nullptr || add_quals == 0 || (t->quals & add_quals) == add_quals) {
        return t;
    }
    cm_type *q = CM_ARENA_NEW(tc->arena, cm_type);
    *q = *t;
    q->quals = (uint8_t)(t->quals | add_quals);
    q->canonical = nullptr;
    return q;
}

bool cm_type_is_integer(const cm_type *t) {
    if (t == nullptr) return false;
    switch (t->kind) {
        case CM_TYPE_BOOL:
        case CM_TYPE_CHAR: case CM_TYPE_SCHAR: case CM_TYPE_UCHAR:
        case CM_TYPE_SHORT: case CM_TYPE_USHORT:
        case CM_TYPE_INT: case CM_TYPE_UINT:
        case CM_TYPE_LONG: case CM_TYPE_ULONG:
        case CM_TYPE_LLONG: case CM_TYPE_ULLONG:
        case CM_TYPE_INT128: case CM_TYPE_UINT128:
        case CM_TYPE_BITINT:
        case CM_TYPE_ENUM:
            return true;
        default:
            return false;
    }
}

bool cm_type_is_floating(const cm_type *t) {
    if (t == nullptr) return false;
    switch (t->kind) {
        case CM_TYPE_FLOAT: case CM_TYPE_DOUBLE: case CM_TYPE_LDOUBLE:
        case CM_TYPE_DECIMAL32: case CM_TYPE_DECIMAL64: case CM_TYPE_DECIMAL128:
        case CM_TYPE_COMPLEX: case CM_TYPE_IMAGINARY:
            return true;
        default:
            return false;
    }
}

bool cm_type_is_arithmetic(const cm_type *t) {
    return cm_type_is_integer(t) || cm_type_is_floating(t);
}

bool cm_type_is_scalar(const cm_type *t) {
    if (t == nullptr) return false;
    return cm_type_is_arithmetic(t) ||
           t->kind == CM_TYPE_POINTER || t->kind == CM_TYPE_NULLPTR_T;
}

const char *cm_type_kind_name(cm_type_kind k) {
    switch (k) {
        case CM_TYPE_NONE:       return "none";
        case CM_TYPE_VOID:       return "void";
        case CM_TYPE_BOOL:       return "bool";
        case CM_TYPE_CHAR:       return "char";
        case CM_TYPE_SCHAR:      return "signed char";
        case CM_TYPE_UCHAR:      return "unsigned char";
        case CM_TYPE_SHORT:      return "short";
        case CM_TYPE_USHORT:     return "unsigned short";
        case CM_TYPE_INT:        return "int";
        case CM_TYPE_UINT:       return "unsigned int";
        case CM_TYPE_LONG:       return "long";
        case CM_TYPE_ULONG:      return "unsigned long";
        case CM_TYPE_LLONG:      return "long long";
        case CM_TYPE_ULLONG:     return "unsigned long long";
        case CM_TYPE_INT128:     return "__int128";
        case CM_TYPE_UINT128:    return "unsigned __int128";
        case CM_TYPE_BITINT:     return "_BitInt";
        case CM_TYPE_FLOAT:      return "float";
        case CM_TYPE_DOUBLE:     return "double";
        case CM_TYPE_LDOUBLE:    return "long double";
        case CM_TYPE_DECIMAL32:  return "_Decimal32";
        case CM_TYPE_DECIMAL64:  return "_Decimal64";
        case CM_TYPE_DECIMAL128: return "_Decimal128";
        case CM_TYPE_COMPLEX:    return "_Complex";
        case CM_TYPE_IMAGINARY:  return "_Imaginary";
        case CM_TYPE_NULLPTR_T:  return "nullptr_t";
        case CM_TYPE_POINTER:    return "pointer";
        case CM_TYPE_ARRAY:      return "array";
        case CM_TYPE_VLA:        return "vla";
        case CM_TYPE_FUNCTION:   return "function";
        case CM_TYPE_STRUCT:     return "struct";
        case CM_TYPE_UNION:      return "union";
        case CM_TYPE_ENUM:       return "enum";
        case CM_TYPE_ATOMIC:     return "_Atomic";
        case CM_TYPE_TYPEDEF:    return "typedef";
        case CM_TYPE_TYPEOF:     return "typeof";
    }
    return "<bad-type-kind>";
}
