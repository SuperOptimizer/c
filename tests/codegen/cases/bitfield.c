// Bit-field codegen regression guard (docs/04 §7.5): little-endian SysV/GCC
// bit-packing, sign/zero-extracting reads, read-modify-write stores that keep
// packed neighbors intact, the C integer-promotion rule on a bit-field rvalue
// (a field that fits in `int` reads back as a SIGNED int — bitfld-1/bf-sign-2),
// static + runtime aggregate initialization (with an unnamed :pad field that
// consumes no initializer), and bit-field ++.
//
// Each block adds 1 to `acc` on the correct result; final acc==6 scales to 42.

struct P { signed int s : 3; unsigned int u : 3; int i : 3; };
static struct P gp = { -1, -1, -1 };   // static init: all bits set in one unit

struct Q { int a : 4; int : 4; int b : 4; int c : 4; };  // unnamed pad skipped
static struct Q gq = { 2, 3, 4 };

struct W { long long pad : 12; unsigned long long field : 52; };

int main(void) {
    int acc = 0;

    // (1) static-init sign/zero extraction: s==-1 (signed 3-bit), u==7 (unsigned).
    acc += (gp.s == -1 && gp.u == 7u && gp.i == -1);

    // (2) unnamed :4 pad consumes no initializer => a,b,c get 2,3,4.
    acc += (gq.a == 2 && gq.b == 3 && gq.c == 4);

    // (3) runtime read-modify-write keeps neighbors: write fields in one unit.
    struct P x;
    x.s = -2; x.u = 5; x.i = 1;
    acc += (x.s == -2 && x.u == 5u && x.i == 1);

    // (4) unsigned bit-field promotes to signed int: (u - 8) must be negative.
    struct { unsigned int b : 4; } y; y.b = 1;
    acc += ((y.b - 8) < 0);

    // (5) wide UNSIGNED field of a long-long type (52 bits) round-trips a
    //     52-bit pattern (bit 51 set), and the 12-bit pad neighbor is untouched.
    struct W w; w.pad = 0x123; w.field = 0x000FEDCBA9876543ULL;
    acc += (w.pad == 0x123 && w.field == 0x000FEDCBA9876543ULL);

    // (6) bit-field increment is a read-modify-write that wraps at field width.
    struct P z; z.s = 0; z.u = 6; z.i = 0;
    z.u++;                                  // 6 -> 7
    acc += (z.u == 7u && z.s == 0 && z.i == 0);

    return acc * 7;   // 6 * 7 = 42
}
