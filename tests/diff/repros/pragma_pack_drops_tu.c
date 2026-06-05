// Regression: an unhandled `#pragma` (e.g. `#pragma pack`) re-emitted into the
// phase-7a token stream must be IGNORED, not silently truncate the rest of the
// translation unit. Before the fix, the `#` at beginning-of-line was mapped to
// CM_TOK_EOF by the token converter (src/parse/cm_token.c), so every top-level
// declaration AFTER the first unhandled pragma — including main — was dropped
// from codegen with rc=0 (link then failed with "undefined reference to main",
// or the program ran wrong). Found by csmith (default options emit #pragma pack).
//
// Expected output: 7  (a()=1 + b()=2 + at least the field bytes; we just check
// every function survives codegen and the value is deterministic).
#include <stdio.h>

static int a(void) { return 1; }

#pragma pack(push)
#pragma pack(1)
struct S0 { char c; int i; };
#pragma pack(pop)

#pragma GCC diagnostic ignored "-Wunused"
#pragma STDC FP_CONTRACT OFF

static int b(void) { return 2; }

int main(void) {
    struct S0 s;
    s.c = 1;
    s.i = 3;
    printf("%d\n", a() + b() + s.c + s.i);  /* 1 + 2 + 1 + 3 = 7 */
    return 0;
}
