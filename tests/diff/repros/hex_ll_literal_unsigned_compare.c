/*
 * Regression: an unsuffixed-for-sign hexadecimal integer constant with the 'LL'
 * size suffix whose value exceeds LLONG_MAX (bit 63 set) has type
 * `unsigned long long` (C 6.4.4.1p5: hex constants try the unsigned candidate at
 * each rank). Pre-fix, int_lit_type() in src/sema/cm_sema_expr.c short-circuited
 * the signed-fit test with `w >= 64 || ...`, so at the long-long rank (w==64) it
 * ACCEPTED the value as *signed* long long without checking the sign bit. The
 * literal was therefore typed signed, the usual-arithmetic-conversion common
 * type came out signed, and a relational compare against it lowered to a SIGNED
 * icmp — so `0xD62488582324C7C1LL > 0` evaluated to false (the bit-63-set value
 * read as a negative two's-complement number) instead of true.
 *
 * This is a frontend (sema) literal-typing bug: it miscompiles at EVERY -O level
 * (the IR is already wrong), affecting any comparison/arithmetic mixing such a
 * constant. Reduced from a csmith program (--no-pointers, seed 1135) that hashed
 * a global whose conditional update was guarded by exactly such a comparison.
 *
 * Defined behavior; gcc==clang==cm at all -O levels must agree.
 * Expected: the comparison is true, so g_chk is set to 0; checksum reflects 0.
 */
#include "csmith.h"

static int32_t g_chk = 0x8A98EEEAL;

int main (int argc, char* argv[])
{
    int print_hash_value = 0;
    if (argc == 2 && strcmp(argv[1], "1") == 0) print_hash_value = 1;
    (void)argv;

    /* 0xD62488582324C7C1LL has bit 63 set -> type is `unsigned long long`,
       so the comparison is UNSIGNED and is true; g_chk becomes 0. */
    if (0xD62488582324C7C1LL > 0)
        g_chk = 0;

    transparent_crc(g_chk, "g_chk", print_hash_value);
    platform_main_end(crc32_context ^ 0xFFFFFFFFUL, print_hash_value);
    return 0;
}
