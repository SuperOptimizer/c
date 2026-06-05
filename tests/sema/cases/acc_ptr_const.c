// Const-placement on (pointer-to-)pointer declarators: a `const` that qualifies
// an OUTER pointer object must NOT propagate to the pointee lvalue produced by a
// dereference. Regression for the declarator-pointer-quals ordering bug where
// `T ** const p` was mis-built as `T * const *` (leaking const onto `*p`).
//
// `cm_parse_declarator` applies a `*` run innermost-to-outermost (leftmost '*'
// is the innermost pointer, closest to the base type). Each of these must
// type-check with ZERO diagnostics — verified to match gcc and clang -c (exit 0).
typedef int T;

void f1(T * const p, T x)        { *p = x; }       // p const, *p is modifiable T
void f2(T ** const p, T *q)      { *p = q; }       // p const, *p is modifiable T*
void f3(T ** const p, T x)       { **p = x; }      // **p is modifiable T
void f4(T * const * p, T x)      { **p = x; }      // **p is modifiable T
void f5(const T ** p, const T *q){ *p = q; }       // *p is `const T *` (modifiable)
void f6(T ** p, T *q)            { *p = q; }        // plain double pointer
void f7(T (* const p)[3], T x)   { (*p)[0] = x; }   // p const, (*p)[0] modifiable
