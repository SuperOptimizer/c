// cm_source.h — the source-manager API contract the diag engine depends on.
//
// Owned (as a contract) by docs/03-diagnostics.md §3.2. The *full* storage and
// the #line/include/macro machinery live with the frontend (docs/04); this header
// fixes the oracle interface the diagnostic engine calls to turn a cm_loc into a
// cm_pos and to fetch raw line text for caret rendering.
//
// To keep the engine usable standalone (cmas/cmld, unit tests), this header also
// exposes a *thin* concrete source manager (cm_srcmgr_simple_*) over a flat set
// of in-memory buffers. It has no #line/macro support; it exists so non-frontend
// tools — and tests — can drive the engine with real line/col data.
#ifndef CM_DIAG_CM_SOURCE_H
#define CM_DIAG_CM_SOURCE_H

#include <stddef.h>

#include "cm_status.h"
#include "cm_loc.h"

// Opaque source manager. The frontend defines the real storage (docs/04); the
// engine only ever sees this handle.
typedef struct cm_srcmgr cm_srcmgr;

// --- presumed (post-#line) location: what diagnostics print by default ---
[[nodiscard]] cm_pos cm_srcmgr_presumed(const cm_srcmgr *sm, cm_loc l);

// --- spelling location: where the bytes physically live (pre-#line, pre-macro) ---
[[nodiscard]] cm_pos cm_srcmgr_spelling(const cm_srcmgr *sm, cm_loc l);

// --- raw line text for caret rendering (the physical line of the spelling) ---
// Returns a non-owning view; valid for srcmgr lifetime. NUL-free, no newline.
[[nodiscard]] cm_strview cm_srcmgr_line_text(const cm_srcmgr *sm, cm_loc l);

// --- macro-expansion provenance (walk one level outward) --------------------
// Returns false when `loc` is a normal (non-macro) location => top of stack.
[[nodiscard]] bool cm_srcmgr_macro_step(const cm_srcmgr *sm, cm_loc loc,
                                        cm_loc *out_spelling,
                                        cm_loc *out_expansion,
                                        cm_strview *out_macro_name);

// --- include provenance: walk the #include stack for a given loc ------------
// Fills caller buffer with the chain of include-site locs, innermost first.
// Returns the count (may exceed cap; truncated to cap).
[[nodiscard]] size_t cm_srcmgr_include_stack(const cm_srcmgr *sm, cm_loc l,
                                             cm_loc *out, size_t cap);

// --- file enumeration (stable order) for JSON / replay manifests ------------
[[nodiscard]] size_t     cm_srcmgr_file_count(const cm_srcmgr *sm);
[[nodiscard]] cm_strview cm_srcmgr_file_name(const cm_srcmgr *sm, size_t idx);

// ---------------------------------------------------------------------------
// Thin standalone implementation (no #line / no macros). Sufficient for cmas,
// cmld, and unit tests. Backed by caller-provided storage so it pulls in no
// allocator (Pillar A's arena is not required here).
//
// A simple srcmgr indexes one or more files laid out contiguously in a single
// loc space: file 0 occupies raw locs [1, len0], file 1 [len0+1, ...], etc.
// (raw == 0 stays CM_LOC_NONE.) A cm_loc.raw is therefore a global 1-based byte
// offset across the concatenated files; presumed == spelling here.
// ---------------------------------------------------------------------------
typedef struct {
    const char *name;   // file name as the user would write it (non-owning)
    const char *data;   // file bytes (non-owning); need not be NUL-terminated
    size_t      size;   // number of bytes in `data`
} cm_src_file;

// A macro-provenance resolver: one outward expansion step for `loc`. Wired by a
// frontend that has a macro engine (e.g. cmcpp delegates this to
// cm_macro_provenance, docs/03 §6.3); the standalone tools (cmas/cmld) never set
// one, so cm_srcmgr_macro_step keeps returning false (top of stack) for them.
// Returns false when `loc` is an ordinary (non-macro) location.
typedef bool (*cm_macro_resolver_fn)(void *ctx, cm_loc loc,
                                     cm_loc *out_spelling, cm_loc *out_expansion,
                                     cm_strview *out_macro_name);

// A simple srcmgr is just an array of files plus their cumulative loc bases.
// `bases[i]` is the first raw loc of file i (>= 1); bases has file_count slots.
struct cm_srcmgr {
    const cm_src_file *files;
    size_t            *bases;   // file_count entries; caller-owned scratch
    size_t             file_count;
    // Optional macro-provenance resolver (default null => no macro stacks).
    cm_macro_resolver_fn macro_resolver;
    void                *macro_resolver_ctx;
};

// Install a macro-provenance resolver on `sm`. Additive (docs/03 §6.3): the
// default (unset) behavior is the historical stub that reports no provenance, so
// non-frontend tools are unaffected. Pass fn==nullptr to clear.
void cm_srcmgr_set_macro_resolver(cm_srcmgr *sm, void *ctx,
                                  cm_macro_resolver_fn fn);

// Initialize `sm` over `files[0..count)`, filling `bases` (count entries). The
// `files` and `bases` arrays are borrowed for the srcmgr's lifetime. Returns
// CM_ERR_INVALID_ARG on a null/empty configuration.
[[nodiscard]] cm_status cm_srcmgr_simple_init(cm_srcmgr *sm,
                                              const cm_src_file *files,
                                              size_t *bases, size_t count);

#endif // CM_DIAG_CM_SOURCE_H
