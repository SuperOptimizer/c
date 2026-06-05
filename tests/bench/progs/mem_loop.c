/* mem_loop.c — memory / array-traversal stress (vectorization, LICM, load/store
 * forwarding, dependence analysis).  Stencil-ish passes over a fixed buffer with
 * affine subscripts so a good optimizer can hoist, unroll and (eventually)
 * vectorize.  Deterministic checksum.  Self-contained. */
int printf(const char *, ...);

#define N 4096
static int a[N];
static int b[N];

int main(void) {
    /* seed deterministically (unsigned math: no signed-overflow UB, so every
     * toolchain agrees on the checksum — the stencil below stays well-defined) */
    for (int i = 0; i < N; i++) {
        a[i] = (int)(((unsigned)i * 1103515245u + 12345u) & 0x7fffffffu);
        b[i] = 0;
    }
    unsigned long sum = 0;
    for (long r = 0; r < 30000; r++) {
        /* 3-point stencil: affine, vectorizable, no aliasing across a/b.
         * Done in unsigned to keep the sum/shift well-defined for all inputs. */
        for (int i = 1; i < N - 1; i++)
            b[i] = (int)(((unsigned)a[i - 1] + 2u * (unsigned)a[i]
                          + (unsigned)a[i + 1]) >> 2);
        /* reduction + write-back with a small rotation to keep it changing */
        int carry = b[N - 2];
        for (int i = 0; i < N; i++) {
            a[i] = b[(i + 1) & (N - 1)] ^ (carry & 7);
            sum += (unsigned)a[i];
            carry = a[i];
        }
    }
    printf("%lu\n", sum);
    return 0;
}
