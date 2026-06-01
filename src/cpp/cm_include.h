// cm_include.h — #include / #include_next / #embed search + resolution
// (docs/04 §4.5, §4.8, §4.9; docs/13 §03-OQ2).
//
// This is the search-path model and the byte-level resolver that the directive
// layer (the #-dispatcher) drives. It owns three jobs:
//
//   1. A DETERMINISTIC search-path model (docs/04 §4.8): quote dirs (-iquote),
//      angle/user dirs (-I), and system dirs (-isystem + builtin/sysroot). The
//      order is fixed by insertion and never by filesystem iteration; we never
//      glob (docs/02 §7 determinism contract).
//
//   2. Header-name resolution: turn a `"q"` / `<h>` header name into a concrete
//      file (read into an arena via cm_read_file) for #include, or merely test
//      existence for __has_include / __has_include_next. #include_next resumes
//      the search *after* the directory the current file was found in (GNU,
//      docs/04 §4.8). The caller pushes the resolved file onto its own source
//      stack; this module returns the bytes + a stable file index + the search
//      slot it was found at (so #include_next can resume).
//
//   3. #embed (C23, docs/04 §4.9): resolve a resource with the SAME search rules
//      as #include, read its bytes, apply limit()/prefix()/suffix()/if_empty(),
//      and emit a comma-separated list of integer-constant pp-tokens (each value
//      0..UCHAR_MAX). The byte snapshot for --emit-repro is the driver's concern
//      (docs/13 §03-OQ2); here we only resolve + read + emit tokens.
//
// Diagnostics flow through the M0 diag engine (docs/03). All storage is
// arena-owned. No global mutable state.
#ifndef CM_CPP_CM_INCLUDE_H
#define CM_CPP_CM_INCLUDE_H

#include <stddef.h>
#include <stdint.h>

#include "cm_status.h"
#include "cm_arena.h"
#include "cm_interner.h"
#include "cm_diag_engine.h"
#include "cm_loc.h"
#include "cm_pptok.h"

// --- search-path model ------------------------------------------------------
// A search list is an ordered set of directories in three classes (docs/04
// §4.8). The classes are searched in a fixed order; within a class, directories
// are searched in insertion order. Quote-form (`"q"`) searches the current
// file's directory first, then the quote class, then the angle+system classes;
// angle-form (`<h>`) searches only angle+system. This mirrors gcc/clang.
typedef enum : uint8_t {
    CM_INCDIR_QUOTE  = 0,  // -iquote : quote-form only, searched first
    CM_INCDIR_ANGLE  = 1,  // -I      : user dirs, both forms
    CM_INCDIR_SYSTEM = 2,  // -isystem + builtin/sysroot : system headers
} cm_incdir_class;

// One directory in the search path. `path` is interned (stable, deduped). The
// `is_system` bit governs system-header diagnostic suppression downstream.
typedef struct {
    cm_strid path;          // interned directory path (no trailing '/')
    cm_incdir_class cls;    // which class this dir belongs to
    bool     is_system;     // treat headers found here as system headers
} cm_incdir;

// The search paths object. Opaque; arena-owned. Built once from the command
// line (-I/-iquote/-isystem/-nostdinc/--sysroot) and frozen for the TU.
typedef struct cm_search_paths cm_search_paths;

// Create an empty search-paths object. `nostdinc` suppresses the builtin system
// directory defaults (the caller adds them explicitly otherwise). Borrows arena
// and interner for its lifetime.
[[nodiscard]] cm_status cm_search_paths_create(cm_search_paths **out,
                                               cm_arena *arena,
                                               cm_interner *in);

// Append a directory to a class (insertion order is the search order within the
// class). `path`/`len` are copied (interned). Duplicate (path,class) pairs are
// collapsed to the first occurrence so the search stays deterministic and a
// repeated -I does not change behavior. `is_system` overrides the class default
// (CM_INCDIR_SYSTEM dirs are system; others are not unless forced).
void cm_search_paths_add(cm_search_paths *sp, cm_incdir_class cls,
                         const char *path, size_t len, bool is_system);

// Number of directories and read-only access (stable order: QUOTE then ANGLE
// then SYSTEM, each in insertion order). Used by -v / dump-search-dirs.
[[nodiscard]] size_t            cm_search_paths_count(const cm_search_paths *sp);
[[nodiscard]] const cm_incdir  *cm_search_paths_at(const cm_search_paths *sp,
                                                   size_t idx);

// --- resolution -------------------------------------------------------------
// The result of resolving a header/resource name to a concrete file.
typedef struct {
    cm_strid path;          // interned absolute-or-relative resolved path
    bool     is_system;     // found in a system dir (or via a system current-dir)
    size_t   found_slot;    // index in the flattened search order where it was
                            // found; SIZE_MAX when found via the current-file
                            // directory (quote form). #include_next resumes at
                            // found_slot+1.
} cm_resolved_header;

