// cm_object.c — format-neutral model: construction, dispatch, verify, canonical
// ordering (docs/08 §2, §3.7). Policy-free; deterministic.
#include "cm_object.h"

#include <string.h>

#include "cm_arena.h"
#include "cm_cmo.h"
#include "cm_coff.h"
#include "cm_elf.h"
#include "cm_macho.h"
#include "cm_sort.h"

cm_status cm_obj_status_to_status(cm_obj_status s) {
    switch (s) {
        case CM_OBJ_OK:        return CM_OK;
        case CM_E_BADMAGIC:    return CM_ERR_PARSE;
        case CM_E_TRUNCATED:   return CM_ERR_PARSE;
        case CM_E_MALFORMED:   return CM_ERR_PARSE;
        case CM_E_UNSUPPORTED: return CM_ERR_UNSUPPORTED;
        case CM_E_VERSION:     return CM_ERR_UNSUPPORTED;
        case CM_E_VERIFY:      return CM_ERR_VERIFY;
        case CM_E_IO:          return CM_ERR_IO;
    }
    return CM_ERR_INTERNAL;
}

cm_format cm_obj_sniff(const uint8_t *buf, size_t len) {
    if (!buf) return CM_FMT_UNKNOWN;
    if (len >= 4 && buf[0] == 0x7f && buf[1] == 'E' && buf[2] == 'L' &&
        buf[3] == 'F') {
        return CM_FMT_ELF;
    }
    // CMO magic "CMO\0" little-endian: bytes C M O 0x00
    if (len >= 4 && buf[0] == 'C' && buf[1] == 'M' && buf[2] == 'O' &&
        buf[3] == 0x00) {
        return CM_FMT_CMO;
    }
    // Mach-O 64-bit: MH_MAGIC_64 (0xFEEDFACF, LE) or byte-swapped CIGAM.
    if (len >= 4) {
        uint32_t m = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) |
                     ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
        if (m == 0xFEEDFACFu || m == 0xCFFAEDFEu) return CM_FMT_MACHO;
    }
    // COFF/PE has no magic; a relocatable .obj begins with a 2-byte Machine
    // field. Recognize only the machines we support (AMD64/ARM64) and require a
    // plausible header (SizeOfOptionalHeader == 0 for a .obj) to avoid false
    // positives. This is a best-effort last-resort sniff.
    if (len >= 20) {
        uint16_t machine = (uint16_t)((uint16_t)buf[0] | ((uint16_t)buf[1] << 8));
        uint16_t optsize = (uint16_t)((uint16_t)buf[16] | ((uint16_t)buf[17] << 8));
        if ((machine == 0x8664 || machine == 0xAA64) && optsize == 0)
            return CM_FMT_COFF;
    }
    return CM_FMT_UNKNOWN;
}

// ---- model construction -----------------------------------------------------

cm_obj *cm_obj_new(cm_arena *arena, cm_arch arch, cm_obj_kind kind) {
    cm_obj *o = CM_ARENA_NEW(arena, cm_obj);
    memset(o, 0, sizeof *o);
    o->format = CM_FMT_UNKNOWN;
    o->arch   = arch;
    o->order  = CM_BYTEORDER_LE;
    o->kind   = kind;
    o->arena  = arena;
    return o;
}

// Grow an array by one (arena: realloc-by-copy; objects are small).
static void *grow1(cm_arena *a, void *base, size_t n, size_t elt) {
    void *nb = cm_arena_alloc(a, (n + 1) * elt, 16);
    if (n) memcpy(nb, base, n * elt);
    return nb;
}

uint32_t cm_obj_add_section(cm_obj *o, const cm_section *tmpl) {
    o->secs = grow1(o->arena, o->secs, o->nsec, sizeof *o->secs);
    o->secs[o->nsec] = *tmpl;
    return (uint32_t)o->nsec++;
}

