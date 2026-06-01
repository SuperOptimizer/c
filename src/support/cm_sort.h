// cm_sort.h — our own STABLE, host-independent sort (docs/02 §3.5, §3.6 C4).
//
// We never use libc qsort: its order among equal elements is unspecified and
// implementation-dependent, which is nondeterministic across hosts. This is a
// bottom-up merge sort: stable, O(n log n), and identical on every host for the
// same input + comparator. The comparator takes an explicit ctx (qsort_r-style,
// docs/02 §3.5) so ordering state is never smuggled through a global.
#ifndef CM_SUPPORT_CM_SORT_H
#define CM_SUPPORT_CM_SORT_H

#include <stddef.h>

#include "cm_status.h"

// Comparator: returns <0, 0, >0 like strcmp. `ctx` is caller state, never global.
typedef int (*cm_cmp_fn)(const void *a, const void *b, void *ctx);

// Stable sort of `n` elements of `size` bytes at `base`. Uses `scratch` (must be
// at least n*size bytes) as merge buffer to stay allocation-free on hot paths.
void cm_sort_stable_buf(void *base, size_t n, size_t size,
                        cm_cmp_fn cmp, void *ctx, void *scratch);

// Convenience: allocates the scratch buffer internally (heap). Returns CM_OK,
// or CM_ERR_OOM if the scratch allocation fails (n*size bytes).
[[nodiscard]] cm_status cm_sort_stable(void *base, size_t n, size_t size,
                                       cm_cmp_fn cmp, void *ctx);

#endif // CM_SUPPORT_CM_SORT_H
