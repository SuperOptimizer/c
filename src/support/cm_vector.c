// cm_vector.c — growable dynamic array (docs/02 §3.2).
//
// Heap-backed vectors allocate via cm_os_alloc and grow by copy-and-free (there
// is no realloc in the OS seam, which is mmap-based). Arena-backed vectors also
// grow by copy: the old slab is simply abandoned in the arena and reclaimed when
// the arena is reset (the arena has no per-object free). Growth is geometric
// with a fixed factor so capacities are reproducible across hosts (docs/02 §3.2).

#include "cm_vector.h"

#include <stdint.h>
#include <string.h>

#include "cm_platform.h"
#include "cm_panic.h"

#define CM_VEC_MIN_CAP ((size_t)8)

void cm_vec_init(cm_vec *v, size_t elem_size, cm_arena *arena) {
    if (!v) cm_panic("vec_init on null vector");
    if (elem_size == 0) cm_panic("vec_init with zero element size");
    v->data = nullptr;
    v->len = 0;
    v->cap = 0;
    v->elem_size = elem_size;
    v->arena = arena;
}

// Allocate `cap` elements of backing storage from the right allocator.
static void *cm_vec_alloc_backing(cm_vec *v, size_t cap, size_t *out_bytes) {
    if (cap != 0 && v->elem_size > (size_t)-1 / cap) cm_panic("vec capacity overflow");
    size_t bytes = cap * v->elem_size;
    *out_bytes = bytes;
    if (v->arena) {
        return cm_arena_alloc(v->arena, bytes, alignof(max_align_t));
    }
    void *p = cm_os_alloc(bytes);
    if (!p) cm_panic("out of memory (vector)");
    return p;
}

void cm_vec_reserve(cm_vec *v, size_t min_cap) {
    if (!v) cm_panic("vec_reserve on null vector");
    if (min_cap <= v->cap) return;

    size_t new_cap = v->cap ? v->cap : CM_VEC_MIN_CAP;
    while (new_cap < min_cap) {
        size_t doubled = new_cap * 2;
        if (doubled < new_cap) { new_cap = min_cap; break; }  // overflow guard
        new_cap = doubled;
    }

    size_t new_bytes = 0;
    void *new_data = cm_vec_alloc_backing(v, new_cap, &new_bytes);
    if (v->len) memcpy(new_data, v->data, v->len * v->elem_size);

    if (!v->arena && v->data) {
        cm_os_free(v->data, v->cap * v->elem_size);
    }
    v->data = new_data;
    v->cap = new_cap;
}

[[nodiscard]] void *cm_vec_push(cm_vec *v) {
    if (!v) cm_panic("vec_push on null vector");
    if (v->len == v->cap) cm_vec_reserve(v, v->len + 1);
    void *slot = (unsigned char *)v->data + v->len * v->elem_size;
    v->len += 1;
    return slot;
}

void cm_vec_push_value(cm_vec *v, const void *elem) {
    void *slot = cm_vec_push(v);
    memcpy(slot, elem, v->elem_size);
}

[[nodiscard]] void *cm_vec_at(const cm_vec *v, size_t i) {
    if (!v) cm_panic("vec_at on null vector");
    if (i >= v->len) cm_panic("vec_at index out of range");
    return (unsigned char *)v->data + i * v->elem_size;
}

void cm_vec_clear(cm_vec *v) {
    if (v) v->len = 0;
}

void cm_vec_free(cm_vec *v) {
    if (!v) return;
    if (!v->arena && v->data) {
        cm_os_free(v->data, v->cap * v->elem_size);
    }
    v->data = nullptr;
    v->len = 0;
    v->cap = 0;
    // elem_size and arena are retained so the vector can be reused after free.
}

[[nodiscard]] cm_status cm_vec_sort(cm_vec *v, cm_cmp_fn cmp, void *ctx) {
    if (!v || !cmp) return CM_ERR_INVALID_ARG;
    if (v->len < 2) return CM_OK;
    // Stable sort via cm_sort (never host qsort, docs/02 §3.5). Scratch is taken
    // from the vector's arena when available so a hot arena-backed sort needs no
    // heap; otherwise cm_sort_stable allocates and frees its own buffer.
    if (v->arena) {
        void *scratch = cm_arena_alloc(v->arena, v->len * v->elem_size,
                                       alignof(max_align_t));
        cm_sort_stable_buf(v->data, v->len, v->elem_size, cmp, ctx, scratch);
        return CM_OK;
    }
    return cm_sort_stable(v->data, v->len, v->elem_size, cmp, ctx);
}
