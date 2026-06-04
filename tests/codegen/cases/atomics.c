// Atomics exec-conformance (must exit 42 on both arches). Exercises the compiler
// lowering of __atomic_* and __sync_* to REAL atomic instructions (x86 lock xadd/
// cmpxchg/xchg + mfence; aarch64 LDAXR/STLXR loops + DMB) with seq_cst ordering.
// Covers load/store/exchange, fetch_add/sub/and/or/xor, add_fetch, the __sync_
// legacy forms, compare_exchange (weak/strong, success + failure-updates-expected),
// and a CAS spin loop that must converge.
int main(void) {
    int x;
    __atomic_store_n(&x, 100, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&x, __ATOMIC_SEQ_CST) != 100) return 1;
    if (__atomic_exchange_n(&x, 5, __ATOMIC_SEQ_CST) != 100) return 2;  // x=5
    if (__atomic_fetch_add(&x, 10, __ATOMIC_SEQ_CST) != 5) return 3;     // x=15
    if (__atomic_fetch_sub(&x, 3, __ATOMIC_SEQ_CST) != 15) return 4;     // x=12
    if (__atomic_add_fetch(&x, 30, __ATOMIC_SEQ_CST) != 42) return 5;    // x=42

    int y; __atomic_store_n(&y, 0xF0, __ATOMIC_SEQ_CST);
    __atomic_fetch_or(&y, 0x0F, __ATOMIC_SEQ_CST);   // 0xFF
    if (y != 0xFF) return 6;
    __atomic_fetch_and(&y, 0x3C, __ATOMIC_SEQ_CST);  // 0x3C
    if (y != 0x3C) return 7;
    __atomic_fetch_xor(&y, 0x06, __ATOMIC_SEQ_CST);  // 0x3A
    if (y != 0x3A) return 8;

    // compare_exchange: success keeps expected; failure writes current to expected.
    int e = 42, ok = __atomic_compare_exchange_n(&x, &e, 99, 0,
                          __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);   // x=99, ok=1
    if (!ok || x != 99 || e != 42) return 9;
    int e2 = 1, ok2 = __atomic_compare_exchange_n(&x, &e2, 7, 0,
                          __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);   // fail: e2=99
    if (ok2 || e2 != 99 || x != 99) return 10;

    // __sync_ legacy (full-barrier) forms.
    int z = 10;
    if (__sync_fetch_and_add(&z, 5) != 10) return 11;            // z=15
    if (__sync_add_and_fetch(&z, 5) != 20) return 12;            // z=20
    if (__sync_val_compare_and_swap(&z, 20, 30) != 20) return 13;// z=30
    if (!__sync_bool_compare_and_swap(&z, 30, 40)) return 14;    // z=40
    if (__sync_lock_test_and_set(&z, 7) != 40) return 15;        // z=7
    __sync_synchronize();

    // A CAS spin loop must converge to the expected total.
    int counter = 0;
    for (int i = 0; i < 21; i++) {
        int old, neu;
        do { old = __atomic_load_n(&counter, __ATOMIC_SEQ_CST); neu = old + 2; }
        while (!__atomic_compare_exchange_n(&counter, &old, neu, 0,
                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    }
    if (counter != 42) return 16;

    return 42;
}
