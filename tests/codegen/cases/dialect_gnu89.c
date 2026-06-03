// dialect_gnu89.c — pre-C23 (K&R / C89) dialect surface the kernel + old Unix
// code relies on. COMPILE WITH -std=gnu89 (it is rejected under C23 by design).
// Exercises: K&R old-style function definition with a trailing declaration-list,
// implicit-int function definitions, and an implicit function declaration (a
// call to a not-yet-declared function). Must exit 42 on both arches.

// K&R old-style definition: identifier-list params + a trailing decl-list.
muladd(a, b, c)        /* implicit int return */
int a, b;
int c;
{
    return a * b + c;
}

/* implicit-int definition; calls helper() before it is declared (implicit
   function declaration -> extern int helper()). */
compute()
{
    return helper() + muladd(4, 9, 0);   /* 6 + 36 == 42 */
}

int helper()
{
    return 6;
}

main()                 /* implicit int */
{
    return compute();
}
