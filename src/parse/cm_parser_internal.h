// cm_parser_internal.h — the parser-context internals + area entry points.
//
// PRIVATE to src/parse/. The per-area agents (declarations, statements,
// expressions, initializers, _Generic, attributes, declarators) include this and
// implement the `parse_*` prototypes below EXACTLY as declared. The token cursor
// (peek/advance/expect) and the recovery hook are shared utilities.
#ifndef CM_PARSE_CM_PARSER_INTERNAL_H
#define CM_PARSE_CM_PARSER_INTERNAL_H

#include "cm_parser.h"

// Size of the lookahead ring (docs/04 §6.2/§6.8: cast-vs-paren and
// sizeof(type)-vs-sizeof expr need a few tokens of bounded lookahead).
enum { CM_PARSE_LOOKAHEAD = 8 };

struct cm_parser {
    cm_arena            *arena;
    const cm_langopts   *lo;
    cm_interner         *in;
    cm_diag_engine      *dg;

    cm_token_next_source src;        // upstream phase-7a token source

    // Lookahead ring buffer (filled lazily by the cursor).
    cm_token             ring[CM_PARSE_LOOKAHEAD];
    uint32_t             ring_head;  // index of the current token (cur)
    uint32_t             ring_fill;  // number of valid tokens from head
    uint64_t             consumed;   // monotone count of advanced tokens
                                     // (forward-progress signal; source locations
                                     // are NOT monotone across macro expansions)

    cm_ast_ctx          *ast;        // owns nodes/types/ids
    cm_scope_stack      *scope;      // §6.2 typedef-name table

    // Recovery state (docs/04 §6.9): cascading-error cap + de-dup of the last
    // error location so we surface multiple distinct diagnostics deterministically.
    uint32_t             error_count;
    uint32_t             error_cap;  // cascading cap before we go quiet
    cm_loc               last_error_loc;
    bool                 had_error;  // any error => TU returns CM_ERR_PARSE

    // Recursion-depth guard (docs/04 §6.9): recursive-descent over pathological
    // nesting (e.g. 10^6-deep `(*` declarators or `(((` expressions) would blow
    // the C stack. We bound the nesting of the recursive grammar productions
    // (declarators, expressions, statements, initializers, struct/union nesting)
    // and, on overflow, emit ONE fatal diagnostic and sticky-stop: every guarded
    // production then unwinds immediately without recursing further. The limit is
    // far above any real program (incl. cm's own source + the kernel).
    uint32_t             depth;        // current guarded-recursion depth
    bool                 depth_fatal;  // sticky: overflow hit; unwind everything
};

// Recursion-nesting cap. The recursive-descent expression/declarator/statement
// path uses several C frames per nesting level (e.g. a `(` cycles
// cm_parse_expr_bp -> parse_unary -> parse_primary -> cm_parse_expr, ~6 frames
// AND bumps `depth` twice), so the native 8MB stack overflows well before a
// naive "one count == one level" intuition would suggest: measured, ~2500
// nested parens (guard depth ~5000) overflow the C stack. We therefore cap at
// 2000, which fires at roughly HALF the empirical crash threshold (margin for
// deeper-framed paths like statements/declarators) yet is ~20x above the
// deepest nesting in cm's own source + the gcc-torture corpus (measured max
// paren depth 88, in a fuzzer repro), so real code never trips it.
enum { CM_PARSE_MAX_DEPTH = 2000 };

// Enter a guarded recursive production. Returns false if the depth limit is
// exceeded (or a prior overflow is still unwinding): on the first overflow it
// emits a single fatal "nesting too deep" diagnostic at `range` and latches
// `depth_fatal`. A caller that gets false MUST NOT recurse and should return an
// error/best-effort node so the stack unwinds. Pair every true return with
// exactly one cm_p_leave().
[[nodiscard]] bool cm_p_enter(cm_parser *p, cm_range range);

// Leave a guarded recursive production (decrements depth). Call only after a
// matching cm_p_enter returned true.
void cm_p_leave(cm_parser *p);

// True if a recursion-depth overflow has latched (parsing is unwinding to stop).
[[nodiscard]] bool cm_p_fatal(const cm_parser *p);

