#define A 1
#define D(x) defined(x)
#if defined(A) && A == 1
ok_a
#endif
#ifdef A
ifdef_a
#endif
#ifndef ZZZ
ifndef_zzz
#endif
#if defined A
defined_no_parens
#endif