// Resolve a header name for #include (docs/04 §4.8).
//   `name`/`name_len`  : the header-name BYTES (without the <> or "" delimiters)
//   `angled`           : true for <h>, false for "q"
//   `cur_dir`/`len`    : directory of the file containing the directive (for the
//                        quote-form "current directory" search); may be len 0.
//   `next_after_slot`  : for #include_next, resume searching strictly after this
//                        flattened slot (pass SIZE_MAX for a plain #include,
//                        which starts from the beginning / current dir).
// On success sets *out and returns CM_OK. Returns CM_ERR_IO when no candidate
// exists on the path (the caller emits the "file not found" diagnostic with the
// header name and the searched directories). Performs NO I/O beyond existence
// probing; it does not read the file (the caller reads via cm_read_file using
// out->path so the file enters the dependency set under its own provenance).
[[nodiscard]] cm_status cm_include_resolve(const cm_search_paths *sp,
                                           const char *name, size_t name_len,
                                           bool angled,
                                           const char *cur_dir, size_t cur_dir_len,
                                           size_t next_after_slot,
                                           cm_resolved_header *out);

// __has_include / __has_include_next (docs/04 §4.7): the SAME search with no
// side effects; returns true iff a candidate exists. `next_after_slot` is
// SIZE_MAX for __has_include and the current file's found_slot for the _next
// form.
[[nodiscard]] bool cm_include_exists(const cm_search_paths *sp,
                                     const char *name, size_t name_len,
                                     bool angled,
                                     const char *cur_dir, size_t cur_dir_len,
                                     size_t next_after_slot);

// --- #embed (C23, docs/04 §4.9) ---------------------------------------------
// The C23 embed parameters. `has_*` distinguishes "absent" from a value/empty
// token list. prefix/suffix/if_empty hold borrowed pp-token slices (the
// directive layer parsed them from the embed parameter list); they are emitted
// verbatim around / in place of the data.
typedef struct {
    bool            has_limit;
    uint64_t        limit;             // at most `limit` elements

    bool            has_prefix;
    const cm_pptok *prefix;            // emitted iff resource non-empty
    size_t          prefix_len;

    bool            has_suffix;
    const cm_pptok *suffix;            // emitted iff resource non-empty
    size_t          suffix_len;

    bool            has_if_empty;
    const cm_pptok *if_empty;          // emitted iff resource empty (after limit)
    size_t          if_empty_len;
} cm_embed_params;

// __has_embed tri-state (docs/04 §4.9 / C23). Values match the C23 constants:
// not found = 0, found-but-empty = 1, found-and-nonempty = 2.
typedef enum : uint8_t {
    CM_EMBED_NOT_FOUND = 0,
    CM_EMBED_EMPTY     = 1,
    CM_EMBED_FOUND     = 2,
} cm_embed_status;

// __has_embed(...): resolve + (cheaply) read to classify. `params` may be null
// (then limit is ignored). Honors limit() for the empty/non-empty distinction
// (limit(0) yields CM_EMBED_EMPTY when the file exists, per C23).
[[nodiscard]] cm_embed_status cm_embed_classify(const cm_search_paths *sp,
                                                cm_arena *arena,
                                                const char *name, size_t name_len,
                                                bool angled,
                                                const char *cur_dir,
                                                size_t cur_dir_len,
                                                const cm_embed_params *params);

// #embed: resolve, read bytes, apply parameters, and emit the pp-token list into
// an arena-owned array (docs/04 §4.9).
//
// The emitted sequence is, deterministically:
//   * if the (post-limit) data is empty: the `if_empty` tokens (or nothing);
//   * else: `prefix` tokens, then for each byte value V the integer pp-number
//     token for V, comma-separated, then `suffix` tokens.
// Each integer token is a CM_PPTOK_NUMBER whose spelling is the decimal value;
// the FIRST emitted token carries at_bol from `bol`, every later token has
// has_leading_space=false so the -E reconstruction is compact and stable. All
// emitted tokens' ranges point at `directive_loc` (synthesized provenance).
//
// On success sets *out_toks/*out_count and returns CM_OK. Returns CM_ERR_IO when
// the resource is not found (caller diagnoses) and CM_ERR_INVALID_ARG on null
// required args.
[[nodiscard]] cm_status cm_embed_expand(const cm_search_paths *sp,
                                        cm_arena *arena, cm_interner *in,
                                        const char *name, size_t name_len,
                                        bool angled,
                                        const char *cur_dir, size_t cur_dir_len,
                                        const cm_embed_params *params,
                                        cm_loc directive_loc, bool bol,
                                        const cm_pptok **out_toks,
                                        size_t *out_count);

#endif // CM_CPP_CM_INCLUDE_H
