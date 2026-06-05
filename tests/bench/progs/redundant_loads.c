/* redundant_loads.c — redundant-load / dead-store target.  The inner loop
 * reloads non-aliasing array elements and writes a scratch slot that is
 * overwritten before any read (dead store), plus a loop-invariant address
 * computation.  GVN load-elimination, DSE, and LICM should all bite here.
 * Deterministic checksum, unsigned math, self-contained, bounded runtime. */
int printf(const char *, ...);

#define N 1024
static unsigned a[N];
static unsigned b[N];
static unsigned scratch[8];

int main(void) {
    for (int i = 0; i < N; i++) { a[i] = (unsigned)i * 7u + 1u; b[i] = 0; }

    unsigned base = a[0];
    unsigned long sum = 0;
    for (long r = 0; r < 40000; r++) {
        for (int i = 1; i < N - 1; i++) {
            /* a[i] is loaded several times (redundant loads, no store between
             * to a-aliasing memory: only b[] is written) */
            unsigned x = a[i];
            unsigned y = a[i] + a[i - 1];     /* a[i] reloaded */
            unsigned z = a[i] + a[i + 1];     /* a[i] reloaded again */
            /* dead stores: scratch[0] is written twice, only last survives */
            scratch[0] = x;
            scratch[0] = y ^ z;
            /* loop-invariant: base + N never changes inside the loop */
            b[i] = (x + y + z + base + (unsigned)N) >> 1;
        }
        for (int i = 1; i < N - 1; i++) { sum += b[i]; a[i] ^= (b[i] & 3u); }
    }
    printf("%lu %u\n", sum, scratch[0]);
    return 0;
}
