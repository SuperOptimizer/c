// asan.c — minimal AddressSanitizer runtime for cm (-fsanitize=address).
//
// Shadow scheme (the standard ASan/x86-64 Linux layout): one shadow byte per
// 8 application bytes, shadow address = (addr >> 3) + 0x7fff8000. A shadow byte
// value k in [0,8] means the first k bytes of that 8-byte granule are
// addressable and the remaining (8-k) are poisoned; a negative (>=0x80) value
// is a poison code (redzone / freed / stack). The compiler emits, before every
// instrumented load/store, an inline shadow probe; on a poisoned access it calls
// one of the __asan_report_{load,store}{1,2,4,8,16,_n} entry points below, which
// print a one-line report and abort.
//
// The runtime also provides redzoned malloc/free interceptors (via the weak
// __asan_malloc_hook / __asan_free_hook that stdlib.c consults), a quarantine
// for use-after-free + double-free detection, global registration, and the
// stack-frame poison helpers the compiler calls. Freestanding: mmap + write(2)
// only. OPT-IN: nothing here runs unless the program was built with
// -fsanitize=address, so the default path is untouched.

#include "cm_internal.h"

void abort(void);   // stdlib.c

// ---------------------------------------------------------------------------
// Shadow memory.
// ---------------------------------------------------------------------------
#define ASAN_SHADOW_OFFSET 0x7fff8000UL
#define ASAN_SHADOW_SCALE  3
#define ASAN_SHADOW_GRAIN  8

// Poison codes (match the classic ASan kHeapLeftRedzone / kStack/Global family
// closely enough for human-readable reports; any value with the high bit set is
// "poisoned").
#define ASAN_HEAP_REDZONE   0xfa
#define ASAN_HEAP_FREED     0xfd
#define ASAN_STACK_LEFT     0xf1
#define ASAN_STACK_MID      0xf2
#define ASAN_STACK_RIGHT    0xf3
#define ASAN_GLOBAL_REDZONE 0xf9

// Master enable. WEAK 0 here; the compiler emits a STRONG `int __asan_active=1`
// into any translation unit built with -fsanitize=address (mirroring the UBSan
// __ubsan_abort_on_error pattern). When 0 the malloc/free/realloc hooks are pure
// passthroughs to the raw allocator and no shadow is mapped — so a cmlibc linked
// into a NON-ASan program behaves exactly as before (default path unchanged).
__attribute__((weak)) int __asan_active = 0;

static int asan_shadow_ready = 0;

static inline unsigned char *asan_shadow_of(unsigned long addr) {
    return (unsigned char *)((addr >> ASAN_SHADOW_SCALE) + ASAN_SHADOW_OFFSET);
}

// The shadow covers the low ~addressable range we use (heap from our mmap'd
// arenas + stack + globals). We map a generous shadow window at startup. For a
// 47-bit user space the full shadow is 2^44 bytes; we cannot reserve that as
// committed memory, but MAP_NORESERVE anonymous memory is lazily faulted, so the
// reservation is cheap (only touched pages cost RAM).
#define ASAN_SHADOW_BEG 0x00007fff8000UL
#define ASAN_SHADOW_END 0x10007fff7fffUL

void __asan_init(void) {
    if (asan_shadow_ready) return;
    asan_shadow_ready = 1;
    unsigned long len = ASAN_SHADOW_END - ASAN_SHADOW_BEG;
    // PROT_READ|WRITE=3 ; MAP_PRIVATE|ANON|NORESERVE|FIXED = 0x22 | 0x4000 | 0x10
    void *p = mmap((void *)ASAN_SHADOW_BEG, len, 3, 0x22 | 0x4000, -1, 0);
    if (p == (void *)-1) {
        // FIXED retry: ask the kernel to place it where we want.
        p = mmap((void *)ASAN_SHADOW_BEG, len, 3, 0x22 | 0x4000 | 0x10, -1, 0);
    }
    (void)p;
}

