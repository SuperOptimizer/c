// REPRO: cmcc spuriously REJECTED a standard-conforming pointer comparison.
//
// csmith default output is full of comparisons like `const T * == T *` and
// `int ** == int *const *`. Per C11 6.5.9p2 / 6.5.8p2 a relational/equality
// comparison is well-formed when both operands are pointers to "qualified or
// unqualified versions of compatible types" — a pure qualifier difference is
// NOT a constraint violation. gcc and clang accept these silently (no warning,
// even under -pedantic-errors).
//
// cmcc was calling cm_type_compatible() directly on the two pointee types,
// which enforces qualifier EQUALITY at every level, so `const int*` vs `int*`
// was flagged "comparison of distinct pointer types lacks a cast" — a hard
// error — and the whole TU was rejected.
//
// Fix: sema now compares the pointees up to top-level qualifiers
// (cm_sema_expr.c:pointees_comparable_unqual), and genuinely-incompatible
// pointee types (e.g. int* vs float*) are downgraded from a hard error to a
// default-on -Wcompare-distinct-pointer-types warning, matching gcc/clang.
//
// EXPECT: compiles with exit 0 at -O0/-O1/-O2/-O3 and returns 0.
int main(void) {
    int x = 0;
    const int *cp = &x;
    int *p = &x;
    int *r = 0;
    int **pp = &r;
    int *const *qq = pp;
    int acc = 0;
    acc += (cp == p);     // const int* vs int*  -> 1
    acc += (cp < p) ? 0 : 0;
    acc += (pp == qq);    // int** vs int*const* -> 1
    return acc - 2;       // 0
}
