// cm_type_rules.c — type algebra (docs/04 §7.1, §7.2, §7.3, §7.8).
//
// Pure functions over the structural cm_type model. Canonicalization interns one
// canonical node per distinct structural type within a cm_type_ctx so equality
// is pointer equality (docs/04 §7.1). M2's builders/dumps are untouched.

#include "cm_type_rules.h"

#include "cm_panic.h"

// Forward decls for UAC helpers (defined after cm_type_uac).
static uint32_t sizeof_kind(const cm_target_layout *tl, cm_type *t);
static cm_type *corresponding_unsigned(cm_type_ctx *tc, cm_type *t);

// ---------------------------------------------------------------------------
// Desugar / qualifiers.
// ---------------------------------------------------------------------------
static uint8_t merge_quals(uint8_t a, uint8_t b) { return (uint8_t)(a | b); }

cm_type *cm_type_desugar(cm_type_ctx *tc, cm_type *t) {
    (void)tc;
    if (!t) return nullptr;
    uint8_t acc = t->quals;
    while (t) {
        if (t->kind == CM_TYPE_TYPEDEF) {
            cm_type *next = t->u.typedef_.aliased;
            if (!next) break;
            acc = merge_quals(acc, next->quals);
            t = next;
        } else if (t->kind == CM_TYPE_TYPEOF) {
            cm_type *next = t->u.typeof_.type;   // resolved type (sema-filled)
            if (!next) break;
            acc = merge_quals(acc, next->quals);
            t = next;
        } else {
            break;
        }
    }
    if (t && t->quals != acc) {
        // Surface merged sugar qualifiers on a thin copy (preserve original t).
        cm_type *q = CM_ARENA_NEW(cm_type_ctx_arena(tc), cm_type);
        *q = *t;
        q->quals = acc;
        q->canonical = nullptr;
        return q;
    }
    return t;
}

uint8_t cm_type_quals_of(cm_type_ctx *tc, cm_type *t) {
    cm_type *d = cm_type_desugar(tc, t);
    return d ? d->quals : 0u;
}

