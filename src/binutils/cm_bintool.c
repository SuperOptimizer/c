// cm_bintool.c — shared scaffolding for the cm binutils suite (docs/08 §8).

#if defined(__APPLE__)
#  define _DARWIN_C_SOURCE 1
#else
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include <stdio.h>
#include <string.h>

#include "cm_bintool.h"

#include "cm_io.h"
#include "cm_elf.h"
#include "cm_coff.h"
#include "cm_macho.h"
#include "cm_cmo.h"

cm_status cm_bin_load(const char *tool, const char *path, cm_bin_fmt_pref pref,
                      cm_arena *arena, cm_obj **out) {
    *out = nullptr;
    cm_span sp;
    if (cm_read_file(arena, path, &sp) != CM_OK) {
        fprintf(stderr, "%s: %s: cannot read file\n", tool, path);
        return CM_ERR_IO;
    }

    cm_format detected = cm_obj_sniff(sp.data, sp.len);
    cm_format use;
    switch (pref) {
        case CM_BIN_FMT_ELF: use = CM_FMT_ELF; break;
        case CM_BIN_FMT_CMO: use = CM_FMT_CMO; break;
        default:             use = detected;   break;
    }

    if (pref != CM_BIN_FMT_AUTO && detected != CM_FMT_UNKNOWN &&
        detected != use) {
        fprintf(stderr, "%s: %s: forced format does not match file contents\n",
                tool, path);
        return CM_ERR_VERIFY;
    }

    const char *err = nullptr;
    cm_obj_status os;
    cm_obj *obj = nullptr;
    switch (use) {
        case CM_FMT_ELF:   os = cm_elf_read(sp.data, sp.len, arena, &obj, &err); break;
        case CM_FMT_CMO:   os = cm_cmo_read(sp.data, sp.len, arena, &obj, &err); break;
        case CM_FMT_MACHO: os = cm_macho_read(sp.data, sp.len, arena, &obj, &err); break;
        case CM_FMT_COFF:  os = cm_coff_read(sp.data, sp.len, arena, &obj, &err); break;
        default:
            fprintf(stderr, "%s: %s: unrecognized object format\n", tool, path);
            return CM_ERR_PARSE;
    }
    if (os != CM_OBJ_OK || !obj) {
        fprintf(stderr, "%s: %s: %s\n", tool, path,
                err ? err : "malformed object");
        return cm_obj_status_to_status(os);
    }
    *out = obj;
    return CM_OK;
}

cm_status cm_bin_emit_stdout(const cm_bytes *b) {
    if (b->len == 0) return CM_OK;
    size_t n = fwrite(b->data, 1, b->len, stdout);
    return n == b->len ? CM_OK : CM_ERR_IO;
}

bool cm_bin_sec_is_text(const cm_section *s) {
    return (s->flags & CM_SEC_F_ALLOC) && (s->flags & CM_SEC_F_EXEC);
}

bool cm_bin_sec_is_bss(const cm_section *s) {
    return (s->flags & CM_SEC_F_ALLOC) && s->kind == CM_SEC_NOBITS;
}

bool cm_bin_sec_is_data(const cm_section *s) {
    return (s->flags & CM_SEC_F_ALLOC) && (s->flags & CM_SEC_F_WRITE) &&
           s->kind != CM_SEC_NOBITS;
}

char cm_bin_nm_letter(const cm_obj *o, const cm_symbol *s) {
    // Undefined / common first (independent of section class).
    if (s->section == CM_SHN_UNDEF) {
        return (s->bind == CM_BIND_WEAK)
                   ? (s->type == CM_SYM_OBJECT ? 'v' : 'w')
                   : 'U';
    }
    if (s->section == CM_SHN_COMMON || s->type == CM_SYM_COMMON) return 'C';
    if (s->section == CM_SHN_ABS) {
        char c = 'A';
        return (s->bind == CM_BIND_LOCAL) ? 'a' : c;
    }

    char base = '?';
    if (s->section < o->nsec) {
        const cm_section *sec = &o->secs[s->section];
        if (s->type == CM_SYM_IFUNC) {
            base = 'i';
        } else if (cm_bin_sec_is_text(sec)) {
            base = 't';
        } else if (cm_bin_sec_is_bss(sec)) {
            base = 'b';
        } else if (sec->flags & CM_SEC_F_ALLOC) {
            // read-only allocated data => 'r', writable => 'd'.
            base = (sec->flags & CM_SEC_F_WRITE) ? 'd' : 'r';
        } else {
            base = 'n';   // non-alloc (debug/note/etc.)
        }
    }

    if (s->bind == CM_BIND_WEAK) {
        return (s->type == CM_SYM_OBJECT) ? 'V' : 'W';
    }
    // GLOBAL => uppercase, LOCAL => keep lowercase.
    if (s->bind == CM_BIND_GLOBAL && base >= 'a' && base <= 'z') {
        return (char)(base - 'a' + 'A');
    }
    return base;
}