uint32_t cm_obj_add_symbol(cm_obj *o, const cm_symbol *tmpl) {
    o->syms = grow1(o->arena, o->syms, o->nsym, sizeof *o->syms);
    o->syms[o->nsym] = *tmpl;
    o->syms[o->nsym].is_defined = (tmpl->section != CM_SHN_UNDEF);
    return (uint32_t)o->nsym++;
}

// ---- canonical ordering (docs/08 §3.7 item 6) -------------------------------

static int bind_rank(cm_bind b) {
    switch (b) {
        case CM_BIND_LOCAL:  return 0;
        case CM_BIND_GLOBAL: return 1;
        case CM_BIND_WEAK:   return 2;
    }
    return 3;
}

typedef struct { const cm_symbol *base; const uint32_t *order; } symsort_ctx;

static int sym_cmp(const void *pa, const void *pb, void *vctx) {
    const symsort_ctx *c = (const symsort_ctx *)vctx;
    const cm_symbol *a = &c->base[*(const uint32_t *)pa];
    const cm_symbol *b = &c->base[*(const uint32_t *)pb];
    int ra = bind_rank(a->bind), rb = bind_rank(b->bind);
    if (ra != rb) return ra < rb ? -1 : 1;
    int n = strcmp(a->name ? a->name : "", b->name ? b->name : "");
    if (n) return n;
    if (a->section != b->section) return a->section < b->section ? -1 : 1;
    if (a->value != b->value) return a->value < b->value ? -1 : 1;
    return 0;
}

static int reloc_cmp(const void *pa, const void *pb, void *ctx) {
    (void)ctx;
    const cm_reloc *a = pa, *b = pb;
    if (a->offset != b->offset) return a->offset < b->offset ? -1 : 1;
    if (a->sym != b->sym) return a->sym < b->sym ? -1 : 1;
    return 0;
}

cm_status cm_obj_canonicalize(cm_obj *o, uint32_t **remap_out) {
    cm_arena *a = o->arena;

    // sort symbols by an index-permutation, then materialize + build remap.
    uint32_t *perm = CM_ARENA_NEW_N(a, uint32_t, o->nsym ? o->nsym : 1);
    for (size_t i = 0; i < o->nsym; i++) perm[i] = (uint32_t)i;
    symsort_ctx ctx = { .base = o->syms, .order = nullptr };
    CM_TRY(cm_sort_stable(perm, o->nsym, sizeof *perm, sym_cmp, &ctx));

    cm_symbol *ns = CM_ARENA_NEW_N(a, cm_symbol, o->nsym ? o->nsym : 1);
    uint32_t *remap = CM_ARENA_NEW_N(a, uint32_t, o->nsym ? o->nsym : 1);
    for (size_t i = 0; i < o->nsym; i++) {
        ns[i] = o->syms[perm[i]];
        remap[perm[i]] = (uint32_t)i;   // old index perm[i] now sits at i
    }
    o->syms = ns;

    // remap and sort relocations per section.
    for (size_t s = 0; s < o->nsec; s++) {
        cm_section *sec = &o->secs[s];
        for (size_t r = 0; r < sec->nreloc; r++) {
            if (sec->relocs[r].sym < o->nsym)
                sec->relocs[r].sym = remap[sec->relocs[r].sym];
        }
        if (sec->nreloc > 1)
            CM_TRY(cm_sort_stable(sec->relocs, sec->nreloc,
                                  sizeof *sec->relocs, reloc_cmp, nullptr));
    }

    if (remap_out) *remap_out = remap;
    return CM_OK;
}

// ---- verify (boundary check) ------------------------------------------------

