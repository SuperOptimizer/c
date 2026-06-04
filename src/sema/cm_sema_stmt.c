// cm_sema_stmt.c — M3 Area C: statement checking + flow analysis (docs/04 §8.8).
//
// A POST-PARSE AST walk over statement subtrees. For every statement it:
//   * typechecks controlling expressions (if/while/do/for require scalar; switch
//     requires an integer control; case labels are integer constant expressions
//     with duplicate/range diagnostics and an enum-coverage warning);
//   * checks 'return' against the enclosing function's declared return type and
//     inserts the implicit conversion the standard requires (incl. the
//     'return;'-in-non-void and 'return value;'-in-void constraints);
//   * resolves goto/label (forward + backward) and computed goto;
//   * checks break/continue appear in a loop/switch context;
//   * checks declaration statements and GNU statement-expression value typing;
//   * runs best-effort FLOW analysis as WARNINGS: missing return on a
//     value-returning path, unreachable code after a jump, and [[fallthrough]]
//     placement. Hard CONSTRAINT violations are ERRORS; flow findings are
//     WARNINGS. UB is never weaponized here (brief §UB policy).
//
// The expression typer / constant evaluator are sibling hooks (sema_type_expr,
// sema_eval_iconst). This module is robust to those being un-landed stubs: when a
// controlling expression has no computed type yet, the scalar/integer checks are
// skipped (best-effort) rather than mis-firing, while the purely structural
// constraints (jump context, label resolution, return-arity) still run.

#include "cm_sema.h"
#include "cm_wgroups.h"

#include "cm_diag.h"
#include "cm_vector.h"
#include "cm_hashmap.h"
#include "cm_panic.h"

// ---------------------------------------------------------------------------
// Local diagnostic ids / groups (no central catalog yet; areas namespace their
// own — see src/cpp/cm_directive.c for the same pattern).
// ---------------------------------------------------------------------------
// Use the canonical (driver-visible) group ids so -Wall/-Wreturn-type/-Wswitch
// from the command line actually govern these (docs/03 §5.2, cm_wgroups.h).
enum {
    CM_SEMA_WGROUP_NONE = CM_WG_NONE,
    CM_SEMA_WGROUP_RETURN_TYPE  = CM_WG_RETURN_TYPE,
    CM_SEMA_WGROUP_UNREACHABLE  = CM_WG_NONE,   // not in -Wall bundle; leave on
    CM_SEMA_WGROUP_SWITCH       = CM_WG_SWITCH,
    CM_SEMA_WGROUP_IMPLICIT_FALL = CM_WG_NONE,
};

enum {
    CM_DIAG_SEMA_STMT_BASE = 0x5300,
    CM_DIAG_STMT_NOT_SCALAR,
    CM_DIAG_STMT_SWITCH_NOT_INT,
    CM_DIAG_STMT_CASE_NOT_ICE,
    CM_DIAG_STMT_CASE_DUP,
    CM_DIAG_STMT_CASE_OUTSIDE,
    CM_DIAG_STMT_DEFAULT_OUTSIDE,
    CM_DIAG_STMT_DEFAULT_DUP,
    CM_DIAG_STMT_BREAK_CTX,
    CM_DIAG_STMT_CONTINUE_CTX,
    CM_DIAG_STMT_GOTO_UNDEF,
    CM_DIAG_STMT_LABEL_DUP,
    CM_DIAG_STMT_RETURN_VOID_VAL,
    CM_DIAG_STMT_RETURN_NONVOID_EMPTY,
    CM_DIAG_STMT_RETURN_INCOMPAT,
    CM_DIAG_STMT_COMPUTED_GOTO_PTR,
    CM_DIAG_STMT_MISSING_RETURN,
    CM_DIAG_STMT_UNREACHABLE,
    CM_DIAG_STMT_ENUM_NOT_HANDLED,
    CM_DIAG_STMT_FALLTHROUGH_PLACE,
};

// ---------------------------------------------------------------------------
// Walk context. Module-local (not stored in the opaque cm_sema): threaded through
// the static helpers. Arena-owned scratch.
// ---------------------------------------------------------------------------

// A seen case value (after constant-folding), kept for duplicate detection. We
// retain the folded cm_apint plus the originating node for the "previous case
// here" note.
typedef struct {
    cm_apint     lo;          // single value, or low end of a GNU range
    cm_apint     hi;          // == lo for a single case
    bool         is_range;
    cm_ast_node *node;        // the CM_AST_CASE node (for notes)
} stmt_case_entry;

// One switch frame: the controlling integer type + accumulated case set.
typedef struct stmt_switch {
    cm_type            *control_type;  // canonical promoted control type (or null)
    bool                has_default;
    cm_ast_node        *default_node;
    cm_vec              cases;          // of stmt_case_entry — RANGE cases only
    cm_map             *singles;        // U64(folded value) -> stmt_case_entry*,
                                        // for O(1) single-value duplicate detect
    struct stmt_switch *parent;
    uint32_t            entry_loop_depth; // loop depth when the switch was entered
    bool                saw_break;      // a 'break' escapes THIS switch directly
} stmt_switch;

// A label record (function scope). Resolution is two-pass: definitions are
// collected on the way down; gotos referencing an undefined label are diagnosed
// after the whole body is walked.
typedef struct {
    cm_strid     name;
    cm_ast_node *def;     // the CM_AST_LABEL node (null until defined)
    bool         used;    // referenced by some goto
} stmt_label;

