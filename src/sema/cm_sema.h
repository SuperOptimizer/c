// cm_sema.h — the M3 semantic-analysis context + entry point (docs/04 §8).
//
// M3 runs sema as a POST-PARSE AST-walking pass (the M2 parser already built the
// full AST). cm_sema_run walks the typed-but-unchecked AST and: fills every
// expression node's canonical cm_type, inserts CM_AST_IMPLICIT_CONV nodes where
// the standard requires (promotions/UAC/decays/assignment/return/arg), checks
// every Constraint clause, evaluates constant expressions (cm_apint/cm_apfloat),
// and checks initializers. NO CMIR — the output is a VERIFIED TYPED AST.
//
// The context owns the four name-space scope tables (ordinary/tag/label/member)
// + storage-duration/linkage computation. Checker AREAS plug into the internal
// sema_* hooks (declared at the bottom); this header + cm_sema.c are the seam the
// area agents build on. No global mutable state; all storage arena-owned;
// diagnostics route through the M0 engine; every checked node keeps its range.
#ifndef CM_SEMA_CM_SEMA_H
#define CM_SEMA_CM_SEMA_H

#include <stdbool.h>
#include <stdint.h>

#include "cm_arena.h"
#include "cm_interner.h"
#include "cm_status.h"
#include "cm_diag_engine.h"
#include "cm_lex.h"          // cm_langopts
#include "cm_ast.h"
#include "cm_type.h"

#include "cm_apint.h"
#include "cm_apfloat.h"
#include "cm_target_layout.h"
#include "cm_type_rules.h"

// ---------------------------------------------------------------------------
// Scope kinds & name spaces (docs/04 §8.1).
// ---------------------------------------------------------------------------
typedef enum : uint8_t {
    CM_SCOPE_FILE = 0,       // outermost translation-unit scope
    CM_SCOPE_BLOCK,          // {} compound statement
    CM_SCOPE_PROTOTYPE,      // function-prototype parameter scope
    CM_SCOPE_FUNCTION,       // function (label) scope
    CM_SCOPE_RECORD,         // struct/union member scope
} cm_sema_scope_kind;

// The four C name spaces (docs/04 §8.1). MEMBER lookups are per-record so the
// member table is keyed on (record, name); the generic table below holds the
// other three.
typedef enum : uint8_t {
    CM_NS_ORDINARY = 0,      // objects, functions, typedefs, enum constants
    CM_NS_TAG,               // struct/union/enum tags
    CM_NS_LABEL,             // goto labels (function scope)
    CM_NS__COUNT,
} cm_name_space;

// Linkage (docs/04 §8.1).
typedef enum : uint8_t {
    CM_LINK_NONE = 0,
    CM_LINK_INTERNAL,
    CM_LINK_EXTERNAL,
} cm_linkage;

// Storage duration (docs/04 §8.1).
typedef enum : uint8_t {
    CM_SD_STATIC = 0,
    CM_SD_AUTOMATIC,
    CM_SD_THREAD,
    CM_SD_ALLOCATED,         // (not produced by decls; placeholder)
} cm_storage_duration;

// A resolved symbol (an entry in the ordinary/tag/label name space). Arena-owned.
typedef struct cm_sema_sym {
    cm_strid            name;
    cm_name_space       ns;
    cm_ast_node        *decl;       // the declaring AST node
    cm_type            *type;       // canonical type (null for labels)
    cm_linkage          linkage;
    cm_storage_duration duration;
    bool                is_typedef;
    bool                is_defined;  // has a definition (vs declaration)
    // constexpr / enum-constant folded value (valid when has_value).
    bool                has_value;
    bool                value_is_float;
    cm_apint            ival;        // when has_value && !value_is_float
    cm_apfloat          fval;        // when has_value && value_is_float
} cm_sema_sym;

// ---------------------------------------------------------------------------
// The sema context. Opaque; checker areas include this header and use the public
// API + the internal hooks below.
// ---------------------------------------------------------------------------
typedef struct cm_sema cm_sema;

// Create over the AST context's arena/interner/types (M2's cm_ast_ctx supplies
// them). `langopts`, `target`, and `diag` are borrowed for the sema lifetime.
// Returns CM_ERR_INVALID_ARG on null required args.
[[nodiscard]] cm_status cm_sema_create(cm_sema **out,
                                       cm_arena *arena, cm_interner *in,
                                       cm_type_ctx *types,
                                       const cm_langopts *langopts,
                                       const cm_target_layout *target,
                                       cm_diag_engine *diag);

void cm_sema_destroy(cm_sema *s);

