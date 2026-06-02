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

// ---- global data layout helpers --------------------------------------------
static uint64_t g_type_size(const cm_target_desc *t, const cm_type *ty) {
    switch (ty->kind) {
        case CM_TY_VOID:  return 0;
        case CM_TY_INT:   return (ty->u.i.bits + 7u) / 8u;
        case CM_TY_PTR:   return t->dm.size_ptr;
        case CM_TY_FUNC:  return t->dm.size_ptr;
        case CM_TY_FLOAT:
            switch (ty->u.f.fp) {
                case CM_FP_F16: case CM_FP_BF16: return 2;
                case CM_FP_F32: return 4; case CM_FP_F64: return 8;
                case CM_FP_F80: case CM_FP_F128: return 16;
            }
            return 0;
        case CM_TY_ARRAY:  return ty->u.arr.n * g_type_size(t, ty->u.arr.elt);
        case CM_TY_VECTOR: return ty->u.vec.n * g_type_size(t, ty->u.vec.elt);
        case CM_TY_STRUCT: {
            uint64_t sz = 0;
            for (uint32_t i = 0; i < ty->u.st.nfields; i++)
                sz += g_type_size(t, ty->u.st.fields[i]);
            return sz;
        }
    }
    return 0;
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

    // ---- file-scope globals -> .data (initialized) / .bss (zero) ------------
    // Section indices are fixed: 0=.text, 1=.data, 2=.bss. .text relocs already
    // recorded against section 0; data relocs (pointer initializers) target 1.
    uint8_t  *data = nullptr; size_t data_len = 0, data_cap = 0;
    uint64_t  bss_len = 0;
    uint32_t  data_align = 1, bss_align = 1;

    for (const cm_global *g = m->globals; g; g = g->next) {
        if (g->is_declaration) continue;        // pure extern: undef symbol only
        uint64_t sz = g_type_size(t, g->type);
        if (sz == 0) sz = 1;
        uint32_t al = g->align ? g->align : 1u;

        bool has_init = g->init != nullptr || g->init_bytes != nullptr;
        cm_emit_symbol ys; memset(&ys, 0, sizeof ys);
        ys.name = cm_arena_strdup(arena, g->name);
        ys.size = sz;
        ys.bind = bind_of(g->linkage);
        ys.vis  = vis_of(g->visibility);
        ys.is_func = false;
        ys.is_defined = true;

        if (has_init) {
            // .data: align, record offset, append `sz` initializer bytes.
            while (data_len % al != 0) {
                if (data_len == data_cap) {
                    size_t nc = data_cap ? data_cap * 2 : 64;
                    uint8_t *nb = cm_arena_alloc(arena, nc, 16);
                    if (data_len) memcpy(nb, data, data_len);
                    data = nb; data_cap = nc;
                }
                data[data_len++] = 0;
            }
            if (al > data_align) data_align = al;
            ys.section = 1; ys.value = data_len;

            // Raw byte blob (string-literal data / serialized aggregate): copy
            // verbatim, then append.
            if (g->init_bytes) {
                uint64_t g_start = data_len;   // .data offset of this global
                for (uint64_t bi = 0; bi < sz; bi++) {
                    if (data_len == data_cap) {
                        size_t nc = data_cap ? data_cap * 2 : 64;
                        uint8_t *nb = cm_arena_alloc(arena, nc, 16);
                        if (data_len) memcpy(nb, data, data_len);
                        data = nb; data_cap = nc;
                    }
                    data[data_len++] = bi < g->init_len ? g->init_bytes[bi] : 0;
                }
                // Data relocations (pointer-to-string members of an aggregate):
                // patch the pointer slot with the target global's address.
                for (uint32_t ri = 0; ri < g->n_init_relocs; ri++) {
                    const cm_global_reloc *gr = &g->init_relocs[ri];
                    uint32_t tsym = sym_find(&ctx, gr->target_name);
                    if (tsym == CM_EMIT_UNDEF_SECTION) {
                        cm_emit_symbol ts; memset(&ts, 0, sizeof ts);
                        ts.name = cm_arena_strdup(arena, gr->target_name);
                        ts.section = CM_EMIT_UNDEF_SECTION;
                        ts.bind = CM_EMIT_BIND_LOCAL;
                        ts.is_defined = false;
                        tsym = sym_add(&ctx, &ts);
                    }
                    if (ctx.nreloc == ctx.relcap) {
                        size_t nc = ctx.relcap ? ctx.relcap * 2 : 8;
                        cm_emit_reloc *nr = cm_arena_alloc(arena, nc * sizeof *nr,
                                                           alignof(cm_emit_reloc));
                        if (ctx.nreloc) memcpy(nr, ctx.relocs, ctx.nreloc * sizeof *nr);
                        ctx.relocs = nr; ctx.relcap = nc;
                    }
                    ctx.relocs[ctx.nreloc++] = (cm_emit_reloc){
                        .section = 1, .offset = g_start + gr->offset,
                        .sym = tsym, .kind = CM_REL_ABS64, .addend = gr->addend };
                }
                uint32_t ex2 = sym_find(&ctx, g->name);
                if (ex2 != CM_EMIT_UNDEF_SECTION) ctx.syms[ex2] = ys;
                else (void)sym_add(&ctx, &ys);
                continue;
            }

            // Lay out the constant bytes (little-endian; LP64 both targets).
            uint8_t buf[16]; memset(buf, 0, sizeof buf);
            const cm_value *iv = g->init;
            if (iv->kind == CM_VAL_CONST_INT) {
                size_t n = sz < sizeof buf ? (size_t)sz : sizeof buf;
                for (size_t bi = 0; bi < n; bi++) {
                    uint64_t limb = iv->u.cint.limbs[bi / 8];
                    buf[bi] = (uint8_t)(limb >> ((bi % 8) * 8));
                }
            } else if (iv->kind == CM_VAL_CONST_FP) {
                if (sz == 4) {
                    float f = (float)0.0; double d;
                    uint64_t b = iv->u.cfp.bits64; memcpy(&d, &b, 8); f = (float)d;
                    uint32_t fb; memcpy(&fb, &f, 4);
                    for (int bi = 0; bi < 4; bi++) buf[bi] = (uint8_t)(fb >> (bi * 8));
                } else {
                    uint64_t b = iv->u.cfp.bits64;
                    for (int bi = 0; bi < 8 && (uint64_t)bi < sz; bi++)
                        buf[bi] = (uint8_t)(b >> (bi * 8));
                }
            } else if (iv->kind == CM_VAL_CONST_NULL) {
                /* zero bytes already */
            }
            // Append sz bytes (buffered constants cover <=16; larger -> zero pad).
            for (uint64_t bi = 0; bi < sz; bi++) {
                if (data_len == data_cap) {
                    size_t nc = data_cap ? data_cap * 2 : 64;
                    uint8_t *nb = cm_arena_alloc(arena, nc, 16);
                    if (data_len) memcpy(nb, data, data_len);
                    data = nb; data_cap = nc;
                }
                data[data_len++] = bi < sizeof buf ? buf[bi] : 0;
            }
        } else {
            // .bss: align, record offset, reserve `sz` zero bytes.
            while (bss_len % al != 0) bss_len++;
            if (al > bss_align) bss_align = al;
            ys.section = 2; ys.value = bss_len;
            bss_len += sz;
        }

        uint32_t ex = sym_find(&ctx, g->name);
        if (ex != CM_EMIT_UNDEF_SECTION) ctx.syms[ex] = ys; else (void)sym_add(&ctx, &ys);
    }

    // Assemble sections (.text always present; .data/.bss only if nonempty so the
    // common all-function object stays single-section and byte-identical).
    bool have_data = data_len != 0, have_bss = bss_len != 0;
    size_t nsec = 1 + (have_data ? 1u : 0u) + (have_bss ? 1u : 0u);
    cm_emit_section *secs = cm_arena_alloc(arena, nsec * sizeof *secs,
                                           alignof(cm_emit_section));
    secs[0] = (cm_emit_section){ .name = cm_arena_strdup(arena, ".text"),
                                 .data = ctx.code_len ? ctx.code
                                       : (const uint8_t *)cm_arena_alloc(arena, 1, 1),
                                 .size = ctx.code_len, .align = 16, .is_code = true };
    size_t si = 1;
    if (have_data) {
        secs[si++] = (cm_emit_section){ .name = cm_arena_strdup(arena, ".data"),
                                        .data = data, .size = data_len,
                                        .align = data_align, .is_writable = true };
    }
    if (have_bss) {
        secs[si++] = (cm_emit_section){ .name = cm_arena_strdup(arena, ".bss"),
                                        .data = nullptr, .size = bss_len,
                                        .align = bss_align, .is_nobits = true,
                                        .is_writable = true };
    }
    // If .bss exists but .data does not, the global symbols recorded section==2
    // must map to the actual emitted index. Re-map: when no .data, .bss is at 1.
    if (have_bss && !have_data) {
        for (size_t i = 0; i < ctx.nsym; i++)
            if (ctx.syms[i].is_defined && ctx.syms[i].section == 2)
                ctx.syms[i].section = 1;
    }

    out->arch = (uint8_t)arch;
    out->secs = secs; out->nsec = nsec;
    out->syms = ctx.syms; out->nsym = ctx.nsym;
    out->relocs = ctx.relocs; out->nreloc = ctx.nreloc;
    out->arena = arena;
    return CM_OK;
}