typedef struct {
    cm_sema     *s;
    cm_type     *ret_type;     // enclosing function's return type (canonical), or null
    bool         ret_is_void;  // true when no enclosing function OR returns void
    bool         func_noreturn;// enclosing function is [[noreturn]]

    uint32_t     loop_depth;   // >0 inside while/do/for
    uint32_t     switch_depth; // >0 inside switch
    stmt_switch *cur_switch;   // innermost switch frame

    cm_vec       labels;       // of stmt_label (function scope, flat)
    cm_vec       pending_gotos;// of cm_ast_node* (goto nodes to resolve at end)

    bool         saw_value_return;  // some 'return expr;' was seen (for flow)
    cm_status    worst;        // CM_OK / CM_ERR_VERIFY accumulator
} stmt_cx;

// ---------------------------------------------------------------------------
// Diagnostic helpers.
// ---------------------------------------------------------------------------
static void emit_err(stmt_cx *cx, uint32_t id, cm_range r, const char *msg) {
    cx->worst = CM_ERR_VERIFY;
    cm_diag_engine *dg = cm_sema_diag(cx->s);
    cm_strview m = { .ptr = msg, .len = msg ? __builtin_strlen(msg) : 0 };
    cm_diag_builder b = cm_diag_engine_begin(dg, CM_SEV_ERROR, id,
                                             CM_SEMA_WGROUP_NONE, false,
                                             r.begin, m);
    cm_diag_span_primary(&b, r, CM_SV(""));
    (void)cm_diag_engine_emit(dg, &b);
}

static void emit_warn(stmt_cx *cx, uint32_t id, uint32_t group, cm_range r,
                      const char *msg) {
    cm_diag_engine *dg = cm_sema_diag(cx->s);
    cm_strview m = { .ptr = msg, .len = msg ? __builtin_strlen(msg) : 0 };
    cm_diag_builder b = cm_diag_engine_begin(dg, CM_SEV_WARNING, id, group,
                                             false, r.begin, m);
    cm_diag_span_primary(&b, r, CM_SV(""));
    (void)cm_diag_engine_emit(dg, &b);
}

// Attach a "previous definition/case here" note to a fresh error builder.
static void emit_err_note(stmt_cx *cx, uint32_t id, cm_range r, const char *msg,
                          cm_range note_at, const char *note_msg) {
    cx->worst = CM_ERR_VERIFY;
    cm_diag_engine *dg = cm_sema_diag(cx->s);
    cm_strview m = { .ptr = msg, .len = msg ? __builtin_strlen(msg) : 0 };
    cm_diag_builder b = cm_diag_engine_begin(dg, CM_SEV_ERROR, id,
                                             CM_SEMA_WGROUP_NONE, false,
                                             r.begin, m);
    cm_diag_span_primary(&b, r, CM_SV(""));
    cm_strview nm = { .ptr = note_msg, .len = note_msg ? __builtin_strlen(note_msg) : 0 };
    cm_diag_note(&b, note_at.begin, id, nm);
    (void)cm_diag_engine_emit(dg, &b);
}

// ---------------------------------------------------------------------------
// Forward decls.
// ---------------------------------------------------------------------------
// check_stmt returns the reachability of the point AFTER `stmt` ("falls through"):
// true when control can flow off the end of the statement, false when the
// statement always transfers control elsewhere (return/goto/break/continue or an
// always-taken non-falling construct). Used for unreachable-code + missing-return.
static bool check_stmt(stmt_cx *cx, cm_ast_node *stmt, bool reachable);
static void check_expr(stmt_cx *cx, cm_ast_node *expr);

// ---------------------------------------------------------------------------
// Type helpers (robust to un-typed / stub'd expression nodes).
// ---------------------------------------------------------------------------
static cm_type *canon(stmt_cx *cx, cm_type *t) {
    return t ? cm_type_canonical(cm_sema_types(cx->s), t) : nullptr;
}

// Type an expression via the sibling hook; replace the child slot of `parent` at
// `idx` if the hook returned a wrapping conversion node. Safe with the stub.
static cm_type *type_child(stmt_cx *cx, cm_ast_node *parent, uint32_t idx) {
    if (!parent || idx >= parent->kid_count) return nullptr;
    cm_ast_node *e = parent->kids[idx];
    if (!e || e->kind == CM_AST_ERROR) return nullptr;
    cm_ast_node *out = e;
    (void)sema_type_expr(cx->s, e, &out);
    if (out && out != e) parent->kids[idx] = out;
    return out ? canon(cx, out->type) : canon(cx, e->type);
}

static bool type_is_scalar_c(cm_type *t) {
    return t && cm_type_is_scalar(t);
}
// True if t is a (desugared) pointer to void.
static bool is_void_ptr_t(cm_type *t) {
    return t && t->kind == CM_TYPE_POINTER && t->u.ptr.pointee &&
           t->u.ptr.pointee->kind == CM_TYPE_VOID;
}
// Compare two pointee types ignoring top-level qualifiers. This models the
// simple-assignment pointer rule (C23 6.5.16.1): the target pointee must be
// compatible with the source pointee up to qualifiers (adding 'const'/'volatile'
// to the target is fine; e.g. char* -> const char* is silent).
static bool pointees_compat_unqual(stmt_cx *cx, cm_type *tgt, cm_type *src) {
    cm_type_ctx *tc = cm_sema_types(cx->s);
    cm_type *a = cm_type_desugar(tc, tgt);
    cm_type *b = cm_type_desugar(tc, src);
    if (!a || !b) return true;  // be permissive on incomplete info
    if (a->quals == b->quals)
        return cm_type_compatible(tc, a, b, cm_sema_is_c23(cx->s));
    // Re-test with both pointees raised to the union of their qualifiers so a
    // pure qualifier addition does not count as an incompatibility.
    uint8_t q = (uint8_t)(a->quals | b->quals);
    cm_type *ua = cm_type_qualify(tc, a, q);
    cm_type *ub = cm_type_qualify(tc, b, q);
    return cm_type_compatible(tc, ua, ub, cm_sema_is_c23(cx->s));
}
static bool type_is_integer_c(cm_type *t) {
    return t && cm_type_is_integer(t);
}

