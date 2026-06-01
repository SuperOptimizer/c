// csmith_gen.c — deterministic defined-behavior program generator for the M5
// csmith-diff gate (docs/12 M5, docs/13 §11-OQ3 "defined-behavior-only config").
//
// WHY NOT raw csmith: cmcc's M4 frontend cannot yet lower the full C that csmith
// emits (no ++/--, no &&/||, no ?:, no pointers/arrays/structs/floats, no
// variable initializers whose RHS is a computed expression, and no system
// headers / libc — csmith.h pulls <string.h>/<stdio.h> + a printf checksum).
// So a faithful DIFFERENTIAL on cmcc requires programs restricted to the lowered
// subset. This generator emits such programs: freestanding `int main(void)` with
// NO includes, a body of straight-line + loop + branch integer computation over
// `unsigned` locals (all arithmetic modular => fully defined, no UB), folding a
// running checksum, and `return (int)(chk & 0xff);` so the 0..255 exit code IS
// the observable — compared between a REFERENCE cc (native) and cmcc -O2 on both
// arches (run under the VM). Same seed => same program => reproducible failures.
//
// This is third-party-free, pure-C23, deterministic test tooling (never in the
// cmcc build path). It is the moral equivalent of a csmith run constrained to the
// defined-behavior subset cmcc currently accepts; as the frontend grows, the
// generator's grammar can widen toward full csmith.
//
// Usage: csmith_gen <seed>   -> writes a complete program to stdout.

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

// A tiny deterministic PRNG (SplitMix64) so a seed fully reproduces a program.
typedef struct { uint64_t s; } rng;
static uint64_t rnd(rng *r) {
    r->s += 0x9E3779B97F4A7C15ull;
    uint64_t z = r->s;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
static unsigned pick(rng *r, unsigned n) { return (unsigned)(rnd(r) % n); }

// Emit one statement that updates the checksum `chk` (an unsigned local) using
// only the cmcc-lowerable, fully-defined subset. `depth` bounds nesting.
static void emit_stmt(rng *r, int depth, int *nvars, int indent) {
    char pad[32]; for (int i = 0; i < indent && i < 30; i++) pad[i] = ' ';
    pad[indent < 30 ? indent : 30] = '\0';

    unsigned kind = pick(r, depth > 0 ? 7u : 5u);
    int v = (int)pick(r, (unsigned)*nvars);   // an existing var index
    int w = (int)pick(r, (unsigned)*nvars);
    unsigned k = pick(r, 251u) + 1u;          // small odd-ish constant

    switch (kind) {
        case 0: printf("%s  chk += v%d;\n", pad, v); break;
        case 1: printf("%s  chk -= v%d;\n", pad, w); break;
        case 2: printf("%s  chk ^= v%d;\n", pad, v); break;
        case 3: printf("%s  v%d += chk + %uu;\n", pad, v, k); break;
        case 4: printf("%s  v%d = v%d * %uu - v%d;\n", pad, v, v, k, w); break;
        case 5: {  // a guarded reduction (always defined: modulo nonzero const)
            printf("%s  if (chk > %uu) chk = chk %% %uu; else chk += v%d;\n",
                   pad, k * 7u + 13u, k + 3u, w);
            break;
        }
        case 6: {  // a bounded counted loop (defined; modular arithmetic)
            unsigned trip = pick(r, 6u) + 2u;
            printf("%s  for (unsigned i%d = 0u; i%d < %uu; i%d = i%d + 1u) {\n",
                   pad, depth, depth, trip, depth, depth);
            int inner = pick(r, 2u) + 1u;
            for (int s = 0; s < inner; s++) emit_stmt(r, depth - 1, nvars, indent + 2);
            printf("%s    chk ^= i%d;\n", pad, depth);
            printf("%s  }\n", pad);
            break;
        }
    }
}

int main(int argc, char **argv) {
    uint64_t seed = (argc > 1) ? strtoull(argv[1], nullptr, 10) : 0;
    rng r = { .s = seed ? seed : 0xD1CE5EEDull };

    int nvars = (int)pick(&r, 4u) + 4;   // 4..7 unsigned locals
    int nstmt = (int)pick(&r, 12u) + 8;  // 8..19 top-level statements

    printf("/* csmith-diff defined-behavior program; seed=%llu */\n",
           (unsigned long long)seed);
    printf("int main(void) {\n");
    printf("  unsigned chk; chk = 0u;\n");
    // Declare + seed each var with a CONSTANT (cmcc lowers const initializers).
    for (int i = 0; i < nvars; i++)
        printf("  unsigned v%d; v%d = %uu;\n", i, i, pick(&r, 9973u) + 1u);

    for (int s = 0; s < nstmt; s++) emit_stmt(&r, 2, &nvars, 0);

    // Mix every var into the checksum so dead-code elimination cannot drop them.
    for (int i = 0; i < nvars; i++) printf("  chk += v%d;\n", i);

    printf("  return (int)(chk & 0xffu);\n");
    printf("}\n");
    return 0;
}
