// signal.c — <signal.h>: signal/raise/sigaction/sigprocmask/kill/sigsetops
// over the rt_sig* syscall tier (docs/10). musl-ABI-compatible.
//
// The userspace `struct sigaction` differs from the kernel's `struct
// k_sigaction`: the kernel struct is {handler, flags, restorer, mask[8]} with
// the *kernel* sigset (8 bytes on both x86_64 and aarch64), whereas the libc
// struct has a 128-byte sigset and places flags after the mask. We translate.
#include "cm_internal.h"

// --- kernel sigset is 8 bytes (NSIG=64). Userspace sigset_t is 128 bytes. ---
#define CM_NSIG 64
#define CM_KSIG_BYTES 8

// musl-compatible userspace struct sigaction layout (x86_64/aarch64):
//   sa_handler @0, sa_mask @8 (128B), sa_flags @136, sa_restorer @144.
struct cm_sigaction {
    void (*sa_handler)(int);     // union with sa_sigaction
    unsigned long sa_mask[16];   // 128-byte sigset_t
    int sa_flags;
    void (*sa_restorer)(void);
};

// Kernel k_sigaction (the rt_sigaction ABI):
struct cm_ksigaction {
    void (*handler)(int);
    unsigned long flags;
    void (*restorer)(void);
    unsigned long mask;          // 8-byte kernel sigset
};

#define CM_SA_RESTORER 0x04000000u

extern void __cm_restore_rt(void);

// --- sigset operations (operate on the 128-byte userspace sigset_t) ---
int sigemptyset(void *set){
    unsigned long *p = set;
    for(int i=0;i<16;i++) p[i]=0;
    return 0;
}
int sigfillset(void *set){
    unsigned long *p = set;
    for(int i=0;i<16;i++) p[i]=~0UL;
    return 0;
}
int sigaddset(void *set, int sig){
    if(sig<1 || sig>CM_NSIG){ cm_errno=22; return -1; }
    unsigned long *p = set;
    unsigned s = (unsigned)sig - 1;
    p[s/64] |= (1UL << (s%64));
    return 0;
}
int sigdelset(void *set, int sig){
    if(sig<1 || sig>CM_NSIG){ cm_errno=22; return -1; }
    unsigned long *p = set;
    unsigned s = (unsigned)sig - 1;
    p[s/64] &= ~(1UL << (s%64));
    return 0;
}
int sigismember(const void *set, int sig){
    if(sig<1 || sig>CM_NSIG){ cm_errno=22; return -1; }
    const unsigned long *p = set;
    unsigned s = (unsigned)sig - 1;
    return (p[s/64] >> (s%64)) & 1;
}

int sigaction(int sig, const void *act_, void *old_){
    const struct cm_sigaction *act = act_;
    struct cm_sigaction *old = old_;
    struct cm_ksigaction ka, ko;
    long r;
    if(act){
        ka.handler  = act->sa_handler;
        ka.flags    = (unsigned long)(unsigned)act->sa_flags;
        ka.mask     = act->sa_mask[0];   // low 64 signals
        // On x86_64 a restorer is mandatory for the kernel to return from the
        // handler; install ours and set SA_RESTORER. aarch64 ignores it.
#if defined(__x86_64__)
        ka.flags   |= CM_SA_RESTORER;
        ka.restorer = __cm_restore_rt;
#else
        ka.restorer = 0;
#endif
    }
    r = sc4(SYS_rt_sigaction, sig, act ? (long)&ka : 0,
            old ? (long)&ko : 0, CM_KSIG_BYTES);
    if(r<0){ cm_errno=(int)-r; return -1; }
    if(old){
        old->sa_handler = ko.handler;
        old->sa_flags   = (int)ko.flags;
        for(int i=0;i<16;i++) old->sa_mask[i]=0;
        old->sa_mask[0] = ko.mask;
        old->sa_restorer = ko.restorer;
    }
    return 0;
}

// signal(): ANSI-C wrapper over sigaction (SA_RESTART semantics, like musl).
typedef void (*cm_sighandler)(int);
cm_sighandler signal(int sig, cm_sighandler handler){
    struct cm_sigaction sa, old;
    sa.sa_handler = handler;
    for(int i=0;i<16;i++) sa.sa_mask[i]=0;
    sa.sa_flags = 0x10000000; // SA_RESTART
    sa.sa_restorer = 0;
    if(sigaction(sig, &sa, &old) < 0) return (cm_sighandler)(long)-1; // SIG_ERR
    return old.sa_handler;
}

int sigprocmask(int how, const void *set, void *old){
    return (int)set_errno(sc4(SYS_rt_sigprocmask, how, (long)set, (long)old, CM_KSIG_BYTES));
}

int kill(int pid, int sig){ return (int)set_errno(sc2(SYS_kill, pid, sig)); }

int raise(int sig){
    long tid = sc0(SYS_gettid);
    long pid = sc0(SYS_getpid);
    return (int)set_errno(sc3(SYS_tgkill, pid, tid, sig));
}

// --- helpers for sigsetjmp/siglongjmp (sigsetjmp asm calls this) ---
// __cm_sigjmp_save(how_ignored, sigset_t *out): capture current blocked set.
void __cm_sigjmp_save(int how, void *out){
    (void)how;
    // SIG_BLOCK with NULL set => no change, oldset returns current mask.
    sc4(SYS_rt_sigprocmask, 0 /*SIG_BLOCK*/, 0, (long)out, CM_KSIG_BYTES);
}

extern void longjmp(void *env, int val);

void siglongjmp(void *env, int val){
    // jmp_buf trailer: flag is right after the __jmp_buf array.
#if defined(__aarch64__)
    unsigned long *flag = (unsigned long *)((char*)env + 176);
    void *ss = (char*)env + 184;
#else
    unsigned long *flag = (unsigned long *)((char*)env + 64);
    void *ss = (char*)env + 72;
#endif
    if(*flag){
        sc4(SYS_rt_sigprocmask, 2 /*SIG_SETMASK*/, (long)ss, 0, CM_KSIG_BYTES);
    }
    longjmp(env, val);
}
