// cm_archive.c — System V / GNU `ar` archive reader + writer (docs/08 §7).

#include "cm_archive.h"

#include <string.h>

#include "cm_object.h"
#include "cm_vector.h"

// ---------------------------------------------------------------------------
// Small ASCII helpers (no libc locale dependence; deterministic).
// ---------------------------------------------------------------------------

// Parse a left-justified, space-padded decimal field of `n` bytes. Trailing
// spaces and an optional trailing '/' (GNU name terminator) stop the scan.
static uint64_t ar_field_dec(const char *p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) {
        char c = p[i];
        if (c < '0' || c > '9') break;
        v = v * 10u + (uint64_t)(c - '0');
    }
    return v;
}

// Big-endian 32-bit store (the SysV symbol index is big-endian on disk).
static void be32_store(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

static uint32_t be32_load(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

bool cm_archive_sniff(const uint8_t *buf, size_t len) {
    if (len < CM_AR_MAGIC_LEN) return false;
    return memcmp(buf, CM_AR_MAGIC, CM_AR_MAGIC_LEN) == 0 ||
           memcmp(buf, CM_AR_THIN_MAGIC, CM_AR_MAGIC_LEN) == 0;
}

// Intern a trimmed copy of [s, s+n) into the arena (drops trailing spaces and a
// single trailing '/'), NUL-terminated.
static const char *ar_name_dup(cm_arena *a, const char *s, size_t n) {
    while (n > 0 && (s[n - 1] == ' ')) n--;
    if (n > 0 && s[n - 1] == '/') n--;   // GNU short-name terminator
    char *out = cm_arena_alloc(a, n + 1, 1);
    memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

// ---------------------------------------------------------------------------
// Reader.
// ---------------------------------------------------------------------------

cm_status cm_archive_read(const uint8_t *buf, size_t len, const char *base_dir,
                          cm_arena *arena, cm_archive *out) {
    if (!cm_archive_sniff(buf, len)) return CM_ERR_PARSE;
    bool thin = memcmp(buf, CM_AR_THIN_MAGIC, CM_AR_MAGIC_LEN) == 0;
    *out = (cm_archive){ .thin = thin };

    size_t pos = CM_AR_MAGIC_LEN;
    const char *longnames = nullptr;   // "//" member contents
    size_t longnames_len = 0;

    cm_vec members;  cm_vec_init(&members, sizeof(cm_ar_member), arena);

    while (pos + CM_AR_HDR_SIZE <= len) {
        const char *h = (const char *)(buf + pos);
        // Member header layout: name[16] mtime[12] uid[6] gid[6] mode[8]
        // size[10] magic[2]="`\n".
        uint64_t msize = ar_field_dec(h + 48, 10);
        uint64_t hdr_off = pos;
        size_t data_off = pos + CM_AR_HDR_SIZE;
        if (data_off > len) return CM_ERR_PARSE;
        // For thin archives the member data is not inline (size is the real
        // size but no bytes follow except for the special // member).
        const uint8_t *mdata = buf + data_off;

        // Resolve member name.
        const char *raw = h;          // 16 bytes
        const char *name = nullptr;
        const char *thin_path = nullptr;
        if (raw[0] == '/' && raw[1] == '/') {
            // Long-name table: record it, do not surface as a member.
            longnames = (const char *)mdata;
            longnames_len = (size_t)msize;
        } else if (raw[0] == '/' && (raw[1] == ' ' || raw[1] == '\0')) {
            // Leading "/" : the symbol index member. We re-derive symbols from
            // members at write time, so skip it on read.
        } else if (raw[0] == '/' && raw[1] >= '0' && raw[1] <= '9') {
            // GNU extended name: "/<offset>" into the long-name table.
            uint64_t lno = ar_field_dec(raw + 1, 15);
            if (longnames && lno < longnames_len) {
                const char *ln = longnames + lno;
                size_t l = 0;
                while (lno + l < longnames_len && ln[l] != '\n' && ln[l] != '\0')
                    l++;
                name = ar_name_dup(arena, ln, l);
            } else {
                name = ar_name_dup(arena, raw, 16);
            }
        } else {
            name = ar_name_dup(arena, raw, 16);
        }

        if (name) {
            if (thin) {
                // Build the on-disk path: "<base_dir>/<name>" (name may itself
                // be relative or absolute; we keep it verbatim if absolute).
                const char *bd = base_dir ? base_dir : ".";
                if (name[0] == '/') {
                    thin_path = name;
                } else {
                    size_t bl = strlen(bd), nl = strlen(name);
                    char *p = cm_arena_alloc(arena, bl + 1 + nl + 1, 1);
                    memcpy(p, bd, bl);
                    p[bl] = '/';
                    memcpy(p + bl + 1, name, nl + 1);
                    thin_path = p;
                }
            }
            cm_ar_member m = {
                .name = name,
                .data = thin ? nullptr : mdata,
                .size = (size_t)msize,
                .offset = hdr_off,
                .path = thin_path,
            };
            cm_vec_push_value(&members, &m);
        }

        // Advance: thin members carry no inline data; all members 2-aligned.
        size_t step = thin ? 0 : (size_t)msize;
        // The "//" long-name member and the symbol index DO carry inline data
        // even in a thin archive.
        if (thin && (raw[0] == '/'))
            step = (size_t)msize;
        pos = data_off + step;
        if (pos & 1u) pos++;   // members are aligned to even boundaries
    }

    out->members = (cm_ar_member *)members.data;
    out->nmember = members.len;
    return CM_OK;
}

// ---------------------------------------------------------------------------
// Writer.
// ---------------------------------------------------------------------------

// Write a single member header into the byte vector. Fields are space-padded
// ASCII; mtime/uid/gid = 0, mode = 100644 (octal), all for determinism.
static void ar_emit_header(cm_vec *out, const char *name, uint64_t size) {
    char hdr[CM_AR_HDR_SIZE];
    memset(hdr, ' ', sizeof hdr);

    size_t nl = strlen(name);
    if (nl > 16) nl = 16;
    memcpy(hdr, name, nl);

    // mtime[12] @16, uid[6] @28, gid[6] @34 — all "0". mode[8] @40 = "100644".
    hdr[16] = '0';
    hdr[28] = '0';
    hdr[34] = '0';
    memcpy(hdr + 40, "100644", 6);

    // size[10] @48, decimal.
    char num[16];
    int k = 0;
    if (size == 0) num[k++] = '0';
    else { char tmp[16]; int t = 0; uint64_t v = size;
           while (v) { tmp[t++] = (char)('0' + (v % 10)); v /= 10; }
           while (t) num[k++] = tmp[--t]; }
    memcpy(hdr + 48, num, (size_t)k);

    // magic[2] @58 = "`\n".
    hdr[58] = '`';
    hdr[59] = '\n';

    for (size_t i = 0; i < CM_AR_HDR_SIZE; i++)
        CM_VEC_PUSH(out, uint8_t, (uint8_t)hdr[i]);
}

static void ar_emit_bytes(cm_vec *out, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) CM_VEC_PUSH(out, uint8_t, p[i]);
}

// A (symbol-name, member-index) pair for the sorted index.
typedef struct { const char *name; size_t member; } ar_symref;

static int ar_symref_cmp(const void *a, const void *b, void *ctx) {
    (void)ctx;
    const ar_symref *x = a, *y = b;
    int c = strcmp(x->name, y->name);
    if (c) return c;
    if (x->member < y->member) return -1;
    if (x->member > y->member) return 1;
    return 0;
}

cm_status cm_archive_write(const cm_ar_input *members, size_t n, bool thin,
                           bool with_index, cm_arena *arena,
                           const uint8_t **out_data, size_t *out_len) {
    cm_vec out;  cm_vec_init(&out, sizeof(uint8_t), arena);
    ar_emit_bytes(&out, (const uint8_t *)(thin ? CM_AR_THIN_MAGIC : CM_AR_MAGIC),
                  CM_AR_MAGIC_LEN);

    // --- Long-name table: any name > 16 bytes (or, for GNU, ending in '/' we
    // always store names with a trailing '/' if short, "/<off>" if long). For
    // simplicity and external compat we use the GNU "//" table for long names.
    cm_vec longtab;  cm_vec_init(&longtab, sizeof(uint8_t), arena);
    size_t *name_loff = CM_ARENA_NEW_N(arena, size_t, n ? n : 1);
    bool *name_long = CM_ARENA_NEW_N(arena, bool, n ? n : 1);
    for (size_t i = 0; i < n; i++) {
        const char *nm = thin ? (members[i].path ? members[i].path
                                                  : members[i].name)
                              : members[i].name;
        size_t l = strlen(nm);
        // GNU short names get a trailing '/'; if name+'/' exceeds 16 it is long.
        if (l + 1 > 16 || thin) {
            name_long[i] = true;
            name_loff[i] = longtab.len;
            ar_emit_bytes(&longtab, (const uint8_t *)nm, l);
            CM_VEC_PUSH(&longtab, uint8_t, (uint8_t)'/');
            CM_VEC_PUSH(&longtab, uint8_t, (uint8_t)'\n');
        } else {
            name_long[i] = false;
            name_loff[i] = 0;
        }
    }

    // --- Symbol index: read each member, collect defined globals → member idx.
    // We must know member *offsets*, which depend on the index size, which
    // depends on the symbol set: classic two-pass. Pass 1 builds the symbol
    // list and computes the index member size; pass 2 lays out and patches.
    cm_vec symrefs;  cm_vec_init(&symrefs, sizeof(ar_symref), arena);
    size_t strtab_len = 0;
    if (with_index) {
        for (size_t i = 0; i < n; i++) {
            const uint8_t *mdata = members[i].data;
            size_t msz = members[i].size;
            if (!mdata || msz == 0) continue;
            cm_obj *o = nullptr;
            // Best-effort: members that are not objects (e.g. text) are skipped.
            if (cm_obj_read(mdata, msz, arena, nullptr, &o) != CM_OK || !o)
                continue;
            for (size_t s = 0; s < o->nsym; s++) {
                const cm_symbol *sy = &o->syms[s];
                if (!sy->is_defined) continue;
                if (sy->bind != CM_BIND_GLOBAL && sy->bind != CM_BIND_WEAK)
                    continue;
                if (!sy->name || sy->name[0] == '\0') continue;
                ar_symref r = { sy->name, i };
                cm_vec_push_value(&symrefs, &r);
                strtab_len += strlen(sy->name) + 1;
            }
        }
        CM_TRY(cm_vec_sort(&symrefs, ar_symref_cmp, nullptr));
    }

    size_t nsym = symrefs.len;
    // Index member payload: count(4) + nsym*4 offsets + string table, even-pad.
    size_t index_payload = with_index ? (4 + nsym * 4 + strtab_len) : 0;
    size_t index_payload_pad = index_payload + (index_payload & 1u);

    // Long-name table payload, even-padded.
    size_t longtab_pad = longtab.len + (longtab.len & 1u);

    // Compute the offset of each member's *header* in the final file.
    uint64_t cursor = CM_AR_MAGIC_LEN;
    if (with_index) cursor += CM_AR_HDR_SIZE + index_payload_pad;
    if (longtab.len) cursor += CM_AR_HDR_SIZE + longtab_pad;
    uint64_t *member_off = CM_ARENA_NEW_N(arena, uint64_t, n ? n : 1);
    {
        uint64_t c = cursor;
        for (size_t i = 0; i < n; i++) {
            member_off[i] = c;
            size_t msz = thin ? 0 : members[i].size;
            c += CM_AR_HDR_SIZE + msz + (msz & 1u);
        }
    }

    // --- Emit the symbol index member ("/").
    if (with_index) {
        ar_emit_header(&out, "/", index_payload);
        uint8_t cnt[4]; be32_store(cnt, (uint32_t)nsym);
        ar_emit_bytes(&out, cnt, 4);
        CM_VEC_FOREACH(&symrefs, ar_symref, r) {
            uint8_t off[4];
            be32_store(off, (uint32_t)member_off[r->member]);
            ar_emit_bytes(&out, off, 4);
        }
        CM_VEC_FOREACH(&symrefs, ar_symref, r) {
            size_t l = strlen(r->name);
            ar_emit_bytes(&out, (const uint8_t *)r->name, l + 1);
        }
        if (index_payload & 1u) CM_VEC_PUSH(&out, uint8_t, (uint8_t)'\n');
        (void)be32_load;  // reserved for the reader/round-trip path
    }

    // --- Emit the long-name table member ("//").
    if (longtab.len) {
        ar_emit_header(&out, "//", longtab.len);
        ar_emit_bytes(&out, (const uint8_t *)longtab.data, longtab.len);
        if (longtab.len & 1u) CM_VEC_PUSH(&out, uint8_t, (uint8_t)'\n');
    }

    // --- Emit each member.
    for (size_t i = 0; i < n; i++) {
        char hname[20];
        if (name_long[i]) {
            // "/<offset>" into the long-name table.
            char num[16]; int k = 0; size_t v = name_loff[i];
            if (v == 0) num[k++] = '0';
            else { char tmp[16]; int t = 0; while (v) { tmp[t++] = (char)('0' + v % 10); v /= 10; }
                   while (t) num[k++] = tmp[--t]; }
            hname[0] = '/';
            memcpy(hname + 1, num, (size_t)k);
            hname[1 + k] = '\0';
        } else {
            size_t l = strlen(members[i].name);
            if (l > 15) l = 15;
            memcpy(hname, members[i].name, l);
            hname[l] = '/';      // GNU short-name terminator
            hname[l + 1] = '\0';
        }
        size_t msz = thin ? 0 : members[i].size;
        ar_emit_header(&out, hname, members[i].size);
        if (!thin) {
            ar_emit_bytes(&out, members[i].data, members[i].size);
            if (msz & 1u) CM_VEC_PUSH(&out, uint8_t, (uint8_t)'\n');
        }
    }

    *out_data = (const uint8_t *)out.data;
    *out_len = out.len;
    return CM_OK;
}