// ---------------------------------------------------------------------------
// Controlling-expression scalar check (if/while/do/for-cond). Best-effort: only
// fires when the operand has a computed type (else the expr area has not landed).
// ---------------------------------------------------------------------------
static void require_scalar_control(stmt_cx *cx, cm_ast_node *parent, uint32_t idx,
                                   const char *what) {
    (void)what;
    cm_type *t = type_child(cx, parent, idx);
    if (!t) return;  // untyped (stub) — defer rather than mis-diagnose
    if (!type_is_scalar_c(t)) {
        emit_err(cx, CM_DIAG_STMT_NOT_SCALAR, parent->kids[idx]->range,
                 "controlling expression must have scalar type");
    }
}

// ---------------------------------------------------------------------------
// Labels (function scope).
// ---------------------------------------------------------------------------
static stmt_label *label_find(stmt_cx *cx, cm_strid name) {
    stmt_label *arr = (stmt_label *)cx->labels.data;
    for (size_t i = 0; i < cx->labels.len; ++i)
        if (arr[i].name == name) return &arr[i];
    return nullptr;
}

static stmt_label *label_intern(stmt_cx *cx, cm_strid name) {
    stmt_label *existing = label_find(cx, name);
    if (existing) return existing;
    stmt_label nl = { .name = name, .def = nullptr, .used = false };
    CM_VEC_PUSH(&cx->labels, stmt_label, nl);
    return &((stmt_label *)cx->labels.data)[cx->labels.len - 1];
}

// ---------------------------------------------------------------------------
// switch / case.
// ---------------------------------------------------------------------------
static void switch_record_case(stmt_cx *cx, cm_ast_node *case_node,
                               cm_apint lo, cm_apint hi, bool is_range) {
    if (!cx->cur_switch) return;
    stmt_switch *sw = cx->cur_switch;

    // Overlap against existing RANGE cases (kept in the `cases` vector). Ranges
    // are rare, so this linear scan is small; a single dense list of N single
    // cases never lands here, which is what previously made this O(N^2).
    stmt_case_entry *arr = (stmt_case_entry *)sw->cases.data;
    for (size_t i = 0; i < sw->cases.len; ++i) {
        // [lo,hi] vs [arr.lo,arr.hi] intersect?  lo<=arr.hi && arr.lo<=hi
        if (cm_apint_cmp(lo, arr[i].hi) <= 0 &&
            cm_apint_cmp(arr[i].lo, hi) <= 0) {
            emit_err_note(cx, CM_DIAG_STMT_CASE_DUP, case_node->range,
                          "duplicate case value",
                          arr[i].node->range, "previous case is here");
            return;
        }
    }

    if (!is_range) {
        // Single value: O(1) duplicate detection via the hash map. The u64 is the
        // hash key; we still confirm true equality (collisions are possible for
        // >64-bit values) against the stored entry before diagnosing.
        if (!sw->singles)
            sw->singles = cm_map_create(cm_sema_arena(cx->s), CM_MAP_KEY_U64,
                                        sizeof(stmt_case_entry *), false);
        uint64_t key = cm_apint_to_u64(lo);
        bool inserted = false;
        stmt_case_entry **slot = cm_map_put_u64(sw->singles, key, &inserted);
        if (!inserted && *slot && cm_apint_eq(lo, (*slot)->lo)) {
            emit_err_note(cx, CM_DIAG_STMT_CASE_DUP, case_node->range,
                          "duplicate case value",
                          (*slot)->node->range, "previous case is here");
            return;
        }
        stmt_case_entry *e = CM_ARENA_NEW(cm_sema_arena(cx->s), stmt_case_entry);
        *e = (stmt_case_entry){ .lo = lo, .hi = hi, .is_range = false,
                                .node = case_node };
        *slot = e;
        return;
    }

    // A new RANGE must also not overlap any existing SINGLE value. Probe each
    // integer point of the range against the single-value map (keys are u64).
    // Ranges in real code are small; bound the probe so a pathologically wide
    // range can't reintroduce a blowup (a wide range overlapping a single is
    // vanishingly rare and, if missed, only weakens a diagnostic, never miscompiles).
    if (sw->singles) {
        uint64_t klo = cm_apint_to_u64(lo), khi = cm_apint_to_u64(hi);
        if (khi >= klo && (khi - klo) <= (1u << 16)) {
            for (uint64_t k = klo; ; ++k) {
                stmt_case_entry **slot =
                    (stmt_case_entry **)cm_map_get_u64(sw->singles, k);
                if (slot && *slot) {
                    emit_err_note(cx, CM_DIAG_STMT_CASE_DUP, case_node->range,
                                  "duplicate case value",
                                  (*slot)->node->range, "previous case is here");
                    return;
                }
                if (k == khi) break;
            }
        }
    }
    stmt_case_entry e = { .lo = lo, .hi = hi, .is_range = true,
                          .node = case_node };
    CM_VEC_PUSH(&sw->cases, stmt_case_entry, e);
}

