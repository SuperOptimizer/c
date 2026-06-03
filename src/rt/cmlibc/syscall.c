// syscall.c — the thin per-arch Linux syscall layer (docs/10 tier 3) plus the
// POSIX wrappers cmlibc and the toolchain need (read/write/open/close/mmap/
// stat/exec/etc.). Everything funnels through __cm_syscall6.
#include "cm_internal.h"

ssize_t_ read(int fd, void *buf, size_t_ n){ return set_errno(sc3(SYS_read,fd,(long)buf,(long)n)); }
ssize_t_ write(int fd, const void *buf, size_t_ n){ return set_errno(sc3(SYS_write,fd,(long)buf,(long)n)); }
int close(int fd){ return (int)set_errno(sc1(SYS_close,fd)); }

int open(const char *path, int flags, ...){
    long mode = 0;
    va_list ap; va_start(ap,flags); mode = (long)va_arg(ap,int); va_end(ap);
#ifndef CM_USE_AT
    return (int)set_errno(sc3(SYS_open,(long)path,flags,mode));
#else
    return (int)set_errno(sc4(SYS_openat,CM_AT_FDCWD,(long)path,flags,mode));
#endif
}

long __cm_lseek(int fd, long off, int whence){
    return set_errno(sc3(SYS_lseek,fd,off,whence));
}

int unlink(const char *path){
#ifndef CM_USE_AT
    return (int)set_errno(sc1(SYS_unlink,(long)path));
#else
    return (int)set_errno(sc3(SYS_unlinkat,CM_AT_FDCWD,(long)path,0));
#endif
}
int rename(const char *a, const char *b){
#ifndef CM_USE_AT
    return (int)set_errno(sc2(SYS_rename,(long)a,(long)b));
#else
    return (int)set_errno(sc4(SYS_renameat,CM_AT_FDCWD,(long)a,CM_AT_FDCWD,(long)b));
#endif
}
int fchmod(int fd, unsigned mode){ return (int)set_errno(sc2(SYS_fchmod,fd,mode)); }
int fsync(int fd){ return (int)set_errno(sc1(SYS_fsync,fd)); }
int getpid(void){ return (int)sc0(SYS_getpid); }

int fstat(int fd, void *st){ return (int)set_errno(sc2(SYS_fstat,fd,(long)st)); }
int stat(const char *path, void *st){
#ifndef CM_USE_AT
    return (int)set_errno(sc2(SYS_stat,(long)path,(long)st));
#else
    return (int)set_errno(sc4(SYS_newfstatat,CM_AT_FDCWD,(long)path,(long)st,0));
#endif
}

void *mmap(void *addr, size_t_ len, int prot, int flags, int fd, long off){
    long r = sc6(SYS_mmap,(long)addr,(long)len,prot,flags,fd,off);
    if(r<0 && r>-4096){ cm_errno=(int)-r; return (void*)-1; }
    return (void*)r;
}
int munmap(void *addr, size_t_ len){ return (int)set_errno(sc2(SYS_munmap,(long)addr,(long)len)); }

int isatty(int fd){
    long TCGETS = 0x5401;
    char buf[64];
    long r = sc3(SYS_ioctl, fd, TCGETS, (long)buf);
    return r==0 ? 1 : 0;
}

int sigaction(int sig, const void *act, void *old){
    return (int)set_errno(sc4(SYS_rt_sigaction,sig,(long)act,(long)old,8));
}
int sigemptyset(void *set){ if(set){ unsigned long *p=set; p[0]=0; } return 0; }
int raise(int sig){ int pid=getpid(); return (int)set_errno(sc2(SYS_tgkill,pid,sig)?sc2(SYS_kill,pid,sig):0); }

char **environ;

// system/execve — fork/execve("/bin/sh","-c",cmd)/wait4.
#if defined(__aarch64__)
static long do_fork(void){ return sc6(SYS_clone, 17 /*SIGCHLD*/, 0,0,0,0,0); }
#else
static long do_fork(void){ return sc0(SYS_fork); }
#endif
int execve(const char *path, char *const argv[], char *const envp[]){
    return (int)set_errno(sc3(SYS_execve,(long)path,(long)argv,(long)envp));
}
int system(const char *cmd){
    if(!cmd) return 1;
    long pid = do_fork();
    if(pid<0) return -1;
    if(pid==0){
        const char *sh="/bin/sh";
        char *argv[4]; argv[0]=(char*)sh; argv[1]=(char*)"-c"; argv[2]=(char*)cmd; argv[3]=0;
        execve(sh, argv, environ);
        sc1(SYS_exit_group,127);
        for(;;){}
    }
    int status=0;
    sc4(SYS_wait4, pid, (long)&status, 0, 0);
    return status;
}

// mkstemps — deterministic-ish unique name via getpid + counter.
static unsigned mkstemp_ctr;
int mkstemps(char *tmpl, int suffixlen){
    size_t_ L=strlen(tmpl);
    if((long)L < 6+suffixlen) return -1;
    char *X = tmpl + (L - 6 - (size_t_)suffixlen);
    for(int attempt=0; attempt<256; attempt++){
        unsigned r = (unsigned)getpid()*2654435761u + (mkstemp_ctr++)*40503u + (unsigned)attempt;
        for(int i=0;i<6;i++){ X[i] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"[r%36]; r/=36; r+=1; }
        int fd = open(tmpl, 0x40|0x80|0x2 /*O_CREAT|O_EXCL|O_RDWR*/, 0600);
        if(fd>=0) return fd;
    }
    return -1;
}
