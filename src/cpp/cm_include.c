// cm_include.c — #include / #include_next / #embed resolution (docs/04 §4.5,
// §4.8, §4.9). See cm_include.h.
//
// Search order is fixed: the quote-form current-file directory (quote only),
// then the QUOTE class, then the ANGLE class, then the SYSTEM class — each class
// in insertion order. We flatten QUOTE+ANGLE+SYSTEM into one stable array of
// slots so #include_next can resume strictly after the slot a file was found
// at. Existence is probed with stat(2); we never glob or otherwise depend on
// directory iteration order (docs/02 §7).

// Feature-test macros before any system header (mirrors cm_io.c / build.c).
#if defined(__APPLE__)
#  define _DARWIN_C_SOURCE 1
#else
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include "cm_include.h"

#include <string.h>
#include <sys/stat.h>

#include "cm_vector.h"
#include "cm_io.h"

// ---------------------------------------------------------------------------
// Diagnostic ids (local to this TU; the docs/03 catalog assigns canonical
// numbers later). Stable within this TU's output.
// ---------------------------------------------------------------------------
enum {
    CM_DIAG_INC_NESTING = 4101,   // (reserved; depth cap enforced by caller)
};

// ---------------------------------------------------------------------------
// Search-paths object.
// ---------------------------------------------------------------------------
struct cm_search_paths {
    cm_arena    *arena;
    cm_interner *in;
    cm_vec       dirs;            // cm_incdir, in (QUOTE, ANGLE, SYSTEM) order
    // Class boundaries kept so insertion preserves class grouping without a
    // re-sort: we store one growable list per class and flatten on read.
    cm_vec       quote;          // cm_incdir
    cm_vec       angle;          // cm_incdir
    cm_vec       system;         // cm_incdir
    bool         flattened;      // `dirs` reflects the three class lists
};

[[nodiscard]] cm_status cm_search_paths_create(cm_search_paths **out,
                                               cm_arena *arena,
                                               cm_interner *in) {
    if (!out || !arena || !in) return CM_ERR_INVALID_ARG;
    cm_search_paths *sp = CM_ARENA_NEW(arena, cm_search_paths);
    sp->arena = arena;
    sp->in = in;
    cm_vec_init(&sp->dirs, sizeof(cm_incdir), arena);
    cm_vec_init(&sp->quote, sizeof(cm_incdir), arena);
    cm_vec_init(&sp->angle, sizeof(cm_incdir), arena);
    cm_vec_init(&sp->system, sizeof(cm_incdir), arena);
    sp->flattened = false;
    *out = sp;
    return CM_OK;
}

// Strip a single trailing '/' (but keep "/" itself) so path joins are uniform.
static size_t cm__trim_dir(const char *path, size_t len) {
    while (len > 1 && path[len - 1] == '/') len--;
    return len;
}

static cm_vec *cm__class_vec(cm_search_paths *sp, cm_incdir_class cls) {
    switch (cls) {
        case CM_INCDIR_QUOTE:  return &sp->quote;
        case CM_INCDIR_ANGLE:  return &sp->angle;
        case CM_INCDIR_SYSTEM: return &sp->system;
    }
    return &sp->angle;
}

void cm_search_paths_add(cm_search_paths *sp, cm_incdir_class cls,
                         const char *path, size_t len, bool is_system) {
    if (!sp || !path) return;
    len = cm__trim_dir(path, len);
    cm_strid id = cm_intern(sp->in, path, len);
    cm_vec *v = cm__class_vec(sp, cls);
    // Collapse a duplicate (path,class) to the first occurrence.
    CM_VEC_FOREACH(v, cm_incdir, it) {
        if (it->path == id) return;
    }
    cm_incdir d = {
        .path = id, .cls = cls,
        .is_system = is_system || (cls == CM_INCDIR_SYSTEM),
    };
    cm_vec_push_value(v, &d);
    sp->flattened = false;
}

// Rebuild the flattened `dirs` array in (QUOTE, ANGLE, SYSTEM) order. Idempotent.
static void cm__flatten(cm_search_paths *sp) {
    if (sp->flattened) return;
    cm_vec_clear(&sp->dirs);
    const cm_vec *classes[3] = { &sp->quote, &sp->angle, &sp->system };
    for (size_t c = 0; c < 3; c++) {
        const cm_vec *v = classes[c];
        for (size_t i = 0; i < v->len; i++) {
            cm_vec_push_value(&sp->dirs, cm_vec_at((cm_vec *)v, i));
        }
    }
    sp->flattened = true;
}

[[nodiscard]] size_t cm_search_paths_count(const cm_search_paths *sp) {
    if (!sp) return 0;
    cm__flatten((cm_search_paths *)sp);
    return sp->dirs.len;
}

[[nodiscard]] const cm_incdir *cm_search_paths_at(const cm_search_paths *sp,
                                                  size_t idx) {
    cm__flatten((cm_search_paths *)sp);
    return (const cm_incdir *)cm_vec_at((cm_vec *)&sp->dirs, idx);
}

// ---------------------------------------------------------------------------
// Path join + existence probe.
// ---------------------------------------------------------------------------

