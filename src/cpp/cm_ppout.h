// cm_ppout.h — the preprocessor output buffer + faithful -E reconstruction
// (docs/04 §4.11: "cmcpp's main loops on cm_pp_next, reconstructing text,
// preserving has_leading_space/at_bol, emitting #line markers like gcc -E").
//
// Two responsibilities:
//
//   1. Accumulate the output pp-token stream (the result of phases 1-6). A
//      consumer (cmcc's phase-7a, or a token-dump mode) reads the tokens back in
//      order. Storage is arena-owned and growth is geometric (cm_vector), so the
//      buffer is deterministic by construction (insertion order == read order).
//
//   2. Reconstruct faithful `-E` text. Tokens are emitted with their original
//      spelling (cm_strid), honoring the two whitespace flags:
//        * `at_bol`            -> begin a new output line;
//        * `has_leading_space` -> a single space before the token.
//      A space is also inserted where omitting it would merge two tokens into a
//      different token on re-lex (e.g. `+` `+` -> `++`); this "paste avoidance"
//      keeps the emitted text re-lexable to the same stream.
//
//      Line position is tracked against the source manager's PRESUMED location
//      (post-#line) so that on a line/file discontinuity (an #include push/pop, a
//      #line directive, or skipped blank lines) we emit a GNU-style line marker
//        # LINENO "FILE" FLAGS
//      exactly like `gcc -E`: flag 1 = start of a new file (push), 2 = returning
//      to a file (pop), 3 = system header, 4 = extern "C" (never set for C).
//
// All text goes through cm_textout/cm_bytesink (docs/02 §4.2) — never host
// printf — so the bytes are host-independent (docs/13 §00-OQ4).
#ifndef CM_CPP_CM_PPOUT_H
#define CM_CPP_CM_PPOUT_H

#include <stddef.h>
#include <stdint.h>

#include "cm_status.h"
#include "cm_arena.h"
#include "cm_interner.h"
#include "cm_bytesink.h"
#include "cm_source.h"
#include "cm_pptok.h"

// --- the token buffer -------------------------------------------------------
// Opaque; arena-owned. Tokens are appended in stream order and read back by
// index. The buffer does not copy spellings — it stores cm_pptok values, whose
// `spelling` ids already point into the (long-lived) interner.
typedef struct cm_ppout cm_ppout;

// Create an empty output buffer. `in` resolves spellings during -E rendering;
// borrowed for the buffer's lifetime. Returns CM_ERR_INVALID_ARG on null args.
[[nodiscard]] cm_status cm_ppout_create(cm_ppout **out, cm_arena *arena,
                                        cm_interner *in);

// Append one pp-token to the stream (NEWLINE and EOF tokens may be appended; the
// renderer treats them per the flags below). Aborts on OOM (arena path).
void cm_ppout_push(cm_ppout *po, cm_pptok t);

// Append a contiguous slice of pp-tokens (e.g. a macro expansion or #embed list).
void cm_ppout_push_n(cm_ppout *po, const cm_pptok *toks, size_t n);

// Stream access (read-back in append order).
[[nodiscard]] size_t          cm_ppout_count(const cm_ppout *po);
[[nodiscard]] const cm_pptok *cm_ppout_at(const cm_ppout *po, size_t idx);

// --- -E text reconstruction -------------------------------------------------
// Rendering options (docs/04 §4.11). `line_markers` toggles GNU `# LINE "FILE"`
// markers; off yields a flat token re-spelling (useful for `-fdirectives-only`
// or quick dumps). `sm` may be null when `line_markers` is false.
typedef struct {
    bool line_markers;     // emit `# N "file" flags` like gcc -E (needs `sm`)
    bool use_presumed;     // track position via presumed (post-#line) loc, else spelling
} cm_ppout_render_cfg;

// Default render config: line markers on, presumed positions.
[[nodiscard]] static inline cm_ppout_render_cfg cm_ppout_render_default(void) {
    return (cm_ppout_render_cfg){ .line_markers = true, .use_presumed = true };
}

// Render the accumulated stream as `-E` text into `out`. `sm` resolves token
// locations to presumed file/line for the line-marker logic (may be null only
// when cfg.line_markers is false). Deterministic and locale-free. Returns
// CM_ERR_INVALID_ARG when line_markers is set but `sm` is null.
[[nodiscard]] cm_status cm_ppout_render(const cm_ppout *po, const cm_srcmgr *sm,
                                        cm_ppout_render_cfg cfg, cm_bytes *out);

// --- paste-avoidance oracle (exposed for tests) -----------------------------
// True iff emitting `b` immediately after `a` with no separating space would
// re-lex as a different token boundary than intended (so the renderer must
// insert a space). Pure function of the two tokens' kinds/spellings.
[[nodiscard]] bool cm_ppout_needs_space(cm_pptok a, cm_pptok b,
                                        cm_interner *in);

#endif // CM_CPP_CM_PPOUT_H
