/* inline_sensitive.c — an INLINE-THRESHOLD-sensitive kernel for the -Omax
 * autotuner (tests/bench/autotune.sh).
 *
 * `blk` is a medium-sized leaf (~13 IR instructions) called from THREE sites in
 * the hot loop, so the inliner's cost gate (CM_INLINE_THRESHOLD) — NOT the
 * single-call-site rule — decides whether it is spliced in.  Sweeping the
 * threshold therefore produces genuinely different code:
 *
 *   threshold >= blk-size  ->  blk inlined at all 3 sites  (larger .text)
 *   threshold <  blk-size  ->  blk kept as a call          (smaller .text)
 *
 * The default -O3 threshold (16) inlines blk and bloats .text; a tuned lower
 * threshold keeps it out-of-line and is smaller.  This is exactly the
 * search-beats-static-default demonstration X4 is meant to prove.
 *
 * Deterministic checksum; self-contained (only an external printf decl);
 * unsigned math (well-defined for every toolchain) so the checksum is a stable
 * correctness oracle across all knob settings. */
int printf(const char *, ...);

static unsigned long blk(unsigned long x, unsigned long y) {
    unsigned long a = x * 2654435761UL + y;
    a ^= a >> 13;
    a *= 0x9E3779B97F4A7C15UL;
    a ^= a >> 7;
    a += y * 40503UL;
    a ^= a << 3;
    return a;
}

int main(void) {
    unsigned long acc = 0;
    for (long r = 0; r < 300000; r++) {
        acc += blk(acc, (unsigned long)r);
        acc ^= blk(acc + 1, (unsigned long)r * 3);
        acc += blk(acc + 2, (unsigned long)r * 7);
        acc = (acc << 1) | (acc >> 63);
    }
    printf("%lu\n", acc);
    return 0;
}
