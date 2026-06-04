// backtrace.c driver — exercise the cm runtime unwinder + symbolizer.
//
// f -> g -> h, where h() calls backtrace() and prints the symbolized frames,
// then a forced crash path verifies the crash handler prints a stack trace.
// Run as: ./backtrace_cm           (prints in-process backtrace)
//         ./backtrace_cm crash     (forces a SIGSEGV -> crash handler trace)
#include <stdio.h>
#include <string.h>

// cm (and glibc) execinfo surface.
extern int backtrace(void **buf, int max);
extern char **backtrace_symbols(void *const *buf, int n);
extern void backtrace_symbols_fd(void *const *buf, int n, int fd);
extern void __cm_install_crash_handler(void);

static volatile int sink;
static int *volatile null_ptr = 0;   // opaque to the optimizer

__attribute__((noinline)) static void h(void){
    void *bt[32];
    int n = backtrace(bt, 32);
    printf("backtrace: %d frames\n", n >= 3 ? 1 : 0);  // stable: >=3 frames
    // Print symbolized frames to stdout via fd.
    fflush(stdout);
    backtrace_symbols_fd(bt, n, 1);
}

__attribute__((noinline)) static void g(void){ sink++; h(); sink++; }
__attribute__((noinline)) static void f(void){ sink++; g(); sink++; }

__attribute__((noinline)) static void crash_h(void){
    int *p = null_ptr;        // optimizer cannot prove this is null
    *p = 42;                  // SIGSEGV
    sink += *p;
}
__attribute__((noinline)) static void crash_g(void){ sink++; crash_h(); }
__attribute__((noinline)) static void crash_f(void){ sink++; crash_g(); }

int main(int argc, char **argv){
    if(argc > 1 && strcmp(argv[1], "crash") == 0){
        __cm_install_crash_handler();
        crash_f();
        return 0;
    }
    f();
    return 0;
}