// Force a depth overflow at `range`: latch `depth_fatal` and emit the single
// fatal "nesting too deep" diagnostic (idempotent). Used by iterative producers
// (e.g. a `*****` pointer run) that don't recurse but would still build a type
// too deep for the recursive sema/codegen walkers.
void cm_p_depth_overflow(cm_parser *p, cm_range range);

// ---------------------------------------------------------------------------
// Token cursor (cm_parser.c). All lookahead/consumption goes through these so
// the recovery and provenance bookkeeping stays in one place.
// ---------------------------------------------------------------------------

// The current token (lookahead 0). Always valid (EOF repeats at end).
[[nodiscard]] cm_token cm_p_cur(cm_parser *p);

// Peek `n` tokens ahead (n==0 is cm_p_cur). n must be < CM_PARSE_LOOKAHEAD.
[[nodiscard]] cm_token cm_p_peek(cm_parser *p, uint32_t n);

// True if the current token is `k`.
[[nodiscard]] bool cm_p_at(cm_parser *p, cm_tokkind k);

// Consume and return the current token, advancing the cursor.
cm_token cm_p_advance(cm_parser *p);

// Monotone count of tokens consumed so far. A forward-progress signal that, unlike
// source locations, is strictly increasing across macro expansions (whose tokens
// share their macro-definition locations).
[[nodiscard]] uint64_t cm_p_consumed(const cm_parser *p);

// If the current token is `k`, consume it and return true; else false.
[[nodiscard]] bool cm_p_accept(cm_parser *p, cm_tokkind k);

// Expect `k`: consume it if present; else emit a diagnostic and DO NOT consume,
// returning false. The caller decides whether to recover. `*out` (if non-null)
// receives the consumed token on success.
[[nodiscard]] bool cm_p_expect(cm_parser *p, cm_tokkind k, cm_token *out);

// Recovery hook (docs/04 §6.9): skip tokens up to and including the next
// synchronizing token among {';', '}', EOF} (and not past a matched closer),
// so the parser can resume at a declaration/statement boundary. Deterministic.
void cm_p_recover_to_sync(cm_parser *p);

// Report a parse error at `range` with a printf-free message id. Increments the
// error count, sets had_error, and respects the cascading cap + de-dup. (Thin
// wrapper over the M0 diag engine; area code calls this, never the engine
// directly, so recovery accounting stays centralized.)
void cm_p_error(cm_parser *p, cm_range range, const char *msg);

// Emit a grouped parser WARNING (subject to -W<group>/-Wno-<group>/-Werror).
void cm_p_warn_group(cm_parser *p, cm_range range, uint32_t group, const char *msg);

// Reclassify the current IDENT token as TYPEDEF_NAME if the scope says so (§6.2).
// Called by the type-specifier and cast/sizeof lookahead paths.
[[nodiscard]] bool cm_p_ident_is_typedef(cm_parser *p, cm_token tok);

// ---------------------------------------------------------------------------
// AREA ENTRY POINTS — implemented by the per-area agents in Phase 2.
// Each MUST compile in this skeleton: the Phase-1 stubs return an error node or
// CM_ERR_UNSUPPORTED so the skeleton links. Signatures are the locked contract.
// ---------------------------------------------------------------------------

// --- declarations (cm_parse_decl.c) ---------------------------------------
// Parse one external/declaration starting at the current token. Returns the
// declaration node (or an error node on recovery). `is_external` true at file
// scope (allows function definitions + K&R), false in block scope.
[[nodiscard]] cm_ast_node *cm_parse_declaration(cm_parser *p, bool is_external);

// --- declarators (cm_parse_declarator.c) ----------------------------------
// A parsed declarator: the inside-out type-builder result (docs/04 §6.3). The
// declarator chain folds `base` (the declaration-specifiers' type) into the full
// type as recursion unwinds; `name` is the declared identifier (CM_STRID_NONE
// for an abstract declarator).
typedef struct {
    cm_type  *type;          // folded type given the base specifier type
    cm_strid  name;          // declared name, or CM_STRID_NONE (abstract)
    cm_range  name_range;    // span of the name (for diagnostics)
    cm_ast_node *attrs;      // declarator-level attributes, or null
    bool      ok;            // false => a recovery error occurred
} cm_declarator;

