// cm_objemit.c — integrated object emitter, CMIR side (docs/07 §5; M6 -c path).
//
// Runs per-function isel + regalloc and drives the shared MC encoder
// (cm_mc_encode.h), accumulating machine bytes, symbols, and relocations into a
// NEUTRAL cm_emit_unit (no cm_object types — see cm_objemit.h for the seam). The
// object side (cm_objemit_build.c) turns the unit into a cm_obj.
#include "cm_objemit.h"

#include <string.h>

#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_mir.h"
#include "cm_codegen.h"      // cm_x86_isel_func
#include "cm_arm64.h"        // cm_arm64_isel_func
#include "cm_regalloc.h"
#include "cm_mc_encode.h"
#include "cm_target.h"

// ---- growable arrays (arena, deterministic) --------------------------------
typedef struct {
    uint8_t  *code; size_t code_len; size_t code_cap;     // .text bytes
    cm_emit_symbol *syms; size_t nsym; size_t symcap;
    cm_emit_reloc  *relocs; size_t nreloc; size_t relcap;
    cm_arena *arena;
} emit_ctx;

static void code_append(emit_ctx *c, const void *p, size_t n) {
    if (c->code_len + n > c->code_cap) {
        size_t nc = c->code_cap ? c->code_cap * 2 : 256;
        while (nc < c->code_len + n) nc *= 2;
        uint8_t *nb = cm_arena_alloc(c->arena, nc, 16);
        if (c->code_len) memcpy(nb, c->code, c->code_len);
        c->code = nb; c->code_cap = nc;
    }
    memcpy(c->code + c->code_len, p, n);
    c->code_len += n;
}

static uint32_t sym_find(emit_ctx *c, const char *name) {
    for (size_t i = 0; i < c->nsym; i++)
        if (c->syms[i].name && strcmp(c->syms[i].name, name) == 0) return (uint32_t)i;
    return CM_EMIT_UNDEF_SECTION;
}

static uint32_t sym_add(emit_ctx *c, const cm_emit_symbol *s) {
    if (c->nsym == c->symcap) {
        size_t nc = c->symcap ? c->symcap * 2 : 16;
        cm_emit_symbol *ns = cm_arena_alloc(c->arena, nc * sizeof *ns, alignof(cm_emit_symbol));
        if (c->nsym) memcpy(ns, c->syms, c->nsym * sizeof *ns);
        c->syms = ns; c->symcap = nc;
    }
    c->syms[c->nsym] = *s;
    return (uint32_t)c->nsym++;
}

// ---- encoder hooks ----------------------------------------------------------
static uint32_t resolve_sym(void *vctx, const char *name) {
    emit_ctx *c = vctx;
    uint32_t idx = sym_find(c, name);
    if (idx != CM_EMIT_UNDEF_SECTION) return idx;
    cm_emit_symbol s; memset(&s, 0, sizeof s);
    s.name = cm_arena_strdup(c->arena, name);
    s.section = CM_EMIT_UNDEF_SECTION;
    s.bind = CM_EMIT_BIND_GLOBAL;
    s.is_defined = false;
    return sym_add(c, &s);
}
static uint32_t resolve_block(void *vctx, const cm_mir_func *f, uint32_t bi) {
    (void)vctx; (void)f; (void)bi; return CM_EMIT_UNDEF_SECTION;
}
static void sink_bytes(void *self, const void *p, size_t n) { code_append(self, p, n); }
static void sink_reloc(void *self, uint64_t off, uint32_t sym, cm_reloc_kind k, int64_t a) {
    emit_ctx *c = self;
    if (c->nreloc == c->relcap) {
        size_t nc = c->relcap ? c->relcap * 2 : 16;
        cm_emit_reloc *nr = cm_arena_alloc(c->arena, nc * sizeof *nr, alignof(cm_emit_reloc));
        if (c->nreloc) memcpy(nr, c->relocs, c->nreloc * sizeof *nr);
        c->relocs = nr; c->relcap = nc;
    }
    c->relocs[c->nreloc++] = (cm_emit_reloc){ .section = 0 /* .text */, .offset = off,
                                              .sym = sym, .kind = k, .addend = a };
}

