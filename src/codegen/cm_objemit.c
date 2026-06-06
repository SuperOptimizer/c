// cm_objemit.c — integrated object emitter, CMIR side (docs/07 §5; M6 -c path).
//
// Runs per-function isel + regalloc and drives the shared MC encoder
// (cm_mc_encode.h), accumulating machine bytes, symbols, and relocations into a
// NEUTRAL cm_emit_unit (no cm_object types — see cm_objemit.h for the seam). The
// object side (cm_objemit_build.c) turns the unit into a cm_obj.
#include "cm_objemit.h"

#include <stdlib.h>
#include <string.h>

#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_mir.h"
#include "cm_codegen.h"      // cm_x86_isel_func
#include "cm_arm64.h"        // cm_arm64_isel_func
#include "cm_regalloc.h"
#include "cm_mc_encode.h"
#include "cm_target.h"
#include "cm_dwarf.h"
#include "cm_ehframe.h"

// A named output section requested via __attribute__((section("name"))) (slice
// 3b). Code/data bytes accumulate into `buf`; nobits sections (all-zero data in
// a custom section) only track `size`. `final_index` is assigned at assembly
// time (after .text/.data/.bss) and used to remap symbol/reloc section fields.
typedef struct {
    const char *name;
    uint8_t    *buf; size_t len, cap;   // emitted bytes (null for nobits)
    bool        is_code;
    bool        is_nobits;
    uint32_t    align;
    uint32_t    final_index;            // filled during assembly
} named_sec;

// ---- growable arrays (arena, deterministic) --------------------------------
typedef struct {
    uint8_t  *code; size_t code_len; size_t code_cap;     // .text bytes
    cm_emit_symbol *syms; size_t nsym; size_t symcap;
    cm_emit_reloc  *relocs; size_t nreloc; size_t relcap;
    cm_arena *arena;
    // slice 3b — custom named sections (lazily created; empty in the common case
    // so the default single-/three-section object stays byte-identical).
    named_sec *nsecs; size_t n_nsec, nsec_cap;
    // -g line-row collection (only used when debug info is requested).
    bool          dbg;
    cm_dwarf_row *rows;  size_t nrow;  size_t rowcap;
    cm_loc        last_loc;        // dedup consecutive identical locs
} emit_ctx;

static void dbg_row(void *vctx, uint64_t text_off, cm_loc loc) {
    emit_ctx *c = vctx;
    if (cm_loc_eq(loc, c->last_loc)) return;   // collapse runs of one line
    if (c->nrow == c->rowcap) {
        size_t nc = c->rowcap ? c->rowcap * 2 : 64;
        cm_dwarf_row *nr = cm_arena_alloc(c->arena, nc * sizeof *nr, alignof(cm_dwarf_row));
        if (c->nrow) memcpy(nr, c->rows, c->nrow * sizeof *nr);
        c->rows = nr; c->rowcap = nc;
    }
    c->rows[c->nrow++] = (cm_dwarf_row){ .text_off = text_off, .loc = loc, .is_stmt = true };
    c->last_loc = loc;
}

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

// Find or create a custom named section (slice 3b). `is_code` selects code vs
// data semantics for ELF flags; the first request fixes it.
static named_sec *nsec_get(emit_ctx *c, const char *name, bool is_code) {
    for (size_t i = 0; i < c->n_nsec; i++)
        if (strcmp(c->nsecs[i].name, name) == 0) return &c->nsecs[i];
    if (c->n_nsec == c->nsec_cap) {
        size_t nc = c->nsec_cap ? c->nsec_cap * 2 : 4;
        named_sec *ns = cm_arena_alloc(c->arena, nc * sizeof *ns, alignof(named_sec));
        if (c->n_nsec) memcpy(ns, c->nsecs, c->n_nsec * sizeof *ns);
        c->nsecs = ns; c->nsec_cap = nc;
    }
    c->nsecs[c->n_nsec] = (named_sec){ .name = cm_arena_strdup(c->arena, name),
                                       .is_code = is_code, .align = is_code ? 16u : 1u };
    return &c->nsecs[c->n_nsec++];
}

