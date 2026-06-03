// GNU `asm goto` — exec-conformance (must exit 42 on both arches). The asm
// compares an input to 5 and branches to a C label on equality; the label path
// returns 42, the fallthrough returns 0. Exercises asm-goto label substitution,
// the asm-block CFG successor edge, and the assembler's undefined-branch reloc
// resolved intra-function by the integrated encoder.
int main(void) {
    int x = 5;
#ifdef __x86_64__
    __asm__ goto("cmpl $5, %0\n\tje %l[hit]" : : "r"(x) : "cc" : hit);
#elif defined(__aarch64__)
    __asm__ goto("cmp %w0, #5\n\tb.eq %l[hit]" : : "r"(x) : "cc" : hit);
#else
    if (x == 5) goto hit;
#endif
    return 0;
hit:
    return 42;
}
