// Exercises the bit-builtins (clz/ctz/popcount/ffs, 32- and 64-bit) heavily in
// one function. The previous fully-unrolled select-chain lowering created
// O(width) simultaneously-live SSA values and exhausted the aarch64 register
// file (a guest SIGSEGV) once 8+ appeared; the loop-based lowering keeps register
// pressure O(1). Also exercises the >504-byte aarch64 frame prologue/epilogue
// path (the many alloca slots). Returns 42.
int main(void) {
    volatile unsigned x = 0x10000u;            // bit 16 set
    volatile unsigned long long y = 0x100ull;  // bit 8 set
    int s = 0;
    s += __builtin_clz(x);          // 15  (31-16)
    s += __builtin_ctz(x);          // 16
    s += __builtin_popcount(x);     // 1
    s += __builtin_ffs(x);          // 17
    s += __builtin_clzll(y);        // 55  (63-8)
    s += __builtin_ctzll(y);        // 8
    s += __builtin_popcountll(y);   // 1
    s += __builtin_ffsll(y);        // 9
    // 15+16+1+17+55+8+1+9 = 122
    s += __builtin_popcount(0xFFu);     // 8  -> 130
    s += __builtin_clz(1u);             // 31 -> 161
    s += __builtin_ctz(0x80000000u);    // 31 -> 192
    s += __builtin_ffs(0);              // 0
    // total s == 192; normalize to the canonical exit-42.
    return s - 150;
}
