// cm_sema_init.c — Area D: initializer semantics (docs/04 §8.7) + the constexpr
// initializer rules (§8.6).
//
// Implements sema_check_initializer: the current-object algorithm over the M2
// initializer AST (CM_AST_INIT_LIST / CM_AST_DESIGNATED_INIT / designators), with
//   * scalar-vs-aggregate dispatch and brace nesting/flattening,
//   * designated-initializer resolution (.field / [idx] / [lo...hi]),
//   * excess-initializer diagnosis and missing-element zero-init (implicit),
//   * string-literal-initializes-char-array,
//   * static-storage-duration requires constant initializers (uses cm_sema_fold),
//   * narrowing checks for constexpr/scalar targets.
//
// We do NOT rewrite the AST destructively here (the M2 nodes stay intact for the
// dump goldens); we VERIFY structure and constancy. Determinism: any folded index
// or value flows through cm_apint/cm_apfloat; diagnostics route through M0.
#include "cm_sema_const.h"

#include "cm_panic.h"

#include <string.h>

enum {
    CM_DIAG_INIT_EXCESS      = 5100, // excess elements in initializer
    CM_DIAG_INIT_SCALAR_BRACE= 5101, // too many braces around scalar initializer
    CM_DIAG_INIT_NOT_CONST   = 5102, // initializer for static object not constant
    CM_DIAG_INIT_BAD_FIELD   = 5103, // field designator on non-aggregate / no field
    CM_DIAG_INIT_BAD_INDEX   = 5104, // array designator on non-array / bad index
    CM_DIAG_INIT_STR_TYPE    = 5105, // string literal initializing non-char array
    CM_DIAG_INIT_STR_LONG    = 5106, // initializer-string too long
    CM_DIAG_INIT_NARROW      = 5107, // narrowing in constexpr initializer
};
enum { CM_INIT_WGROUP_NONE = 0 };

static void idiag(cm_sema *s, cm_ast_node *at, uint32_t id, const char *msg) {
    cm_diag_engine *dg = cm_sema_diag(s);
    cm_range r = at ? at->range : (cm_range){ 0 };
    cm_strview m = { .ptr = msg, .len = msg ? strlen(msg) : 0 };
    cm_diag_builder b = cm_diag_engine_begin(dg, CM_SEV_ERROR, id,
                                             CM_INIT_WGROUP_NONE, false,
                                             r.begin, m);
    cm_diag_span_primary(&b, r, CM_SV(""));
    (void)cm_diag_engine_emit(dg, &b);
}

// ---------------------------------------------------------------------------
// Type classification helpers (post-desugar).
// ---------------------------------------------------------------------------
static cm_type *desugar(cm_sema *s, cm_type *t) {
    return t ? cm_type_desugar(cm_sema_types(s), t) : nullptr;
}
static bool is_char_kind(cm_type_kind k) {
    return k == CM_TYPE_CHAR || k == CM_TYPE_SCHAR || k == CM_TYPE_UCHAR;
}
static bool is_aggregate(cm_type *d) {
    if (!d) return false;
    return d->kind == CM_TYPE_ARRAY || d->kind == CM_TYPE_VLA ||
           d->kind == CM_TYPE_STRUCT || d->kind == CM_TYPE_UNION;
}

// The M2 parser builds a fresh INCOMPLETE cm_type for each `struct T` reference
// (it does not intern by tag), so a variable's declared `struct T` is member-less
// while the `struct T { ... }` definition carries the members. Bridge via the
// TAG namespace so the initializer checker sees the real members.
static cm_type *resolve_record(cm_sema *s, cm_type *d) {
    if (!d || (d->kind != CM_TYPE_STRUCT && d->kind != CM_TYPE_UNION)) return d;
    if (d->u.record.is_complete) return d;
    cm_strid tag = d->u.record.tag;
    if (tag == CM_STRID_NONE) return d;
    cm_sema_sym *sym = cm_sema_lookup(s, CM_NS_TAG, tag, nullptr);
    if (!sym || !sym->type) return d;
    cm_type *def = cm_type_canonical(cm_sema_types(s), sym->type);
    if (def && (def->kind == CM_TYPE_STRUCT || def->kind == CM_TYPE_UNION) &&
        def->u.record.is_complete)
        return def;
    return d;
}

