// stdlib.c — <stdlib.h>: a real binning allocator, numeric conversions,
// abs/div, qsort/bsearch, rand/srand, getenv/setenv, abort/exit/atexit.
// C23 semantics; behavior matched to musl.
#include "cm_internal.h"

// ===========================================================================
// Allocator — segregated free lists (size-class bins) backed by mmap'd arenas.
//
// Layout: every allocation carries a 16-byte header { size; magic } and is
// 16-byte aligned. Free blocks are threaded on a per-class free list. Small
// requests (<= 4096 after rounding) use power-of-two-ish size classes; larger
// requests are served directly from the arena (and from a "large" first-fit
// list on free, so realloc/free of large blocks are reusable).
//
// This is a real allocator (correct free + realloc + reuse), single-threaded,
// deterministic (no address-dependent behavior in control flow). It never
// returns memory to the kernel — fine for a toolchain process lifetime.
// ===========================================================================

#define HDR_MAGIC 0x6d416c6cu  // 'mAll'
typedef struct hdr {
    size_t_ size;        // usable payload size (the rounded class size)
    unsigned magic;
    unsigned cls;        // size-class index, or 0xffffffff for "large"
    struct hdr *next;    // free-list link (only valid while free)
} hdr;

#define ALIGN_UP(n,a) (((n)+((a)-1)) & ~(size_t_)((a)-1))
#define HDR_SZ ALIGN_UP(sizeof(hdr),16)

// Size classes: 16,32,48,64,...,256, then 384,512,768,1024,1536,2048,3072,4096.
#define NCLASS 23
static const size_t_ class_sz[NCLASS] = {
    16,32,48,64,80,96,112,128,160,192,224,256,
    320,384,512,640,768,1024,1280,1536,2048,3072,4096
};
static hdr *bins[NCLASS];
static hdr *large_free;   // first-fit list for large blocks

static char *arena_ptr;
static size_t_ arena_left;
#define ARENA_CHUNK (1u<<20)

static void *arena_alloc(size_t_ n){
    n = ALIGN_UP(n,16);
    if(arena_left < n){
        size_t_ want = n>ARENA_CHUNK ? ALIGN_UP(n,4096) : ARENA_CHUNK;
        // PROT_READ|WRITE=3, MAP_PRIVATE|MAP_ANONYMOUS=0x22
        void *p = mmap(0, want, 3, 0x22, -1, 0);
        if(p==(void*)-1) return 0;
        arena_ptr=(char*)p; arena_left=want;
    }
    void *r=arena_ptr; arena_ptr+=n; arena_left-=n; return r;
}

static int size_to_class(size_t_ n){
    for(int i=0;i<NCLASS;i++) if(class_sz[i]>=n) return i;
    return -1;  // large
}

// ASan interception hooks (defined strong in asan.c when -fsanitize=address is
// linked; weak-null otherwise). When non-null they own the allocation/free,
// adding redzones + quarantine. The public malloc/free/realloc below consult
// them; __cm_raw_* is the underlying binning allocator the hooks call back into
// (and which the default, non-ASan build uses directly).
__attribute__((weak)) void *__asan_malloc_hook(size_t_ n);
__attribute__((weak)) int   __asan_free_hook(void *p);
__attribute__((weak)) int   __asan_realloc_hook(void *p, size_t_ n, void **out);

static void *__cm_raw_malloc(size_t_ n);
static void  __cm_raw_free(void *p);

// Bridges used by asan.c to reach the underlying allocator without re-entering
// the hook (raw chunk carries our hdr already via __cm_raw_malloc).
void *__asan_real_alloc(size_t_ total){ return __cm_raw_malloc(total); }
void  __asan_real_free(void *raw){ __cm_raw_free(raw); }

void *malloc(size_t_ n){
    if(__asan_malloc_hook) return __asan_malloc_hook(n);
    return __cm_raw_malloc(n);
}

