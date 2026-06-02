// cm_mc.c — the OBJECT streamer: drives the shared MC vtable to build a cm_obj
// (docs/07 §5.1, docs/08 §8.2). Records bytes, fixups (as arch-neutral reloc
// requests), labels (local symbols), and directives into the model. The per-
// target instruction *encoding* (emit_inst) is owned by codegen's encode tables
// (cm_x86_emit / cm_arm64_emit); this streamer provides the plumbing and the
// single point where those bytes + fixups land on a cm_obj section.
#include "cm_mc.h"

#include <string.h>

#include "cm_arena.h"
#include "cm_bytesink.h"

struct cm_mc_obj_streamer {
    cm_obj   *obj;
    cm_arena *arena;
    uint32_t  cur;          // current section index (CM_NO_INDEX if none)
    cm_bytes  buf;          // bytes accumulating for the current section
    bool      have_section;
    cm_status status;       // sticky first error
};

static void flush_section(cm_mc_obj_streamer *s) {
    if (!s->have_section || s->cur >= s->obj->nsec) return;
    cm_section *sec = &s->obj->secs[s->cur];
    if (s->buf.len) {
        sec->data = cm_arena_memdup(s->arena, s->buf.data, s->buf.len, 1);
        sec->size = s->buf.len;
    }
}

// ---- vtable implementations -------------------------------------------------

static void v_switch_section(void *self, uint32_t sect) {
    cm_mc_obj_streamer *s = self;
    flush_section(s);
    s->cur = sect;
    s->have_section = (sect < s->obj->nsec);
    cm_bytes_init(&s->buf, s->arena);
    if (s->have_section && s->obj->secs[sect].data && s->obj->secs[sect].size)
        cm_bytes_write(&s->buf, s->obj->secs[sect].data, s->obj->secs[sect].size);
}

static void v_emit_label(void *self, uint32_t sym) {
    cm_mc_obj_streamer *s = self;
    if (sym >= s->obj->nsym || !s->have_section) return;
    cm_symbol *y = &s->obj->syms[sym];
    y->section = s->cur;
    y->value = s->buf.len;               // offset within section so far
    y->is_defined = true;
}

static void v_emit_bytes(void *self, const void *p, size_t n) {
    cm_mc_obj_streamer *s = self;
    cm_bytes_write(&s->buf, p, n);
}

static void v_emit_inst(void *self, const cm_mc_inst *i) {
    // The byte encoding is owned by codegen's per-target encode tables. When the
    // codegen encoder is wired in (M6 phase 2), it calls v_emit_bytes/v_emit_reloc
    // through this same streamer. Until then, an unencoded instruction is a hard
    // error rather than a silent drop (verify-at-boundary).
    cm_mc_obj_streamer *s = self;
    (void)i;
    if (s->status == CM_OK) s->status = CM_ERR_UNSUPPORTED;
}

static void v_emit_reloc(void *self, uint32_t off, uint32_t sym,
                         cm_reloc_kind kind, int64_t addend) {
    cm_mc_obj_streamer *s = self;
    if (!s->have_section) return;
    cm_section *sec = &s->obj->secs[s->cur];
    cm_reloc *nr = cm_arena_alloc(s->arena, (sec->nreloc + 1) * sizeof *nr, 16);
    if (sec->nreloc) memcpy(nr, sec->relocs, sec->nreloc * sizeof *nr);
    nr[sec->nreloc].offset = off;
    nr[sec->nreloc].sym = sym;
    nr[sec->nreloc].kind = kind;
    nr[sec->nreloc].addend = addend;
    sec->relocs = nr;
    sec->nreloc++;
}

static void v_emit_cfi(void *self, const cm_cfi_op *op) {
    (void)self; (void)op;   // .eh_frame framing lands with the codegen CFI wiring
}

static void v_emit_align(void *self, uint32_t align, uint8_t fill) {
    cm_mc_obj_streamer *s = self;
    cm_bytes_align(&s->buf, align ? align : 1, fill);
    if (s->have_section && align > s->obj->secs[s->cur].align)
        s->obj->secs[s->cur].align = align;
}

static void v_emit_zero(void *self, uint64_t n) {
    cm_mc_obj_streamer *s = self;
    cm_bytes_zero(&s->buf, (size_t)n);
}

static void v_emit_sym_attr(void *self, uint32_t sym, cm_bind bind,
                            cm_sym_type type, cm_vis vis) {
    cm_mc_obj_streamer *s = self;
    if (sym >= s->obj->nsym) return;
    s->obj->syms[sym].bind = bind;
    s->obj->syms[sym].type = type;
    s->obj->syms[sym].vis = vis;
}

static const cm_mc_streamer_vtbl OBJ_VTBL = {
    .emit_label = v_emit_label,
    .switch_section = v_switch_section,
    .emit_inst = v_emit_inst,
    .emit_bytes = v_emit_bytes,
    .emit_reloc = v_emit_reloc,
    .emit_cfi = v_emit_cfi,
    .emit_align = v_emit_align,
    .emit_zero = v_emit_zero,
    .emit_sym_attr = v_emit_sym_attr,
};

cm_mc_obj_streamer *cm_mc_obj_streamer_create(cm_obj *obj, cm_arena *arena) {
    cm_mc_obj_streamer *s = CM_ARENA_NEW(arena, cm_mc_obj_streamer);
    memset(s, 0, sizeof *s);
    s->obj = obj;
    s->arena = arena;
    s->cur = CM_NO_INDEX;
    s->have_section = false;
    s->status = CM_OK;
    cm_bytes_init(&s->buf, arena);
    return s;
}

cm_mc_streamer cm_mc_obj_streamer_iface(cm_mc_obj_streamer *s) {
    return (cm_mc_streamer){ .vt = &OBJ_VTBL, .self = s };
}

cm_status cm_mc_obj_streamer_finish(cm_mc_obj_streamer *s) {
    flush_section(s);
    return s->status;
}

uint64_t cm_mc_obj_streamer_cur_offset(const cm_mc_obj_streamer *s) {
    return s ? (uint64_t)s->buf.len : 0;
}

cm_status cm_mc_obj_streamer_status(const cm_mc_obj_streamer *s) {
    return s ? s->status : CM_ERR_INVALID_ARG;
}