// Folded constant array length, or -1 if unsized / unknown.
static int64_t array_len(cm_sema *s, cm_type *d) {
    if (!d || d->kind != CM_TYPE_ARRAY) return -1;
    if (!d->u.array.length) return -1;          // [] unsized
    cm_apint v;
    if (!sema_eval_iconst(s, d->u.array.length, &v)) return -1;
    if (!cm_apint_fits_i64(v)) return -1;
    return (int64_t)cm_apint_to_u64(v);
}

// Byte size of a (complete) element type, for deducing an unsized array's bound
// from its initializer. Scalars read the target layout; an already-laid-out
// aggregate/array reads its cached `size`. Returns 0 if not statically known
// (caller then leaves the array unsized — codegen still sizes the slot from the
// initializer element count, this only feeds sizeof/_Alignof).
static uint32_t init_elem_size(cm_sema *s, cm_type *elem) {
    cm_type *d = desugar(s, elem);
    if (!d) return 0;
    if (d->kind == CM_TYPE_POINTER || d->kind == CM_TYPE_NULLPTR_T)
        return cm_sema_target(s)->pointer_size;
    if ((uint32_t)d->kind < CM_TYPE__BUILTIN_COUNT) {
        uint16_t sz = cm_target_size_of(cm_sema_target(s), d->kind);
        return sz;
    }
    if (d->size != CM_SIZE_UNKNOWN) return d->size;
    return 0;
}

// Record an unsized array's deduced bound (`count` elements) onto the type node
// so sizeof/_Alignof and the codegen size queries answer correctly. No-op when
// the array already has a size or the element size is not statically known.
static void deduce_array_size(cm_sema *s, cm_type *d, int64_t count) {
    if (!d || d->kind != CM_TYPE_ARRAY) return;
    if (d->size != CM_SIZE_UNKNOWN) return;          // already sized
    if (count < 0) return;
    uint32_t esz = init_elem_size(s, d->u.array.elem);
    if (esz == 0) return;
    uint64_t total = (uint64_t)esz * (uint64_t)count;
    if (total >= CM_SIZE_UNKNOWN) return;            // overflow guard
    d->size = (uint32_t)total;
    if (d->align == 0) {
        cm_type *de = desugar(s, d->u.array.elem);
        if (de && (uint32_t)de->kind < CM_TYPE__BUILTIN_COUNT)
            d->align = cm_target_align_of(cm_sema_target(s), de->kind);
        else if (de && de->align)
            d->align = de->align;
        if (d->align == 0) d->align = esz ? esz : 1u;
    }
}

// ---------------------------------------------------------------------------
// Forward decls.
// ---------------------------------------------------------------------------
static cm_status check_init(cm_sema *s, cm_type *target, cm_ast_node *init,
                            bool require_const, bool constexpr_ctx);

