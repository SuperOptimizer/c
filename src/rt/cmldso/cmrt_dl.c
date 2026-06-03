// cmrt_dl.c — cmld.so, the cm runtime dynamic loader (docs/09 §8).
//
// A no-malloc, position-independent ELF interpreter for cmld-built dynamic
// executables. It is the PT_INTERP of those exes. The kernel maps the exe and
// this interpreter, then jumps to our _start (cmrt_dlstart_*.s) with the
// process-startup stack (argc/argv/envp/auxv) intact.
//
// Sequence (docs/09 §8.2):
//   (1) self-relocate (asm stub already applied our RELATIVE relocs)
//   (2) read auxv (AT_PHDR/AT_PHNUM/AT_ENTRY/AT_BASE/...)
//   (3) build the link map from the main exe's PT_DYNAMIC
//   (4) load DT_NEEDED dependencies (mmap PT_LOAD segments)
//   (5) apply RELATIVE + GLOB_DAT + JUMP_SLOT relocations (eager bind)
//   (6) set up initial-exec TLS (build TCB + DTV, copy .tdata templates)
//   (7) run DT_INIT / DT_INIT_ARRAY (deps first)
//   (8) jump to the program entry (AT_ENTRY)
//
// Constraints (docs/09 §8.1): NO libc, NO arenas, NO malloc, NO diagnostics
// engine. Freestanding over raw syscalls. A tiny mmap-backed bump allocator for
// bookkeeping. Self-relocates before touching any global.
//
// This file is compiled -ffreestanding -nostdinc and links ONLY the asm stub
// (cmrt_dlstart_x86_64.s) — no cmlibc, no libcm_support. Built into cmld.so.

// Freestanding: no system headers (cmcc ships none). Define exactly what we use.
typedef unsigned char      uint8_t;
typedef unsigned short     uint16_t;
typedef unsigned int       uint32_t;
typedef unsigned long      uint64_t;
typedef long               int64_t;
typedef unsigned long      size_t;
#define UINT64_C(x) x##UL
#define INT64_C(x)  x##L

// ---------------------------------------------------------------------------
// Syscalls (x86-64 only for the shipped slice; arm64 mirrors via the stub).
// ---------------------------------------------------------------------------
extern long __cm_dl_syscall6(long n, long a1, long a2, long a3,
                             long a4, long a5, long a6);

enum {
    SYS_read = 0, SYS_write = 1, SYS_close = 3, SYS_mmap = 9,
    SYS_munmap = 11, SYS_openat = 257, SYS_exit_group = 231,
};
#define AT_FDCWD (-100)
#define O_RDONLY 0

#define PROT_READ  0x1
#define PROT_WRITE 0x2
#define PROT_EXEC  0x4
#define MAP_PRIVATE  0x02
#define MAP_ANON     0x20
#define MAP_FIXED    0x10
#define PAGE 0x1000UL

static long sc1(long n, long a){ return __cm_dl_syscall6(n,a,0,0,0,0,0); }
static long sc3(long n, long a, long b, long c){ return __cm_dl_syscall6(n,a,b,c,0,0,0); }
static long sc6(long n, long a, long b, long c, long d, long e, long f){
    return __cm_dl_syscall6(n,a,b,c,d,e,f);
}

static void dl_write(int fd, const char *s, size_t n){ (void)sc3(SYS_write, fd, (long)s, (long)n); }
static size_t dl_strlen(const char *s){ size_t n=0; while (s[n]) n++; return n; }
static void dl_puts2(const char *s){ dl_write(2, s, dl_strlen(s)); }

[[noreturn]] static void dl_fatal(const char *msg, const char *arg){
    dl_puts2("cmld.so: ");
    dl_puts2(msg);
    if (arg){ dl_puts2(": "); dl_puts2(arg); }
    dl_puts2("\n");
    (void)sc1(SYS_exit_group, 127);
    for(;;){}
}