static void *__cm_raw_malloc(size_t_ n){
    if(n==0) n=1;
    int cls = size_to_class(n);
    if(cls >= 0){
        size_t_ csz = class_sz[cls];
        if(bins[cls]){
            hdr *h=bins[cls]; bins[cls]=h->next;
            h->magic=HDR_MAGIC; h->next=0;
            return (char*)h+HDR_SZ;
        }
        hdr *h = arena_alloc(HDR_SZ+csz);
        if(!h) return 0;
        h->size=csz; h->magic=HDR_MAGIC; h->cls=(unsigned)cls; h->next=0;
        return (char*)h+HDR_SZ;
    }
    // large: first-fit on the large free list.
    size_t_ need = ALIGN_UP(n,16);
    for(hdr **pp=&large_free; *pp; pp=&(*pp)->next){
        if((*pp)->size >= need){
            hdr *h=*pp; *pp=h->next;
            h->magic=HDR_MAGIC; h->next=0;
            return (char*)h+HDR_SZ;
        }
    }
    hdr *h = arena_alloc(HDR_SZ+need);
    if(!h) return 0;
    h->size=need; h->magic=HDR_MAGIC; h->cls=0xffffffffu; h->next=0;
    return (char*)h+HDR_SZ;
}

void free(void *p){
    if(!p) return;
    if(__asan_free_hook){ if(__asan_free_hook(p)) return; }
    __cm_raw_free(p);
}

static void __cm_raw_free(void *p){
    if(!p) return;
    hdr *h=(hdr*)((char*)p-HDR_SZ);
    if(h->magic!=HDR_MAGIC) return;  // not ours / double-ish; ignore safely
    h->magic=0;
    if(h->cls==0xffffffffu){ h->next=large_free; large_free=h; }
    else { h->next=bins[h->cls]; bins[h->cls]=h; }
}

void *realloc(void *p, size_t_ n){
    if(__asan_realloc_hook){ void *out=0; if(__asan_realloc_hook(p,n,&out)) return out; }
    if(!p) return malloc(n);
    if(n==0){ free(p); return 0; }
    hdr *h=(hdr*)((char*)p-HDR_SZ);
    if(h->magic!=HDR_MAGIC) return 0;
    if(h->size >= n) return p;       // current block already big enough
    void *q=malloc(n);
    if(!q) return 0;
    memcpy(q,p,h->size);             // copy old payload (<= h->size, <= n)
    free(p);
    return q;
}

void *calloc(size_t_ nm, size_t_ sz){
    size_t_ total;
    if(nm && sz > (size_t_)-1 / nm){ cm_errno=12; return 0; }  // ENOMEM on overflow
    total = nm*sz;
    void *p=malloc(total);
    if(p) memset(p,0,total);
    return p;
}

void *aligned_alloc(size_t_ align, size_t_ n){
    if(align<16) align=16;
    // Over-allocate and align within. We store the original header by ensuring
    // the returned pointer's preceding HDR_SZ holds a valid hdr we created.
    // Simpler: since our base payloads are 16-aligned, satisfy larger aligns by
    // allocating align+n and placing an aligned payload with its own back-link.
    if((align & (align-1)) != 0) return 0;  // must be power of two
    size_t_ req = n + align + sizeof(void*);
    char *raw = malloc(req);
    if(!raw) return 0;
    size_t_ base = (size_t_)raw + sizeof(void*);
    size_t_ aligned = ALIGN_UP(base, align);
    ((void**)aligned)[-1] = raw;   // back-link to the malloc'd block
    return (void*)aligned;
}

// ===========================================================================
// abs / div
// ===========================================================================
int abs(int x){ return x<0 ? -x : x; }
long labs(long x){ return x<0 ? -x : x; }
long long llabs(long long x){ return x<0 ? -x : x; }

typedef struct { int quot, rem; } div_t;
typedef struct { long quot, rem; } ldiv_t;
typedef struct { long long quot, rem; } lldiv_t;
div_t div(int a, int b){ div_t r; r.quot=a/b; r.rem=a%b; return r; }
ldiv_t ldiv(long a, long b){ ldiv_t r; r.quot=a/b; r.rem=a%b; return r; }
lldiv_t lldiv(long long a, long long b){ lldiv_t r; r.quot=a/b; r.rem=a%b; return r; }

