// cm_sort.c — bottom-up stable merge sort (docs/02 §3.5).
#include "cm_sort.h"

#include <stdlib.h>
#include <string.h>

// Merge two sorted runs src[lo,mid) and src[mid,hi) into dst[lo,hi). On equal
// keys the left element is taken first, which is what makes the sort STABLE.
static void cm_merge(unsigned char *src, unsigned char *dst,
                     size_t lo, size_t mid, size_t hi, size_t size,
                     cm_cmp_fn cmp, void *ctx) {
    size_t i = lo, j = mid, k = lo;
    while (i < mid && j < hi) {
        const void *a = src + i * size;
        const void *b = src + j * size;
        if (cmp(a, b, ctx) <= 0) {            // <= 0 keeps left first => stable
            memcpy(dst + k * size, a, size);
            i++;
        } else {
            memcpy(dst + k * size, b, size);
            j++;
        }
        k++;
    }
    while (i < mid) { memcpy(dst + k * size, src + i * size, size); i++; k++; }
    while (j < hi)  { memcpy(dst + k * size, src + j * size, size); j++; k++; }
}

void cm_sort_stable_buf(void *base, size_t n, size_t size,
                        cm_cmp_fn cmp, void *ctx, void *scratch) {
    if (n < 2) return;
    unsigned char *a = (unsigned char *)base;
    unsigned char *b = (unsigned char *)scratch;

    // Bottom-up: merge runs of width 1,2,4,... ping-ponging between a and b.
    bool in_a = true;
    for (size_t width = 1; width < n; width *= 2) {
        unsigned char *src = in_a ? a : b;
        unsigned char *dst = in_a ? b : a;
        for (size_t lo = 0; lo < n; lo += 2 * width) {
            size_t mid = lo + width < n ? lo + width : n;
            size_t hi  = lo + 2 * width < n ? lo + 2 * width : n;
            cm_merge(src, dst, lo, mid, hi, size, cmp, ctx);
        }
        in_a = !in_a;
    }
    // If the final sorted data ended up in scratch, copy it back to base.
    if (!in_a) memcpy(a, b, n * size);
}

cm_status cm_sort_stable(void *base, size_t n, size_t size,
                         cm_cmp_fn cmp, void *ctx) {
    if (n < 2) return CM_OK;
    void *scratch = malloc(n * size);
    if (scratch == nullptr) return CM_ERR_OOM;
    cm_sort_stable_buf(base, n, size, cmp, ctx, scratch);
    free(scratch);
    return CM_OK;
}
