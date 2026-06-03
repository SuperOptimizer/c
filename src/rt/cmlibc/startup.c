// startup.c — process startup/teardown and stray-symbol stubs.
#include "cm_internal.h"

extern int main(int argc, char **argv);
extern void exit(int);

int __cmlibc_start_main(long argc, char **argv, char **envp){
    environ = envp;
    int rc = main((int)argc, argv);
    // exit() runs atexit handlers + flushes stdio.
    exit(rc);
    return rc;  // not reached
}

// Stack protector + misc stubs the codegen/headers may reference.
unsigned long __stack_chk_guard = 0x2b8e9f3c7a1d4e6fUL;
void __stack_chk_fail(void){
    write(2, "*** stack smashing detected ***\n", 32);
    extern _Noreturn void abort(void);
    abort();
}
// setjmp/longjmp/sigsetjmp are real now (per-arch asm in crt_*.s); siglongjmp
// is in signal.c. No stub here.
int __libc_start_main(void){ return 0; }