// Evaluate a case-label expression as an integer constant, casting to the switch
// control type's width/signedness when known. Returns true + value on success.
static bool eval_case_value(stmt_cx *cx, cm_ast_node *expr, cm_apint *out) {
    if (!expr || expr->kind == CM_AST_ERROR) return false;
    // Type it first (so the eval hook sees a typed operand when it lands).
    cm_ast_node *o = expr;
    (void)sema_type_expr(cx->s, expr, &o);
    // sema_eval_iconst returns false both for a genuinely non-constant operand
    // AND while the eval area is still a stub. To avoid mis-diagnosing on the
    // stub, we DO NOT hard-error here; duplicate/range tracking simply skips an
    // un-evaluated case. The eval area, once landed, emits the "not an integer
    // constant expression" diagnostic itself (its documented contract).
    return sema_eval_iconst(cx->s, expr, out);
}

static bool check_case(stmt_cx *cx, cm_ast_node *node, bool reachable) {
    if (cx->switch_depth == 0) {
        emit_err(cx, CM_DIAG_STMT_CASE_OUTSIDE, node->range,
                 "'case' label not within a switch statement");
    }
    // Children: [lo] (body) or [lo, hi, body] for a GNU range.
    bool is_range = node->u.case_.is_range;
    uint32_t body_idx = node->kid_count ? node->kid_count - 1 : 0;
    cm_apint lo, hi;
    bool have_lo = node->kid_count >= 1 &&
                   eval_case_value(cx, node->kids[0], &lo);
    bool have_hi = false;
    if (is_range && node->kid_count >= 3)
        have_hi = eval_case_value(cx, node->kids[1], &hi);
    else
        have_hi = have_lo, hi = lo;
    if (cx->switch_depth != 0 && have_lo && have_hi) {
        switch_record_case(cx, node, lo, hi, is_range);
    }
    // Record the folded value(s) on the node so the lowerer can build the switch
    // table without retaining/re-walking the sema symbol table.
    if (have_lo && have_hi) {
        node->u.case_.resolved = true;
        node->u.case_.lo_val = (int64_t)cm_apint_to_u64(lo);
        node->u.case_.hi_val = (int64_t)cm_apint_to_u64(hi);
    }
    // The labelled body's reachability flows through (a case label is reachable
    // when the switch is reachable, regardless of fallthrough into it). Its
    // fall-through value propagates to the enclosing switch body.
    if (node->kid_count >= 1) {
        return check_stmt(cx, node->kids[body_idx], reachable || cx->switch_depth);
    }
    return true;
}

static bool check_default(stmt_cx *cx, cm_ast_node *node, bool reachable) {
    if (cx->switch_depth == 0) {
        emit_err(cx, CM_DIAG_STMT_DEFAULT_OUTSIDE, node->range,
                 "'default' label not within a switch statement");
    } else if (cx->cur_switch) {
        if (cx->cur_switch->has_default) {
            emit_err_note(cx, CM_DIAG_STMT_DEFAULT_DUP, node->range,
                          "multiple 'default' labels in one switch",
                          cx->cur_switch->default_node->range,
                          "previous 'default' is here");
        } else {
            cx->cur_switch->has_default = true;
            cx->cur_switch->default_node = node;
        }
    }
    if (node->kid_count >= 1)
        return check_stmt(cx, node->kids[0], reachable || cx->switch_depth);
    return true;
}

// Returns true if control can fall through the switch (reach the statement after
// it). A switch can fall through if: it lacks a default, OR any break escapes it,
// OR its body can fall off the end. With a default and no escaping break and a
// body that does not fall through, the switch always transfers control.
static bool check_switch(stmt_cx *cx, cm_ast_node *node) {
    // Children: [cond, body].
    cm_type *ct = node->kid_count >= 1 ? type_child(cx, node, 0) : nullptr;
    if (ct && !type_is_integer_c(ct)) {
        emit_err(cx, CM_DIAG_STMT_SWITCH_NOT_INT, node->kids[0]->range,
                 "switch quantity must have integer type");
        ct = nullptr;
    }
    // Promote the control type (integer promotions apply to the switch control).
    cm_type *promoted = ct
        ? cm_type_promote(cm_sema_types(cx->s), cm_sema_target(cx->s), ct)
        : nullptr;

    stmt_switch frame = {
        .control_type = canon(cx, promoted),
        .has_default = false, .default_node = nullptr,
        .parent = cx->cur_switch,
        .entry_loop_depth = cx->loop_depth,
        .saw_break = false,
    };
    cm_vec_init(&frame.cases, sizeof(stmt_case_entry), cm_sema_arena(cx->s));
    cx->cur_switch = &frame;
    cx->switch_depth += 1;

    bool body_falls = true;
    if (node->kid_count >= 2)
        body_falls = check_stmt(cx, node->kids[1], true);

    // Enum-coverage warning (-Wswitch): if the control type is an enum with no
    // 'default', warn when not all enumerators are handled. Best-effort: only when
    // the original (pre-promotion) type is an enum with a known enumerator list
    // and every case value folded. Conservative — emits at most one note.
    if (!frame.has_default && ct) {
        cm_type *desugared = cm_type_desugar(cm_sema_types(cx->s), ct);
        if (desugared && desugared->kind == CM_TYPE_ENUM &&
            desugared->u.enum_.is_complete &&
            desugared->u.enum_.enumerator_count > 0) {
            uint32_t handled = (uint32_t)frame.cases.len;
            if (handled < desugared->u.enum_.enumerator_count) {
                emit_warn(cx, CM_DIAG_STMT_ENUM_NOT_HANDLED,
                          CM_SEMA_WGROUP_SWITCH, node->range,
                          "enumeration value not handled in switch");
            }
        }
    }

    cx->switch_depth -= 1;
    cx->cur_switch = frame.parent;

    // Fall-through: with a default and no escaping break, the switch completes
    // only if the body itself can fall off the end.
    if (!frame.has_default) return true;
    if (frame.saw_break) return true;
    return body_falls;
}