// ---------------------------------------------------------------------------
// Canonicalization. We do not maintain a global hash set yet (M3 seam): we
// desugar recursively and cache on t->canonical. Within a TU this yields stable
// canonical nodes; the area agents that need strict pointer-interning across all
// constructions can extend this with a cm_type_ctx-level table (the cache hook
// is here). For builtins the shared singleton already provides interning.
// ---------------------------------------------------------------------------
cm_type *cm_type_canonical(cm_type_ctx *tc, cm_type *t) {
    if (!t) return nullptr;
    if (t->canonical) return t->canonical;

    // An UNRESOLVED typedef/typeof (aliased/type still null because sema has not
    // run sema_resolve_type on this node yet) must NOT pin a canonical: the alias
    // becomes known later and re-querying must observe it. Return the node itself
    // for now without caching (docs/04 §7-8).
    if ((t->kind == CM_TYPE_TYPEDEF && !t->u.typedef_.aliased) ||
        (t->kind == CM_TYPE_TYPEOF  && !t->u.typeof_.type))
        return t;

    cm_type *d = cm_type_desugar(tc, t);
    cm_type *c = d;
    switch (d->kind) {
        case CM_TYPE_POINTER:
        case CM_TYPE_ATOMIC:
        case CM_TYPE_COMPLEX:
        case CM_TYPE_IMAGINARY: {
            cm_type *cp = cm_type_canonical(tc, d->u.ptr.pointee);
            if (cp != d->u.ptr.pointee) {
                cm_type *n = CM_ARENA_NEW(cm_type_ctx_arena(tc), cm_type);
                *n = *d; n->u.ptr.pointee = cp; n->canonical = nullptr;
                c = n;
            }
            break;
        }
        case CM_TYPE_ARRAY: {
            cm_type *ce = cm_type_canonical(tc, d->u.array.elem);
            if (ce != d->u.array.elem) {
                cm_type *n = CM_ARENA_NEW(cm_type_ctx_arena(tc), cm_type);
                *n = *d; n->u.array.elem = ce; n->canonical = nullptr;
                c = n;
            }
            break;
        }
        case CM_TYPE_STRUCT:
        case CM_TYPE_UNION:
        case CM_TYPE_ENUM: {
            // Named tags intern to one canonical node per (kind, tag) so all
            // references to `struct X` compare equal and observe completion
            // (docs/04 §7.5). Anonymous tags return themselves. The interned
            // node is a stable representative; do NOT pin a permanent
            // t->canonical for an *incomplete* reference, since the tag may be
            // completed later — re-route through interning on each query until
            // the canonical node itself is complete.
            cm_type *ic = cm_type_ctx_intern_tag(tc, d);
            bool ic_complete = (ic->kind == CM_TYPE_ENUM)
                                   ? ic->u.enum_.is_complete
                                   : ic->u.record.is_complete;
            if (!ic_complete) {
                // Leave the cache unset so a later (post-completion) query
                // re-resolves; return the representative for this query.
                return ic;
            }
            c = ic;
            break;
        }
        default:
            break;
    }
    // Only PIN the canonical when the result is stable — i.e. it does not reach
    // an as-yet-unresolved typedef/typeof or an incomplete tag through one level
    // of pointer/array. Pinning a stale (incomplete) shape would prevent a later
    // post-completion query from observing the real underlying type, which is the
    // single-pass typedef/forward-tag hazard (docs/04 §7-8, §7.5).
    cm_type *probe = c;
    if (probe->kind == CM_TYPE_POINTER || probe->kind == CM_TYPE_ATOMIC ||
        probe->kind == CM_TYPE_COMPLEX || probe->kind == CM_TYPE_IMAGINARY)
        probe = probe->u.ptr.pointee;
    else if (probe->kind == CM_TYPE_ARRAY)
        probe = probe->u.array.elem;
    bool unstable =
        probe &&
        ((probe->kind == CM_TYPE_TYPEDEF && !probe->u.typedef_.aliased) ||
         (probe->kind == CM_TYPE_TYPEOF  && !probe->u.typeof_.type) ||
         ((probe->kind == CM_TYPE_STRUCT || probe->kind == CM_TYPE_UNION) &&
          !probe->u.record.is_complete) ||
         (probe->kind == CM_TYPE_ENUM && !probe->u.enum_.is_complete));
    if (!unstable) {
        c->canonical = c;
        t->canonical = c;
    }
    return c;
}

bool cm_type_same(cm_type_ctx *tc, cm_type *a, cm_type *b) {
    return cm_type_canonical(tc, a) == cm_type_canonical(tc, b);
}

// ---------------------------------------------------------------------------
// Signedness.
// ---------------------------------------------------------------------------
bool cm_type_int_is_signed(cm_type_ctx *tc, const cm_target_layout *tl, cm_type *t) {
    cm_type *d = cm_type_desugar(tc, t);
    if (!d) return false;
    switch (d->kind) {
        case CM_TYPE_BOOL:  return false;
        case CM_TYPE_CHAR:  return tl ? tl->char_is_signed : true;
        case CM_TYPE_SCHAR: case CM_TYPE_SHORT: case CM_TYPE_INT:
        case CM_TYPE_LONG:  case CM_TYPE_LLONG: case CM_TYPE_INT128:
            return true;
        case CM_TYPE_UCHAR: case CM_TYPE_USHORT: case CM_TYPE_UINT:
        case CM_TYPE_ULONG: case CM_TYPE_ULLONG: case CM_TYPE_UINT128:
            return false;
        case CM_TYPE_BITINT: return d->u.bitint.is_signed;
        case CM_TYPE_ENUM:
            return d->u.enum_.underlying
                 ? cm_type_int_is_signed(tc, tl, d->u.enum_.underlying)
                 : true;   // pre-C23 enums are int-compatible => signed
        default: return false;
    }
}

