// Regression: a VLA-bound function parameter's size expression must be EVALUATED
// at function entry, even though the parameter itself adjusts to a pointer
// (C11 6.7.6.2p5 / 6.9.1 — the size expressions are evaluated on every call and
// their side effects are observable). This is gcc.c-torture/execute/970217-1.
//
// Pre-fix, sema adjusted `int array[i++]` to `int *array` and DROPPED the `i++`
// expression entirely, so `i` stayed 10 and sub() returned 10 (wrong) at ALL -O
// levels — a pure frontend bug. Fixed by prepending each non-constant param
// bound, in declaration order, to the body as an entry-time expression-statement.
//
// Defined behavior; gcc==clang==cm@all-O must all print 11.
extern int printf(const char *, ...);

int sub(int i, int array[i++]) {
    return i;          /* i was post-incremented at entry: 11 */
}

int main(void) {
    int array[10];
    printf("%d\n", sub(10, array));   /* defined: 11 */
    return 0;
}