static void *dl_memcpy(void *d, const void *s, size_t n){
    unsigned char *dp=d; const unsigned char *sp=s;
    for (size_t i=0;i<n;i++) dp[i]=sp[i];
    return d;
}
static void dl_memset(void *d, int c, size_t n){
    unsigned char *dp=d; for (size_t i=0;i<n;i++) dp[i]=(unsigned char)c;
}
static int dl_strcmp(const char *a, const char *b){
    while (*a && *a==*b){a++;b++;} return (int)((unsigned char)*a)-(int)((unsigned char)*b);
}

// ---------------------------------------------------------------------------
// Minimal ELF structs (LE, ELFCLASS64). Local copy — no shared header to keep
// this TU truly freestanding.
// ---------------------------------------------------------------------------
typedef struct { uint8_t e_ident[16]; uint16_t e_type, e_machine; uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff; uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx; } Ehdr;
typedef struct { uint32_t p_type, p_flags; uint64_t p_offset, p_vaddr, p_paddr,
    p_filesz, p_memsz, p_align; } Phdr;
typedef struct { int64_t d_tag; uint64_t d_val; } Dyn;
typedef struct { uint32_t st_name; uint8_t st_info, st_other; uint16_t st_shndx;
    uint64_t st_value, st_size; } Sym;
typedef struct { uint64_t r_offset, r_info; int64_t r_addend; } Rela;

#define PT_LOAD 1
#define PT_DYNAMIC 2
#define PT_INTERP 3
#define PT_TLS 7
#define PF_X 1
#define PF_W 2
#define PF_R 4

#define DT_NULL 0
#define DT_NEEDED 1
#define DT_PLTRELSZ 2
#define DT_PLTGOT 3
#define DT_HASH 4
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_RELAENT 9
#define DT_STRSZ 10
#define DT_SYMENT 11
#define DT_INIT 12
#define DT_FINI 13
#define DT_SONAME 14
#define DT_PLTREL 20
#define DT_JMPREL 23
#define DT_INIT_ARRAY 25
#define DT_FINI_ARRAY 26
#define DT_INIT_ARRAYSZ 27
#define DT_FINI_ARRAYSZ 28
#define DT_GNU_HASH 0x6ffffef5

#define R_X86_64_64        1
#define R_X86_64_GLOB_DAT  6
#define R_X86_64_JUMP_SLOT 7
#define R_X86_64_RELATIVE  8
#define R_X86_64_DTPMOD64  16
#define R_X86_64_DTPOFF64  17
#define R_X86_64_TPOFF64   18

#define SHN_UNDEF 0
#define STB_WEAK 2
#define STT_TLS 6
#define ELF_R_SYM(i)  ((uint32_t)((i) >> 32))
#define ELF_R_TYPE(i) ((uint32_t)((i) & 0xffffffffu))
#define ELF_ST_BIND(i) ((i) >> 4)
#define ELF_ST_TYPE(i) ((i) & 0xf)

// auxv
#define AT_NULL 0
#define AT_PHDR 3
#define AT_PHENT 4
#define AT_PHNUM 5
#define AT_BASE 7
#define AT_ENTRY 9

// ---------------------------------------------------------------------------
// Self-relocation. Called from the asm stub BEFORE any global is touched, so it
// must reference ONLY its arguments and locals (no global/static data, no calls
// into functions that read globals). Applies our own R_X86_64_RELATIVE relocs.
// base = load bias; dynamic = runtime &_DYNAMIC.
// ---------------------------------------------------------------------------
void cm_dl_self_relocate(uint64_t base, const Dyn *dynamic){
    uint64_t rela_off = 0, rela_sz = 0;
    for (const Dyn *d = dynamic; d->d_tag != DT_NULL; d++){
        if (d->d_tag == DT_RELA)   rela_off = d->d_val;
        else if (d->d_tag == DT_RELASZ) rela_sz = d->d_val;
    }
    if (!rela_off || !rela_sz) return;
    const Rela *r = (const Rela *)(base + rela_off);
    size_t n = rela_sz / sizeof(Rela);
    for (size_t i = 0; i < n; i++){
        if (ELF_R_TYPE(r[i].r_info) != R_X86_64_RELATIVE) continue;
        uint64_t *where = (uint64_t *)(base + r[i].r_offset);
        *where = base + (uint64_t)r[i].r_addend;
    }
}