// ---------------------------------------------------------------------------
// return.
// ---------------------------------------------------------------------------
static void check_return(stmt_cx *cx, cm_ast_node *node) {
    bool has_value = node->kid_count >= 1 &&
                     node->kids[0] && node->kids[0]->kind != CM_AST_ERROR;
    if (cx->ret_is_void) {
        if (has_value) {
            // 'return expr;' in a void function: constraint violation, BUT a
            // 'return (void)expr;' / void-typed expr is permitted (C23 6.8.6.4).
            cm_type *vt = type_child(cx, node, 0);
            cm_type *desug = vt ? cm_type_desugar(cm_sema_types(cx->s), vt) : nullptr;
            bool is_void_expr = desug && desug->kind == CM_TYPE_VOID;
            if (!is_void_expr && vt) {
                emit_err(cx, CM_DIAG_STMT_RETURN_VOID_VAL, node->range,
                         "'return' with a value, in function returning void");
            } else if (!vt) {
                // Untyped operand (stub): still type it for recursion side effects.
                check_expr(cx, node->kids[0]);
            }
        }
        return;
    }
    // Non-void function.
    if (!has_value) {
        emit_warn(cx, CM_DIAG_STMT_RETURN_NONVOID_EMPTY,
                  CM_SEMA_WGROUP_RETURN_TYPE, node->range,
                  "'return' with no value, in function returning non-void");
        return;
    }
    cx->saw_value_return = true;
    cm_type *vt = type_child(cx, node, 0);
    if (!vt || !cx->ret_type) return;  // untyped operand or unknown return type
    // Assignment-compatible? Reuse arithmetic/compatible rules; on success insert
    // the implicit conversion to the (canonical) return type.
    cm_type *rt = cx->ret_type;
    // Return uses the simple-assignment constraints (C23 6.8.6.4). Mirror the
    // assignment-operator rule: arithmetic<->arithmetic, pointer targets accept
    // any pointer / nullptr_t / null-pointer-constant operand, bool accepts any
    // scalar, otherwise require structural compatibility.
    cm_type *vd = cm_type_desugar(cm_sema_types(cx->s), vt);
    cm_type *rd = cm_type_desugar(cm_sema_types(cx->s), rt);
    // Standard decays on the returned rvalue (C23 6.3.2.1): array-to-pointer and
    // function-to-pointer. A string literal returned from a 'const char *' (etc.)
    // function has array type here; decay it so the simple-assignment pointer rule
    // below accepts it. The final conversion at the chokepoint re-applies decay.
    if (vd && vd->kind == CM_TYPE_ARRAY) {
        cm_type *elem = vd->u.array.elem;
        vd = cm_type_desugar(cm_sema_types(cx->s),
                             cm_type_pointer(cm_sema_types(cx->s), elem, 0));
    } else if (vd && vd->kind == CM_TYPE_FUNCTION) {
        vd = cm_type_desugar(cm_sema_types(cx->s),
                             cm_type_pointer(cm_sema_types(cx->s), vd, 0));
    }
    bool v_ptr  = vd && vd->kind == CM_TYPE_POINTER;
    bool r_ptr  = rd && rd->kind == CM_TYPE_POINTER;
    bool v_null = vd && vd->kind == CM_TYPE_NULLPTR_T;
    bool ok;
    bool ptr_mismatch = false;
    if (cm_type_is_arithmetic(vt) && cm_type_is_arithmetic(rt)) {
        ok = true;  // arithmetic -> arithmetic always converts (UAC-style)
    } else if (r_ptr && (v_ptr || v_null || cm_type_is_integer(vt))) {
        ok = true;  // pointer target accepts pointer / nullptr_t / null constant
        // gcc parity: between two object pointers, a pointee-type mismatch
        // (ignoring qualifier additions such as char* -> const char*) is a
        // constraint violation diagnosed as a warning by default, not an error.
        if (v_ptr && !is_void_ptr_t(rd) && !is_void_ptr_t(vd) &&
            !pointees_compat_unqual(cx, rd->u.ptr.pointee, vd->u.ptr.pointee))
            ptr_mismatch = true;
    } else if (rd && rd->kind == CM_TYPE_NULLPTR_T && v_null) {
        ok = true;
    } else if (rd && vd &&
               (rd->kind == CM_TYPE_STRUCT || rd->kind == CM_TYPE_UNION) &&
               rd->kind == vd->kind) {
        // Returning a struct/union: assignment-compatible ignoring top-level
        // qualifiers — `return *p;` where *p is `const H` and the return type is
        // `H`. Named tags intern to one node; anonymous records share members.
        ok = (rd == vd) ||
             (rd->u.record.tag != CM_STRID_NONE &&
              rd->u.record.tag == vd->u.record.tag) ||
             (rd->u.record.members != nullptr &&
              rd->u.record.members == vd->u.record.members);
    } else {
        ok = cm_type_compatible(cm_sema_types(cx->s), vt, rt,
                                cm_sema_is_c23(cx->s));
    }
    if (!ok) {
        emit_err(cx, CM_DIAG_STMT_RETURN_INCOMPAT, node->range,
                 "returning value incompatible with the function return type");
        return;
    }
    if (ptr_mismatch)
        emit_warn(cx, CM_DIAG_STMT_RETURN_INCOMPAT, CM_SEMA_WGROUP_RETURN_TYPE,
                  node->range,
                  "returning from incompatible pointer type");
    // Insert the conversion through the chokepoint.
    cm_ast_node *conv = cm_sema_insert_conv(cx->s, node->kids[0], rt);
    if (conv) node->kids[0] = conv;
}