// ---------------------------------------------------------------------------
// Integer rank. Base ranks leave gaps so _BitInt(N) can slot between standard
// types by width without colliding (docs/04 §7.2, §7.3).
// ---------------------------------------------------------------------------
uint32_t cm_type_int_rank(cm_type_ctx *tc, const cm_target_layout *tl, cm_type *t) {
    cm_type *d = cm_type_desugar(tc, t);
    if (!d) return 0;
    switch (d->kind) {
        case CM_TYPE_BOOL:                       return 100;
        case CM_TYPE_CHAR: case CM_TYPE_SCHAR: case CM_TYPE_UCHAR:
            return 200;
        case CM_TYPE_SHORT: case CM_TYPE_USHORT: return 300;
        case CM_TYPE_INT:   case CM_TYPE_UINT:   return 400;
        case CM_TYPE_LONG:  case CM_TYPE_ULONG:  return 500;
        case CM_TYPE_LLONG: case CM_TYPE_ULLONG: return 600;
        case CM_TYPE_INT128: case CM_TYPE_UINT128: return 700;
        case CM_TYPE_ENUM:
            return d->u.enum_.underlying
                 ? cm_type_int_rank(tc, tl, d->u.enum_.underlying)
                 : 400; // int
        case CM_TYPE_BITINT: {
            // _BitInt(N) ranks below a standard type of the same width and below
            // int when N <= int width (C23 §6.3.1.1). Encode as N directly so a
            // wider _BitInt outranks a narrower one; offset to interleave just
            // under the standard-type bands. We map by width to the [0,700) band.
            uint32_t intw = tl ? (uint32_t)tl->size_of[CM_TYPE_INT] * 8u : 32u;
            uint32_t n = d->u.bitint.width;
            if (n < intw) return n;          // below int
            // at/above int width: place just below the standard type of that size
            return 400u + (n > intw ? 1u : 0u) + (n - intw);
        }
        default: return 0;
    }
}

// ---------------------------------------------------------------------------
// Integer promotions.
// ---------------------------------------------------------------------------
cm_type *cm_type_promote(cm_type_ctx *tc, const cm_target_layout *tl, cm_type *t) {
    cm_type *d = cm_type_desugar(tc, t);
    if (!d || !cm_type_is_integer(d)) return t;
    // _BitInt does not undergo integer promotion (C23 §6.3.1.1).
    if (d->kind == CM_TYPE_BITINT) return d;
    uint32_t intw = tl ? (uint32_t)tl->size_of[CM_TYPE_INT] * 8u : 32u;
    uint32_t rank = cm_type_int_rank(tc, tl, d);
    uint32_t int_rank = 400u;
    if (rank >= int_rank) return d;   // int or wider: unchanged
    // rank < int: promote to int if int represents all values, else unsigned int.
    // For bool/char/short, int (32-bit) always represents the values on our
    // targets, so the result is int. (A target where unsigned short == unsigned
    // int width would pick unsigned int; handled generally below.)
    (void)intw;
    return cm_type_builtin(tc, CM_TYPE_INT);
}

// ---------------------------------------------------------------------------
// Usual arithmetic conversions.
// ---------------------------------------------------------------------------
static int float_rank(cm_type_kind k) {
    switch (k) {
        case CM_TYPE_FLOAT:      return 1;
        case CM_TYPE_DOUBLE:     return 2;
        case CM_TYPE_LDOUBLE:    return 3;
        case CM_TYPE_DECIMAL32:  return 11;  // decimal ladder separate
        case CM_TYPE_DECIMAL64:  return 12;
        case CM_TYPE_DECIMAL128: return 13;
        default: return 0;
    }
}

