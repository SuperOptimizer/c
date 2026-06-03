// atomic.c driver — cm-vs-musl differential for <stdatomic.h>.
// Single-threaded sequencing/result checks (deterministic, byte-identical).
// The multi-threaded fetch_add sum is exercised in the threads driver.
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

int main(void){
    atomic_int x = 0;
    printf("init=%d\n", atomic_load(&x));
    atomic_store(&x, 10);
    printf("store=%d\n", atomic_load(&x));
    printf("exchange ret=%d now=%d\n", atomic_exchange(&x, 20), atomic_load(&x));

    int expected = 20;
    int ok = atomic_compare_exchange_strong(&x, &expected, 30);
    printf("cas_ok=%d val=%d\n", ok, atomic_load(&x));
    expected = 99;
    ok = atomic_compare_exchange_strong(&x, &expected, 40);
    printf("cas_fail=%d expected_now=%d val=%d\n", ok, expected, atomic_load(&x));

    atomic_store(&x, 100);
    printf("fetch_add ret=%d now=%d\n", atomic_fetch_add(&x, 5), atomic_load(&x));
    printf("fetch_sub ret=%d now=%d\n", atomic_fetch_sub(&x, 3), atomic_load(&x));
    printf("fetch_or  ret=%d now=%d\n", atomic_fetch_or(&x, 0xF), atomic_load(&x));
    printf("fetch_and ret=%d now=%d\n", atomic_fetch_and(&x, 0x3C), atomic_load(&x));
    printf("fetch_xor ret=%d now=%d\n", atomic_fetch_xor(&x, 0xFF), atomic_load(&x));

    // 64-bit
    atomic_llong y = 0;
    atomic_store(&y, 0x100000000LL);
    printf("ll fetch_add ret=%lld now=%lld\n",
           (long long)atomic_fetch_add(&y, 1), (long long)atomic_load(&y));

    // pointer
    int arr[4]; atomic_intptr_t pp;
    atomic_store(&pp, (intptr_t)&arr[0]);
    atomic_fetch_add(&pp, sizeof(int)*2);
    printf("ptr_off=%ld\n", (long)((int*)atomic_load(&pp) - arr));

    // atomic_flag
    atomic_flag f = ATOMIC_FLAG_INIT;
    printf("flag first=%d second=%d\n",
           atomic_flag_test_and_set(&f), atomic_flag_test_and_set(&f));
    atomic_flag_clear(&f);
    printf("flag after_clear=%d\n", atomic_flag_test_and_set(&f));

    // fences (no observable output, just must link/run)
    atomic_thread_fence(memory_order_seq_cst);
    atomic_signal_fence(memory_order_acq_rel);
    printf("fences_ok=1\n");

    printf("lockfree_int=%d\n", atomic_is_lock_free(&x));
    return 0;
}
