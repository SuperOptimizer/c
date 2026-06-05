/* lsr_index.c — strength-reduction target.  Inner loops index memory with an
 * affine product (i*C) that LSR should turn into a strided add IV, eliminating
 * the per-iteration multiply.  Several distinct multipliers per loop so the win
 * is visible in .text.  Deterministic checksum; unsigned math (well-defined for
 * every toolchain).  Self-contained, bounded runtime. */
int printf(const char *, ...);

#define N 256
static unsigned g[N];

int main(void) {
    for (int i = 0; i < N; i++) g[i] = (unsigned)i * 2654435761u;

    unsigned long sum = 0;
    for (long r = 0; r < 200000; r++) {
        /* one affine memory subscript (i*5, strength-reducible to an add-IV)
         * combined with two pure arithmetic IV products (i*11, i*13) that are
         * also reducible.  Single memory stride keeps every toolchain in
         * agreement on the checksum (a multi-stride gather trips a gcc-O2
         * vectorizer quirk on otherwise-defined code). */
        unsigned acc = 0;
        for (unsigned i = 0; i < 64u; i++) {
            acc += g[(i * 5u) & (N - 1)] ^ (i * 11u);
            acc += i * 13u;
        }
        sum = (sum + acc) & 0xffffffffu;
        /* perturb so the loop is not pure-invariant across r */
        g[r & (N - 1)] += (acc & 7u);
    }
    printf("%lu\n", sum);
    return 0;
}
