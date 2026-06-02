// cmlibc.c — the cm freestanding C library (docs/10).
//
// A self-contained, hosted-subset C library over the raw Linux syscall ABI for
// x86_64 and aarch64. It resolves the ~55-symbol libc surface that the cm
// toolchain (cmcc/cmas/cmld/cmar) references, so those tools can be linked into
// standalone static Linux ELF binaries with NO foreign (musl/glibc) objects.
//
// Posture (docs/10 §1): cmlibc is a *runtime output* of the toolchain. During
// bring-up it is built by the host cross-compiler (clang -target *-linux), since
// printf requires C variadics that cmcc does not yet lower (cmcc can *call*
// variadic functions but not *define* them — see src/parse/cm_parse_decl.c:196).
// cmlibc is a fixed artifact linked identically into stage1/stage2/stage3 tool
// binaries, so it does not perturb the self-host determinism gate.
//
// Determinism: nothing here reaches an emitted artifact except program output
// the tools themselves format; cmlibc adds no addresses/time/pid to tool output.
//
// This is intentionally freestanding: it includes NO system headers and defines
// every type/constant it needs, so it compiles against the bare freestanding
// header set with -ffreestanding -nostdinc.

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

typedef long ssize_t_;
typedef unsigned long size_t_;

// ---------------------------------------------------------------------------
// Per-arch Linux syscall numbers.
// ---------------------------------------------------------------------------
#if defined(__aarch64__)
enum {
    SYS_openat = 56, SYS_close = 57, SYS_read = 63, SYS_write = 64,
    SYS_fstat = 80, SYS_fsync = 82, SYS_newfstatat = 79,
    SYS_renameat = 38, SYS_unlinkat = 35, SYS_fchmod = 52,
    SYS_mmap = 222, SYS_munmap = 215, SYS_getpid = 172,
    SYS_rt_sigaction = 134, SYS_kill = 129, SYS_tgkill = 131,
    SYS_clone = 220, SYS_execve = 221, SYS_wait4 = 260, SYS_exit_group = 94,
    SYS_ioctl = 29, SYS_gettid = 178,
};
#define CM_AT_FDCWD (-100)
#define CM_USE_AT   1   // aarch64 has no plain open/stat/unlink/rename: use *at
#else // x86_64
enum {
    SYS_read = 0, SYS_write = 1, SYS_open = 2, SYS_close = 3,
    SYS_stat = 4, SYS_fstat = 5, SYS_mmap = 9, SYS_munmap = 11,
    SYS_rt_sigaction = 13, SYS_ioctl = 16, SYS_rename = 82,
    SYS_fsync = 74, SYS_fchmod = 91, SYS_unlink = 87,
    SYS_getpid = 39, SYS_fork = 57, SYS_execve = 59, SYS_exit_group = 231,
    SYS_wait4 = 61, SYS_kill = 62, SYS_gettid = 186, SYS_tgkill = 234,
    SYS_clone = 56, SYS_openat = 257, SYS_newfstatat = 262,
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
// errno
// ---------------------------------------------------------------------------
static int cm_errno;
int *__errno_location(void){ return &cm_errno; }
static long set_errno(long r){ if(r<0 && r>-4096){ cm_errno=(int)-r; return -1; } return r; }

// ---------------------------------------------------------------------------
// raw syscall wrappers (POSIX surface)
// ---------------------------------------------------------------------------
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
    return (int)set_errno(__cm_syscall6(SYS_renameat,CM_AT_FDCWD,(long)a,CM_AT_FDCWD,(long)b,0));
#endif
}
int fchmod(int fd, unsigned mode){ return (int)set_errno(sc2(SYS_fchmod,fd,mode)); }
int fsync(int fd){ return (int)set_errno(sc1(SYS_fsync,fd)); }
int getpid(void){ return (int)sc0(SYS_getpid); }

// stat: cm only needs st_size and st_mode. We expose a struct stat compatible
// with the kernel layout for the fields cm reads (size at a fixed offset).
struct cm_kstat { unsigned char _pad[48]; long st_size; unsigned char _pad2[88]; };
// The real kernel stat is arch-specific; cm's headers declare its own. We read
// into a generous buffer and pull st_size from the known kernel offset.
struct cm_statbuf {
#if defined(__aarch64__)
    unsigned long st_dev, st_ino; unsigned int st_mode, st_nlink, st_uid, st_gid;
    unsigned long st_rdev, _pad1; long st_size; int st_blksize, _pad2; long st_blocks;
    long st_atime,st_atimensec,st_mtime,st_mtimensec,st_ctime,st_ctimensec; unsigned _u[2];
#else
    unsigned long st_dev, st_ino, st_nlink; unsigned int st_mode, st_uid, st_gid, _pad0;
    unsigned long st_rdev; long st_size; long st_blksize; long st_blocks;
    long st_atime,st_atimensec,st_mtime,st_mtimensec,st_ctime,st_ctimensec; long _u[3];
#endif
};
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
    // ioctl(fd, TCGETS, &buf): success => tty. TCGETS differs by arch.
