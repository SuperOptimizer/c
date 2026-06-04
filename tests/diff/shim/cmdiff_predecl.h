#ifndef _CM_DIFF_PREDECL_H
#define _CM_DIFF_PREDECL_H
/* Predeclarations so csmith's CSMITH_MINIMAL safe_math.h compiles cleanly under
 * all three compilers (gcc/clang reject the implicit fabs/fabsf declarations
 * that csmith's minimal mode emits when --float is disabled).  These are the
 * only libm symbols the minimal runtime can reference; with --no-float they are
 * dead code, but they must still type-check.  Mapping to the compiler builtins
 * keeps every oracle self-contained (no -lm / libm needed). */
double fabs(double);
float  fabsf(float);
#endif
