// cm_hashmap.c — open-addressing map with linear probing and backward-shift
// deletion (docs/02 §3.3).
//
// Layout: a power-of-two slot table. Each slot holds a small header (hash, key
// pointer/length, occupancy) plus an inline value payload. Key bytes are copied
// into map-owned storage so the caller's key buffer need not outlive the call.
// Physical slot order is hash-dependent and therefore NEVER exposed (docs/02
// §3.1): the only ordered views walk a parallel insertion-order index or sort an
// extracted snapshot with a caller comparator.
//
// Hashing is FNV-1a with a FIXED seed (docs/02 §3.6 C3): no per-run
// randomization, so lookups are reproducible. The hash never reaches output.

#include "cm_hashmap.h"

#include <stdint.h>
#include <string.h>

#include "cm_platform.h"
#include "cm_panic.h"
#include "cm_sort.h"

// Fixed FNV-1a 64-bit constants (matches the build tool's vendored hash).
#define CM_FNV_OFFSET ((uint64_t)1469598103934665603u)
#define CM_FNV_PRIME  ((uint64_t)1099511628211u)

#define CM_MAP_MIN_CAP   ((size_t)8)     // power of two
#define CM_MAP_MAX_LOAD_N 3              // grow when load > 3/4
#define CM_MAP_MAX_LOAD_D 4

typedef struct {
    uint64_t hash;     // cached key hash (0 reserved? no — `used` tracks state)
    void    *key;      // map-owned copy of the key bytes
    size_t   key_len;
    bool     used;     // slot occupied
} cm_map_slot;

struct cm_map {
    cm_arena      *arena;        // nullptr ⇒ heap-backed
    cm_map_keykind kk;
    size_t         value_size;
    size_t         count;        // live entries
    size_t         cap;          // slot count (power of two)
    cm_map_slot   *slots;        // cap slot headers
    unsigned char *values;       // cap * value_size payload bytes
    // Insertion-order index: slot indices in the order keys were first inserted.
    bool           track_order;
    size_t        *order;        // track_order ? array of slot indices : nullptr
    size_t         order_len;
    size_t         order_cap;
};

// --- small allocation helpers (route arena vs OS) ---------------------------
static void *cm_map_alloc(cm_map *m, size_t bytes) {
    if (bytes == 0) return nullptr;
    if (m->arena) return cm_arena_alloc(m->arena, bytes, alignof(max_align_t));
    void *p = cm_os_alloc(bytes);
    if (!p) cm_panic("out of memory (hashmap)");
    return p;
}
static void *cm_map_calloc(cm_map *m, size_t bytes) {
    void *p = cm_map_alloc(m, bytes);
    if (p) memset(p, 0, bytes);
    return p;
}
static void cm_map_free_raw(cm_map *m, void *p, size_t bytes) {
    if (!m->arena && p) cm_os_free(p, bytes);
}

static uint64_t cm_map_hash(const void *key, size_t len) {
    const unsigned char *p = (const unsigned char *)key;
    uint64_t h = CM_FNV_OFFSET;
    for (size_t i = 0; i < len; i++) { h ^= p[i]; h *= CM_FNV_PRIME; }
    return h;
}

[[nodiscard]] cm_map *cm_map_create(cm_arena *arena, cm_map_keykind kk,
                                    size_t value_size,
                                    bool track_insertion_order) {
    cm_map *m;
    if (arena) {
        m = (cm_map *)cm_arena_alloc(arena, sizeof *m, alignof(cm_map));
    } else {
        m = (cm_map *)cm_os_alloc(sizeof *m);
        if (!m) cm_panic("out of memory (hashmap header)");
    }
    m->arena = arena;
    m->kk = kk;
    m->value_size = value_size;
    m->count = 0;
    m->cap = CM_MAP_MIN_CAP;
    m->track_order = track_insertion_order;
    m->order = nullptr;
    m->order_len = 0;
    m->order_cap = 0;
    m->slots = (cm_map_slot *)cm_map_calloc(m, m->cap * sizeof(cm_map_slot));
    m->values = value_size ? (unsigned char *)cm_map_calloc(m, m->cap * value_size)
                           : nullptr;
    if (track_insertion_order) {
        m->order_cap = CM_MAP_MIN_CAP;
        m->order = (size_t *)cm_map_alloc(m, m->order_cap * sizeof(size_t));
    }
    return m;
}

void cm_map_destroy(cm_map *m) {
    if (!m || m->arena) return;  // arena-backed maps die with the arena
    cm_map_free_raw(m, m->slots, m->cap * sizeof(cm_map_slot));
    if (m->values) cm_map_free_raw(m, m->values, m->cap * m->value_size);
    if (m->order) cm_map_free_raw(m, m->order, m->order_cap * sizeof(size_t));
    cm_os_free(m, sizeof *m);
}