// Poison [addr, addr+size) with the given code (size need not be granule-
// aligned for the tail; we mark whole granules as poisoned).
static void asan_poison(unsigned long addr, unsigned long size, unsigned char code) {
    if (!asan_shadow_ready) return;
    unsigned long beg = addr;
    unsigned long end = addr + size;
    // Whole granules in [beg,end) -> shadow = code.
    unsigned long g = beg;
    while (g < end) {
        unsigned char *s = asan_shadow_of(g);
        *s = code;
        g += ASAN_SHADOW_GRAIN;
    }
}

// Unpoison [addr, addr+size): mark fully-addressable granules 0 and the final
// partial granule with the count of addressable bytes.
static void asan_unpoison(unsigned long addr, unsigned long size) {
    if (!asan_shadow_ready) return;
    unsigned long beg = addr;
    unsigned long end = addr + size;
    unsigned long full_end = end & ~(unsigned long)(ASAN_SHADOW_GRAIN - 1);
    unsigned long g = beg & ~(unsigned long)(ASAN_SHADOW_GRAIN - 1);
    for (; g < full_end; g += ASAN_SHADOW_GRAIN)
        *asan_shadow_of(g) = 0;
    unsigned rem = (unsigned)(end & (ASAN_SHADOW_GRAIN - 1));
    if (rem) *asan_shadow_of(full_end) = (unsigned char)rem;
}

// ---------------------------------------------------------------------------
// Reporting.
// ---------------------------------------------------------------------------
unsigned long __asan_error_count = 0;

static void a_puts(const char *s) {
    if (!s) return;
    unsigned long n = 0; while (s[n]) n++;
    if (n) (void)write(2, s, n);
}
static void a_puthex(unsigned long v) {
    char buf[19]; int i = (int)sizeof buf; buf[--i] = '\0';
    buf[--i] = '0'; buf[--i] = '0'; // placeholder overwritten below if needed
    i = (int)sizeof buf; buf[--i] = '\0';
    if (v == 0) { buf[--i] = '0'; }
    while (v) { unsigned d = (unsigned)(v & 0xf); buf[--i] = (char)(d < 10 ? '0'+d : 'a'+(d-10)); v >>= 4; }
    a_puts("0x"); a_puts(buf + i);
}

// Classify a poison code into a human kind for the report.
static const char *asan_kind_of(unsigned long addr) {
    if (!asan_shadow_ready) return "unknown-crash";
    unsigned char s = *asan_shadow_of(addr);
    switch (s) {
        case ASAN_HEAP_REDZONE:   return "heap-buffer-overflow";
        case ASAN_HEAP_FREED:     return "heap-use-after-free";
        case ASAN_STACK_LEFT:
        case ASAN_STACK_MID:
        case ASAN_STACK_RIGHT:    return "stack-buffer-overflow";
        case ASAN_GLOBAL_REDZONE: return "global-buffer-overflow";
        default:                  return "heap-buffer-overflow";
    }
}

static void asan_report(unsigned long addr, unsigned long size, int is_write) {
    __asan_error_count++;
    a_puts("==ERROR: AddressSanitizer: ");
    a_puts(asan_kind_of(addr));
    a_puts(is_write ? " on write of size " : " on read of size ");
    // small size, decimal
    char d[4]; int j = 4; d[--j] = '\0';
    if (size == 0) d[--j] = '0';
    { unsigned long v = size; while (v) { d[--j] = (char)('0' + v % 10); v /= 10; } }
    a_puts(d + j);
    a_puts(" at ");
    a_puthex(addr);
    a_puts("\n");
    abort();
}

// The compiler-called report entry points. Fixed-size variants take just the
// address; the _n variant also takes the size.
#define ASAN_REPORT(sz) \
    void __asan_report_load##sz(unsigned long a)  { asan_report(a, sz, 0); } \
    void __asan_report_store##sz(unsigned long a) { asan_report(a, sz, 1); }