// ===========================================================================
// strtol family
// ===========================================================================
#define CM_LONG_MAX  0x7fffffffffffffffL
#define CM_LONG_MIN  (-CM_LONG_MAX-1L)
#define CM_ULONG_MAX 0xffffffffffffffffUL

static int ctype_space(int c){ return c==' '||c=='\t'||c=='\n'||c=='\v'||c=='\f'||c=='\r'; }

// Core unsigned parse with overflow clamping + errno=ERANGE(34).
static int strtox_overflow;  // set by the last strtox call
static unsigned long long strtox(const char *s, char **end, int base,
                                 int *neg_out, unsigned long long limit){
    const char *p=s;
    while(ctype_space((unsigned char)*p)) p++;
    int neg=0;
    if(*p=='+'||*p=='-'){ neg=(*p=='-'); p++; }
    if((base==0||base==16) && p[0]=='0' && (p[1]=='x'||p[1]=='X')){
        // only consume 0x if a hex digit follows
        char d=p[2];
        if((d>='0'&&d<='9')||(d>='a'&&d<='f')||(d>='A'&&d<='F')){ p+=2; base=16; }
        else { base=(base==0)?10:base; }
    } else if(base==0){
        base = (p[0]=='0') ? 8 : 10;
    }
    const char *start=p;
    unsigned long long v=0; int overflow=0;
    for(;;p++){
        int d; char c=*p;
        if(c>='0'&&c<='9') d=c-'0';
        else if(c>='a'&&c<='z') d=c-'a'+10;
        else if(c>='A'&&c<='Z') d=c-'A'+10;
        else break;
        if(d>=base) break;
        if(v > (limit-(unsigned long long)d)/(unsigned long long)base) overflow=1;
        v = v*(unsigned long long)base + (unsigned long long)d;
    }
    if(p==start){ // no digits consumed: end points at original s (per C);
                  // musl sets EINVAL(22) on a no-conversion strtol/strtoul.
        if(end) *end=(char*)s;
        if(neg_out) *neg_out=0;
        strtox_overflow=0;
        cm_errno=22;
        return 0;
    }
    if(end) *end=(char*)p;
    if(neg_out) *neg_out=neg;
    strtox_overflow = overflow;
    if(overflow){ cm_errno=34; v=limit; }
    return v;
}

long strtol(const char *s, char **end, int base){
    int neg;
    unsigned long long lim = CM_ULONG_MAX;
    unsigned long long v = strtox(s,end,base,&neg, lim);
    // clamp to LONG range
    if(neg){
        if(v > (unsigned long long)CM_LONG_MAX+1ull){ cm_errno=34; return CM_LONG_MIN; }
        return -(long)v;
    } else {
        if(v > (unsigned long long)CM_LONG_MAX){ cm_errno=34; return CM_LONG_MAX; }
        return (long)v;
    }
}
long long strtoll(const char *s, char **end, int base){ return (long long)strtol(s,end,base); }

unsigned long strtoul(const char *s, char **end, int base){
    int neg;
    unsigned long long v = strtox(s,end,base,&neg, CM_ULONG_MAX);
    // On overflow musl returns ULONG_MAX for BOTH signs (no modular negate).
    if(strtox_overflow) return (unsigned long)CM_ULONG_MAX;
    return neg ? (unsigned long)(0ULL - v) : (unsigned long)v;
}
unsigned long long strtoull(const char *s, char **end, int base){
    int neg;
    unsigned long long v = strtox(s,end,base,&neg, CM_ULONG_MAX);
    if(strtox_overflow) return CM_ULONG_MAX;
    return neg ? (0ULL - v) : v;
}

int atoi(const char *s){ return (int)strtol(s,0,10); }
long atol(const char *s){ return strtol(s,0,10); }
long long atoll(const char *s){ return strtoll(s,0,10); }

