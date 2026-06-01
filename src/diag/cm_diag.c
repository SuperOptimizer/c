// cm_diag.c — diagnostic record helpers + the record builder (docs/03 §4).
//
// The builder accumulates into fixed-capacity stack buffers, then copies them
// into arena-owned arrays at finish(). No allocation happens mid-build, so the
// memory layout is a pure function of the call sequence (docs/02 determinism).
#include "cm_diag.h"

#include "cm_arena.h"   // Pillar A: cm_arena_alloc / cm_arena_memdup

[[nodiscard]] const char *cm_severity_word(cm_severity s) {
    switch (s) {
        case CM_SEV_IGNORED: return "ignored";
        case CM_SEV_NOTE:    return "note";
        case CM_SEV_REMARK:  return "remark";
        case CM_SEV_WARNING: return "warning";
        case CM_SEV_ERROR:   return "error";
        case CM_SEV_FATAL:   return "fatal error";
        case CM_SEV_ICE:     return "error";   // rendered with the ICE banner
    }
    return "error";
}

[[nodiscard]] cm_diag_builder cm_diag_builder_init(cm_arena *arena,
                                                   cm_severity sev,
                                                   uint32_t diag_id,
                                                   uint32_t group_id,
                                                   cm_loc primary,
                                                   cm_strview message) {
    cm_diag_builder b = {0};
    b.arena  = arena;
    b.active = (sev != CM_SEV_IGNORED);   // disabled diags build nothing
    b.diag.severity = sev;
    b.diag.diag_id  = diag_id;
    b.diag.group_id = group_id;
    b.diag.primary  = primary;
    b.diag.message  = message;
    return b;
}

void cm_diag_arg_tok(cm_diag_builder *b, cm_strview spelling) {
    if (!b->active) return;
    if (b->arg_n >= CM_DIAG_MAX_ARGS) { b->overflowed = true; return; }
    b->arg_buf[b->arg_n++] = (cm_diag_arg){
        .kind = CM_ARG_TOKEN, .v = { .text = spelling }, .loc = CM_LOC_NONE };
}

void cm_diag_arg_type(cm_diag_builder *b, cm_strview text) {
    if (!b->active) return;
    if (b->arg_n >= CM_DIAG_MAX_ARGS) { b->overflowed = true; return; }
    b->arg_buf[b->arg_n++] = (cm_diag_arg){
        .kind = CM_ARG_TYPE, .v = { .text = text }, .loc = CM_LOC_NONE };
}

void cm_diag_arg_str(cm_diag_builder *b, cm_strview text) {
    if (!b->active) return;
    if (b->arg_n >= CM_DIAG_MAX_ARGS) { b->overflowed = true; return; }
    b->arg_buf[b->arg_n++] = (cm_diag_arg){
        .kind = CM_ARG_STR, .v = { .text = text }, .loc = CM_LOC_NONE };
}

void cm_diag_arg_int(cm_diag_builder *b, int64_t value) {
    if (!b->active) return;
    if (b->arg_n >= CM_DIAG_MAX_ARGS) { b->overflowed = true; return; }
    b->arg_buf[b->arg_n++] = (cm_diag_arg){
        .kind = CM_ARG_INT, .v = { .i = value }, .loc = CM_LOC_NONE };
}

void cm_diag_arg_uint(cm_diag_builder *b, uint64_t value) {
    if (!b->active) return;
    if (b->arg_n >= CM_DIAG_MAX_ARGS) { b->overflowed = true; return; }
    b->arg_buf[b->arg_n++] = (cm_diag_arg){
        .kind = CM_ARG_UINT, .v = { .u = value }, .loc = CM_LOC_NONE };
}

static void cm_push_span(cm_diag_builder *b, cm_range r, cm_strview label,
                         bool primary) {
    if (!b->active) return;
    if (b->span_n >= CM_DIAG_MAX_SPANS) { b->overflowed = true; return; }
    if (primary && b->span_n != 0) {
        // Primary must be spans[0]; ignore a misordered primary request.
        b->overflowed = true;
        return;
    }
    b->span_buf[b->span_n++] = (cm_diag_span){ .range = r, .label = label };
}

void cm_diag_span_primary(cm_diag_builder *b, cm_range r, cm_strview label) {
    cm_push_span(b, r, label, /*primary=*/true);
}

void cm_diag_span_secondary(cm_diag_builder *b, cm_range r, cm_strview label) {
    cm_push_span(b, r, label, /*primary=*/false);
}

void cm_diag_fixit_insert(cm_diag_builder *b, cm_loc at, cm_strview text) {
    if (!b->active) return;
    if (b->fixit_n >= CM_DIAG_MAX_FIXITS) { b->overflowed = true; return; }
    b->fixit_buf[b->fixit_n++] = (cm_fixit){
        .remove = cm_range_point(at), .insert = text };
}

void cm_diag_fixit_replace(cm_diag_builder *b, cm_range r, cm_strview text) {
    if (!b->active) return;
    if (b->fixit_n >= CM_DIAG_MAX_FIXITS) { b->overflowed = true; return; }
    b->fixit_buf[b->fixit_n++] = (cm_fixit){ .remove = r, .insert = text };
}

void cm_diag_note(cm_diag_builder *b, cm_loc loc, uint32_t diag_id,
                  cm_strview message) {
    if (!b->active) return;
    if (b->note_n >= CM_DIAG_MAX_NOTES) { b->overflowed = true; return; }
    cm_diag note = {0};
    note.severity = CM_SEV_NOTE;
    note.diag_id  = diag_id;
    note.primary  = loc;
    note.message  = message;
    b->note_buf[b->note_n++] = note;
}

// Copy `n` elements of `elem_size` from `src` into a fresh arena array.
// Returns nullptr for an empty array (callers treat null+count==0 as "none").
static void *cm_arena_dup_array(cm_arena *a, const void *src, size_t n,
                                size_t elem_size, size_t align) {
    if (n == 0) return nullptr;
    void *dst = cm_arena_alloc(a, n * elem_size, align);
    const unsigned char *s = (const unsigned char *)src;
    unsigned char *d = (unsigned char *)dst;
    for (size_t i = 0; i < n * elem_size; ++i) d[i] = s[i];
    return dst;
}

[[nodiscard]] cm_status cm_diag_builder_finish(cm_diag_builder *b,
                                               cm_diag *out) {
    if (out == nullptr) return CM_ERR_INVALID_ARG;
    if (!b->active) {
        // Disabled (IGNORED) diagnostic: hand back the empty record verbatim.
        *out = b->diag;
        return CM_OK;
    }
    if (b->arena == nullptr) return CM_ERR_INVALID_ARG;

    b->diag.args = cm_arena_dup_array(b->arena, b->arg_buf, b->arg_n,
                                      sizeof(cm_diag_arg), alignof(cm_diag_arg));
    b->diag.arg_count = b->arg_n;

    b->diag.spans = cm_arena_dup_array(b->arena, b->span_buf, b->span_n,
                                       sizeof(cm_diag_span), alignof(cm_diag_span));
    b->diag.span_count = b->span_n;

    b->diag.fixits = cm_arena_dup_array(b->arena, b->fixit_buf, b->fixit_n,
                                        sizeof(cm_fixit), alignof(cm_fixit));
    b->diag.fixit_count = b->fixit_n;

    b->diag.notes = cm_arena_dup_array(b->arena, b->note_buf, b->note_n,
                                       sizeof(cm_diag), alignof(cm_diag));
    b->diag.note_count = b->note_n;

    *out = b->diag;
    b->active = false;
    return b->overflowed ? CM_ERR_LIMIT : CM_OK;
}