// Find the slot index for `key` (occupied match) or the insertion slot (free).
// Returns the index and sets *found.
static size_t cm_map_probe(const cm_map *m, const void *key, size_t key_len,
                           uint64_t h, bool *found) {
    size_t mask = m->cap - 1;
    size_t i = (size_t)h & mask;
    for (;;) {
        const cm_map_slot *s = &m->slots[i];
        if (!s->used) { *found = false; return i; }
        if (s->hash == h && s->key_len == key_len &&
            memcmp(s->key, key, key_len) == 0) {
            *found = true;
            return i;
        }
        i = (i + 1) & mask;
    }
}

static void cm_map_grow(cm_map *m);

static void cm_order_push(cm_map *m, size_t slot_index) {
    if (!m->track_order) return;
    if (m->order_len == m->order_cap) {
        size_t new_cap = m->order_cap ? m->order_cap * 2 : CM_MAP_MIN_CAP;
        size_t *no = (size_t *)cm_map_alloc(m, new_cap * sizeof(size_t));
        if (m->order_len) memcpy(no, m->order, m->order_len * sizeof(size_t));
        cm_map_free_raw(m, m->order, m->order_cap * sizeof(size_t));
        m->order = no;
        m->order_cap = new_cap;
    }
    m->order[m->order_len++] = slot_index;
}

[[nodiscard]] void *cm_map_get(const cm_map *m, const void *key, size_t key_len) {
    if (!m || m->count == 0) return nullptr;
    uint64_t h = cm_map_hash(key, key_len);
    bool found = false;
    size_t i = cm_map_probe(m, key, key_len, h, &found);
    if (!found) return nullptr;
    return m->value_size ? (m->values + i * m->value_size) : (void *)&m->slots[i];
}

[[nodiscard]] void *cm_map_put(cm_map *m, const void *key, size_t key_len,
                               bool *inserted) {
    if (!m) cm_panic("map_put on null map");
    if ((m->count + 1) * CM_MAP_MAX_LOAD_D > m->cap * CM_MAP_MAX_LOAD_N) {
        cm_map_grow(m);
    }
    uint64_t h = cm_map_hash(key, key_len);
    bool found = false;
    size_t i = cm_map_probe(m, key, key_len, h, &found);
    if (found) {
        if (inserted) *inserted = false;
        return m->value_size ? (m->values + i * m->value_size)
                             : (void *)&m->slots[i];
    }
    // New entry: copy the key into map-owned storage.
    cm_map_slot *s = &m->slots[i];
    void *kc = cm_map_alloc(m, key_len ? key_len : 1);
    if (key_len) memcpy(kc, key, key_len);
    s->used = true;
    s->hash = h;
    s->key = kc;
    s->key_len = key_len;
    m->count++;
    cm_order_push(m, i);
    if (inserted) *inserted = true;
    void *val = m->value_size ? (m->values + i * m->value_size) : (void *)s;
    if (m->value_size) memset(val, 0, m->value_size);
    return val;
}

// Grow doubles capacity and rehashes. Because backward-shift deletion keeps the
// table compact, a full rebuild is the simplest correct rehash. The insertion-
// order index stores slot indices, so it is rebuilt in lockstep to stay valid.
static void cm_map_grow(cm_map *m) {
    size_t old_cap = m->cap;
    cm_map_slot *old_slots = m->slots;
    unsigned char *old_values = m->values;
    size_t *old_order = m->order;
    size_t old_order_len = m->order_len;

    m->cap = old_cap * 2;
    m->slots = (cm_map_slot *)cm_map_calloc(m, m->cap * sizeof(cm_map_slot));
    m->values = m->value_size
                    ? (unsigned char *)cm_map_calloc(m, m->cap * m->value_size)
                    : nullptr;

    // Rebuild the order index by re-inserting in the original insertion order so
    // insertion-order iteration is preserved exactly across a grow.
    size_t *new_order = nullptr;
    if (m->track_order) {
        new_order = (size_t *)cm_map_alloc(m, m->order_cap * sizeof(size_t));
    }
    m->order = new_order;
    m->order_len = 0;

    size_t mask = m->cap - 1;
    if (m->track_order) {
        for (size_t k = 0; k < old_order_len; k++) {
            cm_map_slot *os = &old_slots[old_order[k]];
            size_t i = (size_t)os->hash & mask;
            while (m->slots[i].used) i = (i + 1) & mask;
            m->slots[i] = *os;
            if (m->value_size) {
                memcpy(m->values + i * m->value_size,
                       old_values + old_order[k] * m->value_size, m->value_size);
            }
            m->order[m->order_len++] = i;
        }
    } else {
        for (size_t k = 0; k < old_cap; k++) {
            cm_map_slot *os = &old_slots[k];
            if (!os->used) continue;
            size_t i = (size_t)os->hash & mask;
            while (m->slots[i].used) i = (i + 1) & mask;
            m->slots[i] = *os;
            if (m->value_size) {
                memcpy(m->values + i * m->value_size,
                       old_values + k * m->value_size, m->value_size);
            }
        }
    }

    cm_map_free_raw(m, old_slots, old_cap * sizeof(cm_map_slot));
    if (old_values) cm_map_free_raw(m, old_values, old_cap * m->value_size);
    if (old_order) cm_map_free_raw(m, old_order, m->order_cap * sizeof(size_t));
}

