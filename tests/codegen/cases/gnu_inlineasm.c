// GNU extended inline asm — exec-conformance (must exit 42 on both arches).
// Exercises: register output ("=r"), register inputs ("r"), matching/tied
// constraint ("0"), a memory-clobber volatile barrier, and (per-arch) the
// correct mnemonics flowing through cmas's encoder.
int main(void) {
    int out, a = 40, b = 2;
#ifdef __x86_64__
    // out = a; out += b   via  add %2,%0  with %0 tied to a.
    __asm__("addl %2, %0" : "=r"(out) : "0"(a), "r"(b));
    __asm__ volatile("" ::: "memory");
#elif defined(__aarch64__)
    __asm__("add %w0, %w1, %w2" : "=r"(out) : "r"(a), "r"(b));
    __asm__ volatile("" ::: "memory");
#else
    out = a + b;
#endif
    return out;   // 42
}
