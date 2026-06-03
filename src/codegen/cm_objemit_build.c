// cm_objemit_build.c — integrated object emitter, object side (docs/07 §5; M6).
//
// Turns the neutral cm_emit_unit (produced by the CMIR side, cm_objemit.c) into
// a relocatable cm_obj using the cm_object model. This TU includes cm_object.h
// and must NEVER include cm_ir.h (the cm_vis / cm_visibility enumerator-name
// clash — see cm_objemit.h). Output is ready for cm_obj_canonicalize +
// cm_obj_write (ELF default, CMO under --format=cmo / -flto).
#include "cm_objemit.h"

#include <string.h>

#include "cm_arena.h"
#include "cm_object.h"

static cm_bind map_bind(cm_emit_bind b) {
    switch (b) {
        case CM_EMIT_BIND_LOCAL:  return CM_BIND_LOCAL;
        case CM_EMIT_BIND_WEAK:   return CM_BIND_WEAK;
        case CM_EMIT_BIND_GLOBAL: default: return CM_BIND_GLOBAL;
    }
}
static cm_vis map_vis(cm_emit_vis v) {
    switch (v) {
        case CM_EMIT_VIS_HIDDEN:    return CM_VIS_HIDDEN;
        case CM_EMIT_VIS_PROTECTED: return CM_VIS_PROTECTED;
        case CM_EMIT_VIS_DEFAULT:   default: return CM_VIS_DEFAULT;
    }
}

cm_status cm_emit_build_obj(cm_arena *arena, const cm_emit_unit *u, cm_obj **out) {
    if (!arena || !u || !out) return CM_ERR_INVALID_ARG;

    cm_arch arch = (u->arch == 1) ? CM_ARCH_AARCH64 : CM_ARCH_X86_64;
    cm_obj *o = cm_obj_new(arena, arch, CM_OBJ_REL);
    if (!o) return CM_ERR_INTERNAL;
    o->format = CM_FMT_ELF;

    // Sections (preserve the unit's order so symbol/reloc indices stay valid).
    uint32_t *sec_map = cm_arena_alloc(arena, (u->nsec ? u->nsec : 1) * sizeof(uint32_t),
                                       alignof(uint32_t));
    for (size_t i = 0; i < u->nsec; i++) {
        const cm_emit_section *es = &u->secs[i];
        cm_section s; memset(&s, 0, sizeof s);
        s.name = es->name;
        s.kind = es->is_cmir   ? CM_SEC_CMIR
               : es->is_nobits ? CM_SEC_NOBITS : CM_SEC_PROGBITS;
        s.flags = (es->is_debug || es->is_cmir)
                ? 0u   // .debug_* / .cmir: non-ALLOC (no runtime memory)
                : (CM_SEC_F_ALLOC
                   | (es->is_code ? CM_SEC_F_EXEC : 0u)
                   | (es->is_writable ? CM_SEC_F_WRITE : 0u));
        s.align = es->align ? es->align : 1;
        s.size = es->size;
        s.data = es->is_nobits ? nullptr : es->data;
        s.link = CM_NO_INDEX;
        uint32_t idx = cm_obj_add_section(o, &s);
        if (idx == CM_NO_INDEX) return CM_ERR_INTERNAL;
        sec_map[i] = idx;
    }

    // Symbols.
    uint32_t *sym_map = cm_arena_alloc(arena, (u->nsym ? u->nsym : 1) * sizeof(uint32_t),
                                       alignof(uint32_t));
    for (size_t i = 0; i < u->nsym; i++) {
        const cm_emit_symbol *ey = &u->syms[i];
        cm_symbol y; memset(&y, 0, sizeof y);
        y.name = ey->name ? ey->name : "";
        y.value = ey->value;
        y.size = ey->size;
        y.bind = map_bind(ey->bind);
        y.type = ey->is_section ? CM_SYM_SECTION
               : ey->is_func    ? CM_SYM_FUNC : CM_SYM_NOTYPE;
        y.vis = map_vis(ey->vis);
        if (!ey->is_defined || ey->section == CM_EMIT_UNDEF_SECTION) {
            y.section = CM_SHN_UNDEF;
            y.is_defined = false;
        } else {
            y.section = sec_map[ey->section];
            y.is_defined = true;
        }
        sym_map[i] = cm_obj_add_symbol(o, &y);
    }

    // Relocations: attach to the patched section, remap symbol indices.
    for (size_t i = 0; i < u->nreloc; i++) {
        const cm_emit_reloc *er = &u->relocs[i];
        uint32_t si = sec_map[er->section];
        cm_section *sec = &o->secs[si];
        cm_reloc *nr = cm_arena_alloc(arena, (sec->nreloc + 1) * sizeof *nr, alignof(cm_reloc));
        if (sec->nreloc) memcpy(nr, sec->relocs, sec->nreloc * sizeof *nr);
        nr[sec->nreloc] = (cm_reloc){ .offset = er->offset, .sym = sym_map[er->sym],
                                      .kind = er->kind, .addend = er->addend };
        sec->relocs = nr;
        sec->nreloc++;
    }

    *out = o;
    return CM_OK;
}

cm_status cm_emit_write_object(cm_arena *arena, const cm_emit_unit *u,
                               cm_emit_format fmt,
                               const uint8_t **out_data, size_t *out_len) {
    if (!arena || !u || !out_data || !out_len) return CM_ERR_INVALID_ARG;
    cm_obj *o = nullptr;
    CM_TRY(cm_emit_build_obj(arena, u, &o));
    // Canonicalize (sorted symbols LOCAL<GLOBAL<WEAK, sorted relocs), remapping
    // reloc.sym to the post-sort indices. Deterministic, no timestamps.
    uint32_t *remap = nullptr;
    CM_TRY(cm_obj_canonicalize(o, &remap));
    cm_format f = (fmt == CM_EMIT_FMT_CMO)   ? CM_FMT_CMO
                : (fmt == CM_EMIT_FMT_MACHO) ? CM_FMT_MACHO
                : (fmt == CM_EMIT_FMT_COFF)  ? CM_FMT_COFF : CM_FMT_ELF;
    return cm_obj_write(o, f, arena, nullptr, out_data, out_len);
}
