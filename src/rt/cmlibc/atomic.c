// atomic.c — <stdatomic.h> runtime support (C11 atomics, docs/10).
//
// <stdatomic.h> itself is a HEADER: atomic_load/store/exchange/
// compare_exchange/fetch_add/... are macros that expand to the compiler's
// __atomic_* / __c11_atomic_* builtins, which for lock-free sizes (1/2/4/8 and
// 16 where supported) the codegen lowers to inline atomic instructions. This TU
// provides the *library* side the compiler may still emit:
//
//   1. The generic, size-taking __atomic_load/store/exchange/
//      compare_exchange — used for objects of non-lock-free size (e.g. big
//      structs in _Atomic) — implemented with a small bank of spinlocks.
//   2. atomic_flag_test_and_set / atomic_flag_clear (the only always-present
//      <stdatomic.h> functions).
//   3. atomic_thread_fence / atomic_signal_fence.
//   4. __atomic_is_lock_free / atomic_is_lock_free.
//
// The fixed-size lock-free builtins (__atomic_fetch_add_4, etc.) are provided by
// the codegen/compiler-rt-equivalent; we do NOT redefine them here (that would
// collide). This directly exercises the compiler's atomic lowering — the
// kernel-readiness path.
#include "cm_internal.h"

// memory_order values (C11): relaxed=0 consume=1 acquire=2 release=3
// acq_rel=4 seq_cst=5. We always pass through to the builtins which honor them;
// the spinlock fallback is seq_cst regardless (a valid strengthening).

// --- spinlock bank for generic (size-taking) atomics on non-lock-free types ---
#define CM_AT_LOCKS 16
static volatile int cm_at_lock[CM_AT_LOCKS];

static unsigned cm_at_hash(const volatile void *p){
    unsigned long a = (unsigned long)p;
    return (unsigned)((a >> 4) ^ (a >> 12)) & (CM_AT_LOCKS - 1);
}
static void cm_at_acquire(const volatile void *p){
    volatile int *l = &cm_at_lock[cm_at_hash(p)];
    while(__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE))
        ;
}
static void cm_at_release(const volatile void *p){
    volatile int *l = &cm_at_lock[cm_at_hash(p)];
    __atomic_store_n(l, 0, __ATOMIC_RELEASE);
}

// Generic size-taking atomics (the libcalls clang/gcc emit for odd sizes).
// These collide with compiler builtins of the same name; define them under a
// private C identifier and bind the public ABI symbol with an asm label so the
// emitted object provides __atomic_load/store/... for the linker.
void cm__atomic_load(size_t_ n, const volatile void *src, void *dst, int mo)
    __asm__("__atomic_load");
void cm__atomic_store(size_t_ n, volatile void *dst, void *src, int mo)
    __asm__("__atomic_store");
void cm__atomic_exchange(size_t_ n, volatile void *ptr, void *val,
                         void *ret, int mo) __asm__("__atomic_exchange");
_Bool cm__atomic_compare_exchange(size_t_ n, volatile void *ptr, void *expected,
                                  void *desired, int smo, int fmo)
    __asm__("__atomic_compare_exchange");
_Bool cm__atomic_is_lock_free(size_t_ size, const volatile void *ptr)
    __asm__("__atomic_is_lock_free");

void cm__atomic_load(size_t_ n, const volatile void *src, void *dst, int mo){
    (void)mo;
    cm_at_acquire(src);
    memcpy(dst, (const void *)src, n);
    cm_at_release(src);
}
void cm__atomic_store(size_t_ n, volatile void *dst, void *src, int mo){
    (void)mo;
    cm_at_acquire(dst);
    memcpy((void *)dst, src, n);
    cm_at_release(dst);
}
void cm__atomic_exchange(size_t_ n, volatile void *ptr, void *val,
                         void *ret, int mo){
    (void)mo;
    cm_at_acquire(ptr);
    memcpy(ret, (void *)ptr, n);
    memcpy((void *)ptr, val, n);
    cm_at_release(ptr);
}
_Bool cm__atomic_compare_exchange(size_t_ n, volatile void *ptr, void *expected,
                                  void *desired, int smo, int fmo){
    (void)smo; (void)fmo;
    _Bool ok;
    cm_at_acquire(ptr);
    if(memcmp((void *)ptr, expected, n) == 0){
        memcpy((void *)ptr, desired, n);
        ok = 1;
    } else {
        memcpy(expected, (void *)ptr, n);
        ok = 0;
    }
    cm_at_release(ptr);
    return ok;
}

// __atomic_is_lock_free(size, ptr): on x86_64/aarch64, naturally-aligned
// 1/2/4/8 (and 16 on these targets) are lock-free.
_Bool cm__atomic_is_lock_free(size_t_ size, const volatile void *ptr){
    unsigned long a = (unsigned long)ptr;
    switch(size){
        case 1: return 1;
        case 2: return (a & 1) == 0;
        case 4: return (a & 3) == 0;
        case 8: return (a & 7) == 0;
        case 16: return (a & 15) == 0;
        default: return 0;
    }
}
// The macro atomic_is_lock_free(obj) calls this with the object pointer.
_Bool atomic_is_lock_free(const volatile void *obj){
    return cm__atomic_is_lock_free(8, obj);  // conservative: pointer-sized
}

// --- atomic_flag (the one mandatory lock-free type) ---
// atomic_flag is { _Atomic _Bool } i.e. a single byte/int. We operate on it via
// the lock-free builtins directly.
_Bool atomic_flag_test_and_set_explicit(volatile int *f, int mo){
    return __atomic_test_and_set((volatile void *)f, mo);
}
_Bool atomic_flag_test_and_set(volatile int *f){
    return __atomic_test_and_set((volatile void *)f, __ATOMIC_SEQ_CST);
}
void atomic_flag_clear_explicit(volatile int *f, int mo){
    __atomic_clear((volatile void *)f, mo);
}
void atomic_flag_clear(volatile int *f){
    __atomic_clear((volatile void *)f, __ATOMIC_SEQ_CST);
}

// --- fences ---
void atomic_thread_fence(int mo){ __atomic_thread_fence(mo); }
void atomic_signal_fence(int mo){ __atomic_signal_fence(mo); }