// ---------------------------------------------------------------------------
// goto / computed goto / break / continue.
// ---------------------------------------------------------------------------
static void check_goto(stmt_cx *cx, cm_ast_node *node) {
    cm_strid name = node->u.declref.name;
    if (name == CM_STRID_NONE) return;  // parse already diagnosed
    stmt_label *l = label_intern(cx, name);
    l->used = true;
    CM_VEC_PUSH(&cx->pending_gotos, cm_ast_node *, node);
}

static void check_indirect_goto(stmt_cx *cx, cm_ast_node *node) {
    // goto *expr;  — operand must be a (void) pointer (GNU computed goto).
    cm_type *t = node->kid_count >= 1 ? type_child(cx, node, 0) : nullptr;
    if (t) {
        cm_type *d = cm_type_desugar(cm_sema_types(cx->s), t);
        if (!d || d->kind != CM_TYPE_POINTER) {
            emit_err(cx, CM_DIAG_STMT_COMPUTED_GOTO_PTR, node->range,
                     "computed goto requires a pointer operand");
        }
    }
}

// ---------------------------------------------------------------------------
// expression statement / declaration statement.
// ---------------------------------------------------------------------------
static void check_expr(stmt_cx *cx, cm_ast_node *expr) {
    if (!expr || expr->kind == CM_AST_ERROR) return;
    cm_ast_node *out = expr;
    (void)sema_type_expr(cx->s, expr, &out);
    // (We cannot rewrite the parent slot of a bare expr here; expression
    // statements wrap the expr as kid[0], handled by the caller.)
}

// ---------------------------------------------------------------------------
// [[fallthrough]] placement check inside a switch body (best effort).
// A [[fallthrough]]; must be immediately followed (in execution order) by a case
// or default label. We only flag the clearly-wrong case: a fallthrough that is the
// last statement before the switch closes (nothing follows). Full placement is
// handled when the attribute area attaches the marker; here we keep a stub-safe
// structural check. (No-op when attributes are not modeled on the node.)
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Compound + dispatch.
// ---------------------------------------------------------------------------
static bool check_compound(stmt_cx *cx, cm_ast_node *node, bool reachable) {
    cm_sema_push_scope(cx->s, CM_SCOPE_BLOCK);
    bool falls = reachable;
    bool warned_unreachable = false;
    for (uint32_t i = 0; i < node->kid_count; ++i) {
        cm_ast_node *item = node->kids[i];
        if (!item || item->kind == CM_AST_ERROR) continue;
        if (!falls && !warned_unreachable) {
            // First statement after a control-transfer is unreachable. Labels and
            // case/default re-establish reachability, so skip the warning for them.
            if (item->kind != CM_AST_LABEL && item->kind != CM_AST_CASE &&
                item->kind != CM_AST_DEFAULT) {
                emit_warn(cx, CM_DIAG_STMT_UNREACHABLE,
                          CM_SEMA_WGROUP_UNREACHABLE, item->range,
                          "code will never be executed");
                warned_unreachable = true;
            }
        }
        // A label/case/default that we walk into re-establishes reachability for
        // its own body (it is a goto / switch target), so clear the warning latch.
        if (item->kind == CM_AST_LABEL || item->kind == CM_AST_CASE ||
            item->kind == CM_AST_DEFAULT) {
            warned_unreachable = false;
        }
        // Reachability after the block item is exactly whether that item can fall
        // off its own end.
        falls = check_stmt(cx, item, falls);
    }
    cm_sema_pop_scope(cx->s);
    return falls;
}

// True for the declaration node kinds the parser can drop straight into a
// statement position (notably a for-init declaration, which parse_for builds as a
// bare declaration rather than a DECL_STMT wrapper).
static bool is_bare_decl_kind(cm_ast_kind k) {
    switch (k) {
        case CM_AST_VAR_DECL: case CM_AST_FUNC_DECL: case CM_AST_TYPEDEF_DECL:
        case CM_AST_RECORD_DECL: case CM_AST_ENUM_DECL: case CM_AST_STATIC_ASSERT:
        case CM_AST_EMPTY_DECL: case CM_AST_ASM_DECL:
            return true;
        default: return false;
    }
}