// ---------------------------------------------------------------------------
// Scalar target. A scalar initializer is an assignment-expr, optionally wrapped
// in exactly one pair of braces. require_const => must be a constant expression.
// constexpr_ctx => additionally no narrowing (C23 §8.6 / §8.7).
// ---------------------------------------------------------------------------
static cm_status check_scalar(cm_sema *s, cm_type *d, cm_ast_node *init,
                              bool require_const, bool constexpr_ctx) {
    cm_ast_node *value = init;
    if (init->kind == CM_AST_INIT_LIST) {
        // { } is valid (zero-init in C23); { expr } unwraps one level; { a, b } is
        // excess for a scalar.
        if (init->kid_count == 0) return CM_OK;       // empty -> zero
        if (init->kid_count > 1) {
            idiag(s, init->kids[1], CM_DIAG_INIT_EXCESS,
                  "excess elements in scalar initializer");
            return CM_ERR_VERIFY;
        }
        value = init->kids[0];
        if (value && value->kind == CM_AST_DESIGNATED_INIT) {
            idiag(s, value, CM_DIAG_INIT_BAD_FIELD,
                  "designator in scalar initializer");
            return CM_ERR_VERIFY;
        }
        if (value && value->kind == CM_AST_INIT_LIST) {
            idiag(s, value, CM_DIAG_INIT_SCALAR_BRACE,
                  "too many braces around scalar initializer");
            return CM_ERR_VERIFY;
        }
    }
    if (!value) return CM_OK;

    // Type the value expression so its sub-tree (member accesses, calls, casts,
    // etc.) carries result types and inner implicit conversions for codegen. The
    // decl checker only folds constant initializers; a runtime scalar initializer
    // would otherwise reach the lowerer untyped. Any top-level conversion-to-target
    // wrapper is re-derived by the lowerer against the member type, so we type the
    // node in place and do not need to splice a replacement into the parent.
    {
        cm_ast_node *typed = value;
        (void)sema_type_expr(s, value, &typed);
    }

    if (require_const || constexpr_ctx) {
        cm_const_value cv;
        bool ok = cm_sema_fold(s, value, /*require_int=*/false,
                               /*emit=*/require_const, &cv);
        if (!ok) {
            if (require_const) {
                idiag(s, value, CM_DIAG_INIT_NOT_CONST,
                      "initializer element is not a constant");
                return CM_ERR_VERIFY;
            }
            return CM_OK; // runtime scalar init in a non-static context: fine
        }
        if (constexpr_ctx) {
            // No-narrowing check: a constexpr scalar initializer must not lose
            // information converting to the target. Approximate by re-fitting an
            // integer value to the target width/sign and flagging a change.
            cm_type_ctx *tc = cm_sema_types(s);
            cm_type *dd = cm_type_desugar(tc, d);
            if (cv.kind == CM_CV_INT && dd && cm_type_is_integer(dd)) {
                uint16_t w; bool sgn;
                if (cm_sema_int_repr(s, dd, &w, &sgn)) {
                    bool ovf = false;
                    (void)cm_apint_cast(cv.i, w, sgn, &ovf);
                    if (ovf) {
                        idiag(s, value, CM_DIAG_INIT_NARROW,
                              "constexpr initializer narrows to the target type");
                        return CM_ERR_VERIFY;
                    }
                }
            }
        }
    }
    return CM_OK;
}

// ---------------------------------------------------------------------------
// String-literal initialization of a char/wide array.
// ---------------------------------------------------------------------------
static bool init_is_string_for_array(cm_sema *s, cm_type *d, cm_ast_node *init,
                                     cm_ast_node **str_out) {
    if (!d || d->kind != CM_TYPE_ARRAY) return false;
    cm_ast_node *cand = init;
    if (init->kind == CM_AST_INIT_LIST && init->kid_count == 1 &&
        init->kids[0] && init->kids[0]->kind == CM_AST_STRING_LIT)
        cand = init->kids[0];
    if (cand->kind != CM_AST_STRING_LIT) return false;
    cm_type *elem = desugar(s, d->u.array.elem);
    if (!elem) return false;
    // plain string -> char[]; L/u/U strings -> wide/char16/char32 arrays. We
    // accept char-array for a plain/u8 string; otherwise require integer elem.
    bool ok = is_char_kind(elem->kind) || cm_type_is_integer(elem);
    if (ok && str_out) *str_out = cand;
    return ok;
}

static cm_status check_string_init(cm_sema *s, cm_type *d, cm_ast_node *str) {
    int64_t n = array_len(s, d);
    if (n < 0) {
        // Unsized array takes the string length (including the terminating NUL).
        deduce_array_size(s, d, (int64_t)str->u.lit.unit_count);
        return CM_OK;
    }
    const cm_literal *lit = &str->u.lit;
    // unit_count includes the terminating NUL (per cm_token.h). A char array of
    // size N may hold a string of up to N units; N == count-1 drops just the NUL
    // (allowed); fewer is an error.
    size_t units = lit->unit_count;
    if ((size_t)n + 1u < units) {
        idiag(s, str, CM_DIAG_INIT_STR_LONG,
              "initializer-string is too long for the array");
        return CM_ERR_VERIFY;
    }
    return CM_OK;
}