ASAN_REPORT(1) ASAN_REPORT(2) ASAN_REPORT(4) ASAN_REPORT(8) ASAN_REPORT(16)
#undef ASAN_REPORT
void __asan_report_load_n(unsigned long a, unsigned long n)  { asan_report(a, n, 0); }
void __asan_report_store_n(unsigned long a, unsigned long n) { asan_report(a, n, 1); }

// Out-of-line slow-path check (the compiler can also inline the probe). Returns
// (never) — reports + aborts when poisoned. Used by the _n size class.
void __asan_loadN(unsigned long addr, unsigned long size) {
    if (!asan_shadow_ready) return;
    for (unsigned long i = 0; i < size; i++) {
        unsigned char s = *asan_shadow_of(addr + i);
        if (s) {
            unsigned k = (unsigned)((addr + i) & (ASAN_SHADOW_GRAIN - 1));
            if (s >= 0x80 || k >= s) asan_report(addr + i, size, 0);
        }
    }
}
void __asan_storeN(unsigned long addr, unsigned long size) {
    if (!asan_shadow_ready) return;
    for (unsigned long i = 0; i < size; i++) {
        unsigned char s = *asan_shadow_of(addr + i);
        if (s) {
            unsigned k = (unsigned)((addr + i) & (ASAN_SHADOW_GRAIN - 1));
            if (s >= 0x80 || k >= s) asan_report(addr + i, size, 1);
        }
    }
}

// ---------------------------------------------------------------------------
// Heap interceptors (redzone + quarantine).
//
// stdlib.c's malloc/free consult the weak hooks __asan_malloc_hook /
// __asan_free_hook; this TU defines them strong so that an ASan-linked program
// gets redzoned allocations. Layout of an ASan chunk:
//
//   [ left redzone (32B, holds asan_chunk header) ][ user payload ][ right rz ]
//
// The header records the user size so free() can poison exactly the payload and
// detect double-free. Freed chunks go on a quarantine FIFO (kept poisoned) so a
// dangling pointer dereference is caught as use-after-free before the memory is
// recycled.
// ---------------------------------------------------------------------------
#define ASAN_RZ_LEFT  32
#define ASAN_RZ_RIGHT 32
#define ASAN_CHUNK_MAGIC   0xA5A5C0DEu
#define ASAN_CHUNK_FREED   0xDEADC0DEu

typedef struct asan_chunk {
    unsigned long  user_size;
    unsigned       magic;
    unsigned       _pad;
} asan_chunk;

// quarantine ring
#define ASAN_QUARANTINE 256
static void  *asan_quar[ASAN_QUARANTINE];
static unsigned long asan_quar_sz[ASAN_QUARANTINE];
static int    asan_quar_head = 0;
static int    asan_quar_count = 0;

void *__asan_real_alloc(unsigned long total); // -> stdlib raw arena alloc
void  __asan_real_free(void *raw);

// Strong hooks consulted by stdlib.c.
void *__asan_malloc_hook(unsigned long n) {
    if (!__asan_active) return __asan_real_alloc(n);  // passthrough (non-ASan)
    if (!asan_shadow_ready) __asan_init();
    unsigned long total = ASAN_RZ_LEFT + n + ASAN_RZ_RIGHT;
    total = (total + 7) & ~7UL;
    char *raw = (char *)__asan_real_alloc(total);
    if (!raw) return 0;
    asan_chunk *h = (asan_chunk *)raw;
    h->user_size = n;
    h->magic = ASAN_CHUNK_MAGIC;
    char *user = raw + ASAN_RZ_LEFT;
    // Poison both redzones; unpoison the user payload.
    asan_poison((unsigned long)raw, ASAN_RZ_LEFT, ASAN_HEAP_REDZONE);
    asan_unpoison((unsigned long)user, n);
    unsigned long right = (unsigned long)user + ((n + 7) & ~7UL);
    asan_poison(right, ASAN_RZ_RIGHT, ASAN_HEAP_REDZONE);
    return user;
}

