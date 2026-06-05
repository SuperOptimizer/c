/* int_kernel.c — integer ALU / strength-reduction / scalar-evolution stress.
 * A tight arithmetic loop with multiplies, shifts, mods and a data-dependent
 * mix so the optimizer must do real strength reduction / reassociation rather
 * than fold the whole thing to a constant.  Deterministic checksum.
 *
 * Self-contained: only an external printf decl, no system headers.  REPS keeps
 * the compute dominant over fixed (SSH/TCG/exec) overhead so the measured time
 * reflects code quality, not harness noise. */
int printf(const char *, ...);

static unsigned long mix(unsigned long x) {
    x ^= x >> 12;
    x *= 0x2545F4914F6CDD1DUL;
    x ^= x >> 25;
    x += (x << 7) | (x >> 57);
    return x;
}

int main(void) {
    unsigned long acc = 0x9E3779B97F4A7C15UL;
    /* REPS chosen so this runs ~1-2s of compute under TCG. */
    for (long r = 0; r < 12000; r++) {
        unsigned long s = (unsigned long)r * 2654435761UL + 1;
        for (int i = 1; i <= 4096; i++) {
            unsigned long t = (unsigned long)i;
            s = s * 1103515245UL + 12345UL;
            s ^= mix(s + t * 31U);
            acc += s / (t | 1U) + (s % (t + 7U)) * (t & 15U);
            acc = (acc << 1) | (acc >> 63);
        }
        acc ^= s;
    }
    printf("%lu\n", acc);
    return 0;
}