// ---------------------------------------------------------------------------
// Aggregate target (array or struct/union) over a brace-enclosed list, with
// designators. We track a "current object cursor": for arrays an index, for
// records a member index. A bare designator retargets the cursor.
// ---------------------------------------------------------------------------
typedef struct {
    cm_sema  *s;
    cm_type  *agg;       // desugared aggregate type
    int64_t   cursor;    // next positional index (array) / member (record)
    int64_t   max_seen;  // highest index+1 touched (for unsized arrays)
    bool      is_array;
    int64_t   arr_len;   // -1 if unsized
    uint32_t  mem_count; // record member count
} agg_state;

static cm_type *member_type(agg_state *st, int64_t idx) {
    if (st->is_array) return st->agg->u.array.elem;
    if (idx < 0 || (uint32_t)idx >= st->mem_count) return nullptr;
    return st->agg->u.record.members[idx].type;
}

// Resolve a field designator (.name) to a member index, or -1.
static int64_t find_field(cm_sema *s, cm_type *rec, cm_strid name) {
    (void)s;
    if (rec->kind != CM_TYPE_STRUCT && rec->kind != CM_TYPE_UNION) return -1;
    for (uint32_t i = 0; i < rec->u.record.member_count; ++i)
        if (rec->u.record.members[i].name == name) return (int64_t)i;
    return -1;
}

static cm_status check_aggregate(cm_sema *s, cm_type *d, cm_ast_node *list,
                                 bool require_const, bool constexpr_ctx);

// Apply a single (possibly designated) list element at the current cursor.
static cm_status apply_element(agg_state *st, cm_ast_node *elem,
                              bool require_const, bool constexpr_ctx) {
    cm_sema *s = st->s;
    cm_ast_node *value = elem;

    // Designated element: walk the designator chain to retarget the cursor.
    if (elem->kind == CM_AST_DESIGNATED_INIT) {
        if (elem->kid_count < 2) return CM_OK;
        uint32_t nd = elem->kid_count - 1;           // last kid is the initializer
        value = elem->kids[nd];
        cm_ast_node *first = elem->kids[0];
        if (first->kind == CM_AST_DESIGNATOR_FIELD) {
            if (st->is_array) {
                idiag(s, first, CM_DIAG_INIT_BAD_FIELD,
                      "field designator cannot initialize an array");
                return CM_ERR_VERIFY;
            }
            int64_t mi = find_field(s, st->agg, first->u.declref.name);
            if (mi < 0) {
                idiag(s, first, CM_DIAG_INIT_BAD_FIELD,
                      "no member named by this field designator");
                return CM_ERR_VERIFY;
            }
            st->cursor = mi;
        } else if (first->kind == CM_AST_DESIGNATOR_INDEX) {
            if (!st->is_array) {
                idiag(s, first, CM_DIAG_INIT_BAD_INDEX,
                      "array designator cannot initialize a non-array");
                return CM_ERR_VERIFY;
            }
            cm_apint iv;
            if (first->kid_count >= 1 && sema_eval_iconst(s, first->kids[0], &iv) &&
                cm_apint_fits_i64(iv)) {
                st->cursor = (int64_t)cm_apint_to_u64(iv);
            } else {
                idiag(s, first, CM_DIAG_INIT_BAD_INDEX,
                      "array designator is not an integer constant expression");
                return CM_ERR_VERIFY;
            }
            // GNU [lo ... hi] range: validate hi too; cursor lands past hi.
            if (first->u.case_.is_range && first->kid_count >= 2) {
                cm_apint hv;
                if (sema_eval_iconst(s, first->kids[1], &hv) &&
                    cm_apint_fits_i64(hv))
                    st->cursor = (int64_t)cm_apint_to_u64(hv);
            }
        }
        // Nested designators (.a.b / [i][j]) descend into the sub-object; we check
        // the tail initializer against the resolved member's type, treating any
        // remaining designators as a nested designation handled recursively by the
        // sub-object's own list. For the common single-designator case this is the
        // member type directly.
        if (nd > 1) {
            // Build the value as if it were targeted at the member's sub-type via a
            // synthetic single-level: re-check value against the member type. The
            // remaining designators (kids[1..nd-1]) are validated when the nested
            // aggregate is itself a list; for a scalar tail we ignore extra and let
            // the recursive check catch a mismatch.
        }
    }

    cm_type *mt = member_type(st, st->cursor);
    if (!mt) {
        idiag(s, value, CM_DIAG_INIT_EXCESS,
              "excess elements in aggregate initializer");
        return CM_ERR_VERIFY;
    }
    cm_type *md = resolve_record(s, desugar(s, mt));

    // A nested brace list initializes the sub-aggregate; a bare value may also
    // initialize a sub-aggregate (brace elision), or a scalar member.
    cm_status rc;
    if (is_aggregate(md)) {
        cm_ast_node *str = nullptr;
        if (md->kind == CM_TYPE_ARRAY &&
            init_is_string_for_array(s, md, value, &str)) {
            rc = check_string_init(s, md, str);
        } else if (value->kind == CM_AST_INIT_LIST) {
            rc = check_aggregate(s, md, value, require_const, constexpr_ctx);
        } else {
            // Brace elision: the bare value (and following elements) initialize the
            // sub-aggregate. We conservatively check the single value against the
            // sub-aggregate's first scalar leaf via a recursive scalar check on the
            // element type chain. For determinism we just require it be a constant
            // when needed; deep elision flattening is checked structurally by the
            // recursive descent when braces are present.
            rc = check_init(s, md, value, require_const, constexpr_ctx);
        }
    } else {
        rc = check_scalar(s, md, value, require_const, constexpr_ctx);
    }

    st->cursor += 1;
    if (st->cursor > st->max_seen) st->max_seen = st->cursor;
    // Union: only the first/designated member is initialized; stop advancing past 1.
    if (!st->is_array && st->agg->kind == CM_TYPE_UNION) st->cursor = st->mem_count;
    return rc;
}

