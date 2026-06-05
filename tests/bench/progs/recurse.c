/* recurse.c — call / recursion stress (inlining, tail-call elimination, call
 * ABI, stack traffic).  A mix of deep non-tail recursion (ackermann-ish, fib)
 * and a tail-recursive accumulator so inlining + TCO both have something to do.
 * Deterministic checksum.  Self-contained. */
int printf(const char *, ...);

static unsigned long fib(unsigned n) {
    if (n < 2) return n;
    return fib(n - 1) + fib(n - 2);
}

/* tail-recursive sum — a good optimizer turns this into a loop */
static unsigned long tsum(unsigned long n, unsigned long acc) {
    if (n == 0) return acc;
    return tsum(n - 1, acc + n * 2654435761UL);
}

/* small mutually-recursive pair (devirtualization-ish call density) */
static int isodd(int n);
static int iseven(int n) { return n == 0 ? 1 : isodd(n - 1); }
static int isodd(int n)  { return n == 0 ? 0 : iseven(n - 1); }

int main(void) {
    unsigned long chk = 0;
    for (int r = 0; r < 220; r++) {
        chk += fib(28 + (r & 1));
        chk ^= tsum(200000UL + r, 0);
        chk += iseven(1000 + (r & 7));
        chk = (chk << 1) | (chk >> 63);
    }
    printf("%lu\n", chk);
    return 0;
}