static void nsec_append(emit_ctx *c, named_sec *s, const void *p, size_t n) {
    if (s->len + n > s->cap) {
        size_t nc = s->cap ? s->cap * 2 : 64;
        while (nc < s->len + n) nc *= 2;
        uint8_t *nb = cm_arena_alloc(c->arena, nc, 16);
        if (s->len) memcpy(nb, s->buf, s->len);
        s->buf = nb; s->cap = nc;
    }
    memcpy(s->buf + s->len, p, n);
    s->len += n;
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

// ---- DWARF producer sink (M8e) ---------------------------------------------
// Bridges cm_dwarf.c to the emit_ctx: appends finished debug sections to the
// growable section array, records relocations against ctx.relocs, and creates
// STT_SECTION symbols on demand for .text and .debug_line reloc targets.
typedef struct {
    emit_ctx        *ec;
    cm_emit_section *secs;   // growable section array (starts as the fixed one)
    size_t           nsec;
    size_t           base_nsec;
    // Cache of section index -> section symbol index (UINT32_MAX = none yet).
    uint32_t         secsym[64];
    bool             secsym_init;
} dwarf_emit_ctx;

static void dwarf_relocrec(emit_ctx *c, uint32_t section, uint64_t off,
                           uint32_t sym, cm_reloc_kind k, int64_t a) {
    if (c->nreloc == c->relcap) {
        size_t nc = c->relcap ? c->relcap * 2 : 16;
        cm_emit_reloc *nr = cm_arena_alloc(c->arena, nc * sizeof *nr, alignof(cm_emit_reloc));
        if (c->nreloc) memcpy(nr, c->relocs, c->nreloc * sizeof *nr);
        c->relocs = nr; c->relcap = nc;
    }
    c->relocs[c->nreloc++] = (cm_emit_reloc){ .section = section, .offset = off,
                                              .sym = sym, .kind = k, .addend = a };
}

static uint32_t dwarf_secsym(dwarf_emit_ctx *d, uint32_t section_index) {
    if (!d->secsym_init) {
        for (size_t i = 0; i < 64; i++) d->secsym[i] = CM_EMIT_UNDEF_SECTION;
        d->secsym_init = true;
    }
    if (section_index < 64 && d->secsym[section_index] != CM_EMIT_UNDEF_SECTION)
        return d->secsym[section_index];
    cm_emit_symbol s; memset(&s, 0, sizeof s);
    s.name = d->secs[section_index].name;   // section symbol shares the section name
    s.section = section_index;
    s.value = 0;
    s.bind = CM_EMIT_BIND_LOCAL;
    s.is_section = true;
    s.is_defined = true;
    uint32_t idx = sym_add(d->ec, &s);
    if (section_index < 64) d->secsym[section_index] = idx;
    return idx;
}

static uint32_t dwarf_sym_for_text(void *ctx) {
    return dwarf_secsym((dwarf_emit_ctx *)ctx, 0 /* .text */);
}
static uint32_t dwarf_sym_for_section(void *ctx, uint32_t section_index) {
    return dwarf_secsym((dwarf_emit_ctx *)ctx, section_index);
}
static uint32_t dwarf_add_section(void *ctx, const cm_emit_section *s) {
    dwarf_emit_ctx *d = ctx;
    cm_emit_section *ns = cm_arena_alloc(d->ec->arena, (d->nsec + 1) * sizeof *ns,
                                         alignof(cm_emit_section));
    memcpy(ns, d->secs, d->nsec * sizeof *ns);
    ns[d->nsec] = *s;
    ns[d->nsec].name = cm_arena_strdup(d->ec->arena, s->name);
    d->secs = ns;
    return (uint32_t)d->nsec++;
}
static void dwarf_add_reloc(void *ctx, uint32_t section, uint64_t offset,
                            uint32_t sym, cm_reloc_kind kind, int64_t addend) {
    dwarf_emit_ctx *d = ctx;
    dwarf_relocrec(d->ec, section, offset, sym, kind, addend);
}

cm_status cm_emit_lower_module(cm_arena *arena, const cm_target_desc *t,
                               const cm_module *m, cm_emit_unit *out,
                               cm_diag_engine *diag, const cm_debug_opts *dbg) {
    if (!arena || !t || !m || !out) return CM_ERR_INVALID_ARG;

    cm_arch arch = t->arch;
    bool want_dbg = dbg && dbg->enabled && dbg->srcmgr;

    emit_ctx ctx; memset(&ctx, 0, sizeof ctx);
    ctx.arena = arena;
    ctx.dbg = want_dbg;

    cm_mc_sink sink = { .self = &ctx, .emit_bytes = sink_bytes, .emit_reloc = sink_reloc };

    // -g: function ranges for subprogram DIEs (collected during the loop).
    cm_dwarf_func *dfuncs = nullptr; size_t ndfunc = 0, dfcap = 0;

    // .eh_frame: per-function frame descriptors (always collected; CFI is a
    // deterministic function of the prologue, emitted for all ELF objects).
    cm_eh_func *ehfuncs = nullptr; size_t nehfunc = 0, ehcap = 0;

    for (const cm_func *fn = m->funcs; fn; fn = fn->next) {
        if (!fn->is_definition) continue;

        uint64_t start = ctx.code_len;
        ctx.last_loc = CM_LOC_NONE;
        size_t row_before = ctx.nrow;
        size_t reloc_before = ctx.nreloc;   // slice 3b: for custom-section retarget

        // Define (or promote) the function symbol at the current .text offset.
        uint32_t idx = sym_find(&ctx, fn->name);
        cm_emit_symbol fs; memset(&fs, 0, sizeof fs);
        fs.name = cm_arena_strdup(arena, fn->name);
        fs.section = 0;   // .text (retargeted below if fn->section)
        fs.value = start;
        fs.bind = bind_of(fn->linkage);
        fs.vis = vis_of(fn->visibility);
        fs.is_func = true;
        fs.is_defined = true;
        fs.keep = fn->used;
        if (idx != CM_EMIT_UNDEF_SECTION) ctx.syms[idx] = fs; else (void)sym_add(&ctx, &fs);

        cm_mir_func *mf = (arch == CM_ARCH_AARCH64)
                              ? cm_arm64_isel_func(arena, t, (cm_func *)fn, diag)
                              : cm_x86_isel_func(arena, t, fn, diag);
        if (!mf) return CM_ERR_INTERNAL;
        if (arch != CM_ARCH_AARCH64) CM_TRY(cm_regalloc_run(mf, diag));
        // Late target-level peephole: drop post-regalloc no-ops (self-moves).
        // Sound on both ISAs; only fires on physreg<-same-physreg copies.
        (void)cm_peephole_run(mf);
        // Local list scheduler (x86-64). DEFAULT OFF (CM_SCHED env); a no-op
        // unless explicitly enabled, so it cannot perturb the default codegen.
        (void)cm_sched_run(mf);

        cm_mc_encode_env env = { .ctx = &ctx, .resolve_block = resolve_block,
                                 .resolve_sym = resolve_sym, .sec_base = start,
                                 .line_row = want_dbg ? dbg_row : nullptr,
                                 .line_ctx = &ctx };
        cm_status es = (arch == CM_ARCH_AARCH64)
                           ? cm_arm64_encode_func(mf, &sink, &env)
                           : cm_x86_encode_func(mf, &sink, &env);
        if (es != CM_OK) return es;

        for (size_t i = 0; i < ctx.nsym; i++)
            if (ctx.syms[i].name && strcmp(ctx.syms[i].name, fn->name) == 0) {
                ctx.syms[i].size = ctx.code_len - start; break;
            }

        // slice 3b — __attribute__((section("name"))) on a function: relocate the
        // freshly-encoded bytes out of .text into the named (code) section, fix
        // the function symbol + this function's relocs to reference it, and rewind
        // .text. Custom-section functions are kept out of DWARF .text ranges.
        bool moved_to_nsec = false;
        if (fn->section) {
            named_sec *ns = nsec_get(&ctx, fn->section, /*is_code=*/true);
            uint64_t nstart = ns->len;
            nsec_append(&ctx, ns, ctx.code + start, (size_t)(ctx.code_len - start));
            // Mark with a sentinel section index so it is remapped at assembly.
            uint32_t marker = CM_NSEC_MARK_BASE + (uint32_t)(ns - ctx.nsecs);
            for (size_t i = 0; i < ctx.nsym; i++)
                if (ctx.syms[i].name && strcmp(ctx.syms[i].name, fn->name) == 0) {
                    ctx.syms[i].section = marker; ctx.syms[i].value = nstart; break;
                }
            for (size_t i = reloc_before; i < ctx.nreloc; i++) {
                ctx.relocs[i].section = marker;
                ctx.relocs[i].offset  = ctx.relocs[i].offset - start + nstart;
            }
            ctx.code_len = start;   // rewind .text
            moved_to_nsec = true;
        }

        if (want_dbg && !moved_to_nsec) {
            // decl_loc: first row's loc within this function (best available).
            cm_loc decl = CM_LOC_NONE;
            if (ctx.nrow > row_before) decl = ctx.rows[row_before].loc;
            if (ndfunc == dfcap) {
                size_t nc = dfcap ? dfcap * 2 : 16;
                cm_dwarf_func *nf = cm_arena_alloc(arena, nc * sizeof *nf,
                                                   alignof(cm_dwarf_func));
                if (ndfunc) memcpy(nf, dfuncs, ndfunc * sizeof *nf);
                dfuncs = nf; dfcap = nc;
            }
            // Resolve MIR debug locals -> frame-base-relative offsets. The frame
            // slot offsets are final post-encode (PEI / layout_frame ran). On
            // x86-64 slots are negative rbp-relative; on arm64 positive sp(=x29)-
            // relative; in both cases the slot offset IS the DW_OP_fbreg operand
            // because DW_AT_frame_base is that very register.
            cm_dwarf_local *locs = nullptr;
            size_t nloc = 0;
            if (mf->n_dbg_locals) {
                locs = cm_arena_alloc(arena, mf->n_dbg_locals * sizeof *locs,
                                      alignof(cm_dwarf_local));
                for (uint32_t i = 0; i < mf->n_dbg_locals; i++) {
                    const cm_mir_dbg_local *dl = &mf->dbg_locals[i];
                    if (dl->slot < 0 || (uint32_t)dl->slot >= mf->nslots) continue;
                    locs[nloc++] = (cm_dwarf_local){
                        .name = dl->name, .type = dl->type,
                        .fb_offset = mf->slots[dl->slot].offset,
                        .is_param = dl->is_param };
                }
            }
            dfuncs[ndfunc++] = (cm_dwarf_func){
                .name = cm_arena_strdup(arena, fn->name),
                .text_off = start, .text_len = ctx.code_len - start,
                .is_external = (bind_of(fn->linkage) == CM_EMIT_BIND_GLOBAL),
                .decl_loc = decl,
                .ret_type = fn->type ? fn->type->u.fn.ret : nullptr,
                .locals = locs, .nlocal = nloc };
        }

        // .eh_frame: collect this function's frame descriptor from the post-PEI
        // MIR state (frame_size + callee-saved set). Custom-section functions are
        // skipped here (they are not part of the .text the FDEs describe). The
        // csr push order on x86 mirrors enc_prologue: pregs 0..15 minus fp/sp.
        if (!moved_to_nsec) {
            uint32_t *csr = nullptr; size_t ncsr = 0;
            if (arch != CM_ARCH_AARCH64) {
                csr = cm_arena_alloc(arena, 16 * sizeof *csr, alignof(uint32_t));
                const cm_reginfo *ri = t->regs;
                for (uint32_t pr = 0; pr < 16; pr++) {
                    if (pr == ri->fp_reg || pr == ri->sp_reg) continue;
                    if (mf->used_callee_saved & (1ull << pr)) csr[ncsr++] = pr;
                }
            }
            if (nehfunc == ehcap) {
                size_t nc = ehcap ? ehcap * 2 : 16;
                cm_eh_func *ne = cm_arena_alloc(arena, nc * sizeof *ne, alignof(cm_eh_func));
                if (nehfunc) memcpy(ne, ehfuncs, nehfunc * sizeof *ne);
                ehfuncs = ne; ehcap = nc;
            }
            ehfuncs[nehfunc++] = (cm_eh_func){
                .name = cm_arena_strdup(arena, fn->name),
                .text_off = start, .text_len = ctx.code_len - start,
                .frame_size = mf->frame_size, .csr = csr, .ncsr = ncsr };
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
        ys.keep = g->used;

        // slice 3b — __attribute__((section("name"))) on a data global: emit the
        // object's bytes into the named (PROGBITS data) section. Uninitialized
        // members are zero-filled so the custom section is addressable + kept.
        if (g->section) {
            named_sec *ns = nsec_get(&ctx, g->section, /*is_code=*/false);
            while (ns->len % al != 0) { uint8_t z = 0; nsec_append(&ctx, ns, &z, 1); }
            if (al > ns->align) ns->align = al;
            uint32_t marker = CM_NSEC_MARK_BASE + (uint32_t)(ns - ctx.nsecs);
            uint64_t g_start = ns->len;
            ys.section = marker; ys.value = g_start;
            // Materialize sz bytes.
            uint8_t buf[16]; memset(buf, 0, sizeof buf);
            const cm_value *iv = g->init;
            if (g->init_bytes) {
                for (uint64_t bi = 0; bi < sz; bi++) {
                    uint8_t b = bi < g->init_len ? g->init_bytes[bi] : 0;
                    nsec_append(&ctx, ns, &b, 1);
                }
                for (uint32_t ri = 0; ri < g->n_init_relocs; ri++) {
                    const cm_global_reloc *gr = &g->init_relocs[ri];
                    uint32_t tsym = sym_find(&ctx, gr->target_name);
                    if (tsym == CM_EMIT_UNDEF_SECTION) {
                        cm_emit_symbol ts; memset(&ts, 0, sizeof ts);
                        ts.name = cm_arena_strdup(arena, gr->target_name);
                        ts.section = CM_EMIT_UNDEF_SECTION;
                        ts.bind = CM_EMIT_BIND_LOCAL; ts.is_defined = false;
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
                        .section = marker, .offset = g_start + gr->offset,
                        .sym = tsym, .kind = CM_REL_ABS64, .addend = gr->addend };
                }
            } else {
                if (iv && iv->kind == CM_VAL_CONST_INT) {
                    size_t n = sz < sizeof buf ? (size_t)sz : sizeof buf;
                    for (size_t bi = 0; bi < n; bi++) {
                        uint64_t limb = iv->u.cint.limbs[bi / 8];
                        buf[bi] = (uint8_t)(limb >> ((bi % 8) * 8));
                    }
                } else if (iv && iv->kind == CM_VAL_CONST_FP) {
                    if (sz == 4) {
                        double d; uint64_t b = iv->u.cfp.bits64; memcpy(&d, &b, 8);
                        float f = (float)d; uint32_t fb; memcpy(&fb, &f, 4);
                        for (int bi = 0; bi < 4; bi++) buf[bi] = (uint8_t)(fb >> (bi*8));
                    } else {
                        uint64_t b = iv->u.cfp.bits64;
                        for (int bi = 0; bi < 8 && (uint64_t)bi < sz; bi++)
                            buf[bi] = (uint8_t)(b >> (bi * 8));
                    }
                }
                for (uint64_t bi = 0; bi < sz; bi++) {
                    uint8_t b = bi < sizeof buf ? buf[bi] : 0;
                    nsec_append(&ctx, ns, &b, 1);
                }
            }
            uint32_t exn = sym_find(&ctx, g->name);
            if (exn != CM_EMIT_UNDEF_SECTION) ctx.syms[exn] = ys;
            else (void)sym_add(&ctx, &ys);
            continue;
        }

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
            // ASan global redzone: trailing zero bytes (poisoned at runtime).
            for (uint32_t rz = 0; rz < g->redzone; rz++) {
                if (data_len == data_cap) {
                    size_t nc = data_cap ? data_cap * 2 : 64;
                    uint8_t *nb = cm_arena_alloc(arena, nc, 16);
                    if (data_len) memcpy(nb, data, data_len);
                    data = nb; data_cap = nc;
                }
                data[data_len++] = 0;
            }
        } else {
            // .bss: align, record offset, reserve `sz` zero bytes.
            while (bss_len % al != 0) bss_len++;
            if (al > bss_align) bss_align = al;
            ys.section = 2; ys.value = bss_len;
            bss_len += sz + g->redzone;   // +redzone (ASan); 0 by default
        }

        uint32_t ex = sym_find(&ctx, g->name);
        if (ex != CM_EMIT_UNDEF_SECTION) ctx.syms[ex] = ys; else (void)sym_add(&ctx, &ys);
    }

    // Assemble sections (.text always present; .data/.bss only if nonempty so the
    // common all-function object stays single-section and byte-identical).
    bool have_data = data_len != 0, have_bss = bss_len != 0;
    size_t nsec = 1 + (have_data ? 1u : 0u) + (have_bss ? 1u : 0u) + ctx.n_nsec;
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
    uint32_t bss_index = (uint32_t)si;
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
                ctx.syms[i].section = bss_index;
    }

    // slice 3b — emit custom named sections after .text/.data/.bss, assign their
    // final indices, and remap the sentinel section fields on symbols + relocs.
    for (size_t k = 0; k < ctx.n_nsec; k++) {
        named_sec *ns = &ctx.nsecs[k];
        ns->final_index = (uint32_t)si;
        secs[si++] = (cm_emit_section){
            .name = ns->name,
            .data = ns->len ? ns->buf
                            : (const uint8_t *)cm_arena_alloc(arena, 1, 1),
            .size = ns->len, .align = ns->align ? ns->align : 1u,
            .is_code = ns->is_code, .is_writable = !ns->is_code };
    }
    if (ctx.n_nsec) {
        for (size_t i = 0; i < ctx.nsym; i++)
            if (ctx.syms[i].section >= CM_NSEC_MARK_BASE &&
                ctx.syms[i].section != CM_EMIT_UNDEF_SECTION) {
                uint32_t k = ctx.syms[i].section - CM_NSEC_MARK_BASE;
                ctx.syms[i].section = ctx.nsecs[k].final_index;
            }
        for (size_t i = 0; i < ctx.nreloc; i++)
            if (ctx.relocs[i].section >= CM_NSEC_MARK_BASE) {
                uint32_t k = ctx.relocs[i].section - CM_NSEC_MARK_BASE;
                ctx.relocs[i].section = ctx.nsecs[k].final_index;
            }
    }

    // ---- -g: DWARF .debug_* sections + relocations --------------------------
    if (want_dbg && ndfunc) {
        dwarf_emit_ctx dctx = { .ec = &ctx, .secs = secs, .nsec = nsec, .base_nsec = nsec };
        cm_dwarf_sink dsink = { .ctx = &dctx,
                                .sym_for_text   = dwarf_sym_for_text,
                                .add_section    = dwarf_add_section,
                                .sym_for_section= dwarf_sym_for_section,
                                .add_reloc      = dwarf_add_reloc };
        cm_dwarf_info di = {
            .srcmgr = dbg->srcmgr,
            .main_file = dbg->main_file ? dbg->main_file : "<stdin>",
            .comp_dir  = dbg->comp_dir  ? dbg->comp_dir  : ".",
            .producer  = dbg->producer  ? dbg->producer  : "cmcc",
            .arch = (uint8_t)arch,
            // DW_AT_frame_base register: x86-64 rbp = DWARF reg 6; aarch64 x29 =
            // DWARF reg 29 (== sp after the prologue's `mov x29,sp`).
            .frame_base_reg = (arch == CM_ARCH_AARCH64) ? 29u : 6u,
            .text_size = ctx.code_len,
            .funcs = dfuncs, .nfunc = ndfunc,
            .rows = ctx.rows, .nrow = ctx.nrow };
        CM_TRY(cm_dwarf_emit(arena, &di, &dsink));
        secs = dctx.secs; nsec = dctx.nsec;
    }

    // ---- .eh_frame + .eh_frame_hdr (CFI; always emitted for unwinding) -------
    // Gated by CM_NO_EH_FRAME for the self-host bootstrap if it ever perturbs the
    // byte-identical gate (the CFI is a deterministic function of the prologue, so
    // it should not — but the escape hatch keeps the gate safe).
    if (nehfunc && !getenv("CM_NO_EH_FRAME")) {
        dwarf_emit_ctx ectx = { .ec = &ctx, .secs = secs, .nsec = nsec, .base_nsec = nsec };
        cm_dwarf_sink esink = { .ctx = &ectx,
                                .sym_for_text   = dwarf_sym_for_text,
                                .add_section    = dwarf_add_section,
                                .sym_for_section= dwarf_sym_for_section,
                                .add_reloc      = dwarf_add_reloc };
        cm_eh_info ei = { .arch = (uint8_t)arch, .funcs = ehfuncs, .nfunc = nehfunc };
        CM_TRY(cm_ehframe_emit(arena, &ei, &esink));
        secs = ectx.secs; nsec = ectx.nsec;
    }

    out->arch = (uint8_t)arch;
    out->secs = secs; out->nsec = nsec;
    out->syms = ctx.syms; out->nsym = ctx.nsym;
    out->relocs = ctx.relocs; out->nreloc = ctx.nreloc;
    out->arena = arena;
    return CM_OK;
}