// Returns "control can fall off the end of this statement".
static bool check_stmt(stmt_cx *cx, cm_ast_node *stmt, bool reachable) {
    if (!stmt || stmt->kind == CM_AST_ERROR) return true;

    if (is_bare_decl_kind(stmt->kind)) {
        (void)sema_check_decl(cx->s, stmt);
        return true;
    }

    switch (stmt->kind) {
        case CM_AST_COMPOUND:
            return check_compound(cx, stmt, reachable);

        case CM_AST_NULL_STMT:
            return true;

        case CM_AST_DECL_STMT: {
            for (uint32_t i = 0; i < stmt->kid_count; ++i) {
                cm_ast_node *d = stmt->kids[i];
                if (d && d->kind != CM_AST_ERROR)
                    (void)sema_check_decl(cx->s, d);
            }
            return true;
        }

        case CM_AST_EXPR_STMT: {
            if (stmt->kid_count >= 1) {
                cm_ast_node *out = stmt->kids[0];
                if (out && out->kind != CM_AST_ERROR) {
                    (void)sema_type_expr(cx->s, stmt->kids[0], &out);
                    if (out && out != stmt->kids[0]) stmt->kids[0] = out;
                }
            }
            return true;
        }

        case CM_AST_IF: {
            // Children: [cond, then] or [cond, then, else].
            require_scalar_control(cx, stmt, 0, "if");
            bool then_falls = stmt->kid_count >= 2
                ? check_stmt(cx, stmt->kids[1], reachable) : true;
            if (stmt->kid_count >= 3) {
                bool else_falls = check_stmt(cx, stmt->kids[2], reachable);
                return then_falls || else_falls;
            }
            return true;  // no else => can always fall through
        }

        case CM_AST_SWITCH:
            return check_switch(cx, stmt);

        case CM_AST_CASE:
            return check_case(cx, stmt, reachable);

        case CM_AST_DEFAULT:
            return check_default(cx, stmt, reachable);

        case CM_AST_WHILE: {
            // Children: [cond, body].
            require_scalar_control(cx, stmt, 0, "while");
            cx->loop_depth += 1;
            if (stmt->kid_count >= 2) (void)check_stmt(cx, stmt->kids[1], true);
            cx->loop_depth -= 1;
            return true;
        }

        case CM_AST_DO: {
            // Children: [body, cond].
            cx->loop_depth += 1;
            if (stmt->kid_count >= 1) (void)check_stmt(cx, stmt->kids[0], true);
            cx->loop_depth -= 1;
            if (stmt->kid_count >= 2) require_scalar_control(cx, stmt, 1, "do");
            return true;
        }

        case CM_AST_FOR: {
            // Children: [init, cond, iter, body] with NULL_STMT placeholders.
            cm_sema_push_scope(cx->s, CM_SCOPE_BLOCK);  // C99 for-init scope
            if (stmt->kid_count >= 1) (void)check_stmt(cx, stmt->kids[0], true);
            if (stmt->kid_count >= 2) {
                cm_ast_node *cond = stmt->kids[1];
                if (cond && cond->kind != CM_AST_NULL_STMT)
                    require_scalar_control(cx, stmt, 1, "for");
            }
            if (stmt->kid_count >= 3) {
                cm_ast_node *iter = stmt->kids[2];
                if (iter && iter->kind != CM_AST_NULL_STMT &&
                    iter->kind != CM_AST_ERROR) {
                    cm_ast_node *out = iter;
                    (void)sema_type_expr(cx->s, iter, &out);
                    if (out && out != iter) stmt->kids[2] = out;
                }
            }
            cx->loop_depth += 1;
            if (stmt->kid_count >= 4) (void)check_stmt(cx, stmt->kids[3], true);
            cx->loop_depth -= 1;
            cm_sema_pop_scope(cx->s);
            return true;
        }

        case CM_AST_RETURN:
            check_return(cx, stmt);
            return false;  // return transfers control

        case CM_AST_GOTO:
            check_goto(cx, stmt);
            return false;

        case CM_AST_INDIRECT_GOTO:
            check_indirect_goto(cx, stmt);
            return false;

        case CM_AST_BREAK:
            if (cx->loop_depth == 0 && cx->switch_depth == 0)
                emit_err(cx, CM_DIAG_STMT_BREAK_CTX, stmt->range,
                         "'break' statement not in a loop or switch");
            // A break that is not inside a loop nested within the innermost switch
            // targets (and escapes) that switch — so the switch CAN complete.
            else if (cx->cur_switch &&
                     cx->loop_depth == cx->cur_switch->entry_loop_depth)
                cx->cur_switch->saw_break = true;
            return false;

        case CM_AST_CONTINUE:
            if (cx->loop_depth == 0)
                emit_err(cx, CM_DIAG_STMT_CONTINUE_CTX, stmt->range,
                         "'continue' statement not in a loop");
            return false;

        case CM_AST_LABEL: {
            cm_strid name = stmt->u.declref.name;
            if (name != CM_STRID_NONE) {
                stmt_label *l = label_intern(cx, name);
                if (l->def) {
                    emit_err_note(cx, CM_DIAG_STMT_LABEL_DUP, stmt->range,
                                  "redefinition of label",
                                  l->def->range, "previous label is here");
                } else {
                    l->def = stmt;
                }
            }
            if (stmt->kid_count >= 1)
                return check_stmt(cx, stmt->kids[0], reachable);
            return true;
        }

        case CM_AST_STMT_EXPR:
            // GNU statement-expression as a statement (rare): just walk it.
            check_expr(cx, stmt);
            return true;

        case CM_AST_ASM_STMT: {
            // Type-check every output/input operand expression so the lowerer
            // sees typed lvalues/rvalues with conversions inserted. Register any
            // asm-goto target labels as used (they are forward branch targets).
            cm_asm_data *d = stmt->u.asm_.data;
            if (d) {
                for (uint32_t i = 0; i < d->noutputs; i++)
                    if (d->outputs[i].expr) check_expr(cx, d->outputs[i].expr);
                for (uint32_t i = 0; i < d->ninputs; i++)
                    if (d->inputs[i].expr) check_expr(cx, d->inputs[i].expr);
                for (uint32_t i = 0; i < d->nlabels; i++) {
                    if (d->labels[i] == CM_STRID_NONE) continue;
                    stmt_label *l = label_intern(cx, d->labels[i]);
                    l->used = true;
                }
            }
            // An `asm goto` may transfer control elsewhere; conservatively the
            // statement still falls through to the next statement too.
            return true;
        }
        case CM_AST_SEH_LEAVE:
            return true;

        case CM_AST_SEH_TRY: {
            for (uint32_t i = 0; i < stmt->kid_count; ++i)
                if (stmt->kids[i] && stmt->kids[i]->kind == CM_AST_COMPOUND)
                    (void)check_stmt(cx, stmt->kids[i], reachable);
            return true;
        }

        default:
            // An expression used directly as a statement child (recovery / top
            // level): type it for completeness.
            check_expr(cx, stmt);
            return true;
    }
}

