// cm_cmo.c — CMO reader + writer (docs/08 §3). Canonical, byte-idempotent.
#include "cm_cmo.h"

#include <string.h>

#include "cm_arena.h"
#include "cm_bytesink.h"

// ---- little-endian load helpers (bounds are pre-checked by the caller) -------
static uint16_t ld16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t ld32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t ld64(const uint8_t *p) {
    return (uint64_t)ld32(p) | ((uint64_t)ld32(p + 4) << 32);
}

// ============================ WRITER =========================================

static void put_pad_to(cm_bytes *b, size_t align) {
    cm_bytes_align(b, align, 0x00);
}

// Build the canonical string table: index 0 == "", then each unique symbol /
// section name in insertion order (deterministic). Returns name->offset via a
// small linear scan (object string sets are tiny relative to compile time).
typedef struct { const char **names; uint64_t *offs; size_t n; } strtab;

static uint64_t strtab_intern(strtab *t, cm_bytes *blob, const char *s) {
    if (!s || !s[0]) return 0;
    for (size_t i = 0; i < t->n; i++)
        if (strcmp(t->names[i], s) == 0) return t->offs[i];
    uint64_t off = blob->len;
    cm_bytes_write(blob, s, strlen(s) + 1);
    t->names[t->n] = s;
    t->offs[t->n]  = off;
    t->n++;
    return off;
}