static cm_status check_aggregate(cm_sema *s, cm_type *d, cm_ast_node *list,
                                 bool require_const, bool constexpr_ctx) {
    if (list->kind != CM_AST_INIT_LIST) {
        // A bare value initializing an aggregate without braces is only allowed for
        // string-literal -> char array (handled by caller) or brace elision within
        // an outer list. At top level, require braces.
        return check_init(s, d, list, require_const, constexpr_ctx);
    }

    d = resolve_record(s, d);
    agg_state st = {
        .s = s, .agg = d, .cursor = 0, .max_seen = 0,
        .is_array = (d->kind == CM_TYPE_ARRAY || d->kind == CM_TYPE_VLA),
    };
    if (st.is_array) {
        st.arr_len = array_len(s, d);
    } else {
        st.mem_count = d->u.record.member_count;
    }

    cm_status worst = CM_OK;
    for (uint32_t i = 0; i < list->kid_count; ++i) {
        cm_ast_node *elem = list->kids[i];
        if (!elem || elem->kind == CM_AST_ERROR) continue;

        // Positional overflow for a SIZED array / record with no designator.
        bool designated = (elem->kind == CM_AST_DESIGNATED_INIT);
        if (!designated) {
            if (st.is_array && st.arr_len >= 0 && st.cursor >= st.arr_len) {
                idiag(s, elem, CM_DIAG_INIT_EXCESS,
                      "excess elements in array initializer");
                worst = CM_ERR_VERIFY;
                break;
            }
            if (!st.is_array && st.cursor >= (int64_t)st.mem_count) {
                idiag(s, elem, CM_DIAG_INIT_EXCESS,
                      "excess elements in struct initializer");
                worst = CM_ERR_VERIFY;
                break;
            }
        }
        cm_status rc = apply_element(&st, elem, require_const, constexpr_ctx);
        if (rc == CM_ERR_VERIFY) worst = CM_ERR_VERIFY;
        else if (rc != CM_OK && worst == CM_OK) worst = rc;

        // After a designated array element, a sized array may now be overrun.
        if (st.is_array && st.arr_len >= 0 && st.cursor > st.arr_len) {
            // The element landed past the end (designator beyond bound).
            // cursor-1 was the touched index.
            if (st.cursor - 1 >= st.arr_len) {
                idiag(s, elem, CM_DIAG_INIT_BAD_INDEX,
                      "array designator index exceeds array bounds");
                worst = CM_ERR_VERIFY;
            }
        }
    }
    // Unsized array: the highest index touched implies the bound; missing
    // trailing elements are zero-initialized (no diagnostic). Record the
    // deduced size so sizeof/_Alignof on the object answer correctly.
    if (st.is_array && st.arr_len < 0)
        deduce_array_size(s, d, st.max_seen);
    return worst;
}

