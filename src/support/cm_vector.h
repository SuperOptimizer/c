// cm_vector.h — growable, order-preserving dynamic array (docs/02 §3.2).
//
// A cm_vec is a classic dynamic array of fixed-size elements. It is the
// deterministic container by construction: iteration is index order, which is
// insertion order. Backing memory is either an arena (lifetime tied to the
// arena; cm_vec_free is a no-op) or the OS allocator (heap-backed; cm_vec_free
// releases it). Growth is geometric with a fixed factor (×2 from a floor of 8)
// so capacities are platform-independent (docs/02 §3.2).
//
// On OOM, growth aborts via the same fatal path as the arena (docs/02 §2.6):
// the support layer has no recovery story for allocation failure.
#ifndef CM_SUPPORT_CM_VECTOR_H
#define CM_SUPPORT_CM_VECTOR_H

#include <stddef.h>

#include "cm_arena.h"
#include "cm_sort.h"

typedef struct {
    void     *data;       // element storage (arena- or heap-backed)
    size_t    len;        // elements in use
    size_t    cap;        // capacity in elements
    size_t    elem_size;  // sizeof(T)
    cm_arena *arena;      // nullptr ⇒ heap-backed (cm_os_alloc/free)
} cm_vec;

// Initialize an empty vector. `arena` nullptr selects heap backing.
void  cm_vec_init(cm_vec *v, size_t elem_size, cm_arena *arena);

// Ensure capacity for at least `min_cap` elements (no-op if already large
// enough). Aborts on OOM.
void  cm_vec_reserve(cm_vec *v, size_t min_cap);

// Append space for one element and return a pointer to it (placement-init).
[[nodiscard]] void *cm_vec_push(cm_vec *v);

// Append a copy of *elem (elem_size bytes).
void  cm_vec_push_value(cm_vec *v, const void *elem);

// Element pointer at index `i`. Out-of-range is a programming error and aborts
// (the "bounds-checked in debug" of docs/02 §3.2, checked always here).
[[nodiscard]] void *cm_vec_at(const cm_vec *v, size_t i);

// Logical clear: len = 0, capacity retained.
void  cm_vec_clear(cm_vec *v);

// Release heap backing (no-op for arena-backed vectors). Leaves an empty,
// re-initializable vector.
void  cm_vec_free(cm_vec *v);

// Stable in-place sort of the elements (docs/02 §3.2/§3.5). Uses cm_sort, never
// host qsort; equal-key elements retain their input order.
[[nodiscard]] cm_status cm_vec_sort(cm_vec *v, cm_cmp_fn cmp, void *ctx);

// Typed wrappers (docs/02 §3.2).
#define CM_VEC_PUSH(v, T, expr) (*(T *)cm_vec_push(v) = (expr))
#define CM_VEC_AT(v, T, i)      (*(T *)cm_vec_at((v), (i)))
#define CM_VEC_FOREACH(v, T, it) \
    for (T *it = (T *)(v)->data, *cm__end = it + (v)->len; it != cm__end; ++it)

#endif // CM_SUPPORT_CM_VECTOR_H
