// cm_scope.h — the lexical scope stack for typedef-name disambiguation (§6.2).
//
// This is the ONE semantic-ish thing the M2 parser does at parse time: maintain
// a stack of lexical scopes recording which identifiers currently name a typedef,
// so the parser can resolve the declaration-vs-expression ambiguity `(A)*b`
// (docs/04 §6.2). It is a SYNTACTIC necessity, not sema: no constraint checking,
// no linkage, no redeclaration merges happen here — those are M3.
//
// Each scope also tracks whether an identifier has been declared as an ORDINARY
// name (object/function/enumerator) so that `T` reverts to an expression-name
// when a nested declaration shadows the typedef (`typedef int T; { int T; T*x; }`
// — here `T*x` is a multiplication). This is the minimal state §6.2 requires.
//
// DETERMINISM (docs/04 §10): per-scope tables are keyed by cm_strid for O(1)
// lookup but are NEVER iterated into output; any dump orders by interned bytes.
// Arena-owned; scopes are pushed/popped in a stack discipline.
#ifndef CM_PARSE_CM_SCOPE_H
#define CM_PARSE_CM_SCOPE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_arena.h"
#include "cm_hashmap.h"
#include "cm_interner.h"

// What an identifier currently names in a scope (the ordinary name space only;
// tags live in a separate namespace handled by the parser directly via types).
typedef enum : uint8_t {
    CM_SYM_NONE = 0,     // not declared in this scope
    CM_SYM_TYPEDEF,      // names a typedef => type-specifier context
    CM_SYM_ORDINARY,     // object/function/enumerator => expression-name
} cm_sym_kind;

typedef struct cm_scope_stack cm_scope_stack;

// Create a scope stack over `arena`, with the file (outermost) scope already
// pushed. `in` is borrowed (for byte-ordered debugging only). Returns
// CM_ERR_INVALID_ARG on null args.
[[nodiscard]] cm_status cm_scope_create(cm_scope_stack **out, cm_arena *arena,
                                        cm_interner *in);

// Push a new innermost scope (block, function-prototype, struct-decl, etc.).
void cm_scope_push(cm_scope_stack *ss);

// Pop the innermost scope. Popping the file scope is a programmer error (aborts).
void cm_scope_pop(cm_scope_stack *ss);

// Current nesting depth (file scope == 1). For tests/asserts.
[[nodiscard]] uint32_t cm_scope_depth(const cm_scope_stack *ss);

// Declare `name` in the INNERMOST scope with the given kind. A later declaration
// of the same name in the same scope overwrites (M2 does not diagnose redecl —
// that is M3); the parser only needs the latest binding for disambiguation.
// `is_typedef` true => CM_SYM_TYPEDEF, else CM_SYM_ORDINARY. (Thin wrapper kept
// for the common call site; cm_scope_declare_kind is the general form.)
void cm_scope_declare(cm_scope_stack *ss, cm_strid name, bool is_typedef);
void cm_scope_declare_kind(cm_scope_stack *ss, cm_strid name, cm_sym_kind kind);

// §6.2 query: does `name` currently name a typedef, searching innermost-outward
// and stopping at the FIRST scope that declares the name in the ordinary name
// space? Returns true only if that nearest binding is a typedef. An undeclared
// name returns false (M2 does not error on undeclared — that is M3).
[[nodiscard]] bool cm_scope_is_typedef_name(const cm_scope_stack *ss,
                                            cm_strid name);

// General lookup: the kind of the nearest binding of `name` (CM_SYM_NONE if
// undeclared anywhere). `out_depth`, if non-null, receives the scope depth where
// found (file scope == 1).
[[nodiscard]] cm_sym_kind cm_scope_lookup(const cm_scope_stack *ss,
                                          cm_strid name, uint32_t *out_depth);

// Whether `name` is declared in the CURRENT innermost scope (for the parser to
// know it is shadowing). Used by §6.2 corner cases.
[[nodiscard]] bool cm_scope_declared_here(const cm_scope_stack *ss,
                                          cm_strid name);

#endif // CM_PARSE_CM_SCOPE_H