// strtod / strtof — implemented in math.c (needs pow10 helpers); declared here.
double strtod(const char *s, char **end);
float strtof(const char *s, char **end){ return (float)strtod(s,end); }
double atof(const char *s){ return strtod(s,0); }

// ===========================================================================
// qsort / bsearch — deterministic. qsort uses median-of-three quicksort with
// insertion-sort cutoff; ties resolved by index-independent comparison only,
// so output is fully determined by the comparator.
// ===========================================================================
static void swap_bytes(char *a, char *b, size_t_ n){
    for(size_t_ i=0;i<n;i++){ char t=a[i]; a[i]=b[i]; b[i]=t; }
}
typedef int (*cmpfn)(const void*, const void*);

static void insertion_sort(char *base, size_t_ n, size_t_ sz, cmpfn cmp){
    for(size_t_ i=1;i<n;i++){
        for(size_t_ j=i; j>0 && cmp(base+j*sz, base+(j-1)*sz)<0; j--)
            swap_bytes(base+j*sz, base+(j-1)*sz, sz);
    }
}
static void qsort_rec(char *base, size_t_ n, size_t_ sz, cmpfn cmp){
    while(n>12){
        // median-of-three pivot (low, mid, high) -> move to position 1
        size_t_ mid=n/2;
        char *lo=base, *md=base+mid*sz, *hi=base+(n-1)*sz;
        if(cmp(md,lo)<0) swap_bytes(md,lo,sz);
        if(cmp(hi,lo)<0) swap_bytes(hi,lo,sz);
        if(cmp(hi,md)<0) swap_bytes(hi,md,sz);
        // pivot = md value; partition (Hoare-ish around md copied to pivot slot)
        char *pivot=md;
        size_t_ i=0, j=n-1;
        for(;;){
            while(cmp(base+i*sz, pivot)<0) i++;
            while(cmp(pivot, base+j*sz)<0) j--;
            if(i>=j) break;
            swap_bytes(base+i*sz, base+j*sz, sz);
            if(pivot==base+i*sz) pivot=base+j*sz;
            else if(pivot==base+j*sz) pivot=base+i*sz;
            i++; if(j>0) j--;
        }
        // recurse into the smaller side, loop on the larger (bounded stack)
        size_t_ left_n=j+1;
        size_t_ right_n=n-left_n;
        if(left_n < right_n){
            qsort_rec(base, left_n, sz, cmp);
            base += left_n*sz; n = right_n;
        } else {
            qsort_rec(base+left_n*sz, right_n, sz, cmp);
            n = left_n;
        }
    }
    insertion_sort(base, n, sz, cmp);
}
void qsort(void *base, size_t_ n, size_t_ sz, cmpfn cmp){
    if(n<2 || sz==0) return;
    qsort_rec((char*)base, n, sz, cmp);
}
void *bsearch(const void *key, const void *base, size_t_ n, size_t_ sz, cmpfn cmp){
    size_t_ lo=0, hi=n;
    while(lo<hi){
        size_t_ mid=lo+(hi-lo)/2;
        const char *e=(const char*)base+mid*sz;
        int c=cmp(key,e);
        if(c<0) hi=mid;
        else if(c>0) lo=mid+1;
        else return (void*)e;
    }
    return 0;
}

// ===========================================================================
// rand / srand — deterministic LCG (musl-compatible glibc-style not required;
// we use a fixed, documented PRNG). RAND_MAX = 0x7fffffff.
// ===========================================================================
static unsigned long long rand_state = 1;
void srand(unsigned seed){ rand_state = seed - 1; }
int rand(void){
    rand_state = 6364136223846793005ULL*rand_state + 1442695040888963407ULL;
    return (int)((rand_state >> 33) & 0x7fffffff);
}

