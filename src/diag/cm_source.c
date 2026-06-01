// cm_source.c — thin standalone source manager (docs/03 §3.2).
//
// Implements the oracle interface over a flat set of in-memory buffers, with
// presumed == spelling and no macro/#include machinery. The frontend (docs/04)
// provides the full implementation; tools and tests use this one. Line/col are
// computed deterministically by scanning bytes — never via host locale routines
// (docs/02 determinism contract).
#include "cm_source.h"

// Locate which file a global raw loc falls in. Returns SIZE_MAX if out of range.
static size_t cm_simple_file_of(const cm_srcmgr *sm, uint32_t raw,
                                size_t *out_byte_off) {
    if (raw == 0 || sm->file_count == 0) return (size_t)-1;
    // Linear walk: file counts are tiny in the standalone path.
    for (size_t i = sm->file_count; i-- > 0;) {
        size_t base = sm->bases[i];
        if ((size_t)raw >= base) {
            size_t off = (size_t)raw - base;   // 0-based byte offset in file i
            if (off >= sm->files[i].size) {
                // Clamp to last byte so a one-past-end loc still resolves.
                off = sm->files[i].size ? sm->files[i].size - 1 : 0;
            }
            if (out_byte_off) *out_byte_off = off;
            return i;
        }
    }
    return (size_t)-1;
}

// Compute 1-based (line, col-in-bytes) for byte offset `off` in `data`.
static void cm_simple_line_col(const char *data, size_t size, size_t off,
                               uint32_t *out_line, uint32_t *out_col) {
    uint32_t line = 1;
    size_t   line_start = 0;
    if (off > size) off = size;
    for (size_t i = 0; i < off; ++i) {
        if (data[i] == '\n') {
            line += 1;
            line_start = i + 1;
        }
    }
    *out_line = line;
    *out_col  = (uint32_t)(off - line_start) + 1u;
}

[[nodiscard]] cm_pos cm_srcmgr_presumed(const cm_srcmgr *sm, cm_loc l) {
    cm_pos p = { .filename = "", .line = 0, .col = 0,
                 .byte_off = 0, .in_macro = false };
    size_t off = 0;
    size_t fi = cm_simple_file_of(sm, l.raw, &off);
    if (fi == (size_t)-1) return p;
    const cm_src_file *f = &sm->files[fi];
    cm_simple_line_col(f->data, f->size, off, &p.line, &p.col);
    p.filename = f->name;
    p.byte_off = (uint64_t)off;
    return p;
}

[[nodiscard]] cm_pos cm_srcmgr_spelling(const cm_srcmgr *sm, cm_loc l) {
    // Standalone srcmgr has no #line/macros: spelling == presumed.
    return cm_srcmgr_presumed(sm, l);
}

[[nodiscard]] cm_strview cm_srcmgr_line_text(const cm_srcmgr *sm, cm_loc l) {
    cm_strview sv = { .ptr = nullptr, .len = 0 };
    size_t off = 0;
    size_t fi = cm_simple_file_of(sm, l.raw, &off);
    if (fi == (size_t)-1) return sv;
    const cm_src_file *f = &sm->files[fi];
    if (f->size == 0) return sv;
    size_t start = off;
    while (start > 0 && f->data[start - 1] != '\n') start -= 1;
    size_t end = off;
    while (end < f->size && f->data[end] != '\n') end += 1;
    sv.ptr = f->data + start;
    sv.len = end - start;
    return sv;
}

[[nodiscard]] bool cm_srcmgr_macro_step(const cm_srcmgr *sm, cm_loc loc,
                                        cm_loc *out_spelling,
                                        cm_loc *out_expansion,
                                        cm_strview *out_macro_name) {
    if (out_spelling)   *out_spelling   = CM_LOC_NONE;
    if (out_expansion)  *out_expansion  = CM_LOC_NONE;
    if (out_macro_name) *out_macro_name = (cm_strview){ .ptr = nullptr, .len = 0 };
    // Delegate to a wired resolver (cmcpp's macro engine, docs/03 §6.3) if any;
    // otherwise this is the historical stub: no macro provenance.
    if (sm != nullptr && sm->macro_resolver != nullptr) {
        return sm->macro_resolver(sm->macro_resolver_ctx, loc,
                                  out_spelling, out_expansion, out_macro_name);
    }
    return false;
}

void cm_srcmgr_set_macro_resolver(cm_srcmgr *sm, void *ctx,
                                  cm_macro_resolver_fn fn) {
    if (sm == nullptr) return;
    sm->macro_resolver = fn;
    sm->macro_resolver_ctx = ctx;
}

[[nodiscard]] size_t cm_srcmgr_include_stack(const cm_srcmgr *sm, cm_loc l,
                                             cm_loc *out, size_t cap) {
    (void)sm; (void)l; (void)out; (void)cap;
    return 0;   // no #include provenance in the standalone srcmgr
}

[[nodiscard]] size_t cm_srcmgr_file_count(const cm_srcmgr *sm) {
    return sm->file_count;
}

[[nodiscard]] cm_strview cm_srcmgr_file_name(const cm_srcmgr *sm, size_t idx) {
    if (idx >= sm->file_count) return (cm_strview){ .ptr = nullptr, .len = 0 };
    const char *n = sm->files[idx].name;
    size_t len = 0;
    if (n) { while (n[len] != '\0') len += 1; }
    return (cm_strview){ .ptr = n, .len = len };
}

[[nodiscard]] cm_status cm_srcmgr_simple_init(cm_srcmgr *sm,
                                              const cm_src_file *files,
                                              size_t *bases, size_t count) {
    if (sm == nullptr || files == nullptr || bases == nullptr || count == 0) {
        return CM_ERR_INVALID_ARG;
    }
    size_t cursor = 1;   // raw == 0 reserved for CM_LOC_NONE
    for (size_t i = 0; i < count; ++i) {
        bases[i] = cursor;
        // +1 so a one-past-end (point at EOF) loc is still inside this file's
        // range and resolves to its last line.
        cursor += files[i].size + 1;
    }
    sm->files = files;
    sm->bases = bases;
    sm->file_count = count;
    sm->macro_resolver = nullptr;
    sm->macro_resolver_ctx = nullptr;
    return CM_OK;
}
