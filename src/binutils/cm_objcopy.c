// cm_objcopy.c — shared objcopy/strip transform core (docs/08 §8.3, §8.5).

#if defined(__APPLE__)
#  define _DARWIN_C_SOURCE 1
#else
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include <stdio.h>
#include <string.h>

#include "cm_objcopy.h"

#include "cm_io.h"

typedef struct { const char *from; const char *to; } rename_pair;
typedef struct { const char *name; cm_objcopy_sym_op op; } sym_action;

void cm_objcopy_cfg_init(cm_objcopy_cfg *c, cm_arena *arena) {
    memset(c, 0, sizeof *c);
    c->arena = arena;
    c->out_fmt = CM_FMT_UNKNOWN;
    cm_vec_init(&c->remove_secs, sizeof(const char *), arena);
    cm_vec_init(&c->only_secs,   sizeof(const char *), arena);
    cm_vec_init(&c->rename_secs, sizeof(rename_pair), arena);
    cm_vec_init(&c->keep_syms,   sizeof(const char *), arena);
    cm_vec_init(&c->sym_actions, sizeof(sym_action), arena);
}

void cm_objcopy_add_remove_section(cm_objcopy_cfg *c, const char *name) {
    const char *s = cm_arena_strdup(c->arena, name);
    cm_vec_push_value(&c->remove_secs, &s);
}
void cm_objcopy_add_only_section(cm_objcopy_cfg *c, const char *name) {
    const char *s = cm_arena_strdup(c->arena, name);
    cm_vec_push_value(&c->only_secs, &s);
}
void cm_objcopy_add_rename_section(cm_objcopy_cfg *c, const char *spec) {
    const char *eq = strchr(spec, '=');
    rename_pair rp;
    if (eq) {
        size_t n = (size_t)(eq - spec);
        char *from = cm_arena_alloc(c->arena, n + 1, 1);
        memcpy(from, spec, n); from[n] = '\0';
        rp.from = from;
        rp.to = cm_arena_strdup(c->arena, eq + 1);
    } else {
        rp.from = cm_arena_strdup(c->arena, spec);
        rp.to = rp.from;
    }
    cm_vec_push_value(&c->rename_secs, &rp);
}
void cm_objcopy_add_keep_symbol(cm_objcopy_cfg *c, const char *name) {
    const char *s = cm_arena_strdup(c->arena, name);
    cm_vec_push_value(&c->keep_syms, &s);
}
void cm_objcopy_add_sym_action(cm_objcopy_cfg *c, const char *name,
                               cm_objcopy_sym_op op) {
    sym_action sa = { cm_arena_strdup(c->arena, name), op };
    cm_vec_push_value(&c->sym_actions, &sa);
}

static bool name_in_vec(const cm_vec *v, const char *name) {
    for (size_t i = 0; i < v->len; i++) {
        if (strcmp(CM_VEC_AT(v, const char *, i), name) == 0) return true;
    }
    return false;
}

static bool is_debug_section(const char *name) {
    return strncmp(name, ".debug", 6) == 0 ||
           strncmp(name, ".zdebug", 7) == 0 ||
           strcmp(name, ".line") == 0 ||
           strcmp(name, ".stab") == 0 ||
           strcmp(name, ".stabstr") == 0 ||
           strncmp(name, ".comment", 8) == 0;
}

// Decide whether a section survives the transform.
static bool keep_section(const cm_objcopy_cfg *c, const cm_section *s) {
    if (c->only_secs.len > 0 && !name_in_vec(&c->only_secs, s->name)) return false;
    if (name_in_vec(&c->remove_secs, s->name)) return false;
    if ((c->strip_debug || c->strip_unneeded || c->strip_all) &&
        is_debug_section(s->name)) return false;
    if (s->kind == CM_SEC_CMIR && c->out_fmt == CM_FMT_ELF && !c->keep_cmir)
        return false;
    return true;
}

static const char *renamed(const cm_objcopy_cfg *c, cm_arena *arena,
                           const char *name) {
    CM_VEC_FOREACH(&c->rename_secs, rename_pair, rp) {
        if (strcmp(rp->from, name) == 0) return cm_arena_strdup(arena, rp->to);
    }
    return name;
}

// Whether a symbol survives. local non-keep stripping handled by strip flags.
static bool keep_symbol(const cm_objcopy_cfg *c, const cm_symbol *s,
                        bool referenced) {
    if (name_in_vec(&c->keep_syms, s->name)) return true;
    if (c->strip_all) return false;
    if (c->strip_unneeded && s->bind == CM_BIND_LOCAL && !referenced &&
        s->type != CM_SYM_SECTION) return false;
    return true;
}

