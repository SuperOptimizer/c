// cm_interner.c — string interner over the byte-keyed hash map (docs/02 §3.4).
//
// Implementation: a cm_map (CM_MAP_KEY_BYTES) maps key bytes -> cm_strid, and a
// cm_vec of records maps id -> (canonical pointer, length). Ids are assigned
// densely starting at 1 (0 is CM_STRID_NONE). All storage is arena-backed, so
// the interner and its strings die with the arena.
//
// Determinism: id assignment is first-encounter order (stable for a fixed input)
// and ids are never emitted as a sort key (docs/02 §3.4) — emission sorts by the
// canonical bytes returned by cm_intern_str.

#include "cm_interner.h"

#include <stdint.h>
#include <string.h>

#include "cm_hashmap.h"
#include "cm_panic.h"

// id -> canonical string record. ids index this vector at (id - 1).
typedef struct {
    const char *ptr;   // canonical, NUL-terminated, arena-owned
    size_t      len;   // length excluding the terminator
} cm_intern_rec;

struct cm_interner {
    cm_arena *arena;
    cm_map   *index;   // key bytes -> cm_strid (value_size == sizeof(cm_strid))
    cm_vec    recs;    // of cm_intern_rec, indexed by (id - 1)
};

[[nodiscard]] cm_interner *cm_interner_create(cm_arena *arena) {
    if (!arena) return nullptr;
    cm_interner *in = CM_ARENA_NEW(arena, cm_interner);
    in->arena = arena;
    in->index = cm_map_create(arena, CM_MAP_KEY_BYTES, sizeof(cm_strid),
                              /*track_insertion_order=*/false);
    cm_vec_init(&in->recs, sizeof(cm_intern_rec), arena);
    return in;
}

cm_strid cm_intern(cm_interner *in, const char *s, size_t len) {
    if (!in) cm_panic("intern on null interner");
    bool inserted = false;
    cm_strid *slot = (cm_strid *)cm_map_put(in->index, s, len, &inserted);
    if (!inserted) return *slot;

    // First encounter: copy the bytes (NUL-terminated) and assign the next id.
    if (in->recs.len >= (size_t)UINT32_MAX - 1) cm_panic("interner id space exhausted");
    char *copy = (char *)cm_arena_alloc(in->arena, len + 1, alignof(char));
    if (len) memcpy(copy, s, len);
    copy[len] = '\0';

    cm_strid id = (cm_strid)(in->recs.len + 1);   // dense, starts at 1
    cm_intern_rec rec = { .ptr = copy, .len = len };
    cm_vec_push_value(&in->recs, &rec);
    *slot = id;
    return id;
}

cm_strid cm_intern_cstr(cm_interner *in, const char *s) {
    return cm_intern(in, s, s ? strlen(s) : 0);
}

const char *cm_intern_str(const cm_interner *in, cm_strid id, size_t *len_out) {
    if (!in) cm_panic("intern_str on null interner");
    if (id == CM_STRID_NONE) {
        if (len_out) *len_out = 0;
        return "";
    }
    size_t idx = (size_t)id - 1;
    if (idx >= in->recs.len) cm_panic("intern_str id out of range");
    const cm_intern_rec *rec = (const cm_intern_rec *)cm_vec_at(&in->recs, idx);
    if (len_out) *len_out = rec->len;
    return rec->ptr;
}

size_t cm_interner_count(const cm_interner *in) {
    return in ? in->recs.len : 0;
}
