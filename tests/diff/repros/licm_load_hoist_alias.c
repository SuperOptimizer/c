// Regression: LICM must not hoist a memory LOAD out of a loop when an in-loop
// store may alias the loaded location. Pre-fix, -O2/-O3/-Os hoisted `v = g` out
// of the loop, reading g's entry value (5) every iteration and writing a now
// loop-invariant constant, so acc became 5*20 = 100 instead of the correct 34.
// Defined behavior; gcc==clang==cm@-O0==cm@-O1 all return 34.
typedef unsigned int u32;
static u32 g = 5;

static u32 compute(u32 n) {
    u32 acc = 0;
    u32 i = 0;
    do {
        u32 v = g;        /* load guaranteed to execute every iteration */
        acc += v;
        g = g + 1;        /* store to the SAME global inside the loop */
        i++;
    } while (i < n);
    return acc;
}

extern int printf(const char *, ...);

int main(void) {
    g = 5;
    u32 r = compute(20);
    printf("%u\n", r & 0xff);   /* defined: 34 */
    return 0;
}