cm_status cm_objcopy_run(const char *tool, const char *infile,
                         const char *outfile, const cm_objcopy_cfg *c,
                         cm_arena *arena) {
    cm_span sp;
    if (cm_read_file(arena, infile, &sp) != CM_OK) {
        fprintf(stderr, "%s: %s: cannot read file\n", tool, infile);
        return CM_ERR_IO;
    }
    cm_obj *o = nullptr;
    if (cm_obj_read(sp.data, sp.len, arena, nullptr, &o) != CM_OK || !o) {
        fprintf(stderr, "%s: %s: malformed object\n", tool, infile);
        return CM_ERR_PARSE;
    }

    cm_format out_fmt = (c->out_fmt == CM_FMT_UNKNOWN) ? o->format : c->out_fmt;

    // ---- section pass: build old->new section index map -------------------
    uint32_t *sec_map = CM_ARENA_NEW_N(arena, uint32_t, o->nsec ? o->nsec : 1);
    cm_section *new_secs = CM_ARENA_NEW_N(arena, cm_section, o->nsec ? o->nsec : 1);
    size_t nnew_sec = 0;
    for (size_t i = 0; i < o->nsec; i++) {
        if (!keep_section(c, &o->secs[i])) { sec_map[i] = CM_NO_INDEX; continue; }
        sec_map[i] = (uint32_t)nnew_sec;
        new_secs[nnew_sec] = o->secs[i];
        new_secs[nnew_sec].name = renamed(c, arena, o->secs[i].name);
        nnew_sec++;
    }

    // mark symbols referenced by surviving relocations (for --strip-unneeded).
    bool *referenced = CM_ARENA_NEW_N(arena, bool, o->nsym ? o->nsym : 1);
    memset(referenced, 0, (o->nsym ? o->nsym : 1) * sizeof(bool));
    for (size_t i = 0; i < o->nsec; i++) {
        if (sec_map[i] == CM_NO_INDEX) continue;
        const cm_section *s = &o->secs[i];
        for (size_t r = 0; r < s->nreloc; r++)
            if (s->relocs[r].sym < o->nsym) referenced[s->relocs[r].sym] = true;
    }

    // ---- symbol pass: build old->new symbol index map ---------------------
    uint32_t *sym_map = CM_ARENA_NEW_N(arena, uint32_t, o->nsym ? o->nsym : 1);
    cm_symbol *new_syms = CM_ARENA_NEW_N(arena, cm_symbol, o->nsym ? o->nsym : 1);
    size_t nnew_sym = 0;
    for (size_t i = 0; i < o->nsym; i++) {
        const cm_symbol *s = &o->syms[i];
        // drop symbols whose defining section was removed.
        if (s->section < o->nsec && sec_map[s->section] == CM_NO_INDEX) {
            sym_map[i] = CM_NO_INDEX; continue;
        }
        if (!keep_symbol(c, s, referenced[i])) { sym_map[i] = CM_NO_INDEX; continue; }
        sym_map[i] = (uint32_t)nnew_sym;
        new_syms[nnew_sym] = *s;
        if (s->section < o->nsec) new_syms[nnew_sym].section = sec_map[s->section];
        // symbol action overrides.
        CM_VEC_FOREACH(&c->sym_actions, sym_action, sa) {
            if (strcmp(sa->name, s->name) != 0) continue;
            switch (sa->op) {
                case CM_OBJCOPY_LOCALIZE:  new_syms[nnew_sym].bind = CM_BIND_LOCAL; break;
                case CM_OBJCOPY_GLOBALIZE: new_syms[nnew_sym].bind = CM_BIND_GLOBAL; break;
                case CM_OBJCOPY_WEAKEN:    new_syms[nnew_sym].bind = CM_BIND_WEAK; break;
            }
        }
        nnew_sym++;
    }

    // ---- fix up relocations on surviving sections -------------------------
    for (size_t i = 0; i < nnew_sec; i++) {
        cm_section *s = &new_secs[i];
        if (s->nreloc == 0) continue;
        cm_reloc *nr = CM_ARENA_NEW_N(arena, cm_reloc, s->nreloc);
        size_t kept = 0;
        for (size_t r = 0; r < s->nreloc; r++) {
            cm_reloc rr = s->relocs[r];
            if (rr.sym >= o->nsym || sym_map[rr.sym] == CM_NO_INDEX) continue;
            rr.sym = sym_map[rr.sym];
            nr[kept++] = rr;
        }
        s->relocs = nr;
        s->nreloc = kept;
    }
    // also fix section sh_link references that point at other sections.
    for (size_t i = 0; i < nnew_sec; i++) {
        if (new_secs[i].link != CM_NO_INDEX && new_secs[i].link < o->nsec)
            new_secs[i].link = sec_map[new_secs[i].link];
    }

    o->secs = new_secs; o->nsec = nnew_sec;
    o->syms = new_syms; o->nsym = nnew_sym;
    o->format = out_fmt;

    // ---- re-verify, canonicalize, write -----------------------------------
    if (cm_obj_verify(o, nullptr) != CM_OK) {
        fprintf(stderr, "%s: %s: transformed object failed verification\n",
                tool, infile);
        return CM_ERR_VERIFY;
    }

    const uint8_t *data = nullptr; size_t len = 0;
    if (cm_obj_write(o, out_fmt, arena, nullptr, &data, &len) != CM_OK) {
        fprintf(stderr, "%s: %s: cannot serialize output\n", tool, outfile);
        return CM_ERR_INTERNAL;
    }
    if (cm_write_file_atomic(outfile, data, len) != CM_OK) {
        fprintf(stderr, "%s: %s: cannot write output\n", tool, outfile);
        return CM_ERR_IO;
    }
    return CM_OK;
}