cm_obj_status cm_cmo_write(const cm_obj *o, cm_arena *scratch,
                           const uint8_t **out_data, size_t *out_len,
                           const char **err) {
    *err = nullptr;

    // 1. Build the string table blob (starts with the mandatory leading NUL).
    cm_bytes strblob; cm_bytes_init(&strblob, scratch);
    cm_put_u8(&strblob, 0);
    size_t cap_names = o->nsym + o->nsec + 1;
    strtab st = {
        .names = CM_ARENA_NEW_N(scratch, const char *, cap_names),
        .offs  = CM_ARENA_NEW_N(scratch, uint64_t, cap_names),
        .n     = 0,
    };
    uint64_t *sec_name_off = CM_ARENA_NEW_N(scratch, uint64_t, o->nsec ? o->nsec : 1);
    uint64_t *sym_name_off = CM_ARENA_NEW_N(scratch, uint64_t, o->nsym ? o->nsym : 1);
    for (size_t i = 0; i < o->nsec; i++)
        sec_name_off[i] = strtab_intern(&st, &strblob, o->secs[i].name);
    for (size_t i = 0; i < o->nsym; i++)
        sym_name_off[i] = strtab_intern(&st, &strblob, o->syms[i].name);

    // 2. Layout: header | shdrs | symtab | strtab | relocs | payloads.
    uint64_t off = CM_CMO_HDR_SIZE;
    uint64_t shdr_off = off;                       off += (uint64_t)o->nsec * CM_CMO_SHDR_SIZE;
    uint64_t sym_off  = off;                       off += (uint64_t)o->nsym * CM_CMO_SYM_SIZE;
    uint64_t str_off  = off;                       off += strblob.len;
    // reloc tables (8-aligned start), per section in order
    off = (off + 7) & ~UINT64_C(7);
    uint64_t reloc_base = off;
    uint64_t *sec_reloc_off = CM_ARENA_NEW_N(scratch, uint64_t, o->nsec ? o->nsec : 1);
    for (size_t i = 0; i < o->nsec; i++) {
        if (o->secs[i].nreloc) {
            sec_reloc_off[i] = off;
            off += (uint64_t)o->secs[i].nreloc * CM_CMO_REL_SIZE;
        } else {
            sec_reloc_off[i] = 0;
        }
    }
    (void)reloc_base;
    // payloads (each 16-aligned)
    uint64_t *sec_payload_off = CM_ARENA_NEW_N(scratch, uint64_t, o->nsec ? o->nsec : 1);
    for (size_t i = 0; i < o->nsec; i++) {
        const cm_section *s = &o->secs[i];
        if (s->kind == CM_SEC_NOBITS || s->size == 0) { sec_payload_off[i] = 0; continue; }
        off = (off + 15) & ~UINT64_C(15);
        sec_payload_off[i] = off;
        off += s->size;
    }
    uint64_t file_size = off;

    // 3. Emit.
    cm_bytes b; cm_bytes_init(&b, scratch);
    cm_bytes_reserve(&b, file_size);

    // header
    cm_put_u32le(&b, CM_CMO_MAGIC);
    cm_put_u16le(&b, CM_CMO_VERSION);
    cm_put_u8(&b, (uint8_t)o->arch);
    cm_put_u8(&b, (uint8_t)o->kind);
    cm_put_u8(&b, (uint8_t)CM_BYTEORDER_LE);
    cm_bytes_zero(&b, 3);                       // reserved0
    cm_put_u32le(&b, o->fmt_flags);
    cm_put_u64le(&b, shdr_off);
    cm_put_u32le(&b, (uint32_t)o->nsec);
    cm_put_u32le(&b, CM_CMO_SHDR_SIZE);
    cm_put_u64le(&b, sym_off);
    cm_put_u32le(&b, (uint32_t)o->nsym);
    cm_put_u32le(&b, CM_CMO_SYM_SIZE);
    cm_put_u64le(&b, str_off);
    cm_put_u64le(&b, strblob.len);
    cm_put_u64le(&b, file_size);
    cm_bytes_zero(&b, 8);                        // reserved1

    // shdrs
    for (size_t i = 0; i < o->nsec; i++) {
        const cm_section *s = &o->secs[i];
        cm_put_u64le(&b, sec_name_off[i]);
        cm_put_u64le(&b, sec_payload_off[i]);
        cm_put_u64le(&b, s->size);
        cm_put_u64le(&b, s->vaddr);
        cm_put_u32le(&b, s->align ? s->align : 1);
        cm_put_u32le(&b, s->entsize);
        cm_put_u8(&b, (uint8_t)s->kind);
        cm_bytes_zero(&b, 3);
        cm_put_u32le(&b, s->flags);
        cm_put_u64le(&b, sec_reloc_off[i]);
        cm_put_u32le(&b, (uint32_t)s->nreloc);
        cm_put_u32le(&b, s->group_id);
    }
    // symtab
    for (size_t i = 0; i < o->nsym; i++) {
        const cm_symbol *s = &o->syms[i];
        cm_put_u64le(&b, sym_name_off[i]);
        cm_put_u64le(&b, s->value);
        cm_put_u64le(&b, s->size);
        cm_put_u32le(&b, s->section);
        cm_put_u8(&b, (uint8_t)s->bind);
        cm_put_u8(&b, (uint8_t)s->type);
        cm_put_u8(&b, (uint8_t)s->vis);
        cm_put_u8(&b, 0);
    }
    // strtab
    cm_bytes_write(&b, strblob.data, strblob.len);
    // relocs (8-aligned)
    put_pad_to(&b, 8);
    for (size_t i = 0; i < o->nsec; i++) {
        const cm_section *s = &o->secs[i];
        for (size_t r = 0; r < s->nreloc; r++) {
            cm_put_u64le(&b, s->relocs[r].offset);
            cm_put_u32le(&b, s->relocs[r].sym);
            cm_put_u32le(&b, (uint32_t)s->relocs[r].kind);
            cm_put_i64le(&b, s->relocs[r].addend);
        }
    }
    // payloads (16-aligned)
    for (size_t i = 0; i < o->nsec; i++) {
        const cm_section *s = &o->secs[i];
        if (s->kind == CM_SEC_NOBITS || s->size == 0) continue;
        put_pad_to(&b, 16);
        cm_bytes_write(&b, s->data, s->size);
    }

    if (b.len != file_size) { *err = "cmo: internal layout size mismatch"; return CM_E_VERIFY; }
    *out_data = b.data;
    *out_len  = b.len;
    return CM_OBJ_OK;
}

// ============================ READER =========================================