// The public M3 entry point (docs/04 §8): walk + verify `tu` (a CM_AST_TU root).
// Returns CM_OK iff no errors were emitted (the AST is then a verified typed AST
// per docs/04 §9); CM_ERR_VERIFY if sema rejected the TU. Never crashes on an
// AST containing error nodes (recovery-safe).
[[nodiscard]] cm_status cm_sema_run(cm_sema *s, cm_ast_node *tu);

// --- accessors (for area agents / tests) ------------------------------------
[[nodiscard]] cm_arena               *cm_sema_arena(cm_sema *s);
[[nodiscard]] cm_interner            *cm_sema_interner(cm_sema *s);
[[nodiscard]] cm_type_ctx            *cm_sema_types(cm_sema *s);
[[nodiscard]] const cm_langopts      *cm_sema_langopts(cm_sema *s);
[[nodiscard]] const cm_target_layout *cm_sema_target(cm_sema *s);
[[nodiscard]] cm_diag_engine         *cm_sema_diag(cm_sema *s);
// True when -std selects C23 (for std-gated rules).
[[nodiscard]] bool                    cm_sema_is_c23(cm_sema *s);

// --- scope management (docs/04 §8.1) ----------------------------------------
void cm_sema_push_scope(cm_sema *s, cm_sema_scope_kind kind);
void cm_sema_pop_scope(cm_sema *s);
// Depth of the current (innermost) scope; file scope == 1. Lets checkers tell
// file-scope from block-scope declarations without reaching into the opaque ctx.
[[nodiscard]] uint32_t cm_sema_scope_depth(cm_sema *s);
// Kind of the current (innermost) scope.
[[nodiscard]] cm_sema_scope_kind cm_sema_scope_current_kind(cm_sema *s);

// --- expression-recursion guard ---------------------------------------------
// The recursive expression checker walks the AST a C frame per nesting level. A
// pathological tree (e.g. a 20000-deep left-leaning `1+1+...` chain, which the
// iterative parser builds without recursing) would overflow the C stack. Bound
// the recursion with this cap (matched to the parser's nesting cap) so it fails
// with a clean fatal diagnostic instead of a segfault. The expression checker's
// cycle (type_expr -> type_binary -> type_child_rvalue -> type_expr) uses ~5
// heavy C frames per nesting level; measured, ~650 nested levels overflow the
// 8MB stack. We cap at 400 — comfortably below that empirical floor, yet ~4.5x
// above the deepest expression nesting in cm's own source + the gcc-torture
// corpus (measured max paren depth 88), so real code never trips it. This cap is
// the binding one for the whole frontend: it is lower than the parser's nesting
// cap, so a tree the parser accepts is always caught cleanly here if too deep.
enum { CM_SEMA_MAX_EXPR_DEPTH = 400 };
// Enter/leave a guarded recursive expression-check frame. Enter returns false
// when the cap is exceeded (or a prior overflow latched): the caller must stop
// recursing and unwind. Pair every true return with exactly one leave.
[[nodiscard]] bool cm_sema_expr_enter(cm_sema *s);
void               cm_sema_expr_leave(cm_sema *s);
// True once an expression-recursion overflow has latched (descent is unwinding).
[[nodiscard]] bool cm_sema_expr_fatal(cm_sema *s);
// Declare/lookup in a name space. Declaration returns the (possibly merged)
// symbol; conflicts are diagnosed by the decl checker, not here. Lookup searches
// innermost-outward; `out_depth` (optional) gets the scope depth where found.
cm_sema_sym *cm_sema_declare(cm_sema *s, cm_name_space ns, cm_strid name,
                             cm_ast_node *decl);
[[nodiscard]] cm_sema_sym *cm_sema_lookup(cm_sema *s, cm_name_space ns,
                                          cm_strid name, uint32_t *out_depth);
[[nodiscard]] cm_sema_sym *cm_sema_lookup_here(cm_sema *s, cm_name_space ns,
                                               cm_strid name);

// --- conversion insertion (docs/04 §8.4) ------------------------------------
// Wrap `expr` in a CM_AST_IMPLICIT_CONV node converting it to `to` (canonical),
// returning the new node (its kid[0] == expr, its type == to, range == expr's).
// If expr's type already equals `to`, returns expr unchanged. The single
// chokepoint for all sema-inserted conversions so the AST contract (docs/04 §9.1)
// is uniform.
[[nodiscard]] cm_ast_node *cm_sema_insert_conv(cm_sema *s, cm_ast_node *expr,
                                               cm_type *to);