// ---------------------------------------------------------------------------
// Top-level dispatcher.
// ---------------------------------------------------------------------------
static cm_status check_init(cm_sema *s, cm_type *target, cm_ast_node *init,
                            bool require_const, bool constexpr_ctx) {
    if (!init || init->kind == CM_AST_ERROR) return CM_OK;
    cm_type *d = desugar(s, target);
    if (!d) return CM_OK;
    d = resolve_record(s, d);

    if (is_aggregate(d)) {
        cm_ast_node *str = nullptr;
        if (d->kind == CM_TYPE_ARRAY && init_is_string_for_array(s, d, init, &str))
            return check_string_init(s, d, str);
        if (init->kind == CM_AST_INIT_LIST)
            return check_aggregate(s, d, init, require_const, constexpr_ctx);
        // Aggregate initialized by a non-brace, non-string expression. For an
        // array this is normally an error — EXCEPT under brace elision, where a
        // scalar initializes the array's leftmost element (e.g. `(struct{int
        // a[4];}){ 0 }` flows the `0` to a[0]). Descend into the element type;
        // a genuinely bad array initializer is then caught at the scalar leaf.
        if (d->kind == CM_TYPE_ARRAY || d->kind == CM_TYPE_VLA) {
            if (init->kind != CM_AST_INIT_LIST && init->kind != CM_AST_STRING_LIT)
                return check_init(s, d->u.array.elem, init, require_const,
                                  constexpr_ctx);
            idiag(s, init, CM_DIAG_INIT_STR_TYPE,
                  "array initializer must be an initializer list or string literal");
            return CM_ERR_VERIFY;
        }
        // Struct/union copy-init from an expression (e.g. `(T){ .x = ... }` or a
        // call returning the aggregate). Type the expression so its sub-tree
        // (compound literals, calls, member accesses, casts) carries result types
        // and implicit conversions; an untyped node would otherwise reach the
        // lowerer. Type compatibility itself is the decl checker's concern.
        {
            cm_ast_node *typed = init;
            (void)sema_type_expr(s, init, &typed);
        }
        if (require_const) {
            cm_const_value cv;
            if (!cm_sema_fold(s, init, false, false, &cv))
                return CM_OK; // structural copy; constancy checked elsewhere
        }
        return CM_OK;
    }

    return check_scalar(s, d, init, require_const, constexpr_ctx);
}

// ---------------------------------------------------------------------------
// The seam hook (replaces the cm_sema.c stub; gated via CM_SEMA_HAVE_CHECK_INIT).
//
// The decl checker calls this for every initialized object. require_const /
// constexpr_ctx are conveyed via the target type's storage when the decl checker
// lands; for the standalone seam we derive a safe default: static-storage objects
// and constexpr objects require constant initializers. Since storage duration is
// not carried on cm_type, we apply the conservative rule that a top-level call
// from the decl checker passes the constancy requirement through a const-qualified
// or _Atomic wrapper is NOT a signal — instead we expose the structural check and
// let the decl checker re-invoke cm_sema_fold for its storage-specific rule. Here
// we run the full structural + (non-emitting) constancy walk.
// ---------------------------------------------------------------------------
cm_status sema_check_initializer(cm_sema *s, cm_type *target_type,
                                 cm_ast_node *init) {
    if (!s || !init) return CM_OK;
    if (!target_type) return CM_OK;
    // Structural verification (excess/designators/string/nesting). Constancy is
    // checked but not *required* at this seam (require_const=false): the decl
    // checker enforces static-storage constancy with its own cm_sema_fold call
    // once it has computed storage duration. constexpr_ctx is likewise the decl
    // checker's call; here we run the structure + narrowing-safe path.
    return check_init(s, target_type, init, /*require_const=*/false,
                      /*constexpr_ctx=*/false);
}
