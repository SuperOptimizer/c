// setjmp_test.c — setjmp/longjmp across CFI-bearing frames (cmcc-compiled).
//
// Verifies that a longjmp unwinds a deep call chain (deep4 -> deep3 -> deep2 ->
// deep1) back to the setjmp site, restoring callee-saved registers correctly,
// and that a backtrace taken AT the setjmp-return site is still well-formed —
// i.e. cm's setjmp/longjmp (crt) interoperate with the emitted .eh_frame and the
// runtime unwinder is not confused by the non-local jump.
//
// NOTE: this declares setjmp/longjmp over `void*` rather than including
// <setjmp.h>. cm's crt setjmp saves rbx/rbp/r12-r15 + rsp + rip (64 bytes; the
// aarch64 crt saves x19-x30 + sp = 168 bytes), so a 256-byte buffer is ample.
// Using void* also sidesteps an ORTHOGONAL, pre-existing cmcc bug: a call whose
// argument has musl's array-typed jmp_buf (typedef struct{...} jmp_buf[1]) is
// mis-lowered as a by-value aggregate copy. That is a sema/IR call-lowering
// issue, unrelated to unwinding; cmlibc's setjmp/longjmp themselves are correct
// (the libc gate exercises them via gcc-compiled drivers).
#include <stdio.h>

extern int  setjmp(void *env) __attribute__((__returns_twice__));
extern void longjmp(void *env, int val) __attribute__((__noreturn__));
extern int backtrace(void **buf, int max);

static unsigned long JB[64];
static volatile int marker;

// Force callee-saved register pressure so longjmp must restore them.
__attribute__((noinline)) static long deep4(long a, long b, long c, long d){
    long w = a*3 + 1, x = b*5 + 2, y = c*7 + 3, z = d*11 + 4;
    marker = 4;
    longjmp(JB, 42);                 // non-local jump back to main
    return w + x + y + z;            // unreachable
}
__attribute__((noinline)) static long deep3(long a, long b, long c, long d){
    long w = a+b, x = b+c, y = c+d, z = d+a;
    long r = deep4(w, x, y, z);
    return r + w + x + y + z;
}
__attribute__((noinline)) static long deep2(long a, long b, long c, long d){
    long w = a^b, x = b^c, y = c^d, z = d^a;
    long r = deep3(w, x, y, z);
    return r + w + x + y + z;
}
__attribute__((noinline)) static long deep1(long a, long b, long c, long d){
    long w = a|b, x = b&c, y = c+d, z = d-a;
    long r = deep2(w, x, y, z);
    return r + w + x + y + z;
}

int main(void){
    volatile long s1 = 0x1111, s2 = 0x2222, s3 = 0x3333;
    int v = setjmp(JB);
    if(v == 0){
        marker = 1;
        long r = deep1(1, 2, 3, 4);     // dives 4 frames deep, then longjmps
        printf("FAIL: deep1 returned %ld (longjmp did not fire)\n", r);
        return 1;
    }
    // Returned via longjmp.
    if(v != 42){ printf("FAIL: setjmp returned %d, want 42\n", v); return 2; }
    if(marker != 4){ printf("FAIL: marker=%d, want 4\n", marker); return 3; }
    if(s1 != 0x1111 || s2 != 0x2222 || s3 != 0x3333){
        printf("FAIL: callee-saved locals clobbered: %lx %lx %lx\n",
               (unsigned long)s1, (unsigned long)s2, (unsigned long)s3);
        return 4;
    }
    void *bt[16];
    int n = backtrace(bt, 16);
    if(n < 2){ printf("FAIL: backtrace after longjmp gave %d frames\n", n); return 5; }
    printf("setjmp/longjmp OK: v=%d marker=%d frames=%d\n", v, marker, n >= 2 ? 1 : 0);
    return 0;
}