// Join `dir` (len) + '/' + `name` (len) into an arena C-string. An empty dir
// yields just the name (current-directory relative). A NUL inside the header
// name is impossible (the lexer never produces one) so this is byte-exact.
static const char *cm__join(cm_arena *arena, const char *dir, size_t dir_len,
                            const char *name, size_t name_len) {
    size_t total = name_len;
    bool sep = (dir_len > 0);
    if (sep) total += dir_len + 1;
    char *buf = CM_ARENA_NEW_N(arena, char, total + 1);
    size_t o = 0;
    if (sep) {
        memcpy(buf + o, dir, dir_len); o += dir_len;
        buf[o++] = '/';
    }
    memcpy(buf + o, name, name_len); o += name_len;
    buf[o] = '\0';
    return buf;
}

// True iff `path` names an existing regular file (or anything stat can see that
// is not a directory). Deterministic: a pure filesystem fact, no iteration.
static bool cm__file_exists(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return false;
    return !S_ISDIR(st.st_mode);
}

// ---------------------------------------------------------------------------
// Core resolver shared by resolve / exists / embed. Fills `out` (path interned,
// is_system, found_slot). `read_path_out` (optional) receives the joined C-path
// for a subsequent read. Returns CM_OK on hit, CM_ERR_IO on miss.
// ---------------------------------------------------------------------------
static cm_status cm__search(const cm_search_paths *sp,
                            const char *name, size_t name_len, bool angled,
                            const char *cur_dir, size_t cur_dir_len,
                            size_t next_after_slot,
                            cm_resolved_header *out,
                            const char **read_path_out) {
    cm__flatten((cm_search_paths *)sp);

    // Quote-form, plain #include (not _next): try the current file's directory
    // first (docs/04 §4.8). #include_next skips this step (next_after_slot set).
    if (!angled && next_after_slot == SIZE_MAX) {
        cur_dir_len = cm__trim_dir(cur_dir ? cur_dir : "", cur_dir_len);
        const char *p = cm__join(sp->arena, cur_dir ? cur_dir : "", cur_dir_len,
                                 name, name_len);
        if (cm__file_exists(p)) {
            if (out) {
                out->path = cm_intern_cstr(sp->in, p);
                out->is_system = false;
                out->found_slot = SIZE_MAX;
            }
            if (read_path_out) *read_path_out = p;
            return CM_OK;
        }
    }

    // Then the directory list. Quote-form searches all classes; angle-form skips
    // the QUOTE class (docs/04 §4.8). #include_next resumes after next_after_slot.
    size_t start = (next_after_slot == SIZE_MAX) ? 0 : next_after_slot + 1;
    for (size_t i = start; i < sp->dirs.len; i++) {
        const cm_incdir *d = (const cm_incdir *)cm_vec_at((cm_vec *)&sp->dirs, i);
        if (angled && d->cls == CM_INCDIR_QUOTE) continue;
        size_t dlen;
        const char *dir = cm_intern_str(sp->in, d->path, &dlen);
        const char *p = cm__join(sp->arena, dir, dlen, name, name_len);
        if (cm__file_exists(p)) {
            if (out) {
                out->path = cm_intern_cstr(sp->in, p);
                out->is_system = d->is_system;
                out->found_slot = i;
            }
            if (read_path_out) *read_path_out = p;
            return CM_OK;
        }
    }
    return CM_ERR_IO;
}

[[nodiscard]] cm_status cm_include_resolve(const cm_search_paths *sp,
                                           const char *name, size_t name_len,
                                           bool angled,
                                           const char *cur_dir, size_t cur_dir_len,
                                           size_t next_after_slot,
                                           cm_resolved_header *out) {
    if (!sp || !name || !out) return CM_ERR_INVALID_ARG;
    return cm__search(sp, name, name_len, angled, cur_dir, cur_dir_len,
                      next_after_slot, out, nullptr);
}

[[nodiscard]] bool cm_include_exists(const cm_search_paths *sp,
                                     const char *name, size_t name_len,
                                     bool angled,
                                     const char *cur_dir, size_t cur_dir_len,
                                     size_t next_after_slot) {
    if (!sp || !name) return false;
    cm_resolved_header r;
    return cm__search(sp, name, name_len, angled, cur_dir, cur_dir_len,
                      next_after_slot, &r, nullptr) == CM_OK;
}

// ---------------------------------------------------------------------------
// #embed (docs/04 §4.9).
// ---------------------------------------------------------------------------

// Effective element count after applying limit().
static size_t cm__embed_count(size_t file_len, const cm_embed_params *params) {
    size_t n = file_len;
    if (params && params->has_limit && params->limit < (uint64_t)n) {
        n = (size_t)params->limit;
    }
    return n;
}