// ---------------------------------------------------------------------------
// Bump allocator (mmap-backed). Used for the link map + DTV. No free.
// ---------------------------------------------------------------------------
static uint8_t *g_heap;
static size_t   g_heap_left;
static void *dl_alloc(size_t n){
    n = (n + 15) & ~(size_t)15;
    if (n > g_heap_left){
        size_t chunk = (n + 8*PAGE) & ~(PAGE-1);
        long p = sc6(SYS_mmap, 0, (long)chunk, PROT_READ|PROT_WRITE,
                     MAP_PRIVATE|MAP_ANON, -1, 0);
        if (p < 0 && p > -4096) dl_fatal("mmap (heap) failed", 0);
        g_heap = (uint8_t *)p; g_heap_left = chunk;
    }
    void *r = g_heap; g_heap += n; g_heap_left -= n; return r;
}

// ---------------------------------------------------------------------------
// link map: one per loaded object.
// ---------------------------------------------------------------------------
typedef struct dl_obj {
    uint64_t       base;        // load bias (vaddr 0 maps here)
    const Dyn     *dynamic;
    const char    *strtab;
    const Sym     *symtab;
    const uint32_t *gnu_hash;
    const char    *name;
    // TLS
    const void    *tls_image;   // p_offset image of .tdata (vaddr-biased ptr)
    uint64_t       tls_filesz, tls_memsz, tls_align;
    int            tls_modid;   // 0 = no TLS
    int64_t        tls_offset;  // initial-exec offset from TP (negative)
    int            relocated;
    struct dl_obj *next;
} dl_obj;

static dl_obj *g_objs;        // list head (main exe first)
static dl_obj *g_objs_tail;
static int     g_next_modid = 1;

// ---------------------------------------------------------------------------
// gnu.hash symbol lookup within one object.
// ---------------------------------------------------------------------------
static uint32_t gnu_hash(const char *s){
    uint32_t h=5381; for (const unsigned char *p=(const unsigned char*)s;*p;p++) h=(h<<5)+h+*p;
    return h;
}

static const Sym *dl_lookup_in(dl_obj *o, const char *name, uint32_t hash){
    if (!o->gnu_hash || !o->symtab || !o->strtab) return 0;
    const uint32_t *gh = o->gnu_hash;
    uint32_t nbuckets = gh[0];
    uint32_t symoffset = gh[1];
    uint32_t bloom_size = gh[2];
    uint32_t bloom_shift = gh[3];
    const uint64_t *bloom = (const uint64_t *)(gh + 4);
    const uint32_t *buckets = (const uint32_t *)(bloom + bloom_size);
    const uint32_t *chain = buckets + nbuckets;
    if (nbuckets == 0) return 0;

    uint64_t word = bloom[(hash / 64) % bloom_size];
    uint64_t mask = (UINT64_C(1) << (hash % 64)) |
                    (UINT64_C(1) << ((hash >> bloom_shift) % 64));
    if ((word & mask) != mask) return 0;

    uint32_t idx = buckets[hash % nbuckets];
    if (idx < symoffset) return 0;
    for (;;){
        uint32_t h2 = chain[idx - symoffset];
        if (((h2 ^ hash) >> 1) == 0){
            const Sym *s = &o->symtab[idx];
            if (s->st_shndx != SHN_UNDEF &&
                dl_strcmp(o->strtab + s->st_name, name) == 0)
                return s;
        }
        if (h2 & 1) break;
        idx++;
    }
    return 0;
}