// Returns 1 if p was an ASan chunk and has been handled (poisoned/quarantined),
// 0 if it is not ours (let stdlib handle / ignore).
int __asan_free_hook(void *p) {
    if (!__asan_active) return 0;  // passthrough: not our chunk -> raw free
    if (!p) return 1;
    char *raw = (char *)p - ASAN_RZ_LEFT;
    asan_chunk *h = (asan_chunk *)raw;
    if (h->magic == ASAN_CHUNK_FREED) {
        a_puts("==ERROR: AddressSanitizer: attempting double-free at ");
        a_puthex((unsigned long)p);
        a_puts("\n");
        __asan_error_count++;
        abort();
    }
    if (h->magic != ASAN_CHUNK_MAGIC) return 0; // not an ASan chunk
    unsigned long n = h->user_size;
    h->magic = ASAN_CHUNK_FREED;
    // Poison the whole user payload as freed -> dangling deref => use-after-free.
    asan_poison((unsigned long)p, (n + 7) & ~7UL, ASAN_HEAP_FREED);
    // Quarantine: defer actual reuse so UAF stays catchable.
    if (asan_quar_count == ASAN_QUARANTINE) {
        // evict oldest -> truly free it
        void *old = asan_quar[asan_quar_head];
        if (old) __asan_real_free(old);
        asan_quar[asan_quar_head] = raw;
        asan_quar_sz[asan_quar_head] = n;
        asan_quar_head = (asan_quar_head + 1) % ASAN_QUARANTINE;
    } else {
        int idx = (asan_quar_head + asan_quar_count) % ASAN_QUARANTINE;
        asan_quar[idx] = raw;
        asan_quar_sz[idx] = n;
        asan_quar_count++;
    }
    return 1;
}

// realloc hook: returns 1 and writes *out when handled, else 0.
int __asan_realloc_hook(void *p, unsigned long n, void **out) {
    if (!__asan_active) return 0;  // passthrough to raw realloc
    if (!p) { *out = __asan_malloc_hook(n); return 1; }
    char *raw = (char *)p - ASAN_RZ_LEFT;
    asan_chunk *h = (asan_chunk *)raw;
    if (h->magic != ASAN_CHUNK_MAGIC) return 0;
    unsigned long old = h->user_size;
    void *q = __asan_malloc_hook(n);
    if (q) {
        unsigned long cpy = old < n ? old : n;
        memcpy(q, p, cpy);
    }
    __asan_free_hook(p);
    *out = q;
    return 1;
}

// ---------------------------------------------------------------------------
// Stack-frame poison helpers (compiler-emitted around frames with locals).
// The compiler poisons each local's redzone on entry and unpoisons (clears) the
// whole frame region on exit.
// ---------------------------------------------------------------------------
void __asan_poison_stack_memory(unsigned long addr, unsigned long size) {
    asan_poison(addr, size, ASAN_STACK_MID);
}
void __asan_unpoison_stack_memory(unsigned long addr, unsigned long size) {
    asan_unpoison(addr, size);
}

// ---------------------------------------------------------------------------
// Global registration. The compiler emits an array of these descriptors and a
// constructor calling __asan_register_globals; we poison each global's right
// redzone.
// ---------------------------------------------------------------------------
typedef struct {
    unsigned long beg;        // address of the global
    unsigned long size;       // size in bytes (without redzone)
    unsigned long size_rz;    // size with right redzone
    const char   *name;       // nullable
} asan_global;

void __asan_register_globals(asan_global *g, unsigned long n) {
    if (!asan_shadow_ready) __asan_init();
    for (unsigned long i = 0; i < n; i++) {
        asan_unpoison(g[i].beg, g[i].size);
        unsigned long rz_beg = g[i].beg + ((g[i].size + 7) & ~7UL);
        unsigned long rz_end = g[i].beg + g[i].size_rz;
        if (rz_end > rz_beg)
            asan_poison(rz_beg, rz_end - rz_beg, ASAN_GLOBAL_REDZONE);
    }
}
void __asan_unregister_globals(asan_global *g, unsigned long n) {
    for (unsigned long i = 0; i < n; i++) asan_unpoison(g[i].beg, g[i].size_rz);
}
