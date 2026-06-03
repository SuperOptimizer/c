// cm_internal.h — shared internal definitions for cmlibc TUs.
//
// cmlibc is freestanding (-ffreestanding -nostdinc): it includes NO system
// headers except the compiler-provided freestanding set (stdint/stddef/stdarg).
// This header centralizes the types, syscall tier, and errno used across the
// per-header translation units (string.c, ctype.c, stdlib.c, stdio.c, math.c,
// errno.c, syscall.c, startup.c).
//
// Build model: each .c file is #included by cmlibc.c (the umbrella TU) so the
// self-host bootstrap continues to compile a single _cmlibc.o. The split into
// per-header files is for structure/maintainability and matches docs/10's
// 3-tier (ISO API -> internal -> per-arch syscall) layering.

#ifndef CMLIBC_INTERNAL_H
#define CMLIBC_INTERNAL_H

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

typedef long ssize_t_;
typedef unsigned long size_t_;

// ---------------------------------------------------------------------------
// Per-arch Linux syscall numbers (tier 3).
// ---------------------------------------------------------------------------
#if defined(__aarch64__)
enum {
    SYS_openat = 56, SYS_close = 57, SYS_read = 63, SYS_write = 64,
    SYS_fstat = 80, SYS_fsync = 82, SYS_newfstatat = 79,
    SYS_renameat = 38, SYS_unlinkat = 35, SYS_fchmod = 52,
    SYS_mmap = 222, SYS_munmap = 215, SYS_getpid = 172,
    SYS_rt_sigaction = 134, SYS_kill = 129, SYS_tgkill = 131,
    SYS_clone = 220, SYS_execve = 221, SYS_wait4 = 260, SYS_exit_group = 94,
    SYS_ioctl = 29, SYS_gettid = 178, SYS_lseek = 62,
    SYS_clock_gettime = 113, SYS_nanosleep = 101, SYS_clock_nanosleep = 115,
    SYS_futex = 98, SYS_set_tid_address = 96, SYS_sched_yield = 124,
    SYS_exit = 93, SYS_rt_sigprocmask = 135,
};
#define CM_AT_FDCWD (-100)
#define CM_USE_AT   1   // aarch64 has no plain open/stat/unlink/rename: use *at
#else // x86_64
enum {
    SYS_read = 0, SYS_write = 1, SYS_open = 2, SYS_close = 3,
    SYS_stat = 4, SYS_fstat = 5, SYS_lseek = 8, SYS_mmap = 9, SYS_munmap = 11,
    SYS_rt_sigaction = 13, SYS_ioctl = 16, SYS_rename = 82,
    SYS_fsync = 74, SYS_fchmod = 91, SYS_unlink = 87,
    SYS_getpid = 39, SYS_fork = 57, SYS_execve = 59, SYS_exit_group = 231,
    SYS_wait4 = 61, SYS_kill = 62, SYS_gettid = 186, SYS_tgkill = 234,
    SYS_clone = 56, SYS_openat = 257, SYS_newfstatat = 262,
    SYS_clock_gettime = 228, SYS_nanosleep = 35, SYS_clock_nanosleep = 230,
    SYS_futex = 202, SYS_set_tid_address = 218, SYS_sched_yield = 24,
    SYS_exit = 60, SYS_rt_sigprocmask = 14,
};
#define CM_AT_FDCWD (-100)
#endif

extern long __cm_syscall6(long n, long a1, long a2, long a3,
                          long a4, long a5, long a6);
static inline long sc0(long n){return __cm_syscall6(n,0,0,0,0,0,0);}
static inline long sc1(long n,long a){return __cm_syscall6(n,a,0,0,0,0,0);}
static inline long sc2(long n,long a,long b){return __cm_syscall6(n,a,b,0,0,0,0);}
static inline long sc3(long n,long a,long b,long c){return __cm_syscall6(n,a,b,c,0,0,0);}
static inline long sc4(long n,long a,long b,long c,long d){return __cm_syscall6(n,a,b,c,d,0,0);}
static inline long sc6(long n,long a,long b,long c,long d,long e,long f){return __cm_syscall6(n,a,b,c,d,e,f);}

// ---------------------------------------------------------------------------
// errno (tier 2). Defined in errno.c.
// ---------------------------------------------------------------------------
int *__errno_location(void);
#define cm_errno (*__errno_location())
// set_errno: translate a kernel return (negative errno in [-4095,-1]) into the
// POSIX -1/errno convention.
long __cm_set_errno(long r);
#define set_errno(r) __cm_set_errno(r)

// ---------------------------------------------------------------------------
// POSIX surface used internally (tier 1/2). Defined in syscall.c.
// ---------------------------------------------------------------------------
ssize_t_ read(int fd, void *buf, size_t_ n);
ssize_t_ write(int fd, const void *buf, size_t_ n);
int close(int fd);
int open(const char *path, int flags, ...);
long __cm_lseek(int fd, long off, int whence);
void *mmap(void *addr, size_t_ len, int prot, int flags, int fd, long off);
int munmap(void *addr, size_t_ len);
int getpid(void);
int raise(int sig);
extern char **environ;

// ---------------------------------------------------------------------------
// Internal cross-TU helpers.
// ---------------------------------------------------------------------------
size_t_ strlen(const char *s);
void *memcpy(void *d, const void *s, size_t_ n);
void *memset(void *d, int c, size_t_ n);
void *memmove(void *d, const void *s, size_t_ n);
void *malloc(size_t_ n);
void free(void *p);
void *realloc(void *p, size_t_ n);
void *calloc(size_t_ nm, size_t_ sz);

// stdio internal: flush all open streams (called at exit).
void __cm_stdio_flush_all(void);
// atexit/exit internal: run registered handlers.
void __cm_run_atexit(void);

// ---------------------------------------------------------------------------
// Threads support (tier 3): the raw clone trampoline (per-arch asm) plus the
// futex primitive. Used by threads.c.
// ---------------------------------------------------------------------------
// __cm_clone: create a thread running fn(arg) on the given (top-of-)stack.
// Returns the child tid in the parent, never returns in the child (the child
// runs fn then exits). Implemented in crt_*.s.
int __cm_clone(int (*fn)(void *), void *stack_top, int flags, void *arg,
               void *ptid, void *tls, void *ctid);

// futex(2) op constants (FUTEX_PRIVATE_FLAG | op).
#define CM_FUTEX_WAIT (0 | 128)
#define CM_FUTEX_WAKE (1 | 128)
static inline int cm_futex(volatile int *uaddr, int op, int val,
                           const void *timeout){
    return (int)sc6(SYS_futex, (long)uaddr, op, val, (long)timeout, 0, 0);
}
static inline void cm_futex_wait(volatile int *uaddr, int expect){
    sc6(SYS_futex, (long)uaddr, CM_FUTEX_WAIT, expect, 0, 0, 0);
}
static inline void cm_futex_wake(volatile int *uaddr, int n){
    sc6(SYS_futex, (long)uaddr, CM_FUTEX_WAKE, n, 0, 0, 0);
}

#endif // CMLIBC_INTERNAL_H