// Global scope lookup: main exe first, then deps in load order (BFS).
static const Sym *dl_lookup_global(const char *name, dl_obj **out_obj){
    uint32_t h = gnu_hash(name);
    for (dl_obj *o = g_objs; o; o = o->next){
        const Sym *s = dl_lookup_in(o, name, h);
        if (s){ if (out_obj) *out_obj = o; return s; }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Parse .dynamic into a dl_obj's cached pointers.
// ---------------------------------------------------------------------------
static void dl_parse_dynamic(dl_obj *o){
    o->strtab=0; o->symtab=0; o->gnu_hash=0;
    for (const Dyn *d = o->dynamic; d->d_tag != DT_NULL; d++){
        uint64_t v = d->d_val;
        switch (d->d_tag){
            case DT_STRTAB:   o->strtab   = (const char *)(o->base + v); break;
            case DT_SYMTAB:   o->symtab   = (const Sym  *)(o->base + v); break;
            case DT_GNU_HASH: o->gnu_hash = (const uint32_t *)(o->base + v); break;
            default: break;
        }
    }
}

static const Dyn *dyn_find(const Dyn *dyn, int64_t tag){
    for (const Dyn *d = dyn; d->d_tag != DT_NULL; d++)
        if (d->d_tag == tag) return d;
    return 0;
}

// ---------------------------------------------------------------------------
// Apply relocations for one object (eager). TLS offsets must be assigned first.
// ---------------------------------------------------------------------------
static void dl_reloc_table(dl_obj *o, const Rela *rela, size_t count){
    for (size_t i=0;i<count;i++){
        const Rela *r = &rela[i];
        uint32_t type = ELF_R_TYPE(r->r_info);
        uint32_t symx = ELF_R_SYM(r->r_info);
        uint64_t *where = (uint64_t *)(o->base + r->r_offset);
        switch (type){
            case R_X86_64_RELATIVE:
                *where = o->base + (uint64_t)r->r_addend;
                break;
            case R_X86_64_GLOB_DAT:
            case R_X86_64_64:
            case R_X86_64_JUMP_SLOT: {
                const Sym *rs = &o->symtab[symx];
                const char *nm = o->strtab + rs->st_name;
                dl_obj *defo = 0;
                const Sym *def = dl_lookup_global(nm, &defo);
                if (!def){
                    if (ELF_ST_BIND(rs->st_info) == STB_WEAK){ *where = 0; break; }
                    dl_fatal("undefined symbol", nm);
                }
                uint64_t val = defo->base + def->st_value + (uint64_t)r->r_addend;
                *where = val;
                break;
            }
            case R_X86_64_DTPMOD64: {
                const Sym *rs = &o->symtab[symx];
                dl_obj *defo = o;
                if (symx){ const char *nm=o->strtab+rs->st_name; (void)dl_lookup_global(nm,&defo); if(!defo) defo=o; }
                *where = (uint64_t)defo->tls_modid;
                break;
            }
            case R_X86_64_DTPOFF64: {
                const Sym *rs = &o->symtab[symx];
                *where = rs->st_value + (uint64_t)r->r_addend;
                break;
            }
            case R_X86_64_TPOFF64: {
                const Sym *rs = &o->symtab[symx];
                dl_obj *defo = o;
                const Sym *def = rs;
                if (symx){ const char *nm=o->strtab+rs->st_name; const Sym *d2=dl_lookup_global(nm,&defo); if(d2){def=d2;} else defo=o; }
                *where = (uint64_t)(defo->tls_offset + (int64_t)def->st_value + r->r_addend);
                break;
            }
            default:
                dl_fatal("unsupported reloc type", 0);
        }
    }
}

static void dl_relocate(dl_obj *o){
    if (o->relocated) return;
    o->relocated = 1;
    const Dyn *dr = dyn_find(o->dynamic, DT_RELA);
    const Dyn *dsz = dyn_find(o->dynamic, DT_RELASZ);
    if (dr && dsz)
        dl_reloc_table(o, (const Rela *)(o->base + dr->d_val),
                       dsz->d_val / sizeof(Rela));
    const Dyn *jr = dyn_find(o->dynamic, DT_JMPREL);
    const Dyn *jsz = dyn_find(o->dynamic, DT_PLTRELSZ);
    if (jr && jsz)
        dl_reloc_table(o, (const Rela *)(o->base + jr->d_val),
                       jsz->d_val / sizeof(Rela));
}

// ---------------------------------------------------------------------------
// Load a shared object by path. Maps its PT_LOAD segments at a contiguous span.
// ---------------------------------------------------------------------------
static uint64_t round_dn(uint64_t x){ return x & ~(PAGE-1); }
static uint64_t round_up(uint64_t x){ return (x + PAGE-1) & ~(PAGE-1); }

static dl_obj *dl_find_loaded(const char *name){
    for (dl_obj *o=g_objs;o;o=o->next)
        if (o->name && dl_strcmp(o->name, name)==0) return o;
    return 0;
}

static const char *g_search_paths[] = {
    "/lib", "/usr/lib", "/usr/local/lib", "/usr/lib/x86_64-linux-musl", 0,
};
static const char *g_ld_library_path;   // from LD_LIBRARY_PATH (':'-separated)

// Try opening dir/soname; on success copy the full path into pathbuf.
static int dl_try_open(const char *dir, size_t dln, const char *soname,
                       char *pathbuf, size_t cap){
    size_t sl = dl_strlen(soname);
    if (dln + 1 + sl + 1 > cap) return -1;
    dl_memcpy(pathbuf, dir, dln); pathbuf[dln] = '/';
    dl_memcpy(pathbuf + dln + 1, soname, sl + 1);
    long fd = sc3(SYS_openat, AT_FDCWD, (long)pathbuf, O_RDONLY);
    return fd >= 0 ? (int)fd : -1;
}

static int dl_open_lib(const char *soname, char *pathbuf, size_t cap){
    // absolute path?
    if (soname[0]=='/'){
        long fd = sc3(SYS_openat, AT_FDCWD, (long)soname, O_RDONLY);
        if (fd>=0){ size_t n=dl_strlen(soname); if(n<cap) dl_memcpy(pathbuf,soname,n+1); return (int)fd; }
        return -1;
    }
    // LD_LIBRARY_PATH (':'-separated) first.
    if (g_ld_library_path){
        const char *p = g_ld_library_path;
        while (*p){
            const char *e = p; while (*e && *e != ':') e++;
            int fd = dl_try_open(p, (size_t)(e - p), soname, pathbuf, cap);
            if (fd >= 0) return fd;
            p = (*e == ':') ? e + 1 : e;
        }
    }
    for (int i=0; g_search_paths[i]; i++){
        int fd = dl_try_open(g_search_paths[i], dl_strlen(g_search_paths[i]),
                             soname, pathbuf, cap);
        if (fd >= 0) return fd;
    }
    return -1;
}

// Read entire file into an mmap'd scratch buffer (we only need headers + we map
// segments from the fd directly). We map segments via MAP_PRIVATE from the fd.
static dl_obj *dl_load_object(const char *soname);

static void dl_load_needed(dl_obj *o){
    for (const Dyn *d=o->dynamic; d->d_tag!=DT_NULL; d++){
        if (d->d_tag != DT_NEEDED) continue;
        const char *nm = o->strtab + d->d_val;
        if (dl_find_loaded(nm)) continue;
        (void)dl_load_object(nm);
    }
}

static dl_obj *dl_load_object(const char *soname){
    dl_obj *ex = dl_find_loaded(soname);
    if (ex) return ex;

    char pathbuf[512];
    int fd = dl_open_lib(soname, pathbuf, sizeof pathbuf);
    if (fd < 0) dl_fatal("cannot find shared object", soname);

    // Read the ELF header + program headers (first page is enough for our .so).
    uint8_t hdr[PAGE];
    long n = sc3(SYS_read, fd, (long)hdr, (long)PAGE);
    if (n < (long)sizeof(Ehdr)) dl_fatal("short read on", soname);
    const Ehdr *eh = (const Ehdr *)hdr;
    if (!(eh->e_ident[0]==0x7f && eh->e_ident[1]=='E')) dl_fatal("not ELF", soname);
    if (eh->e_phoff + (uint64_t)eh->e_phnum*sizeof(Phdr) > PAGE)
        dl_fatal("phdrs beyond first page", soname);
    const Phdr *ph = (const Phdr *)(hdr + eh->e_phoff);

    // span of all PT_LOAD
    uint64_t lo = ~UINT64_C(0), hi = 0;
    for (int i=0;i<eh->e_phnum;i++){
        if (ph[i].p_type != PT_LOAD) continue;
        if (ph[i].p_vaddr < lo) lo = ph[i].p_vaddr;
        if (ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
    }
    if (lo == ~UINT64_C(0)) dl_fatal("no PT_LOAD in", soname);
    lo = round_dn(lo); hi = round_up(hi);

    // Reserve the whole span anonymously, then map each segment over it.
    long span = sc6(SYS_mmap, 0, (long)(hi-lo), PROT_READ|PROT_WRITE,
                    MAP_PRIVATE|MAP_ANON, -1, 0);
    if (span < 0 && span > -4096) dl_fatal("mmap reserve failed", soname);
    uint64_t base = (uint64_t)span - lo;

    for (int i=0;i<eh->e_phnum;i++){
        if (ph[i].p_type != PT_LOAD) continue;
        uint64_t vstart = round_dn(base + ph[i].p_vaddr);
        uint64_t voff   = (base + ph[i].p_vaddr) - vstart;
        uint64_t fstart = round_dn(ph[i].p_offset);
        uint64_t fdelta = ph[i].p_offset - fstart;
        uint64_t mapsz  = round_up(voff + ph[i].p_filesz);
        int prot = ((ph[i].p_flags & PF_R)?PROT_READ:0) |
                   ((ph[i].p_flags & PF_W)?PROT_WRITE:0) |
                   ((ph[i].p_flags & PF_X)?PROT_EXEC:0);
        if (ph[i].p_filesz){
            long m = sc6(SYS_mmap, (long)vstart, (long)mapsz,
                         prot|PROT_WRITE, MAP_PRIVATE|MAP_FIXED, fd,
                         (long)(fstart));
            if (m < 0 && m > -4096) dl_fatal("mmap segment failed", soname);
            // We mapped from fstart; the data we want starts at fdelta within.
            // Shift: copy is avoided because file offset == vaddr in our images,
            // so fdelta==voff; if they differ (general ELF) we'd need a memmove.
            (void)fdelta;
            // zero the .bss tail within this segment's last page
            uint64_t filend = base + ph[i].p_vaddr + ph[i].p_filesz;
            uint64_t memend = base + ph[i].p_vaddr + ph[i].p_memsz;
            for (uint64_t a=filend; a<memend && a < round_up(filend); a++)
                ((uint8_t*)a)[0]=0;
            // map remaining bss pages anonymously
            uint64_t bss_from = round_up(filend);
            if (memend > bss_from){
                (void)sc6(SYS_mmap, (long)bss_from, (long)(round_up(memend)-bss_from),
                          prot|PROT_WRITE, MAP_PRIVATE|MAP_ANON|MAP_FIXED, -1, 0);
            }
        } else if (ph[i].p_memsz){
            (void)sc6(SYS_mmap, (long)vstart, (long)mapsz,
                      prot|PROT_WRITE, MAP_PRIVATE|MAP_ANON|MAP_FIXED, -1, 0);
        }
    }
    (void)sc1(SYS_close, fd);

    // Find PT_DYNAMIC + PT_TLS.
    dl_obj *o = dl_alloc(sizeof *o);
    dl_memset(o, 0, sizeof *o);
    o->base = base;
    o->name = soname;
    for (int i=0;i<eh->e_phnum;i++){
        if (ph[i].p_type == PT_DYNAMIC) o->dynamic = (const Dyn *)(base + ph[i].p_vaddr);
        else if (ph[i].p_type == PT_TLS){
            o->tls_image = (const void *)(base + ph[i].p_vaddr);
            o->tls_filesz = ph[i].p_filesz; o->tls_memsz = ph[i].p_memsz;
            o->tls_align = ph[i].p_align;
            o->tls_modid = g_next_modid++;
        }
    }
    if (!o->dynamic) dl_fatal("no PT_DYNAMIC in", soname);
    dl_parse_dynamic(o);

    // append to global list
    if (g_objs_tail){ g_objs_tail->next = o; g_objs_tail = o; }
    else { g_objs = g_objs_tail = o; }

    // recurse deps
    dl_load_needed(o);
    return o;
}

// ---------------------------------------------------------------------------
// TLS (initial-exec): static layout. Assign each module a TP-relative offset
// below the thread pointer; build a TCB at the TP with a DTV; copy templates.
// x86-64 variant II: TP points at the TCB; static blocks live BELOW the TP.
// ---------------------------------------------------------------------------
extern void cm_dl_set_fs(uint64_t tp);   // asm: arch_prctl(ARCH_SET_FS, tp)

static void dl_setup_tls(void){
    // total static TLS size = sum of memsz (aligned). Layout blocks contiguous
    // below TP. Each module's offset is negative.
    uint64_t total = 0, maxalign = 16;
    int nmod = 0;
    for (dl_obj *o=g_objs;o;o=o->next){
        if (!o->tls_modid) continue;
        uint64_t a = o->tls_align ? o->tls_align : 1;
        if (a > maxalign) maxalign = a;
        total = (total + a - 1) & ~(a-1);
        total += o->tls_memsz;
        o->tls_offset = -(int64_t)total;   // block sits at TP+offset
        nmod++;
    }
    if (nmod == 0){
        // still set up a minimal TCB so __tls_get_addr / %fs:0 are valid
    }
    total = (total + maxalign - 1) & ~(maxalign-1);

    // allocate: [ static TLS blocks ][ TCB (>=2 words: self ptr + dtv) ]
    size_t tcb = 64;
    uint8_t *block = dl_alloc(total + tcb);
    dl_memset(block, 0, total + tcb);
    uint8_t *tp = block + total;          // TP at end of TLS blocks (variant II)
    // TCB self-pointer at *tp (glibc/musl convention: tp[0] = tp)
    *(uint64_t *)tp = (uint64_t)tp;

    // DTV: dtv[0]=generation, dtv[1..nmod]=module base pointers.
    uint64_t *dtv = dl_alloc(sizeof(uint64_t) * (size_t)(g_next_modid + 1));
    dtv[0] = 1;
    *(uint64_t *)(tp + 8) = (uint64_t)dtv;   // tp[1] = dtv (musl/glibc slot)

    // copy each module's template into its block at tp+offset
    for (dl_obj *o=g_objs;o;o=o->next){
        if (!o->tls_modid) continue;
        uint8_t *dst = tp + o->tls_offset;
        if (o->tls_filesz) dl_memcpy(dst, o->tls_image, o->tls_filesz);
        dtv[o->tls_modid] = (uint64_t)dst;
    }
    cm_dl_set_fs((uint64_t)tp);
}

// __tls_get_addr backing (general-dynamic). The arg is a {modid, offset} pair.
// The DTV pointer lives at TP+8 (%fs:8); cm_dl_get_dtv() reads it in asm.
extern uint64_t cm_dl_get_dtv(void);
typedef struct { uint64_t modid, offset; } tls_index;
void *__tls_get_addr(tls_index *ti){
    uint64_t *dtv = (uint64_t *)cm_dl_get_dtv();
    return (void *)(dtv[ti->modid] + ti->offset);
}

// ---------------------------------------------------------------------------
// init / fini.
// ---------------------------------------------------------------------------
typedef void (*init_fn)(void);
static void dl_run_init(dl_obj *o){
    const Dyn *di = dyn_find(o->dynamic, DT_INIT);
    const Dyn *dia = dyn_find(o->dynamic, DT_INIT_ARRAY);
    const Dyn *dias = dyn_find(o->dynamic, DT_INIT_ARRAYSZ);
    if (di && di->d_val){ ((init_fn)(o->base + di->d_val))(); }
    if (dia && dias){
        init_fn *arr = (init_fn *)(o->base + dia->d_val);
        size_t n = dias->d_val / sizeof(init_fn);
        for (size_t i=0;i<n;i++) if (arr[i]) arr[i]();
    }
}

// ---------------------------------------------------------------------------
// Entry: called from the asm stub with the raw initial stack pointer and our
// own load base. Returns the program entry address; the stub jmps to it.
// ---------------------------------------------------------------------------
uint64_t cm_dl_start(uint64_t *sp){
    // stack layout: [argc][argv0..argvN][NULL][envp..][NULL][auxv...]
    long argc = (long)sp[0];
    char **argv = (char **)(sp + 1);
    char **envp = argv + argc + 1;
    char **p = envp;
    for (; *p; p++){
        const char *e = *p;
        // match "LD_LIBRARY_PATH="
        const char *k = "LD_LIBRARY_PATH=";
        size_t i = 0; while (k[i] && e[i] == k[i]) i++;
        if (!k[i]) g_ld_library_path = e + i;
    }
    p++;                                   // skip the NULL terminator → auxv
    uint64_t *auxv = (uint64_t *)p;

    uint64_t at_phdr=0, at_phnum=0, at_entry=0;
    for (uint64_t *a=auxv; a[0]!=AT_NULL; a+=2){
        switch (a[0]){
            case AT_PHDR:  at_phdr  = a[1]; break;
            case AT_PHNUM: at_phnum = a[1]; break;
            case AT_ENTRY: at_entry = a[1]; break;
            default: break;
        }
    }
    if (!at_phdr || !at_entry) dl_fatal("missing auxv (PHDR/ENTRY)", 0);

    // Build the main exe's link map from its phdrs. The exe load bias is
    // (AT_PHDR - exe_phoff). For our images phdr is at file/vaddr offset
    // sizeof(Ehdr); but more robustly, find PT_PHDR's p_vaddr.
    const Phdr *ph = (const Phdr *)at_phdr;
    uint64_t exe_base = 0, lo = ~UINT64_C(0);
    const Dyn *exe_dyn = 0;
    const Phdr *tls_ph = 0;
    for (uint64_t i=0;i<at_phnum;i++){
        if (ph[i].p_type == PT_LOAD && ph[i].p_vaddr < lo) lo = ph[i].p_vaddr;
    }
    // exe_base = address of phdrs - vaddr-of-phdrs. The phdrs sit at file offset
    // e_phoff; in a PIE the first PT_LOAD covers offset 0, so phdr vaddr ==
    // e_phoff. Compute from PT_PHDR if present.
    for (uint64_t i=0;i<at_phnum;i++){
        if (ph[i].p_type == 6 /*PT_PHDR*/){ exe_base = at_phdr - ph[i].p_vaddr; break; }
    }
    // fallback: assume lowest PT_LOAD is at offset 0 and phdrs at e_phoff
    if (exe_base == 0 && lo != ~UINT64_C(0)){
        // at_phdr corresponds to vaddr e_phoff (== sizeof(Ehdr) typically) plus base
        exe_base = at_phdr - (uint64_t)sizeof(Ehdr);
    }
    for (uint64_t i=0;i<at_phnum;i++){
        if (ph[i].p_type == PT_DYNAMIC) exe_dyn = (const Dyn *)(exe_base + ph[i].p_vaddr);
        else if (ph[i].p_type == PT_TLS) tls_ph = &ph[i];
    }
    if (!exe_dyn) dl_fatal("main exe has no PT_DYNAMIC", 0);

    dl_obj *exe = dl_alloc(sizeof *exe);
    dl_memset(exe, 0, sizeof *exe);
    exe->base = exe_base;
    exe->dynamic = exe_dyn;
    exe->name = (const char *)(argc > 0 ? argv[0] : "<exe>");
    if (tls_ph){
        exe->tls_image = (const void *)(exe_base + tls_ph->p_vaddr);
        exe->tls_filesz = tls_ph->p_filesz; exe->tls_memsz = tls_ph->p_memsz;
        exe->tls_align = tls_ph->p_align; exe->tls_modid = g_next_modid++;
    }
    dl_parse_dynamic(exe);
    g_objs = g_objs_tail = exe;

    // load DT_NEEDED deps (BFS).
    dl_load_needed(exe);

    // TLS setup before relocation (TPOFF relocs need module offsets).
    dl_setup_tls();

    // relocate in reverse dependency order (deps first), then main.
    // Our list is [exe, dep1, dep2, ...]; reloc deps first then exe is fine
    // for eager binding since lookups are global.
    for (dl_obj *o=g_objs;o;o=o->next) dl_relocate(o);

    // run init: deps first, then exe.
    // collect into a small array and run in reverse list order (deps first).
    dl_obj *stack[256]; int ns=0;
    for (dl_obj *o=g_objs;o && ns<256;o=o->next) stack[ns++]=o;
    for (int i=ns-1;i>=0;i--) dl_run_init(stack[i]);

    return at_entry;
}