cm_status cm_obj_verify(const cm_obj *o, void *diag) {
    (void)diag;
    if (!o) return CM_ERR_INVALID_ARG;
    if (o->order != CM_BYTEORDER_LE) return CM_ERR_UNSUPPORTED;

    // section validity
    for (size_t i = 0; i < o->nsec; i++) {
        const cm_section *s = &o->secs[i];
        if (!s->name) return CM_ERR_VERIFY;
        if (s->align == 0 || (s->align & (s->align - 1)) != 0)
            return CM_ERR_VERIFY;
        if (s->kind != CM_SEC_NOBITS && s->size != 0 && !s->data)
            return CM_ERR_VERIFY;
        for (size_t r = 0; r < s->nreloc; r++) {
            const cm_reloc *rl = &s->relocs[r];
            if (rl->sym >= o->nsym) return CM_ERR_VERIFY;
            if (s->size != 0 && rl->offset >= s->size) return CM_ERR_VERIFY;
            // The kind must be representable on this object's arch (the arch-
            // tagged-kind / wrong-arch rejection of docs/08 §4.1).
            if (rl->kind != CM_REL_NONE &&
                cm_reloc_info_for(o->arch, rl->kind) == nullptr)
                return CM_ERR_VERIFY;
        }
    }

    // symbol validity + the ELF symbol-table ordering invariant. ELF only
    // requires that every LOCAL symbol precede every non-LOCAL one (sh_info is
    // the index of the first non-LOCAL); GLOBAL and WEAK may interleave freely
    // (musl's crt1.o has GLOBAL,WEAK,...,GLOBAL). Enforcing the canonical
    // LOCAL<GLOBAL<WEAK sort here would reject conforming foreign objects, so
    // verify only checks the LOCAL/non-LOCAL partition. (The canonical sort is
    // still applied on write via bind_rank; this only loosens the read gate.)
    bool seen_nonlocal = false;
    for (size_t i = 0; i < o->nsym; i++) {
        const cm_symbol *sy = &o->syms[i];
        if (sy->section != CM_SHN_UNDEF && sy->section != CM_SHN_ABS &&
            sy->section != CM_SHN_COMMON && sy->section >= o->nsec)
            return CM_ERR_VERIFY;
        bool is_local = (sy->bind == CM_BIND_LOCAL);
        if (is_local && seen_nonlocal) return CM_ERR_VERIFY; // LOCAL after non-LOCAL
        if (!is_local) seen_nonlocal = true;
    }
    return CM_OK;
}

// ---- read / write dispatch --------------------------------------------------

cm_status cm_obj_read(const uint8_t *buf, size_t len, cm_arena *into,
                      void *diag, cm_obj **out) {
    (void)diag;
    if (!buf || !into || !out) return CM_ERR_INVALID_ARG;
    cm_format fmt = cm_obj_sniff(buf, len);
    const char *err = nullptr;
    cm_obj_status st;
    switch (fmt) {
        case CM_FMT_ELF:   st = cm_elf_read(buf, len, into, out, &err); break;
        case CM_FMT_CMO:   st = cm_cmo_read(buf, len, into, out, &err); break;
        case CM_FMT_MACHO: st = cm_macho_read(buf, len, into, out, &err); break;
        case CM_FMT_COFF:  st = cm_coff_read(buf, len, into, out, &err); break;
        default:           return CM_ERR_PARSE;   // bad magic
    }
    if (st != CM_OBJ_OK) return cm_obj_status_to_status(st);
    return cm_obj_verify(*out, diag);
}

cm_status cm_obj_write(const cm_obj *o, cm_format fmt, cm_arena *scratch,
                       void *diag, const uint8_t **out_data,
                       size_t *out_len) {
    if (!o || !scratch || !out_data || !out_len) return CM_ERR_INVALID_ARG;
    CM_TRY(cm_obj_verify(o, diag));
    const char *err = nullptr;
    cm_obj_status st;
    switch (fmt) {
        case CM_FMT_ELF:   st = cm_elf_write(o, scratch, out_data, out_len, &err); break;
        case CM_FMT_CMO:   st = cm_cmo_write(o, scratch, out_data, out_len, &err); break;
        case CM_FMT_MACHO: st = cm_macho_write(o, scratch, out_data, out_len, &err); break;
        case CM_FMT_COFF:  st = cm_coff_write(o, scratch, out_data, out_len, &err); break;
        default:           return CM_ERR_UNSUPPORTED;
    }
    return cm_obj_status_to_status(st);
}
