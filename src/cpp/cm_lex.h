// cm_lex.h — translation phases 1-3: the pp-token lexer (docs/04 §4.2-4.4, §5).
//
// The lexer turns a single source file's raw bytes into a stream of pp-tokens
// (cm_pptok.h). It implements:
//   phase 1 — UTF-8 validation, BOM strip, \r\n / lone \r -> \n, trigraphs (gated);
//   phase 2 — backslash-newline line splicing;
//   phase 3 — pp-token formation (identifiers + UCNs, pp-numbers, char/string
//             literals with all prefixes, punctuators + digraphs, comments and
//             whitespace as separators, significant newlines).
//
// It is deliberately free of macro/directive logic so the SAME code serves both
// preprocessing (phases 1-6) and, after phase 7a, real-token production in M2
// (docs/04 §4.4). Byte offsets are converted to cm_loc/cm_range at token
// creation via a caller-supplied loc base (the file's first raw loc; docs/04
// §4.1). Diagnostics (bad UCN, unterminated string/char/comment, stray byte,
// invalid UTF-8) flow through the M0 diag engine (docs/03).
#ifndef CM_CPP_CM_LEX_H
#define CM_CPP_CM_LEX_H

#include <stddef.h>
#include <stdint.h>

#include "cm_status.h"
#include "cm_loc.h"
#include "cm_arena.h"
#include "cm_interner.h"
#include "cm_diag_engine.h"
#include "cm_pptok.h"

// --- cm_langopts (lexer-relevant subset) -----------------------------------
// The full dialect-gating struct is docs/04 §3 and is computed once from the
// command line and frozen for the TU. The lexer needs only the gates below; we
// define them under a shared include guard so the eventual full cm_langopts
// (owned by the driver) can carry a superset without a double definition. The
// macro/directive layer and driver populate this.
#ifndef CM_LANGOPTS_DEFINED
#define CM_LANGOPTS_DEFINED
typedef enum : uint8_t {
    CM_STD_C89 = 0, CM_STD_C99, CM_STD_C11, CM_STD_C17, CM_STD_C23,
} cm_std;

typedef struct {
    cm_std std;             // base standard selector
    bool   gnu;             // -std=gnu* : GNU extensions on by default
    bool   ms;              // -fms-extensions / MSVC mode
    bool   pedantic;        // -pedantic
    bool   pedantic_errors; // -pedantic-errors
    bool   trigraphs;       // phase-1 trigraph replacement (off by default; C23 removes)
    bool   digraphs;        // recognize <: :> <% %> %: %:%: (on from C94/C99)
    bool   dollar_in_ident; // GNU: allow `$` in identifiers
} cm_langopts;

// A sane default langopts for callers/tests: C23, no GNU, digraphs on,
// trigraphs off (matches C23 which removed them).
[[nodiscard]] static inline cm_langopts cm_langopts_default(void) {
    return (cm_langopts){
        .std = CM_STD_C23, .gnu = false, .ms = false,
        .pedantic = false, .pedantic_errors = false,
        .trigraphs = false, .digraphs = true, .dollar_in_ident = false,
    };
}
#endif // CM_LANGOPTS_DEFINED

// --- Lexer object -----------------------------------------------------------
// Opaque; allocated in the caller-supplied arena and living for the file scan.
typedef struct cm_lexer cm_lexer;

// Create a lexer over `src` (the file's `len` bytes, need not be NUL-terminated).
// `loc_base` is the cm_loc.raw of byte offset 0 of this buffer in the source
// manager's loc space (docs/04 §4.1): the lexer forms a token's cm_range as
// raw = loc_base + byte_offset. `lo` and `dg` are borrowed for the lexer's
// lifetime. `in` interns lexeme spellings. All lexer storage is arena-owned;
// destroy is implicit when the arena is reset/destroyed.
//
// Returns CM_ERR_INVALID_ARG on null required args; otherwise emits phase-1
// diagnostics (BOM, invalid UTF-8) lazily as scanning reaches them, never here.
[[nodiscard]] cm_status cm_lex_create(cm_lexer **out, cm_arena *arena,
                                      const cm_langopts *lo, cm_interner *in,
                                      cm_diag_engine *dg,
                                      const char *src, size_t len,
                                      uint32_t loc_base);

// Produce the next pp-token (docs/04 §5.5). At end of input the returned token
// has kind == CM_PPTOK_EOF and is returned indefinitely on further calls.
// Newlines surface as CM_PPTOK_NEWLINE tokens (the directive layer needs them);
// whitespace and comments do not produce tokens but set has_leading_space on the
// following token. Never fails: malformed input is reported via the diag engine
// and the lexer recovers (returns a best-effort token).
cm_pptok cm_lex_next(cm_lexer *lx);

// Enter/leave "header-name mode" for the operand of #include / #embed (docs/04
// §5.1). While enabled, the next token starting with `<` is lexed as a single
// CM_PPTOK_HEADERNAME up to the matching `>`, and `"..."` as a quoted header
// name, instead of as punctuator/string-literal. The directive layer toggles
// this around the header-name operand only.
void cm_lex_set_header_mode(cm_lexer *lx, bool on);

#endif // CM_CPP_CM_LEX_H
