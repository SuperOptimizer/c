// cm_directive.h — the phase-4 directive dispatcher + conditional stack
// (docs/04 §4.5, §4.7, §4.9).
//
// This is the control core of the preprocessor: it reads pp-tokens (from the
// lexer, cm_lex.h), recognizes a directive when a `#` (or digraph `%:`) is the
// first pp-token of a logical line (at_bol), parses each directive, and drives
//   * the macro engine  (cm_macro.h) for #define/#undef and #if-line expansion,
//   * the include resolver (cm_include.h) for #include/#embed/__has_include,
//   * the #if-expression evaluator (cm_ppexpr.h) for #if/#elif,
// while maintaining the nested conditional-inclusion stack (#if/#ifdef/#ifndef/
// #elif/#elifdef/#elifndef/#else/#endif, docs/04 §4.7) that decides whether the
// current line region is "live" (emitted) or skipped.
//
// The dispatcher does NOT itself splice included files into the token stream —
// that file-stack management is the top-level cm_pp_next reader's job (docs/04
// §4.11); this module RESOLVES an #include and reports the result to the reader
// via a callback so file management stays in one place. Likewise #pragma is
// classified here and handed to a pragma sink. This keeps cm_directive.c a pure
// line-level transducer with no file I/O of its own.
//
// All diagnostics flow through the M0 diag engine (docs/03). No global state.
#ifndef CM_CPP_CM_DIRECTIVE_H
#define CM_CPP_CM_DIRECTIVE_H

#include <stddef.h>
#include <stdint.h>

#include "cm_status.h"
#include "cm_arena.h"
#include "cm_interner.h"
#include "cm_diag_engine.h"
#include "cm_loc.h"
#include "cm_pptok.h"
#include "cm_lex.h"        // cm_langopts, cm_lexer
#include "cm_macro.h"      // cm_macro_engine
#include "cm_include.h"    // cm_search_paths, cm_resolved_header

// --- directive kinds (docs/04 §4.5) -----------------------------------------
// The canonical directive identity after recognizing the directive-name token.
typedef enum : uint8_t {
    CM_DIR_NONE = 0,     // not a directive line (or the null directive `#`)
    CM_DIR_DEFINE,
    CM_DIR_UNDEF,
    CM_DIR_INCLUDE,
    CM_DIR_INCLUDE_NEXT, // gnu
    CM_DIR_EMBED,        // C23
    CM_DIR_IF,
    CM_DIR_IFDEF,
    CM_DIR_IFNDEF,
    CM_DIR_ELIF,
    CM_DIR_ELIFDEF,      // C23
    CM_DIR_ELIFNDEF,     // C23
    CM_DIR_ELSE,
    CM_DIR_ENDIF,
    CM_DIR_LINE,
    CM_DIR_ERROR,
    CM_DIR_WARNING,      // C23 / gnu
    CM_DIR_PRAGMA,
    CM_DIR_IDENT,        // gnu, recognize+ignore
    CM_DIR_SCCS,         // gnu, recognize+ignore
    CM_DIR_ASSERT,       // gnu, recognize+warn (docs/13 §04-OQ4)
    CM_DIR_UNASSERT,     // gnu, recognize+warn (docs/13 §04-OQ4)
    CM_DIR_UNKNOWN,      // unrecognized: error (strict) / warn (gnu)
} cm_directive_kind;

// Classify a directive-name spelling (the identifier after `#`) into a kind.
// `len` 0 (a bare `#` then newline) yields CM_DIR_NONE (the null directive).
// Exposed for testing the dispatcher's recognition table.
[[nodiscard]] cm_directive_kind cm_directive_classify(const char *name,
                                                      size_t len);

