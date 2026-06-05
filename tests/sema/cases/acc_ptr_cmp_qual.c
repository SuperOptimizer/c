// C11 6.5.9p2 / 6.5.8p2: relational and equality comparisons are well-formed
// when both operands are pointers to qualified-or-unqualified versions of
// COMPATIBLE types. A pure qualifier difference (const/volatile, at any pointer
// level whose unqualified versions are compatible) is NOT a constraint
// violation — gcc and clang accept these silently, with no diagnostic, even
// under -pedantic-errors. cmcc must accept with ZERO diagnostics.
int eq_top(void) {
    int x = 0;
    const int *cp = &x;
    int *p = &x;
    return cp == p;            // const int* vs int*
}
int rel_top(void) {
    int x = 0;
    const int *cp = &x;
    int *p = &x;
    return cp < p;             // relational, same rule
}
int eq_nested(void) {
    int *r = 0;
    int **pp = &r;
    int *const *qq = pp;       // const at the inner pointer level
    return pp == qq;           // int** vs int*const* — compatible up to quals
}
int main(void) { return eq_top() + rel_top() + eq_nested(); }