// Parse a declarator (concrete if `allow_abstract` is false, abstract-or-concrete
// if true) given the already-parsed `base` specifier type. Builds the type
// inside-out. `pdecl` is filled; returns the status (CM_OK or CM_ERR_PARSE).
[[nodiscard]] cm_status cm_parse_declarator(cm_parser *p, cm_type *base,
                                            bool allow_abstract,
                                            cm_declarator *out);

// Parse declaration-specifiers into a base type + storage/function flags
// (docs/04 §6.3 multiset accumulation). `*out_flags` receives CM_DECLF_* bits;
// `*out_align` the alignas value (0 if none, pre-fold left as expr otherwise).
// Returns the resolved base specifier type (best-effort for M2).
[[nodiscard]] cm_status cm_parse_decl_specifiers(cm_parser *p,
                                                 cm_type **out_base,
                                                 uint32_t *out_flags,
                                                 cm_ast_node **out_attrs);

// True if the current token can begin a declaration-specifier in this scope
// (used to resolve declaration-vs-statement and the K&R/proto fork). Consults
// §6.2 for typedef-names.
[[nodiscard]] bool cm_parse_at_decl_specifier(cm_parser *p);

// --- statements (cm_parse_stmt.c) -----------------------------------------
// Parse one statement (incl. labeled, compound, selection, iteration, jump, and
// the gnu/ms extensions). Returns the statement node (or an error node).
[[nodiscard]] cm_ast_node *cm_parse_statement(cm_parser *p);

// Parse a brace-delimited compound statement `{ ... }` (pushes/pops a scope).
[[nodiscard]] cm_ast_node *cm_parse_compound(cm_parser *p);

// --- expressions (cm_parse_expr.c, Pratt) ---------------------------------
// Parse a full expression (comma operator at the top). Returns the expr node.
[[nodiscard]] cm_ast_node *cm_parse_expr(cm_parser *p);

// Parse an assignment-expression (no top-level comma) — the unit of arg lists,
// initializers, and _Generic associations.
[[nodiscard]] cm_ast_node *cm_parse_assignment_expr(cm_parser *p);

// Parse a constant-expression (a conditional-expr; folding is sema's job).
[[nodiscard]] cm_ast_node *cm_parse_constant_expr(cm_parser *p);

// Pratt core: parse an expression with binding power >= `min_bp` (internal but
// shared so unary/primary can re-enter). Area agents may call this.
[[nodiscard]] cm_ast_node *cm_parse_expr_bp(cm_parser *p, int min_bp);

// --- initializers (cm_parse_init.c) ---------------------------------------
// Parse an initializer: an assignment-expr or a brace-enclosed initializer-list
// with designators (docs/04 §6.4). Returns the initializer node.
[[nodiscard]] cm_ast_node *cm_parse_initializer(cm_parser *p);

// --- _Generic (cm_parse_generic.c) ----------------------------------------
// Parse a `_Generic(...)` primary expression (current token is _Generic).
[[nodiscard]] cm_ast_node *cm_parse_generic(cm_parser *p);

// --- attributes (cm_parse_attr.c) -----------------------------------------
// Parse a run of attribute-specifiers in either syntax ([[...]] and
// __attribute__((...))) wherever the grammar permits, into ONE unified
// CM_AST_ATTR_LIST node. Returns null if no attribute is present at the cursor.
[[nodiscard]] cm_ast_node *cm_parse_attributes(cm_parser *p);

// --- type-name (shared; cm_parse_declarator.c) ----------------------------
// Parse a type-name (`(type-name)` operand of casts, sizeof, _Generic, va_arg):
// declaration-specifiers + abstract declarator. Returns the resolved type via
// `*out_type` and a TYPE_EXPR-ready range. Returns CM_ERR_PARSE on recovery.
[[nodiscard]] cm_status cm_parse_type_name(cm_parser *p, cm_type **out_type,
                                           cm_range *out_range);

// True if the tokens at the cursor begin a `(type-name)` (cast/compound-literal
// disambiguation, docs/04 §6.8) — bounded lookahead + §6.2.
[[nodiscard]] bool cm_parse_at_type_name(cm_parser *p);

#endif // CM_PARSE_CM_PARSER_INTERNAL_H