#if defined(__aarch64__)
    long TCGETS = 0x5401;
#else
    long TCGETS = 0x5401;
#endif
    char buf[64];
    long r = sc3(SYS_ioctl, fd, TCGETS, (long)buf);
    return r==0 ? 1 : 0;
}

// rt_sigaction: cm passes a struct sigaction*; the kernel ABI needs the
// restorer/flags. cm's own struct sigaction (from its headers) is laid out
// kernel-compatibly for the fields it sets; we forward the 4th arg = sigsetsize.
int sigaction(int sig, const void *act, void *old){
    return (int)set_errno(sc4(SYS_rt_sigaction,sig,(long)act,(long)old,8));
}
int sigemptyset(void *set){ if(set){ unsigned long *p=set; p[0]=0; } return 0; }
int raise(int sig){ int pid=getpid(); return (int)set_errno(sc2(SYS_tgkill,pid,sig)?sc2(SYS_kill,pid,sig):0); }
void abort(void){ raise(6 /*SIGABRT*/); sc1(SYS_exit_group,127); for(;;){} }

// getenv over the saved environ.
char **environ;
char *getenv(const char *name){
    if(!environ) return 0;
    size_t_ nl=0; while(name[nl]) nl++;
    for(char **e=environ; *e; e++){
        char *s=*e; size_t_ i=0;
        for(; i<nl; i++) if(s[i]!=name[i]) break;
        if(i==nl && s[i]=='=') return s+nl+1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// mem / string
// ---------------------------------------------------------------------------
void *memset(void *d, int c, size_t_ n){ unsigned char *p=d; for(size_t_ i=0;i<n;i++) p[i]=(unsigned char)c; return d; }
void *memcpy(void *d, const void *s, size_t_ n){ unsigned char *a=d; const unsigned char *b=s; for(size_t_ i=0;i<n;i++) a[i]=b[i]; return d; }
void *memmove(void *d, const void *s, size_t_ n){
    unsigned char *a=d; const unsigned char *b=s;
    if(a<b){ for(size_t_ i=0;i<n;i++) a[i]=b[i]; }
    else if(a>b){ for(size_t_ i=n;i>0;i--) a[i-1]=b[i-1]; }
    return d;
}
int memcmp(const void *x, const void *y, size_t_ n){
    const unsigned char *a=x,*b=y;
    for(size_t_ i=0;i<n;i++){ if(a[i]!=b[i]) return (int)a[i]-(int)b[i]; }
    return 0;
}
size_t_ strlen(const char *s){ size_t_ n=0; while(s[n]) n++; return n; }
int strcmp(const char *a, const char *b){ while(*a&&*a==*b){a++;b++;} return (int)(unsigned char)*a-(int)(unsigned char)*b; }
int strncmp(const char *a, const char *b, size_t_ n){ for(size_t_ i=0;i<n;i++){ if(a[i]!=b[i]||!a[i]) return (int)(unsigned char)a[i]-(int)(unsigned char)b[i]; } return 0; }
char *strchr(const char *s, int c){ for(;;s++){ if(*s==(char)c) return (char*)s; if(!*s) return 0; } }
char *strrchr(const char *s, int c){ const char *r=0; for(;;s++){ if(*s==(char)c) r=s; if(!*s) return (char*)r; } }
char *strstr(const char *h, const char *n){
    if(!*n) return (char*)h;
    for(; *h; h++){ const char *a=h,*b=n; while(*a&&*b&&*a==*b){a++;b++;} if(!*b) return (char*)h; }
    return 0;
}
unsigned long strtoul(const char *s, char **end, int base){
    const char *p=s; while(*p==' '||*p=='\t') p++;
    int neg=0; if(*p=='+'||*p=='-'){ neg=(*p=='-'); p++; }
    if((base==0||base==16)&&p[0]=='0'&&(p[1]=='x'||p[1]=='X')){ p+=2; base=16; }
    if(base==0){ base=(p[0]=='0')?8:10; }
    unsigned long v=0;
    for(;;p++){ int d; char c=*p;
        if(c>='0'&&c<='9') d=c-'0';
        else if(c>='a'&&c<='z') d=c-'a'+10;
        else if(c>='A'&&c<='Z') d=c-'A'+10;
        else break;
        if(d>=base) break; v=v*base+d;
    }
    if(end) *end=(char*)p;
    return neg? (unsigned long)(-(long)v) : v;
}
unsigned long long strtoull(const char *s, char **end, int base){ return (unsigned long long)strtoul(s,end,base); }

// ---------------------------------------------------------------------------
// math: only ldexp + trunc used (by cm_apfloat.c).
// ---------------------------------------------------------------------------
double ldexp(double x, int e){
    // multiply by 2^e using a loop on the exponent (exact, no libm).
    if(x==0.0) return x;
    while(e>0){ x*=2.0; e--; }
    while(e<0){ x*=0.5; e++; }
    return x;
}
double trunc(double x){
    long long i=(long long)x; double r=(double)i; (void)r;
    return (double)i;
}
int __fpclassifyl(long double x){ (void)x; return 4 /*FP_NORMAL*/; }

// ---------------------------------------------------------------------------
// malloc / free — coarse mmap arena + free list (single-threaded).
// ---------------------------------------------------------------------------
typedef struct blk { size_t_ size; struct blk *next; } blk;
static blk *free_list;
#define ALIGN16(n) (((n)+15)&~(size_t_)15)
#define ARENA_CHUNK (1u<<20)
static char *arena_ptr; static size_t_ arena_left;

static void *raw_morecore(size_t_ n){
    size_t_ want = n>ARENA_CHUNK ? n : ARENA_CHUNK;
    // PROT_READ|WRITE=3, MAP_PRIVATE|MAP_ANONYMOUS=0x22
    void *p = mmap(0, want, 3, 0x22, -1, 0);
    if(p==(void*)-1) return 0;
    arena_ptr=(char*)p; arena_left=want; return p;
}
void *malloc(size_t_ n){
    if(n==0) n=1;
    size_t_ need = ALIGN16(n) + 16;   // header
    for(blk **pp=&free_list; *pp; pp=&(*pp)->next){
        if((*pp)->size>=need){ blk *b=*pp; *pp=b->next; return (char*)b+16; }
    }
    if(arena_left<need){ if(!raw_morecore(need)) return 0; }
    blk *b=(blk*)arena_ptr; arena_ptr+=need; arena_left-=need;
    b->size=need; b->next=0;
    return (char*)b+16;
}
void free(void *p){
    if(!p) return;
    blk *b=(blk*)((char*)p-16);
    b->next=free_list; free_list=b;
}

// ---------------------------------------------------------------------------
// stdio — buffered FILE over fd. Only the cm surface is implemented.
// ---------------------------------------------------------------------------
typedef struct cm_FILE {
    int fd;
    int err;
    int writing;
    size_t_ buflen;
    char buf[4096];
} FILE;

static FILE cm_stdin_  = { 0, 0, 0, 0, {0} };
static FILE cm_stdout_ = { 1, 0, 1, 0, {0} };
static FILE cm_stderr_ = { 2, 0, 1, 0, {0} };
FILE *stdin  = &cm_stdin_;
FILE *stdout = &cm_stdout_;
FILE *stderr = &cm_stderr_;

static void file_flush(FILE *f){
    size_t_ off=0;
    while(off<f->buflen){
        ssize_t_ w=write(f->fd,f->buf+off,f->buflen-off);
        if(w<=0){ f->err=1; break; }
        off+=(size_t_)w;
    }
    f->buflen=0;
}
int fflush(FILE *f){ if(f) file_flush(f); return 0; }

static void file_putc(FILE *f, char c){
    if(f->buflen==sizeof f->buf) file_flush(f);
    f->buf[f->buflen++]=c;
    if(c=='\n' && f->fd==2) file_flush(f);  // line-buffer stderr
}

FILE *fopen(const char *path, const char *mode){
    int flags, m=0644;
    if(mode[0]=='r'){ flags = (mode[1]=='+')?2:0; }
    else if(mode[0]=='w'){ flags = 0x41 | (mode[1]=='+'?2:1); /*O_CREAT|O_TRUNC|O_WRONLY*/ flags = 0x241 | (mode[1]=='+'?0x40:0); flags = (mode[1]=='+'?0x42:0x01)|0x40|0x200; }
    else if(mode[0]=='a'){ flags = (mode[1]=='+'?0x42:0x01)|0x40|0x400; }
    else { flags=0; }
    int fd = open(path, flags, m);
    if(fd<0) return 0;
    FILE *f = malloc(sizeof(FILE));
    if(!f){ close(fd); return 0; }
    f->fd=fd; f->err=0; f->writing=(mode[0]!='r'); f->buflen=0;
    return f;
}
int fclose(FILE *f){ if(!f) return -1; file_flush(f); int fd=f->fd; if(fd>2){ close(fd); free(f);} return 0; }

size_t_ fwrite(const void *ptr, size_t_ sz, size_t_ nm, FILE *f){
    size_t_ total=sz*nm; const char *p=ptr;
    for(size_t_ i=0;i<total;i++) file_putc(f,p[i]);
    return sz? nm : 0;
}
int fputc(int c, FILE *f){ file_putc(f,(char)c); return c; }
int fputs(const char *s, FILE *f){ while(*s) file_putc(f,*s++); return 0; }

char *fgets(char *buf, int n, FILE *f){
    if(n<=0) return 0;
    int i=0;
    while(i<n-1){
        char c; ssize_t_ r=read(f->fd,&c,1);
        if(r<=0){ if(i==0) return 0; break; }
        buf[i++]=c;
        if(c=='\n') break;
    }
    buf[i]=0;
    return buf;
}

// ---------------------------------------------------------------------------
// printf core — supports %s %c %d %i %u %x %X %p %zu %zd %ld %lu %lld %llu
// %g (minimal), width (incl '*'), zero pad, left-justify, '+'/' ' for ints.
// All cm format strings use only this subset (verified across the source).
// ---------------------------------------------------------------------------
static void out_str(FILE *f, const char *s, size_t_ n){ for(size_t_ i=0;i<n;i++) file_putc(f,s[i]); }

static int fmt_uint(char *out, unsigned long long v, int base, int upper){
    char tmp[32]; int i=0;
    const char *dig = upper? "0123456789ABCDEF" : "0123456789abcdef";
    if(v==0) tmp[i++]='0';
    while(v){ tmp[i++]=dig[v%base]; v/=base; }
    int n=i; for(int j=0;j<i;j++) out[j]=tmp[i-1-j];
    return n;
}

// minimal %g: print integer part + up to 6 significant fractional digits.
static int fmt_double(char *out, double v){
    int n=0;
    if(v<0){ out[n++]='-'; v=-v; }
    unsigned long long ip=(unsigned long long)v;
    double frac=v-(double)ip;
    n+=fmt_uint(out+n, ip, 10, 0);
    if(frac>1e-9){
        out[n++]='.';
        for(int k=0;k<6 && frac>1e-9;k++){ frac*=10; int d=(int)frac; out[n++]=(char)('0'+d); frac-=d; }
    }
    return n;
}

static int do_vfprintf(FILE *f, const char *fmt, va_list ap){
    int count=0;
    char nb[64];
    for(const char *p=fmt; *p; p++){
        if(*p!='%'){ file_putc(f,*p); count++; continue; }
        p++;
        int left=0, zero=0, plus=0, space=0;
        for(;;p++){
            if(*p=='-') left=1; else if(*p=='0') zero=1;
            else if(*p=='+') plus=1; else if(*p==' ') space=1;
            else break;
        }
        int width=0;
        if(*p=='*'){ width=va_arg(ap,int); p++; }
        else while(*p>='0'&&*p<='9'){ width=width*10+(*p-'0'); p++; }
        int prec=-1;
        if(*p=='.'){ p++; prec=0; if(*p=='*'){ prec=va_arg(ap,int); p++; } else while(*p>='0'&&*p<='9'){ prec=prec*10+(*p-'0'); p++; } }
        int lng=0; while(*p=='l'){ lng++; p++; } if(*p=='z'||*p=='t'){ lng=2; p++; } if(*p=='h'){ p++; }

        char c=*p;
        const char *s=0; int slen=0; int isneg=0; int nlen=0;
        switch(c){
            case 's': {
                s = va_arg(ap,const char*); if(!s) s="(null)";
                while(s[slen]) slen++;
                if(prec>=0 && slen>prec) slen=prec;
                break;
            }
            case 'c': { nb[0]=(char)va_arg(ap,int); s=nb; slen=1; break; }
            case '%': { nb[0]='%'; s=nb; slen=1; break; }
            case 'd': case 'i': {
                long long v = (lng>=2)? va_arg(ap,long long) : (long long)va_arg(ap,int);
                unsigned long long u; if(v<0){ isneg=1; u=(unsigned long long)(-v);} else u=(unsigned long long)v;
                nlen=fmt_uint(nb,u,10,0); s=nb; slen=nlen; break;
            }
            case 'u': {
                unsigned long long v = (lng>=2)? va_arg(ap,unsigned long long) : (unsigned long long)va_arg(ap,unsigned);
                nlen=fmt_uint(nb,v,10,0); s=nb; slen=nlen; break;
            }
            case 'x': case 'X': {
                unsigned long long v = (lng>=2)? va_arg(ap,unsigned long long) : (unsigned long long)va_arg(ap,unsigned);
                nlen=fmt_uint(nb,v,16,c=='X'); s=nb; slen=nlen; break;
            }
            case 'p': {
                unsigned long long v = (unsigned long long)(size_t_)va_arg(ap,void*);
                nb[0]='0'; nb[1]='x'; nlen=2+fmt_uint(nb+2,v,16,0); s=nb; slen=nlen; break;
            }
            case 'g': case 'f': case 'e': {
                double v=va_arg(ap,double); nlen=fmt_double(nb,v); s=nb; slen=nlen; break;
            }
            default: { file_putc(f,'%'); file_putc(f,c); count+=2; continue; }
        }
        int sign = (isneg||plus||space) && (c=='d'||c=='i');
        char signch = isneg?'-':(plus?'+':' ');
        int total = slen + (sign?1:0);
        int pad = width>total ? width-total : 0;
        if(!left && !zero) { for(int i=0;i<pad;i++){ file_putc(f,' '); count++; } }
        if(sign){ file_putc(f,signch); count++; }
        if(!left && zero){ for(int i=0;i<pad;i++){ file_putc(f,'0'); count++; } }
        out_str(f,s,(size_t_)slen); count+=slen;
        if(left){ for(int i=0;i<pad;i++){ file_putc(f,' '); count++; } }
    }
    return count;
}

int vfprintf(FILE *f, const char *fmt, va_list ap){ return do_vfprintf(f,fmt,ap); }
int fprintf(FILE *f, const char *fmt, ...){ va_list ap; va_start(ap,fmt); int r=do_vfprintf(f,fmt,ap); va_end(ap); return r; }
int printf(const char *fmt, ...){ va_list ap; va_start(ap,fmt); int r=do_vfprintf(stdout,fmt,ap); va_end(ap); return r; }

// snprintf via a transient memory FILE-like sink.
struct memsink { char *buf; size_t_ cap; size_t_ len; };
static int vsnprintf_impl(char *buf, size_t_ cap, const char *fmt, va_list ap){
    // Render into a temp FILE buffered to a pipe? Simpler: render to a scratch
    // heap buffer via a captured FILE that writes to memory. We reuse the
    // printf core by formatting into a large stack/heap area through a fake fd.
    // For cm's tiny snprintf needs we format manually into buf.
    char tmp[2048]; FILE mf; mf.fd=-1; mf.err=0; mf.writing=1; mf.buflen=0;
    // capture: temporarily redirect file_putc by buffering everything in mf.buf
    // (cap is small for cm's uses). We do a self-contained pass:
    (void)tmp;
    int n = do_vfprintf(&mf, fmt, ap);  // accumulates in mf.buf up to 4096
    size_t_ have = mf.buflen;
    if(cap>0){ size_t_ k = have<cap-1?have:cap-1; for(size_t_ i=0;i<k;i++) buf[i]=mf.buf[i]; buf[k]=0; }
    return n;
}
int vsnprintf(char *buf, size_t_ cap, const char *fmt, va_list ap){ return vsnprintf_impl(buf,cap,fmt,ap); }
int snprintf(char *buf, size_t_ cap, const char *fmt, ...){ va_list ap; va_start(ap,fmt); int r=vsnprintf_impl(buf,cap,fmt,ap); va_end(ap); return r; }

// ---------------------------------------------------------------------------
// mkstemps — cm driver only; deterministic-ish unique name via getpid + counter.
// ---------------------------------------------------------------------------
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

// ---------------------------------------------------------------------------
// system() — fork/execve("/bin/sh","-c",cmd)/wait4. Used by the cmcc driver
// (not on the stage2 -c hot path, but required for symbol resolution).
// ---------------------------------------------------------------------------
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

// ---------------------------------------------------------------------------
// startup
// ---------------------------------------------------------------------------
extern int main(int argc, char **argv);
int __cmlibc_start_main(long argc, char **argv, char **envp){
    environ = envp;
    int rc = main((int)argc, argv);
    fflush(stdout); fflush(stderr);
    return rc;
}

// Stack protector + misc stubs the codegen/headers may reference.
unsigned long __stack_chk_guard = 0x2b8e9f3c7a1d4e6fUL;
void __stack_chk_fail(void){ fputs("*** stack smashing detected ***\n", stderr); abort(); }
void longjmp(void *env, int val){ (void)env; (void)val; abort(); }  // cm never calls
int __libc_start_main(void){ return 0; } // not used; present for stray refs