[[nodiscard]] cm_embed_status cm_embed_classify(const cm_search_paths *sp,
                                                cm_arena *arena,
                                                const char *name, size_t name_len,
                                                bool angled,
                                                const char *cur_dir,
                                                size_t cur_dir_len,
                                                const cm_embed_params *params) {
    if (!sp || !arena || !name) return CM_EMBED_NOT_FOUND;
    const char *path = nullptr;
    cm_resolved_header r;
    if (cm__search(sp, name, name_len, angled, cur_dir, cur_dir_len,
                   SIZE_MAX, &r, &path) != CM_OK) {
        return CM_EMBED_NOT_FOUND;
    }
    cm_span bytes;
    if (cm_read_file(arena, path, &bytes) != CM_OK) return CM_EMBED_NOT_FOUND;
    size_t n = cm__embed_count(bytes.len, params);
    return (n == 0) ? CM_EMBED_EMPTY : CM_EMBED_FOUND;
}

// Build one integer-constant pp-number token for byte value `v`.
static cm_pptok cm__int_tok(cm_interner *in, uint8_t v, cm_loc loc,
                            bool at_bol, bool leading_space) {
    char buf[4];                       // 0..255 fits in 3 digits
    size_t n = 0;
    if (v >= 100) buf[n++] = (char)('0' + (v / 100));
    if (v >= 10)  buf[n++] = (char)('0' + ((v / 10) % 10));
    buf[n++] = (char)('0' + (v % 10));
    return (cm_pptok){
        .kind = CM_PPTOK_NUMBER,
        .punct = CM_PUNCT_NONE,
        .at_bol = at_bol,
        .has_leading_space = leading_space,
        .from_digraph = false,
        .had_ucn = false,
        .range = { .begin = loc, .end = loc },
        .spelling = cm_intern(in, buf, n),
    };
}

// A synthesized comma punctuator token at `loc`.
static cm_pptok cm__comma_tok(cm_interner *in, cm_loc loc) {
    return (cm_pptok){
        .kind = CM_PPTOK_PUNCT,
        .punct = CM_PUNCT_COMMA,
        .at_bol = false,
        .has_leading_space = false,
        .from_digraph = false,
        .had_ucn = false,
        .range = { .begin = loc, .end = loc },
        .spelling = cm_intern(in, ",", 1),
    };
}

[[nodiscard]] cm_status cm_embed_expand(const cm_search_paths *sp,
                                        cm_arena *arena, cm_interner *in,
                                        const char *name, size_t name_len,
                                        bool angled,
                                        const char *cur_dir, size_t cur_dir_len,
                                        const cm_embed_params *params,
                                        cm_loc directive_loc, bool bol,
                                        const cm_pptok **out_toks,
                                        size_t *out_count) {
    if (!sp || !arena || !in || !name || !out_toks || !out_count) {
        return CM_ERR_INVALID_ARG;
    }
    const char *path = nullptr;
    cm_resolved_header r;
    if (cm__search(sp, name, name_len, angled, cur_dir, cur_dir_len,
                   SIZE_MAX, &r, &path) != CM_OK) {
        return CM_ERR_IO;
    }
    cm_span bytes;
    CM_TRY(cm_read_file(arena, path, &bytes));
    size_t n = cm__embed_count(bytes.len, params);

    // Collect into a vector then snapshot to an arena array (deterministic;
    // order is byte order, never iteration order).
    cm_vec toks;
    cm_vec_init(&toks, sizeof(cm_pptok), arena);

    bool first = true;   // the first emitted token carries `bol`
    if (n == 0) {
        // Empty (after limit): emit if_empty(...) tokens (or nothing).
        if (params && params->has_if_empty) {
            for (size_t i = 0; i < params->if_empty_len; i++) {
                cm_pptok t = params->if_empty[i];
                t.at_bol = first && bol;
                if (first) t.has_leading_space = false;
                first = false;
                cm_vec_push_value(&toks, &t);
            }
        }
    } else {
        if (params && params->has_prefix) {
            for (size_t i = 0; i < params->prefix_len; i++) {
                cm_pptok t = params->prefix[i];
                t.at_bol = first && bol;
                if (first) t.has_leading_space = false;
                first = false;
                cm_vec_push_value(&toks, &t);
            }
        }
        for (size_t i = 0; i < n; i++) {
            if (i > 0) {
                cm_pptok comma = cm__comma_tok(in, directive_loc);
                cm_vec_push_value(&toks, &comma);
            }
            cm_pptok num = cm__int_tok(in, bytes.data[i], directive_loc,
                                       first && bol, !first && (i == 0));
            first = false;
            cm_vec_push_value(&toks, &num);
        }
        if (params && params->has_suffix) {
            for (size_t i = 0; i < params->suffix_len; i++) {
                cm_pptok t = params->suffix[i];
                t.at_bol = false;
                t.has_leading_space = (i == 0);
                cm_vec_push_value(&toks, &t);
            }
        }
    }

    // Snapshot to an arena array so the result outlives the vector.
    cm_pptok *arr = CM_ARENA_NEW_N(arena, cm_pptok, toks.len == 0 ? 1 : toks.len);
    for (size_t i = 0; i < toks.len; i++) {
        arr[i] = CM_VEC_AT(&toks, cm_pptok, i);
    }
    *out_toks = arr;
    *out_count = toks.len;
    (void)CM_DIAG_INC_NESTING;
    return CM_OK;
}