// ===========================================================================
// INTERNAL CHECKER HOOKS (docs/04 §8.10) — the area agents implement EXACTLY
// these prototypes (one .c per area, all sharing this header). The cm_sema.c
// skeleton provides weak/stub definitions returning CM_OK so the seam links;
// an area agent REPLACES its stub .c. Each takes the sema context + the node and
// returns a cm_status (CM_OK = checked/clean; CM_ERR_VERIFY = a hard error was
// emitted; other codes propagate). Every hook is recovery-safe on error nodes.
// ===========================================================================

// Declarations (var/func/typedef/record/enum/static_assert). Computes linkage,
// storage duration, declarator type completion, redeclaration merge + conflict
// diagnostics, attribute semantics, constexpr evaluation. (cm_sema_check_decl.c)
[[nodiscard]] cm_status sema_check_decl(cm_sema *s, cm_ast_node *decl);

// Resolve typedef-name / by-name tag references inside a type IN PLACE (fills
// CM_TYPE_TYPEDEF.aliased via the ordinary-namespace typedef symbol; links
// incomplete struct/union/enum tag refs to their completed definition),
// recursing through all compound type forms. Idempotent and cycle-safe.
// Declarator entry points call it internally; expression checkers that read a
// type-name (compound literal, cast, sizeof/alignof of a type, va_arg, _Generic
// associations) must call it on the type before querying it. Returns `t`.
// (cm_sema_decl.c)
cm_type *sema_resolve_type(cm_sema *s, cm_type *t);

// Statements (compound/if/switch/loops/jumps/labels/return/...). Pushes block
// scopes, checks jump/label/case constraints, flow analysis hooks.
// (cm_sema_check_stmt.c)
[[nodiscard]] cm_status sema_check_stmt(cm_sema *s, cm_ast_node *stmt);

// Current-function context (set by the decl checker around a function body so the
// stmt checker can resolve 'return' against the declared return type and the
// [[noreturn]] attribute). `cm_sema_set_cur_func` returns the previous value so
// the caller can restore it (functions never nest, but this keeps it robust).
// The stmt checker reads `cm_sema_cur_func`; null means "no enclosing function"
// (e.g. a stray top-level statement under recovery). These are additive seam
// accessors; the stmt area also exposes cm_sema_check_function_body below.
cm_ast_node *cm_sema_set_cur_func(cm_sema *s, cm_ast_node *func);
[[nodiscard]] cm_ast_node *cm_sema_cur_func(cm_sema *s);

// Drive the statement checker over a complete function definition `func`
// (CM_AST_FUNC_DECL with a body): sets the current-function context, pushes the
// FUNCTION scope (for labels), checks the body, then runs the deferred passes
// (label/goto resolution, missing-return). The decl checker calls this once it
// has declared the parameters into the prototype/function scope. Returns
// CM_ERR_VERIFY if any hard error was emitted. (cm_sema_stmt.c)
[[nodiscard]] cm_status cm_sema_check_function_body(cm_sema *s, cm_ast_node *func);

// Type an expression: fills *expr->type with the canonical result type, inserts
// implicit conversions on its operands, checks operand-type Constraints, records
// value category + tags. Returns the node's canonical type via *out (may be the
// node, or a replacement node when a conversion wraps it — callers must use the
// returned node). (cm_sema_type_expr.c)
[[nodiscard]] cm_status sema_type_expr(cm_sema *s, cm_ast_node *expr,
                                       cm_ast_node **out_node);

// Evaluate `expr` as an INTEGER constant expression (docs/04 §8.5 context 2):
// array bounds, bit-field widths, enum values, case labels, _Alignas,
// static_assert, _BitInt width. Returns true + *out on success; false (and emits
// "not an integer constant expression") otherwise. (cm_sema_eval.c)
[[nodiscard]] bool sema_eval_iconst(cm_sema *s, cm_ast_node *expr, cm_apint *out);

// Evaluate `expr` as a general constant expression (arithmetic/address/constexpr,
// docs/04 §8.5 contexts 3-4): fills *out_is_float + the matching value union.
// Returns true on success. (cm_sema_eval.c)
[[nodiscard]] bool sema_eval_const(cm_sema *s, cm_ast_node *expr,
                                   bool *out_is_float, cm_apint *out_i,
                                   cm_apfloat *out_f);

// Check (and normalize) an initializer `init` against target type `target_type`
// using the current-object algorithm (docs/04 §8.7). Rewrites `init` in place to
// a normalized positional form. (cm_sema_check_init.c)
[[nodiscard]] cm_status sema_check_initializer(cm_sema *s, cm_type *target_type,
                                               cm_ast_node *init);

#endif // CM_SEMA_CM_SEMA_H