static cm_emit_bind bind_of(cm_linkage l) {
    if (l == CM_LINK_INTERNAL || l == CM_LINK_PRIVATE) return CM_EMIT_BIND_LOCAL;
    if (l == CM_LINK_WEAK) return CM_EMIT_BIND_WEAK;
    return CM_EMIT_BIND_GLOBAL;
}
static cm_emit_vis vis_of(cm_visibility v) {
    if (v == CM_VIS_HIDDEN) return CM_EMIT_VIS_HIDDEN;
    if (v == CM_VIS_PROTECTED) return CM_EMIT_VIS_PROTECTED;
    return CM_EMIT_VIS_DEFAULT;
}

cm_status cm_emit_lower_module(cm_arena *arena, const cm_target_desc *t,
                               const cm_module *m, cm_emit_unit *out,
                               cm_diag_engine *diag) {
    if (!arena || !t || !m || !out) return CM_ERR_INVALID_ARG;

    cm_arch arch = t->arch;

    emit_ctx ctx; memset(&ctx, 0, sizeof ctx);
    ctx.arena = arena;

    cm_mc_sink sink = { .self = &ctx, .emit_bytes = sink_bytes, .emit_reloc = sink_reloc };

    for (const cm_func *fn = m->funcs; fn; fn = fn->next) {
        if (!fn->is_definition) continue;

        uint64_t start = ctx.code_len;

        // Define (or promote) the function symbol at the current .text offset.
        uint32_t idx = sym_find(&ctx, fn->name);
        cm_emit_symbol fs; memset(&fs, 0, sizeof fs);
        fs.name = cm_arena_strdup(arena, fn->name);
        fs.section = 0;   // .text
        fs.value = start;
        fs.bind = bind_of(fn->linkage);
        fs.vis = vis_of(fn->visibility);
        fs.is_func = true;
        fs.is_defined = true;
        if (idx != CM_EMIT_UNDEF_SECTION) ctx.syms[idx] = fs; else (void)sym_add(&ctx, &fs);

        cm_mir_func *mf = (arch == CM_ARCH_AARCH64)
                              ? cm_arm64_isel_func(arena, t, (cm_func *)fn, diag)
                              : cm_x86_isel_func(arena, t, fn, diag);
        if (!mf) return CM_ERR_INTERNAL;
        if (arch != CM_ARCH_AARCH64) CM_TRY(cm_regalloc_run(mf, diag));

        cm_mc_encode_env env = { .ctx = &ctx, .resolve_block = resolve_block,
                                 .resolve_sym = resolve_sym, .sec_base = start };
        cm_status es = (arch == CM_ARCH_AARCH64)
                           ? cm_arm64_encode_func(mf, &sink, &env)
                           : cm_x86_encode_func(mf, &sink, &env);
        if (es != CM_OK) return es;

        for (size_t i = 0; i < ctx.nsym; i++)
            if (ctx.syms[i].name && strcmp(ctx.syms[i].name, fn->name) == 0) {
                ctx.syms[i].size = ctx.code_len - start; break;
            }
    }

    // Assemble the single .text section into the unit.
    cm_emit_section *secs = cm_arena_alloc(arena, sizeof *secs, alignof(cm_emit_section));
    secs[0] = (cm_emit_section){ .name = cm_arena_strdup(arena, ".text"),
                                 .data = ctx.code_len ? ctx.code
                                       : (const uint8_t *)cm_arena_alloc(arena, 1, 1),
                                 .size = ctx.code_len, .align = 16, .is_code = true };

    out->arch = (uint8_t)arch;
    out->secs = secs; out->nsec = 1;
    out->syms = ctx.syms; out->nsym = ctx.nsym;
    out->relocs = ctx.relocs; out->nreloc = ctx.nreloc;
    out->arena = arena;
    return CM_OK;
}