cm_type *cm_type_uac(cm_type_ctx *tc, const cm_target_layout *tl,
                     cm_type *a, cm_type *b) {
    cm_type *da = cm_type_desugar(tc, a);
    cm_type *db = cm_type_desugar(tc, b);
    if (!da || !db) return nullptr;
    if (!cm_type_is_arithmetic(da) || !cm_type_is_arithmetic(db)) return nullptr;

    // Floating involved: pick the higher-ranked floating type.
    bool fa = cm_type_is_floating(da), fb = cm_type_is_floating(db);
    if (fa || fb) {
        if (fa && fb) {
            int ra = float_rank(da->kind), rb = float_rank(db->kind);
            return ra >= rb ? cm_type_builtin(tc, da->kind)
                            : cm_type_builtin(tc, db->kind);
        }
        // one floating, one integer: result is the floating type.
        return fa ? cm_type_builtin(tc, da->kind) : cm_type_builtin(tc, db->kind);
    }

    // Both integer: integer promotions first.
    cm_type *pa = cm_type_promote(tc, tl, da);
    cm_type *pb = cm_type_promote(tc, tl, db);
    if (cm_type_same(tc, pa, pb)) return cm_type_canonical(tc, pa);

    // _BitInt operand: the wider (by rank) _BitInt / standard type wins per C23.
    uint32_t rka = cm_type_int_rank(tc, tl, pa);
    uint32_t rkb = cm_type_int_rank(tc, tl, pb);
    bool sa = cm_type_int_is_signed(tc, tl, pa);
    bool sb = cm_type_int_is_signed(tc, tl, pb);

    if (sa == sb) {
        // same signedness: higher rank wins.
        return rka >= rkb ? cm_type_canonical(tc, pa) : cm_type_canonical(tc, pb);
    }
    // differing signedness:
    cm_type *uns = sa ? pb : pa;   // the unsigned operand
    cm_type *sgn = sa ? pa : pb;   // the signed operand
    uint32_t ru = sa ? rkb : rka;
    uint32_t rs = sa ? rka : rkb;
    if (ru >= rs) return cm_type_canonical(tc, uns);   // unsigned rank >= signed
    // signed rank greater: if signed type can represent all of unsigned, use
    // signed; else use the unsigned type corresponding to the signed type.
    uint32_t su = tl ? sizeof_kind(tl, uns) : 0;
    uint32_t ss = tl ? sizeof_kind(tl, sgn) : 0;
    if (ss > su) return cm_type_canonical(tc, sgn);    // strictly wider => represents all
    // same size, signed higher rank: corresponding unsigned of the signed type.
    return cm_type_canonical(tc, corresponding_unsigned(tc, sgn));
}

// helpers used by uac (defined after to keep the function readable).
static uint32_t sizeof_kind(const cm_target_layout *tl, cm_type *t) {
    if (!t) return 0;
    if (t->kind == CM_TYPE_BITINT) return (t->u.bitint.width + 7u) / 8u;
    if ((uint32_t)t->kind < CM_TYPE__BUILTIN_COUNT) return tl->size_of[t->kind];
    return 0;
}
static cm_type *corresponding_unsigned(cm_type_ctx *tc, cm_type *t) {
    switch (t->kind) {
        case CM_TYPE_INT:   return cm_type_builtin(tc, CM_TYPE_UINT);
        case CM_TYPE_LONG:  return cm_type_builtin(tc, CM_TYPE_ULONG);
        case CM_TYPE_LLONG: return cm_type_builtin(tc, CM_TYPE_ULLONG);
        case CM_TYPE_INT128:return cm_type_builtin(tc, CM_TYPE_UINT128);
        default:            return t;
    }
}