// --- callbacks the host reader supplies -------------------------------------
// The dispatcher calls back into the top-level reader for the two effects it
// must not own: pulling in an included file and consuming a #pragma. Both are
// optional (null = the dispatcher resolves/diagnoses but does nothing further).
typedef struct {
    // An #include / #include_next resolved to `hdr`. The reader pushes the file
    // onto its source stack (restarting phases 1-4). `is_next` marks
    // #include_next. Returning non-OK aborts the directive with that status.
    cm_status (*on_include)(void *ctx, const cm_resolved_header *hdr,
                            bool is_next, cm_loc at);
    // A #pragma whose tokens are `toks[0..n)` (after the `pragma` keyword, before
    // the newline). The dispatcher has already handled the pragmas it owns
    // (once / push_macro / pop_macro); this fires for the rest (GCC/STDC/unknown).
    cm_status (*on_pragma)(void *ctx, const cm_pptok *toks, size_t n, cm_loc at);
    // Directory of the file containing `at` (the file issuing the directive), for
    // the quote-form #include "current directory" search (docs/04 §4.8). Returns
    // an empty view when unknown (file scope / built-in). Optional; null disables
    // the current-file-directory search step.
    cm_strview (*cur_dir)(void *ctx, cm_loc at);
    // Search-path slot the file containing `at` was resolved from, so that an
    // #include_next in that file resumes strictly AFTER it (docs/04 §4.8).
    // Returns SIZE_MAX when unknown (the primary input or a cur-dir hit), in
    // which case #include_next searches the whole list. Optional.
    size_t (*cur_found_slot)(void *ctx, cm_loc at);
    void *ctx;
} cm_directive_hooks;

// --- the dispatcher object --------------------------------------------------
typedef struct cm_directive_proc cm_directive_proc;

// Configuration: all borrowed for the processor's lifetime.
typedef struct {
    cm_arena            *arena;
    const cm_langopts   *lo;
    cm_interner         *in;
    cm_diag_engine      *dg;
    cm_macro_engine     *macros;   // the macro table/engine (cm_macro.h)
    cm_search_paths     *includes; // header search paths (cm_include.h); may be null
    cm_directive_hooks   hooks;    // host reader callbacks (fields may be null)
    uint32_t             max_cond_depth;  // 0 = a sane default (e.g. 256)
} cm_directive_cfg;

// Create a processor. Returns CM_ERR_INVALID_ARG on null required args
// (arena/lo/in/dg/macros).
[[nodiscard]] cm_status cm_directive_proc_create(cm_directive_proc **out,
                                                 const cm_directive_cfg *cfg);

// --- the conditional state (docs/04 §4.7) -----------------------------------
// Whether the region currently being read is "live" (its tokens reach output).
// False while inside a #if/#ifdef whose condition was false (and no matching
// #elif/#else has gone true yet), or while inside any branch nested in a dead
// region. The reader queries this to decide whether to forward non-directive
// pp-tokens downstream or drop them.
[[nodiscard]] bool cm_directive_is_live(const cm_directive_proc *dp);

// Current conditional nesting depth (0 at file scope). The reader uses this to
// diagnose an unterminated conditional at end of file.
[[nodiscard]] uint32_t cm_directive_cond_depth(const cm_directive_proc *dp);

// --- driving a directive line -----------------------------------------------
// Process ONE directive line. The caller has already pulled the leading `#` (or
// `%:`) pp-token and verified it was at_bol; it then collects the rest of the
// logical line's pp-tokens up to (and including) the terminating CM_PPTOK_NEWLINE
// (or EOF) and hands them here as `line[0..n)` WITHOUT the leading `#`. The
// trailing newline token may be included or omitted; the dispatcher tolerates
// both. `hash_loc` is the `#`'s location (for diagnostics).
//
// The dispatcher mutates its conditional stack and macro table, resolves
// includes / fires pragmas via the hooks, and emits diagnostics. It NEVER reads
// files or splices tokens itself. Returns CM_OK normally; CM_ERR_PARSE on a
// malformed directive it recovered from (still safe to continue); a hook's
// non-OK status is propagated. A directive seen while the region is dead is
// still parsed for the conditional-control directives (#if family) but its
// effects (#define, #include, ...) are suppressed.
[[nodiscard]] cm_status cm_directive_line(cm_directive_proc *dp,
                                          const cm_pptok *line, size_t n,
                                          cm_loc hash_loc);

// Convenience for the reader: lex a header-name operand. The reader toggles the
// lexer into header-name mode around #include's operand (cm_lex_set_header_mode);
// this is exposed so a test can mirror the reader. (No state; pure helper that
// strips <>/"" delimiters from a HEADERNAME spelling into a (bytes,len,angled).)
[[nodiscard]] bool cm_directive_split_header(const char *spelling, size_t len,
                                             const char **name_out,
                                             size_t *name_len_out,
                                             bool *angled_out);

#endif // CM_CPP_CM_DIRECTIVE_H
