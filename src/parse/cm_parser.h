// cm_parser.h — the recursive-descent + Pratt parser (docs/04 §6).
//
// Input is the post-phase-7a token stream (cm_token, via cm_token_converter);
// output is the AST (cm_ast, docs/04 §9). The parser maintains the §6.2 scope
// stack for typedef-name disambiguation. M2 is PARSE-ONLY: it builds a
// typed-but-not-yet-sema'd AST with structural cm_type shapes and EXCELLENT
// error recovery; it does NOT do semantic analysis (that is M3).
//
// This header fixes the parser-context type, the public entry point, and the
// INTERNAL area entry points that the per-area agents implement. The signatures
// here are the contract: area agents implement EXACTLY these prototypes.
#ifndef CM_PARSE_CM_PARSER_H
#define CM_PARSE_CM_PARSER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_arena.h"
#include "cm_diag_engine.h"
#include "cm_interner.h"
#include "cm_lex.h"          // cm_langopts
#include "cm_ast.h"
#include "cm_scope.h"
#include "cm_token.h"
#include "cm_type.h"

// ---------------------------------------------------------------------------
// Parser context (docs/04 §6.10). Opaque to callers; the area .c files include
// cm_parser_internal.h (below) to touch the fields. Owns: the token converter,
// a lookahead ring, the AST context, the scope stack, langopts, the diag engine,
// and recovery state. No global mutable state.
// ---------------------------------------------------------------------------
typedef struct cm_parser cm_parser;

// A token source: pull-by-value next-token plus its context, mirroring
// cm_token_next over a cm_token_converter. (A trivial adapter wraps a converter.)
typedef struct {
    cm_token (*next)(void *ctx);
    void      *ctx;
} cm_token_next_source;

// Create a parser pulling tokens from `src.next(src.ctx)` (a phase-7a source;
// typically a cm_token_converter wrapper). All AST/type/scope storage lives in
// `arena`. `lo`/`in`/`dg` are borrowed for the parser's lifetime. The parser
// creates and owns its cm_ast_ctx and cm_scope_stack. Returns CM_ERR_INVALID_ARG
// on null required args.
[[nodiscard]] cm_status cm_parse_create(cm_parser **out, cm_arena *arena,
                                        const cm_langopts *lo, cm_interner *in,
                                        cm_diag_engine *dg,
                                        cm_token_next_source src);

// Parse a whole translation unit (docs/04 §6.10). Returns the AST root via
// `*out_tu` and a status: CM_OK if no errors were emitted, CM_ERR_PARSE if the
// AST contains error nodes (lowering must be skipped, docs/04 §9.2). Never null
// out on CM_OK. The AST lives in the parser's arena.
[[nodiscard]] cm_status cm_parse_translation_unit(cm_parser *p,
                                                  cm_ast_node **out_tu);

// Access the AST context the parser built (for the dump/driver after parsing).
[[nodiscard]] cm_ast_ctx *cm_parser_ast_ctx(cm_parser *p);

#endif // CM_PARSE_CM_PARSER_H