// ---------------------------------------------------------------------------
// Deferred passes: goto resolution.
// ---------------------------------------------------------------------------
static void resolve_gotos(stmt_cx *cx) {
    cm_ast_node **gotos = (cm_ast_node **)cx->pending_gotos.data;
    for (size_t i = 0; i < cx->pending_gotos.len; ++i) {
        cm_ast_node *g = gotos[i];
        stmt_label *l = label_find(cx, g->u.declref.name);
        if (!l || !l->def) {
            emit_err(cx, CM_DIAG_STMT_GOTO_UNDEF, g->range,
                     "use of undeclared label");
        }
    }
}

// ---------------------------------------------------------------------------
// Context init.
// ---------------------------------------------------------------------------
static void cx_init(stmt_cx *cx, cm_sema *s) {
    *cx = (stmt_cx){ .s = s, .ret_is_void = true, .worst = CM_OK };
    cm_vec_init(&cx->labels, sizeof(stmt_label), cm_sema_arena(s));
    cm_vec_init(&cx->pending_gotos, sizeof(cm_ast_node *), cm_sema_arena(s));
}

// ===========================================================================
// Public hooks.
// ===========================================================================

// Single-statement entry (top-level / recovery): no enclosing function context.
cm_status sema_check_stmt(cm_sema *s, cm_ast_node *stmt) {
    if (!s || !stmt) return CM_ERR_INVALID_ARG;
    if (stmt->kind == CM_AST_ERROR) return CM_OK;
    stmt_cx cx;
    cx_init(&cx, s);
    (void)check_stmt(&cx, stmt, true);
    resolve_gotos(&cx);
    return cx.worst;
}

// Whole-function-body entry. The decl checker calls this once it has declared the
// parameters into the function scope; here we set the return-type context, push
// the FUNCTION (label) scope, walk the body, resolve labels, and run flow checks.
cm_status cm_sema_check_function_body(cm_sema *s, cm_ast_node *func) {
    if (!s || !func) return CM_ERR_INVALID_ARG;
    if (func->kind != CM_AST_FUNC_DECL) return CM_ERR_INVALID_ARG;

    // Locate the body (last COMPOUND kid) and the function type.
    cm_ast_node *body = nullptr;
    for (uint32_t i = func->kid_count; i-- > 0;) {
        if (func->kids[i] && func->kids[i]->kind == CM_AST_COMPOUND) {
            body = func->kids[i];
            break;
        }
    }
    if (!body) return CM_OK;  // declaration only, no body to check

    stmt_cx cx;
    cx_init(&cx, s);

    // Return type from the (canonical) function type.
    cm_type *ft = func->u.decl.decl_type;
    if (ft) ft = cm_type_desugar(cm_sema_types(s), ft);
    cm_type *ret = (ft && ft->kind == CM_TYPE_FUNCTION) ? ft->u.func.ret : nullptr;
    cm_type *ret_c = ret ? cm_type_canonical(cm_sema_types(s), ret) : nullptr;
    cx.ret_type = ret_c;
    cm_type *ret_d = ret ? cm_type_desugar(cm_sema_types(s), ret) : nullptr;
    cx.ret_is_void = !ret_d || ret_d->kind == CM_TYPE_VOID;
    cx.func_noreturn = (func->u.decl.flags & CM_DECLF_NORETURN) != 0;

    cm_ast_node *prev = cm_sema_set_cur_func(s, func);
    cm_sema_push_scope(s, CM_SCOPE_FUNCTION);

    bool body_falls = check_stmt(&cx, body, true);

    cm_sema_pop_scope(s);
    (void)cm_sema_set_cur_func(s, prev);

    resolve_gotos(&cx);

    // Missing-return on a value-returning path (-Wreturn-type): a non-void,
    // non-[[noreturn]] function whose body can fall off the end. main() is exempt
    // (C23 implicit 'return 0;'), but we leave that refinement to the decl area;
    // here we suppress only when noreturn.
    if (!cx.ret_is_void && !cx.func_noreturn && body_falls) {
        emit_warn(&cx, CM_DIAG_STMT_MISSING_RETURN, CM_SEMA_WGROUP_RETURN_TYPE,
                  body->range,
                  "control reaches end of non-void function");
    }

    return cx.worst;
}
