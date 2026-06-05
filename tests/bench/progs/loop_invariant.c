/* loop_invariant.c — LICM target.  The inner loop repeatedly recomputes a chain
 * of loop-invariant arithmetic (depending only on outer-loop values) plus a
 * loop-invariant load, all of which should hoist into the preheader, leaving the
 * inner loop with just the array update.  Deterministic checksum, unsigned math,
 * self-contained, bounded runtime. */
int printf(const char *, ...);

#define N 2048
static unsigned v[N];
static unsigned k[4];

int main(void) {
    for (int i = 0; i < N; i++) v[i] = (unsigned)i;
    k[0] = 3u; k[1] = 5u; k[2] = 7u; k[3] = 9u;

    unsigned long sum = 0;
    for (long r = 0; r < 60000; r++) {
        unsigned p = (unsigned)r;
        for (int i = 0; i < N; i++) {
            /* every term below is invariant in i (depends only on r / globals);
             * a good LICM hoists the whole (inv) computation out of the i-loop */
            unsigned inv = (p * 1103515245u + 12345u)
                         ^ (k[0] * k[1])
                         ^ (k[2] + k[3])
                         ^ (p << 3);
            v[i] = (v[i] + inv) * 2654435761u;
        }
        for (int i = 0; i < N; i++) sum += v[i];
    }
    printf("%lu\n", sum);
    return 0;
}
