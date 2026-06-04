// Volatile-correctness exec-conformance (must exit 42 on both arches). A volatile
// object's loads/stores must NOT be elided, reordered past other volatiles,
// duplicated, or coalesced by the optimizer (MMIO-critical). Each loop iteration
// performs a volatile store followed by a volatile load; if the optimizer hoisted
// or coalesced them the accumulated sum would be wrong.
static volatile int slot;

int main(void) {
    int acc = 0;
    for (int i = 1; i <= 8; i++) {
        slot = i;          // volatile store, must happen every iteration
        acc += slot;       // volatile load, must re-read every iteration
    }
    // acc = 1+2+...+8 = 36. Return acc + 6 = 42.
    return acc + 6;
}