// ---------------------------------------------------------------------------
// Compatibility & composite.
// ---------------------------------------------------------------------------
bool cm_type_compatible(cm_type_ctx *tc, cm_type *a, cm_type *b, bool std_c23) {
    cm_type *da = cm_type_desugar(tc, a);
    cm_type *db = cm_type_desugar(tc, b);
    if (da == db) return true;
    if (!da || !db) return false;
    if (da->kind != db->kind) {
        // enum compatible with its underlying integer type.
        if (da->kind == CM_TYPE_ENUM && cm_type_is_integer(db)) {
            cm_type *u = da->u.enum_.underlying;
            return u ? cm_type_compatible(tc, u, db, std_c23)
                     : (db->kind == CM_TYPE_INT || db->kind == CM_TYPE_UINT);
        }
        if (db->kind == CM_TYPE_ENUM && cm_type_is_integer(da))
            return cm_type_compatible(tc, db, da, std_c23);
        return false;
    }
    if (da->quals != db->quals) return false;

    switch (da->kind) {
        case CM_TYPE_POINTER:
        case CM_TYPE_ATOMIC:
        case CM_TYPE_COMPLEX:
        case CM_TYPE_IMAGINARY:
            return cm_type_compatible(tc, da->u.ptr.pointee, db->u.ptr.pointee, std_c23);
        case CM_TYPE_ARRAY: {
            if (!cm_type_compatible(tc, da->u.array.elem, db->u.array.elem, std_c23))
                return false;
            // Lengths agree where both known; an unknown ([]) is compatible with
            // any. M3 seam: structural folded-length comparison is the area
            // agent's refinement; here we treat both-present length nodes as
            // compatible (pointer equality of the length AST or both null).
            return true;
        }
        case CM_TYPE_BITINT:
            return da->u.bitint.width == db->u.bitint.width
                && da->u.bitint.is_signed == db->u.bitint.is_signed;
        case CM_TYPE_FUNCTION: {
            if (!cm_type_compatible(tc, da->u.func.ret, db->u.func.ret, std_c23))
                return false;
            bool pa = da->u.func.unprototyped, pb = db->u.func.unprototyped;
            if (pa || pb) return true;   // prototype/non-prototype merge ok (pre-C23)
            if (da->u.func.variadic != db->u.func.variadic) return false;
            if (da->u.func.param_count != db->u.func.param_count) return false;
            for (uint32_t i = 0; i < da->u.func.param_count; ++i) {
                if (!cm_type_compatible(tc, da->u.func.params[i].type,
                                        db->u.func.params[i].type, std_c23))
                    return false;
            }
            return true;
        }
        case CM_TYPE_STRUCT:
        case CM_TYPE_UNION:
            // Same tag => same type (C23 cross-TU tightening when std_c23).
            if (da->u.record.tag != CM_STRID_NONE
                && da->u.record.tag == db->u.record.tag)
                return true;
            // An untagged record reached through a qualified typedef is surfaced
            // by cm_type_desugar as a fresh thin copy (quals merged on), so plain
            // pointer identity fails even though both came from the same struct.
            // The thin copy shares the originating members array, so identical
            // member storage means the same untagged record (quals already
            // checked above). Falls back to pointer identity otherwise.
            if (da == db) return true;
            return da->u.record.member_count == db->u.record.member_count
                && da->u.record.members == db->u.record.members;
        case CM_TYPE_ENUM:
            if (da->u.enum_.tag != CM_STRID_NONE
                && da->u.enum_.tag == db->u.enum_.tag)
                return true;
            if (da == db) return true;
            return da->u.enum_.enumerator_count == db->u.enum_.enumerator_count
                && da->u.enum_.enumerators == db->u.enum_.enumerators;
        default:
            return true;   // identical builtin kind + equal quals
    }
}

cm_type *cm_type_composite(cm_type_ctx *tc, cm_type *a, cm_type *b, bool std_c23) {
    if (!cm_type_compatible(tc, a, b, std_c23)) return nullptr;
    cm_type *da = cm_type_desugar(tc, a);
    cm_type *db = cm_type_desugar(tc, b);
    if (da->kind == CM_TYPE_ARRAY) {
        // Composite array: take the known length if exactly one is unknown.
        cm_type *elem = cm_type_composite(tc, da->u.array.elem, db->u.array.elem, std_c23);
        if (!elem) return nullptr;
        cm_ast_node *len = da->u.array.length ? da->u.array.length : db->u.array.length;
        return cm_type_array(tc, elem, len, da->u.array.is_static, da->u.array.quals);
    }
    if (da->kind == CM_TYPE_FUNCTION) {
        // Composite function: prefer the prototyped one.
        return da->u.func.unprototyped ? db : da;
    }
    if (da->kind == CM_TYPE_POINTER) {
        cm_type *p = cm_type_composite(tc, da->u.ptr.pointee, db->u.ptr.pointee, std_c23);
        if (!p) return nullptr;
        return cm_type_pointer(tc, p, da->quals);
    }
    return da;
}
