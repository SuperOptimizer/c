// Comparing pointers to genuinely NON-compatible types (int* vs float*) is a
// constraint violation (C11 6.5.9p2). By default cmcc — like gcc/clang —
// accepts it as a -Wcompare-distinct-pointer-types warning so real-world code
// (e.g. csmith output) still compiles, but -Werror=compare-distinct-pointer-types
// promotes it back to a hard error. This case verifies the promotion path.
int f(void) {
    int x = 0; float y = 0;
    int *p = &x;
    float *q = &y;
    return p == q;   // 'int *' vs 'float *' — distinct, not compatible
}
int main(void) { return f(); }
