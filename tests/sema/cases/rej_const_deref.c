// The mirror of acc_ptr_const: when a `const` genuinely qualifies the POINTEE
// (not the outer pointer), assigning through the dereference is ill-formed.
// `T * const * p` => `*p` has type `T * const`, a const-qualified lvalue, so
// `*p = q` must be REJECTED. This guards against the declarator-pointer-quals
// fix over-correcting into accepting a real const violation. gcc and clang -c
// both reject this (exit != 0).
typedef int T;
void f(T * const * p, T *q) { *p = q; }
