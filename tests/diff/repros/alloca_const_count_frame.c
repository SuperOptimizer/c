// Regression: a CONSTANT-count alloca must reserve `count` bytes, not one slot.
//
// cm_build_alloca(b, i8, count, 16) records `count` in alloca_.count, but both
// instruction selectors (x86 cm_x86_isel.c pre-scan, arm64 cm_arm64_isel.c)
// computed the frame-slot size from the ELEMENT type ALONE and ignored
// alloca_.count. For `alloca(64)` they reserved one rounded 8-byte slot instead
// of 64 bytes, so writing all 64 bytes smashed the stack — overwriting adjacent
// locals (here `guard`) and the saved frame. A real -O-all miscompile.
//
// Defined behavior; gcc==clang==cm@all-O must all print: 64 11223344
extern int printf(const char *, ...);

// noinline so the compiler can't const-fold the buffer away.
__attribute__((noinline))
static unsigned long fill_and_sum(unsigned long guard0) {
    volatile unsigned long guard = guard0;   // adjacent local; must NOT be clobbered
    unsigned char *p = __builtin_alloca(64);
    for (int i = 0; i < 64; i++) p[i] = (unsigned char)(i + 1);
    unsigned long s = 0;
    for (int i = 0; i < 64; i++) s += p[i];  // 1+2+...+64 = 2080
    // s used only to defeat DCE; the real check is `guard` survived intact.
    if (s != 2080) return 0;
    return guard;
}

int main(void) {
    unsigned long g = fill_and_sum(0x11223344UL);
    // 64 = buffer length proven written; the guard word proves no clobber.
    printf("64 %lx\n", g);
    return 0;
}