bool cm_map_remove(cm_map *m, const void *key, size_t key_len) {
    if (!m || m->count == 0) return false;
    // Removal is unsupported once insertion-order tracking is on, because the
    // order index stores slot indices that backward-shift would invalidate.
    // Callers needing both should rebuild instead (no current need; docs/02 §9
    // lists churn tests only for the untracked map).
    if (m->track_order) cm_panic("map_remove on an insertion-ordered map");

    uint64_t h = cm_map_hash(key, key_len);
    bool found = false;
    size_t i = cm_map_probe(m, key, key_len, h, &found);
    if (!found) return false;

    // Backward-shift deletion: pull the following run back over the hole.
    size_t mask = m->cap - 1;
    size_t hole = i;
    for (;;) {
        size_t next = (hole + 1) & mask;
        cm_map_slot *ns = &m->slots[next];
        if (!ns->used) break;
        size_t ideal = (size_t)ns->hash & mask;
        // Can ns move back into hole? Only if hole is "between" ideal and next.
        bool can_move;
        if (next >= ideal) can_move = (hole >= ideal && hole < next);
        else               can_move = (hole >= ideal || hole < next);
        if (!can_move) break;
        m->slots[hole] = *ns;
        if (m->value_size) {
            memcpy(m->values + hole * m->value_size,
                   m->values + next * m->value_size, m->value_size);
        }
        hole = next;
    }
    m->slots[hole].used = false;
    m->slots[hole].key = nullptr;
    m->slots[hole].key_len = 0;
    m->slots[hole].hash = 0;
    m->count--;
    return true;
}

size_t cm_map_count(const cm_map *m) { return m ? m->count : 0; }

[[nodiscard]] void *cm_map_get_u64(const cm_map *m, uint64_t key) {
    uint8_t b[8];
    for (int i = 0; i < 8; i++) b[i] = (uint8_t)(key >> (8 * i));
    return cm_map_get(m, b, 8);
}

[[nodiscard]] void *cm_map_put_u64(cm_map *m, uint64_t key, bool *inserted) {
    uint8_t b[8];
    for (int i = 0; i < 8; i++) b[i] = (uint8_t)(key >> (8 * i));
    return cm_map_put(m, b, 8, inserted);
}

[[nodiscard]] cm_status cm_map_entries_insertion_order(const cm_map *m,
                                                       cm_vec *out) {
    if (!m || !out) return CM_ERR_INVALID_ARG;
    if (!m->track_order) return CM_ERR_UNSUPPORTED;
    for (size_t k = 0; k < m->order_len; k++) {
        size_t i = m->order[k];
        const cm_map_slot *s = &m->slots[i];
        cm_map_entry e = {
            .key = s->key,
            .key_len = s->key_len,
            .value = m->value_size ? (void *)(m->values + i * m->value_size)
                                   : nullptr,
        };
        cm_vec_push_value(out, &e);
    }
    return CM_OK;
}

// Adapter so the entry comparator (which takes cm_map_entry*) plugs into cm_sort
// (which takes void*). The user comparator pointer + ctx ride in this struct.
typedef struct {
    int (*cmp)(const cm_map_entry *, const cm_map_entry *, void *);
    void *ctx;
} cm_entry_cmp_ctx;

static int cm_entry_cmp_adapter(const void *a, const void *b, void *vctx) {
    const cm_entry_cmp_ctx *c = (const cm_entry_cmp_ctx *)vctx;
    return c->cmp((const cm_map_entry *)a, (const cm_map_entry *)b, c->ctx);
}

[[nodiscard]] cm_status cm_map_entries_sorted(
    const cm_map *m, cm_vec *out,
    int (*cmp)(const cm_map_entry *, const cm_map_entry *, void *ctx),
    void *ctx, cm_arena *scratch_arena) {
    if (!m || !out || !cmp) return CM_ERR_INVALID_ARG;

    size_t first = out->len;
    // Snapshot occupied slots in physical order (irrelevant — we sort next).
    for (size_t i = 0; i < m->cap; i++) {
        const cm_map_slot *s = &m->slots[i];
        if (!s->used) continue;
        cm_map_entry e = {
            .key = s->key,
            .key_len = s->key_len,
            .value = m->value_size ? (void *)(m->values + i * m->value_size)
                                   : nullptr,
        };
        cm_vec_push_value(out, &e);
    }
    size_t n = out->len - first;
    if (n < 2) return CM_OK;

    cm_entry_cmp_ctx adapter = { cmp, ctx };
    cm_map_entry *base = (cm_map_entry *)cm_vec_at(out, first);
    if (scratch_arena) {
        void *scratch = cm_arena_alloc(scratch_arena, n * sizeof(cm_map_entry),
                                       alignof(cm_map_entry));
        cm_sort_stable_buf(base, n, sizeof(cm_map_entry),
                           cm_entry_cmp_adapter, &adapter, scratch);
        return CM_OK;
    }
    return cm_sort_stable(base, n, sizeof(cm_map_entry),
                          cm_entry_cmp_adapter, &adapter);
}