cm_obj_status cm_cmo_read(const uint8_t *buf, size_t len, cm_arena *into,
                          cm_obj **out, const char **err) {
    *err = nullptr;
    if (len < CM_CMO_HDR_SIZE) { *err = "cmo: truncated header"; return CM_E_TRUNCATED; }
    if (ld32(buf) != CM_CMO_MAGIC) { *err = "cmo: bad magic"; return CM_E_BADMAGIC; }
    uint16_t ver = ld16(buf + 4);
    if (ver != CM_CMO_VERSION) { *err = "cmo: version mismatch"; return CM_E_VERSION; }

    uint8_t arch = buf[6], kind = buf[7], bo = buf[8];
    if (bo != CM_BYTEORDER_LE) { *err = "cmo: non-LE unsupported"; return CM_E_UNSUPPORTED; }
    uint32_t fmt_flags = ld32(buf + 12);
    uint64_t shdr_off = ld64(buf + 16);
    uint32_t nsec = ld32(buf + 24), shent = ld32(buf + 28);
    uint64_t sym_off = ld64(buf + 32);
    uint32_t nsym = ld32(buf + 40), syment = ld32(buf + 44);
    uint64_t str_off = ld64(buf + 48), str_size = ld64(buf + 56);
    uint64_t file_size = ld64(buf + 64);

    if (shent != CM_CMO_SHDR_SIZE || syment != CM_CMO_SYM_SIZE) {
        *err = "cmo: bad entsize"; return CM_E_MALFORMED;
    }
    if (file_size != len) { *err = "cmo: file_size mismatch"; return CM_E_MALFORMED; }

    // bounds
    if (shdr_off + (uint64_t)nsec * CM_CMO_SHDR_SIZE > len ||
        sym_off + (uint64_t)nsym * CM_CMO_SYM_SIZE > len ||
        str_off + str_size > len) {
        *err = "cmo: table out of bounds"; return CM_E_TRUNCATED;
    }
    if (str_size == 0 || buf[str_off] != 0 || buf[str_off + str_size - 1] != 0) {
        *err = "cmo: malformed strtab"; return CM_E_MALFORMED;
    }

    cm_obj *o = cm_obj_new(into, (cm_arch)arch, (cm_obj_kind)kind);
    o->format = CM_FMT_CMO;
    o->fmt_flags = fmt_flags;

    // strtab accessor
    const char *strbase = (const char *)(buf + str_off);
    #define STR(off) ((off) < str_size ? strbase + (off) : "")

    // sections
    o->secs = nsec ? CM_ARENA_NEW_N(into, cm_section, nsec) : nullptr;
    o->nsec = nsec;
    for (uint32_t i = 0; i < nsec; i++) {
        const uint8_t *p = buf + shdr_off + (uint64_t)i * CM_CMO_SHDR_SIZE;
        cm_section *s = &o->secs[i];
        memset(s, 0, sizeof *s);
        uint64_t noff = ld64(p);
        s->name = cm_arena_strdup(into, STR(noff));
        uint64_t poff = ld64(p + 8);
        s->size = ld64(p + 16);
        s->vaddr = ld64(p + 24);
        s->align = ld32(p + 32);
        s->entsize = ld32(p + 36);
        s->kind = (cm_sec_kind)p[40];
        s->flags = ld32(p + 44);
        uint64_t roff = ld64(p + 48);
        uint32_t rcount = ld32(p + 56);
        s->group_id = ld32(p + 60);
        if (s->kind != CM_SEC_NOBITS && s->size) {
            if (poff + s->size > len) { *err = "cmo: payload OOB"; return CM_E_TRUNCATED; }
            s->data = cm_arena_memdup(into, buf + poff, s->size, 1);
        }
        if (rcount) {
            if (roff + (uint64_t)rcount * CM_CMO_REL_SIZE > len) {
                *err = "cmo: reloc OOB"; return CM_E_TRUNCATED;
            }
            s->relocs = CM_ARENA_NEW_N(into, cm_reloc, rcount);
            s->nreloc = rcount;
            for (uint32_t r = 0; r < rcount; r++) {
                const uint8_t *rp = buf + roff + (uint64_t)r * CM_CMO_REL_SIZE;
                s->relocs[r].offset = ld64(rp);
                s->relocs[r].sym = ld32(rp + 8);
                s->relocs[r].kind = (cm_reloc_kind)ld32(rp + 12);
                s->relocs[r].addend = (int64_t)ld64(rp + 16);
            }
        }
    }

    // symbols
    o->syms = nsym ? CM_ARENA_NEW_N(into, cm_symbol, nsym) : nullptr;
    o->nsym = nsym;
    for (uint32_t i = 0; i < nsym; i++) {
        const uint8_t *p = buf + sym_off + (uint64_t)i * CM_CMO_SYM_SIZE;
        cm_symbol *s = &o->syms[i];
        memset(s, 0, sizeof *s);
        s->name = cm_arena_strdup(into, STR(ld64(p)));
        s->value = ld64(p + 8);
        s->size = ld64(p + 16);
        s->section = ld32(p + 24);
        s->bind = (cm_bind)p[28];
        s->type = (cm_sym_type)p[29];
        s->vis = (cm_vis)p[30];
        s->is_defined = (s->section != CM_SHN_UNDEF);
    }
    #undef STR

    *out = o;
    return CM_OBJ_OK;
}
