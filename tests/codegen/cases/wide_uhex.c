// Regression guard for the integer-constant typing bug that broke self-host:
// a hex/octal/binary integer literal with a 'u' suffix (and no l/ll) whose
// value exceeds UINT_MAX was mis-typed as `unsigned int`, truncating it to its
// low 32 bits. This is exactly how musl spells UINT64_MAX:
//     #define UINT64_MAX (0xffffffffffffffffu)
// cm_lower.c lowers `~x` to `x ^ UINT64_MAX`, so the truncated mask cleared the
// upper 32 bits of every pointer in cm_arena_alloc's alignment math, crashing
// the cmcc-built cmcc (cmcc2) on its first allocation.
//
// Per C23 6.4.4.1: such a literal must take the first candidate type that can
// represent its value -> unsigned long / unsigned long long (64-bit on LP64).
//
// Expected program exit code: 42.

typedef unsigned long uintptr_t;

// align_up via the canonical ~(align-1) mask — the exact construct that broke.
static uintptr_t align_up(uintptr_t cur, uintptr_t align) {
    return (cur + (align - 1)) & ~(uintptr_t)(align - 1);
}

int main(void) {
    int acc = 0;

    // The u-suffixed wide hex literal must be a full 64-bit value, not 0xFFFFFFFF.
    unsigned long long m = 0xffffffffffffffffu;
    acc += (m == 0xffffffffffffffffULL);            // 1 if not truncated

    // The ~ mask must clear NO high bits: aligning a large value keeps bit 32+.
    uintptr_t big = 0x1234567800ul;                 // > 4 GiB
    acc += (align_up(big, 0x1000ul) == 0x1234568000ul);

    // A 64-bit NOT must produce a full-width complement.
    unsigned long long mask = ~(uintptr_t)(0x1000ul - 1);
    acc += (mask == 0xfffffffffffff000ULL);

    // acc must be 3 if all are correct; scale to 42 (= 14 * 3).
    return acc * 14;
}