// ===========================================================================
// getenv / setenv / unsetenv
// ===========================================================================
char *getenv(const char *name){
    if(!environ) return 0;
    size_t_ nl=strlen(name);
    for(char **e=environ; *e; e++){
        char *s=*e; size_t_ i=0;
        for(; i<nl; i++) if(s[i]!=name[i]) break;
        if(i==nl && s[i]=='=') return s+nl+1;
    }
    return 0;
}
// A growable environ. We keep our own array once we mutate.
static char **env_alloc;     // our malloc'd environ array (NULL-terminated)
static size_t_ env_cap;
static int env_owned;

static int env_index(const char *name, size_t_ nl){
    if(!environ) return -1;
    for(int i=0; environ[i]; i++){
        char *s=environ[i]; size_t_ k=0;
        for(; k<nl; k++) if(s[k]!=name[k]) break;
        if(k==nl && s[k]=='=') return i;
    }
    return -1;
}
static void env_take_ownership(void){
    if(env_owned) return;
    size_t_ n=0; if(environ) while(environ[n]) n++;
    env_cap = n+8;
    env_alloc = malloc(env_cap*sizeof(char*));
    if(!env_alloc){ env_cap=0; return; }
    for(size_t_ i=0;i<n;i++) env_alloc[i]=environ[i];
    env_alloc[n]=0;
    environ=env_alloc; env_owned=1;
}
int setenv(const char *name, const char *val, int overwrite){
    if(!name || !*name){ cm_errno=22; return -1; }
    size_t_ nl=strlen(name);
    int idx=env_index(name,nl);
    if(idx>=0 && !overwrite) return 0;
    size_t_ vl=strlen(val);
    char *entry=malloc(nl+vl+2);
    if(!entry){ cm_errno=12; return -1; }
    memcpy(entry,name,nl); entry[nl]='=';
    memcpy(entry+nl+1,val,vl); entry[nl+1+vl]=0;
    env_take_ownership();
    if(!env_owned){ cm_errno=12; return -1; }
    if(idx>=0){ environ[idx]=entry; return 0; }
    size_t_ n=0; while(environ[n]) n++;
    if(n+2 > env_cap){
        size_t_ ncap=env_cap*2+8;
        char **ne=realloc(env_alloc, ncap*sizeof(char*));
        if(!ne){ cm_errno=12; return -1; }
        env_alloc=ne; environ=ne; env_cap=ncap;
    }
    environ[n]=entry; environ[n+1]=0;
    return 0;
}
int unsetenv(const char *name){
    if(!name || !*name){ cm_errno=22; return -1; }
    size_t_ nl=strlen(name);
    int idx=env_index(name,nl);
    if(idx<0) return 0;
    env_take_ownership();
    if(!env_owned) return 0;
    idx=env_index(name,nl);  // re-find after possible reorg
    if(idx<0) return 0;
    int i=idx;
    for(; environ[i]; i++) environ[i]=environ[i+1];
    return 0;
}

// ===========================================================================
// atexit / exit / abort / _Exit / quick_exit
// ===========================================================================
#define ATEXIT_MAX 64
static void (*atexit_fns[ATEXIT_MAX])(void);
static int atexit_n;
static void (*quick_fns[ATEXIT_MAX])(void);
static int quick_n;

int atexit(void (*fn)(void)){
    if(atexit_n>=ATEXIT_MAX) return -1;
    atexit_fns[atexit_n++]=fn; return 0;
}
int at_quick_exit(void (*fn)(void)){
    if(quick_n>=ATEXIT_MAX) return -1;
    quick_fns[quick_n++]=fn; return 0;
}
void __cm_run_atexit(void){
    for(int i=atexit_n-1;i>=0;i--) atexit_fns[i]();
}
_Noreturn void _Exit(int code){
    sc1(SYS_exit_group, code & 0xff);
    for(;;){}
}
_Noreturn void exit(int code){
    __cm_run_atexit();
    __cm_stdio_flush_all();
    _Exit(code);
}
_Noreturn void quick_exit(int code){
    for(int i=quick_n-1;i>=0;i--) quick_fns[i]();
    _Exit(code);
}
_Noreturn void abort(void){
    raise(6 /*SIGABRT*/);
    sc1(SYS_exit_group,134);
    for(;;){}
}

extern int raise(int);
