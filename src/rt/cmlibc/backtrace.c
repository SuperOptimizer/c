// backtrace.c — runtime stack unwinder + backtrace() + crash handler.
//
// Phase 2 of the cm unwinding work (docs/10 §2.3, scoped to C). Provides:
//
//   int   backtrace(void **buf, int max);
//   char **backtrace_symbols(void *const *buf, int n);
//   void  backtrace_symbols_fd(void *const *buf, int n, int fd);
//   void  __cm_install_crash_handler(void);   // SIGSEGV/SIGABRT/... -> trace
//
// The unwinder walks the program's own DWARF .eh_frame Call Frame Information
// (emitted by Phase 1, cm_ehframe.c) — found via the PT_GNU_EH_FRAME program
// header (auxv AT_PHDR) pointing at the version-1 .eh_frame_hdr binary-search
// index. For each return PC we binary-search the index for its FDE, interpret
// the CFA program to recover the CFA + saved return address + saved frame
// pointer, and step to the caller. Because cm's prologue is frame-pointer based
// (CFA becomes rbp+16 / x29+fs after the prologue), a frame-pointer chain walk
// is an exact fallback when no FDE covers a PC (e.g. asm in crt) — we use it to
// keep walking instead of giving up.
//
// Symbolization (func + file:line) reads the process's own ELF image from
// /proc/self/exe: .symtab/.strtab give function names; the M8e DWARF .debug_line
// program gives file:line. Both are optional — when absent (a cmld-linked static
// exe that does not yet carry them) we still print module+address frames.
//
// Freestanding: no system headers; uses the cm_internal.h syscall tier only.
#include "cm_internal.h"

// --------------------------------------------------------------------------
// Tiny no-libc-dependency helpers (this TU runs inside crash context too, so it
// avoids malloc on the crash path and avoids re-entrant stdio buffering).
// --------------------------------------------------------------------------
extern void *mmap(void *addr, size_t_ len, int prot, int flags, int fd, long off);
extern int munmap(void *addr, size_t_ len);

static size_t_ bt_strlen(const char *s){ size_t_ n=0; while(s[n]) n++; return n; }

static void fd_write(int fd, const char *s, size_t_ n){
    while(n){ long w = write(fd, s, n); if(w<=0) break; s+=w; n-=(size_t_)w; }
}
static void fd_puts(int fd, const char *s){ fd_write(fd, s, bt_strlen(s)); }

// hex/dec formatting into a caller buffer (no stdio dependency on crash path).
static int bt_u64_hex(char *out, uint64_t v){
    char tmp[16]; int n=0;
    if(v==0){ out[0]='0'; return 1; }
    while(v){ unsigned d=(unsigned)(v&0xF); tmp[n++]="0123456789abcdef"[d]; v>>=4; }
    for(int i=0;i<n;i++) out[i]=tmp[n-1-i];
    return n;
}
static int bt_u64_dec(char *out, uint64_t v){
    char tmp[24]; int n=0;
    if(v==0){ out[0]='0'; return 1; }
    while(v){ tmp[n++]=(char)('0'+(v%10)); v/=10; }
    for(int i=0;i<n;i++) out[i]=tmp[n-1-i];
    return n;
}

// --------------------------------------------------------------------------
// ELF / DWARF minimal types (LP64 little-endian, the cm target set).
// --------------------------------------------------------------------------
typedef struct { uint8_t e_ident[16]; uint16_t e_type, e_machine; uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff; uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx; } Elf64_Ehdr;
typedef struct { uint32_t p_type, p_flags; uint64_t p_offset, p_vaddr, p_paddr,
    p_filesz, p_memsz, p_align; } Elf64_Phdr;
typedef struct { uint32_t sh_name, sh_type; uint64_t sh_flags, sh_addr, sh_offset,
    sh_size; uint32_t sh_link, sh_info; uint64_t sh_addralign, sh_entsize; } Elf64_Shdr;
typedef struct { uint32_t st_name; uint8_t st_info, st_other; uint16_t st_shndx;
    uint64_t st_value, st_size; } Elf64_Sym;

#define PT_LOAD          1u
#define PT_GNU_EH_FRAME  0x6474e550u
#define SHT_SYMTAB       2u
#define SHT_PROGBITS     1u
#define STT_FUNC         2u

// --------------------------------------------------------------------------
// Process self-image discovery (one-time): load base, PT_GNU_EH_FRAME, and a
// mmap of /proc/self/exe for the symtab/.debug_line.
// --------------------------------------------------------------------------
#define AT_NULL   0
#define AT_PHDR   3
#define AT_PHNUM  5
#define AT_PHENT  4
#define AT_ENTRY  9

typedef struct {
    int   inited;
    uint64_t load_bias;          // runtime vaddr - link vaddr (PIE) or 0
    const Elf64_Phdr *phdr; uint64_t phnum;
    const uint8_t *eh_hdr;       // PT_GNU_EH_FRAME runtime address (.eh_frame_hdr)
    // .eh_frame runtime extents (for a linear FDE scan when no hdr index exists,
    // e.g. gcc-linked binaries with .eh_frame but no .eh_frame_hdr).
    const uint8_t *eh_frame; size_t_ eh_frame_len;
    // mmap of the on-disk image for symbol/line tables.
    const uint8_t *img; size_t_ img_len;
    const Elf64_Sym *symtab; size_t_ nsym; const char *strtab;
    const uint8_t *debug_line; size_t_ debug_line_len;
    const char *debug_line_str; size_t_ debug_line_str_len;
    const char *debug_str; size_t_ debug_str_len;
} bt_self;

static bt_self g_self;

// environ is set by startup; we read auxv just past the envp NULL terminator.
static const uint64_t *find_auxv(void){
    char **e = environ;
    if(!e) return 0;
    while(*e) e++;            // walk to envp NULL
    return (const uint64_t *)(e + 1);
}

static long bt_open_ro(const char *path){
#if defined(CM_USE_AT)
    return sc4(SYS_openat, CM_AT_FDCWD, (long)path, 0 /*O_RDONLY*/, 0);
#else
    return sc3(SYS_open, (long)path, 0 /*O_RDONLY*/, 0);
#endif
}

static void map_self_image(bt_self *s){
    long fd = bt_open_ro("/proc/self/exe");
    if(fd < 0) return;
    // fstat to get size.
    // struct stat is large/arch-specific; read incrementally via lseek to end.
    long sz = __cm_lseek((int)fd, 0, 2 /*SEEK_END*/);
    if(sz <= 0){ close((int)fd); return; }
    void *m = mmap(0, (size_t_)sz, 1 /*PROT_READ*/, 2 /*MAP_PRIVATE*/, (int)fd, 0);
    close((int)fd);
    if(m == (void*)-1 || !m) return;
    s->img = m; s->img_len = (size_t_)sz;

    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)m;
    if(eh->e_ident[0]!=0x7f||eh->e_ident[1]!='E'||eh->e_ident[2]!='L'||eh->e_ident[3]!='F')
        return;
    if((uint64_t)eh->e_shoff + (uint64_t)eh->e_shnum*sizeof(Elf64_Shdr) > (uint64_t)sz) return;
    const Elf64_Shdr *sh = (const Elf64_Shdr *)((const uint8_t*)m + eh->e_shoff);
    const Elf64_Shdr *shstr = &sh[eh->e_shstrndx];
    const char *shnames = (const char*)m + shstr->sh_offset;
    for(uint16_t i=0;i<eh->e_shnum;i++){
        const char *nm = shnames + sh[i].sh_name;
        if(sh[i].sh_type==SHT_SYMTAB){
            s->symtab = (const Elf64_Sym*)((const uint8_t*)m + sh[i].sh_offset);
            s->nsym = sh[i].sh_entsize ? (size_t_)(sh[i].sh_size / sh[i].sh_entsize) : 0;
            const Elf64_Shdr *str = &sh[sh[i].sh_link];
            s->strtab = (const char*)m + str->sh_offset;
        } else if(nm[0]=='.'&&nm[1]=='d'&&nm[2]=='e'&&nm[3]=='b'&&nm[4]=='u'&&nm[5]=='g'
                  &&nm[6]=='_'&&nm[7]=='l'&&nm[8]=='i'&&nm[9]=='n'&&nm[10]=='e'&&nm[11]==0){
            s->debug_line = (const uint8_t*)m + sh[i].sh_offset;
            s->debug_line_len = (size_t_)sh[i].sh_size;
        } else if(sh[i].sh_type==SHT_PROGBITS && nm[0]=='.'&&nm[1]=='d'&&nm[2]=='e'
                  &&nm[3]=='b'&&nm[4]=='u'&&nm[5]=='g'&&nm[6]=='_'&&nm[7]=='l'&&nm[8]=='i'
                  &&nm[9]=='n'&&nm[10]=='e'&&nm[11]=='_'&&nm[12]=='s'&&nm[13]=='t'&&nm[14]=='r'){
            s->debug_line_str = (const char*)m + sh[i].sh_offset;
            s->debug_line_str_len = (size_t_)sh[i].sh_size;
        } else if(sh[i].sh_type==SHT_PROGBITS && nm[0]=='.'&&nm[1]=='d'&&nm[2]=='e'
                  &&nm[3]=='b'&&nm[4]=='u'&&nm[5]=='g'&&nm[6]=='_'&&nm[7]=='s'&&nm[8]=='t'
                  &&nm[9]=='r'&&nm[10]==0){
            s->debug_str = (const char*)m + sh[i].sh_offset;
            s->debug_str_len = (size_t_)sh[i].sh_size;
        } else if(nm[0]=='.'&&nm[1]=='e'&&nm[2]=='h'&&nm[3]=='_'&&nm[4]=='f'&&nm[5]=='r'
                  &&nm[6]=='a'&&nm[7]=='m'&&nm[8]=='e'&&nm[9]==0){
            // Record link addr + size; runtime address resolved (sh_addr+bias) in
            // bt_init. We stash the link sh_addr in eh_frame temporarily.
            s->eh_frame = (const uint8_t*)(uintptr_t)sh[i].sh_addr;
            s->eh_frame_len = (size_t_)sh[i].sh_size;
        }
    }
}

static void bt_init(void){
    bt_self *s = &g_self;
    if(s->inited) return;
    s->inited = 1;

    const uint64_t *auxv = find_auxv();
    uint64_t at_phdr=0, at_phnum=0;
    if(auxv){
        for(const uint64_t *a=auxv; a[0]!=AT_NULL; a+=2){
            if(a[0]==AT_PHDR)  at_phdr  = a[1];
            else if(a[0]==AT_PHNUM) at_phnum = a[1];
        }
    }
    if(at_phdr && at_phnum){
        const Elf64_Phdr *ph = (const Elf64_Phdr *)at_phdr;
        s->phdr = ph; s->phnum = at_phnum;
        // Compute load bias: the PT_LOAD with the lowest p_vaddr maps where the
        // ELF header (= phdr - e_phoff... but simplest: AT_PHDR is the runtime
        // address of the program headers, whose link offset is e_phoff). For a
        // non-PIE static exe the bias is 0; for PIE it is AT_PHDR - p_vaddr_of_phdr.
        uint64_t min_vaddr = ~0ull; uint64_t phdr_fileoff = 0;
        for(uint64_t i=0;i<at_phnum;i++){
            if(ph[i].p_type==PT_LOAD && ph[i].p_vaddr < min_vaddr) min_vaddr = ph[i].p_vaddr;
        }
        // The program headers themselves live at file offset e_phoff inside the
        // first PT_LOAD; their runtime address is min_vaddr + bias + e_phoff.
        // bias = at_phdr - (min_vaddr + e_phoff). We recover e_phoff as the file
        // offset implied by (at_phdr - first PT_LOAD runtime start). Simpler and
        // robust: find the PT_LOAD covering the phdrs by file offset.
        (void)phdr_fileoff;
        // Determine bias by matching a PT_LOAD whose [p_vaddr, p_vaddr+filesz)
        // (link) plus the phdr file-offset equals at_phdr.
        uint64_t bias = 0; int got=0;
        for(uint64_t i=0;i<at_phnum && !got;i++){
            if(ph[i].p_type!=PT_LOAD) continue;
            // candidate: phdrs at p_offset within this segment.
            // runtime phdr addr = p_vaddr + bias + (phoff - p_offset). We don't
            // have e_phoff here, but at_phdr is that runtime address. For the
            // common case (phdrs in the first segment at its start region) the
            // bias is at_phdr's high bits minus the link layout. Use: bias =
            // at_phdr - p_vaddr - (assumed phoff). We instead read e_phoff from
            // the mapped image below if available.
        }
        s->load_bias = bias; // refined after image map
        for(uint64_t i=0;i<at_phnum;i++){
            if(ph[i].p_type==PT_GNU_EH_FRAME){
                s->eh_hdr = (const uint8_t*)(ph[i].p_vaddr); // refined w/ bias below
            }
        }
    }

    map_self_image(s);

    // Refine load bias using the mapped ELF header's e_phoff (exact).
    if(s->img && s->phdr){
        const Elf64_Ehdr *eh = (const Elf64_Ehdr*)s->img;
        // runtime phdr address = link_phdr_vaddr + bias. The link phdr vaddr is
        // (min PT_LOAD vaddr) + e_phoff for our images (phdrs at start of text).
        uint64_t min_vaddr = ~0ull;
        const Elf64_Phdr *fph = (const Elf64_Phdr*)((const uint8_t*)s->img + eh->e_phoff);
        for(uint16_t i=0;i<eh->e_phnum;i++)
            if(fph[i].p_type==PT_LOAD && fph[i].p_vaddr<min_vaddr) min_vaddr=fph[i].p_vaddr;
        uint64_t link_phdr_vaddr = min_vaddr + eh->e_phoff;
        s->load_bias = (uint64_t)s->phdr - link_phdr_vaddr;
        // Refine eh_hdr with bias.
        for(uint64_t i=0;i<s->phnum;i++)
            if(s->phdr[i].p_type==PT_GNU_EH_FRAME)
                s->eh_hdr = (const uint8_t*)(s->phdr[i].p_vaddr + s->load_bias);
        // Convert .eh_frame link addr -> runtime addr.
        if(s->eh_frame)
            s->eh_frame = (const uint8_t*)((uint64_t)(uintptr_t)s->eh_frame + s->load_bias);
    }
}

// --------------------------------------------------------------------------
// .eh_frame_hdr lookup: binary-search the version-1 table for the FDE of `pc`.
// Layout (see cm_ehframe.c build_eh_frame_hdr):
//   u8 version=1; u8 eh_frame_ptr_enc; u8 fde_count_enc; u8 table_enc;
//   s4 eh_frame_ptr (pcrel); u4 fde_count;
//   table[fde_count] of { s4 initial_loc (datarel), s4 fde (datarel) }
// datarel == value + hdr_base; pcrel == value + slot_addr.
// --------------------------------------------------------------------------
static int32_t rd_s4(const uint8_t *p){ return (int32_t)((uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24)); }
static uint32_t rd_u4(const uint8_t *p){ return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24); }

// Find the FDE runtime address whose function range covers `pc`. Returns 0 if none.
static const uint8_t *eh_find_fde(uint64_t pc, uint64_t *out_func_start){
    bt_self *s = &g_self;
    const uint8_t *h = s->eh_hdr;
    if(!h) return 0;
    if(h[0]!=1) return 0;             // version
    uint64_t hdr_base = (uint64_t)h;
    const uint8_t *p = h + 4;         // skip 4 enc bytes
    p += 4;                            // skip eh_frame_ptr (s4 pcrel)
    uint32_t n = rd_u4(p); p += 4;
    if(n==0) return 0;
    const uint8_t *tab = p;           // table of 8-byte entries
    // binary search by initial_loc (datarel -> +hdr_base).
    uint32_t lo=0, hi=n;
    const uint8_t *best=0; uint64_t best_loc=0;
    while(lo<hi){
        uint32_t mid=(lo+hi)/2;
        const uint8_t *ent = tab + (uint64_t)mid*8;
        uint64_t loc = hdr_base + (uint64_t)(int64_t)rd_s4(ent);
        if(loc<=pc){ best=ent; best_loc=loc; lo=mid+1; }
        else hi=mid;
    }
    if(!best) return 0;
    if(out_func_start) *out_func_start = best_loc;
    uint64_t fde = hdr_base + (uint64_t)(int64_t)rd_s4(best+4);
    return (const uint8_t*)fde;
}

// Linear .eh_frame scan: walk CIE/FDE records, decode each FDE's pcrel
// initial_location + range, and return the FDE whose [start,start+range) covers
// `pc`. Works without an .eh_frame_hdr index (gcc-linked binaries). Runtime
// addresses throughout.
static const uint8_t *eh_scan_fde(uint64_t pc, uint64_t *out_func_start){
    bt_self *s = &g_self;
    const uint8_t *p = s->eh_frame;
    const uint8_t *end = p + s->eh_frame_len;
    if(!p) return 0;
    while(p + 4 <= end){
        uint32_t len = rd_u4(p);
        if(len==0) break;                  // terminator
        if(len==0xffffffffu) break;        // 64-bit unsupported
        const uint8_t *rec = p + 4;
        const uint8_t *next = rec + len;
        if(next > end) break;
        uint32_t id = rd_u4(rec);
        if(id != 0){
            // FDE: id is the back-distance to its CIE. initial_location is the
            // next 4 bytes, pcrel|sdata4 relative to its own slot address.
            const uint8_t *loc_slot = rec + 4;
            int32_t disp = rd_s4(loc_slot);
            uint64_t func = (uint64_t)(uintptr_t)loc_slot + (uint64_t)(int64_t)disp;
            uint32_t range = rd_u4(loc_slot + 4);
            if(pc >= func && pc < func + range){
                if(out_func_start) *out_func_start = func;
                return p;                  // FDE length field
            }
        }
        p = next;
    }
    return 0;
}

// --------------------------------------------------------------------------
// Minimal CFI interpreter. We only need, per the cm producer's program:
//   - CFA = reg + offset (def_cfa / def_cfa_register / def_cfa_offset)
//   - offset rules for the frame-pointer reg and the return-address column.
// We interpret the FDE's rows up to (and including) `pc`, then read RA + saved
// FP from the resulting CFA. Encoding details mirror cm_ehframe.c.
// --------------------------------------------------------------------------
#define DW_CFA_advance_loc      0x40
#define DW_CFA_offset           0x80
#define DW_CFA_advance_loc1     0x02
#define DW_CFA_advance_loc2     0x03
#define DW_CFA_advance_loc4     0x04
#define DW_CFA_def_cfa          0x0c
#define DW_CFA_def_cfa_register 0x0d
#define DW_CFA_def_cfa_offset   0x0e
#define DW_CFA_offset_extended  0x05
#define DW_CFA_nop              0x00
#define DW_CFA_def_cfa_offset_sf 0x13
#define DW_CFA_def_cfa_sf        0x12

#if defined(__aarch64__)
#  define BT_RA_COL  30u
#  define BT_FP_REG  29u
#  define BT_CODE_ALIGN 4
#else
#  define BT_RA_COL  16u
#  define BT_FP_REG  6u
#  define BT_CODE_ALIGN 1
#endif
#define BT_DATA_ALIGN (-8)

static uint64_t rd_uleb(const uint8_t **pp){
    uint64_t r=0; int sh=0; uint8_t b;
    do{ b=*(*pp)++; r|=(uint64_t)(b&0x7F)<<sh; sh+=7; }while(b&0x80);
    return r;
}
static int64_t rd_sleb(const uint8_t **pp){
    int64_t r=0; int sh=0; uint8_t b;
    do{ b=*(*pp)++; r|=(int64_t)(b&0x7F)<<sh; sh+=7; }while(b&0x80);
    if(sh<64 && (b&0x40)) r|=-(int64_t)1<<sh;
    return r;
}

// Recovered unwind row for the queried pc.
typedef struct { uint64_t cfa_reg; int64_t cfa_off; int has_ra; int64_t ra_cfa_off;
    int has_fp; int64_t fp_cfa_off; } bt_row;

// Parse one CIE to recover code/data align and the FDE pointer encoding, plus the
// initial CFI program (which sets RA col rule on x86). Returns the start of the
// instruction stream and fills *cie_aug_z (whether 'z' augmentation present).
static int run_cfi(const uint8_t *fde, uint64_t pc, uint64_t func_start, bt_row *row){
    // FDE: u4 length; u4 cie_ptr(back-offset); s4 init_loc(pcrel); u4 range;
    //      [aug data]; CFI program.
    uint32_t fde_len = rd_u4(fde);
    if(fde_len==0 || fde_len==0xffffffffu) return -1;
    const uint8_t *fde_end = fde + 4 + fde_len;
    uint32_t cie_back = rd_u4(fde+4);
    const uint8_t *cie = (fde+4) - cie_back;   // cie length field
    // ---- parse CIE ----
    uint32_t cie_len = rd_u4(cie);
    const uint8_t *cie_end = cie + 4 + cie_len;
    const uint8_t *cp = cie + 8;               // skip len + CIE_id(0)
    uint8_t ver = *cp++; (void)ver;
    const char *aug = (const char*)cp;
    while(*cp) cp++; cp++;                       // aug string + NUL
    uint64_t code_align = rd_uleb(&cp);
    int64_t  data_align = rd_sleb(&cp);
    /*uint64_t ra_col =*/ rd_uleb(&cp);
    uint8_t fde_enc = 0x1b; // default pcrel|sdata4
    if(aug[0]=='z'){
        uint64_t al = rd_uleb(&cp);
        const uint8_t *aend = cp + al;
        for(const char *a=aug+1; *a; a++){
            if(*a=='R'){ fde_enc = *cp++; }
            else if(*a=='P'){ cp++; /*personality enc+ptr — skip crudely*/ }
            else if(*a=='L'){ cp++; }
        }
        cp = aend;
    }
    (void)fde_enc;
    const uint8_t *cie_prog = cp;

    // ---- initialize row from CIE state (x86: CFA=rsp+8, RA@cfa-8) ----
    row->cfa_reg = 0; row->cfa_off = 0;
    row->has_ra = 0; row->ra_cfa_off = 0;
    row->has_fp = 0; row->fp_cfa_off = 0;

    uint64_t loc = func_start;
    // Run a CFI instruction stream over [start,end), advancing loc, until loc>pc.
    // We process CIE program first (location-independent: no advances expected),
    // then the FDE program.
    for(int pass=0; pass<2; pass++){
        const uint8_t *ip  = pass==0 ? cie_prog : 0;
        const uint8_t *end = pass==0 ? cie_end  : 0;
        if(pass==1){
            // locate FDE program: skip init_loc(s4) + range(u4) + aug data.
            const uint8_t *fp2 = fde + 8;        // after len+cie_ptr
            fp2 += 4;                             // init_loc (sdata4 pcrel)
            fp2 += 4;                             // range
            if(aug[0]=='z'){ uint64_t al=rd_uleb(&fp2); fp2 += al; }
            ip = fp2; end = fde_end;
        }
        while(ip < end){
            if(loc > pc) break;
            uint8_t op = *ip++;
            uint8_t hi = op & 0xc0;
            if(hi==DW_CFA_advance_loc){ loc += (uint64_t)(op&0x3f)*code_align; continue; }
            if(hi==DW_CFA_offset){
                uint8_t reg = op&0x3f; uint64_t f = rd_uleb(&ip);
                int64_t off = (int64_t)f * data_align;
                if(reg==BT_RA_COL){ row->has_ra=1; row->ra_cfa_off=off; }
                else if(reg==BT_FP_REG){ row->has_fp=1; row->fp_cfa_off=off; }
                continue;
            }
            // hi==0xc0 (DW_CFA_restore reg) — not emitted by cm; ignore reg ops.
            if(hi==0xc0){ continue; }
            switch(op){
                case DW_CFA_nop: break;
                case DW_CFA_advance_loc1: { uint8_t d=*ip++; loc += (uint64_t)d*code_align; } break;
                case DW_CFA_advance_loc2: { uint16_t d=(uint16_t)(ip[0]|(ip[1]<<8)); ip+=2; loc += (uint64_t)d*code_align; } break;
                case DW_CFA_advance_loc4: { uint32_t d=rd_u4(ip); ip+=4; loc += (uint64_t)d*code_align; } break;
                case DW_CFA_def_cfa: { row->cfa_reg=rd_uleb(&ip); row->cfa_off=(int64_t)rd_uleb(&ip); } break;
                case DW_CFA_def_cfa_sf: { row->cfa_reg=rd_uleb(&ip); row->cfa_off=rd_sleb(&ip)*data_align; } break;
                case DW_CFA_def_cfa_register: { row->cfa_reg=rd_uleb(&ip); } break;
                case DW_CFA_def_cfa_offset: { row->cfa_off=(int64_t)rd_uleb(&ip); } break;
                case DW_CFA_def_cfa_offset_sf: { row->cfa_off=rd_sleb(&ip)*data_align; } break;
                case DW_CFA_offset_extended: { uint64_t reg=rd_uleb(&ip); int64_t off=(int64_t)rd_uleb(&ip)*data_align;
                    if(reg==BT_RA_COL){ row->has_ra=1; row->ra_cfa_off=off; }
                    else if(reg==BT_FP_REG){ row->has_fp=1; row->fp_cfa_off=off; } } break;
                default:
                    // Unknown/unsupported op: stop interpreting this stream.
                    ip = end; break;
            }
        }
    }
    (void)code_align;
    return 0;
}

// --------------------------------------------------------------------------
// A machine register snapshot the unwinder steps. We only track pc, cfa-regs
// we care about: the stack pointer (DWARF 7 x86 / 31 arm) and the frame pointer.
// --------------------------------------------------------------------------
typedef struct { uint64_t pc; uint64_t sp; uint64_t fp; uint64_t lr; int has_lr; } bt_regs;

#if defined(__x86_64__)
#  define DW_SP 7u
#  define DW_FP 6u
#elif defined(__aarch64__)
#  define DW_SP 31u
#  define DW_FP 29u
#endif

// Capture the current frame's registers (this function's own frame). Defined in
// asm (crt) for a precise snapshot; declared here.
extern void __cm_bt_capture(bt_regs *out);

// Plausible stack window for the unwind (set when a walk starts). Any CFA / saved
// slot must lie inside [sp_at_start, stack_hi). stack_hi is derived from the
// initial sp rounded up generously; this turns a wild read into a clean stop.
static uint64_t g_stack_lo, g_stack_hi;

static int on_stack(uint64_t a){ return a>=g_stack_lo && a+8<=g_stack_hi && (a&7)==0; }

// Establish the plausible stack window from a starting sp: the stack grows down,
// so [sp, sp rounded up to the next 16 MiB) bounds any saved slot we'll read.
static void bt_set_stack_window(uint64_t sp){
    g_stack_lo = sp & ~(uint64_t)0xf;
    g_stack_hi = (sp + (16ull<<20)) & ~((16ull<<20)-1);
}

// Step one frame using CFI (or FP-chain fallback). Returns 0 on success, -1 if
// the chain ends / is unrecoverable.
static int unwind_step(bt_regs *r){
    uint64_t pc = r->pc;
    // .eh_frame path: find the FDE for pc (use pc-1 for return addresses so we
    // land inside the call, not at the instruction after it / past a noreturn).
    uint64_t lookup_pc = pc;
    uint64_t func_start=0;
    // eh_hdr addresses are runtime; the table is keyed by runtime func addr.
    const uint8_t *fde = eh_find_fde(lookup_pc, &func_start);
    if(!fde) fde = eh_scan_fde(lookup_pc, &func_start);  // linear .eh_frame scan
    if(fde){
        bt_row row;
        if(run_cfi(fde, lookup_pc, func_start, &row)==0){
            uint64_t cfa;
            if(row.cfa_reg==DW_FP)      cfa = r->fp + (uint64_t)row.cfa_off;
            else /*DW_SP*/              cfa = r->sp + (uint64_t)row.cfa_off;
            if(!on_stack(cfa) || cfa < r->sp) goto fp_fallback;
            uint64_t new_fp = r->fp;
            if(row.has_fp){ uint64_t a=cfa+(uint64_t)row.fp_cfa_off; if(!on_stack(a)) goto fp_fallback; new_fp=*(uint64_t*)a; }
            uint64_t ra;
            if(row.has_ra){ uint64_t a=cfa+(uint64_t)row.ra_cfa_off; if(!on_stack(a)) goto fp_fallback; ra=*(uint64_t*)a; }
            else {
#if defined(__x86_64__)
                if(!on_stack(cfa-8)) goto fp_fallback;
                ra = *(uint64_t*)(cfa - 8);   // CIE default RA@cfa-8
#else
                // arm64: RA (x30) is still live in a register at this PC (leaf or
                // pre-prologue). Use the seeded LR for the very first step.
                if(r->has_lr) ra = r->lr;
                else goto fp_fallback;
#endif
            }
            if(ra==0) return -1;
            r->has_lr = 0;    // LR only valid for the seeded frame
            r->pc = ra; r->sp = cfa; r->fp = new_fp;
            return 0;
        }
    }
fp_fallback:;
    // ---- frame-pointer chain fallback (cm always emits a frame pointer) ----
    // Layout after prologue: [fp] -> saved_fp, [fp+8] -> return address (x86);
    // arm64 stp x29,x30 at frame base: [fp] -> saved_fp, [fp+8] -> saved lr.
    uint64_t fp = r->fp;
    if(!on_stack(fp) || !on_stack(fp+8)) return -1;
    uint64_t saved_fp = *(uint64_t*)(fp + 0);
    uint64_t ra       = *(uint64_t*)(fp + 8);
    if(ra==0) return -1;
    if(saved_fp && saved_fp <= fp) return -1;   // FP must increase up the stack
    r->has_lr = 0;
    r->pc = ra; r->sp = fp + 16; r->fp = saved_fp;
    return 0;
}

// --------------------------------------------------------------------------
// Public: backtrace().
// --------------------------------------------------------------------------
int backtrace(void **buf, int max){
    if(max<=0) return 0;
    bt_init();
    bt_regs r;
    __cm_bt_capture(&r);
    r.has_lr = 0;
    bt_set_stack_window(r.sp);
    int n=0;
    // The captured frame is backtrace() itself; record its callers.
    // First, step out of backtrace() to its caller.
    for(int guard=0; n<max && guard<1024; guard++){
        if(unwind_step(&r)!=0) break;
        if(r.pc==0) break;
        buf[n++] = (void*)(uintptr_t)r.pc;
        // Stop at _start / outermost (fp becomes 0).
        if(r.fp==0) break;
    }
    return n;
}

// --------------------------------------------------------------------------
// Symbolization.
// --------------------------------------------------------------------------
// Find the function symbol covering a runtime address. Returns name or 0 and
// sets *off to addr - sym_value.
static const char *sym_lookup(uint64_t rt_addr, uint64_t *off){
    bt_self *s = &g_self;
    if(!s->symtab || !s->strtab) return 0;
    uint64_t link_addr = rt_addr - s->load_bias;
    const Elf64_Sym *best=0; uint64_t best_val=0;
    for(size_t_ i=0;i<s->nsym;i++){
        const Elf64_Sym *sy=&s->symtab[i];
        if((sy->st_info&0xf)!=STT_FUNC) continue;
        if(sy->st_value==0) continue;
        if(sy->st_value<=link_addr && (sy->st_size==0 || link_addr<sy->st_value+sy->st_size)){
            if(!best || sy->st_value>best_val){ best=sy; best_val=sy->st_value; }
        }
    }
    if(!best) return 0;
    if(off) *off = link_addr - best->st_value;
    return s->strtab + best->st_name;
}

// --- DWARF .debug_line resolver (M8e line tables): map a link address to
// file:line by running the line-number program. Minimal DWARF2..5 support for
// the cm producer's output. Returns 1 if found. ---
typedef struct { const char *file; uint32_t line; } bt_lineinfo;

static int debug_line_lookup(uint64_t link_addr, bt_lineinfo *out);

// Print one symbolized frame to fd.
static void print_frame(int fd, int idx, uint64_t pc){
    char line[512]; int p=0;
    line[p++]='#'; p+=bt_u64_dec(line+p,(uint64_t)idx); line[p++]=' ';
    line[p++]='0'; line[p++]='x'; p+=bt_u64_hex(line+p, pc);
    uint64_t off=0;
    const char *name = sym_lookup(pc, &off);
    if(name){
        line[p++]=' '; line[p++]='i'; line[p++]='n'; line[p++]=' ';
        const char *q=name; while(*q && p<400) line[p++]=*q++;
        if(off){ line[p++]='+'; line[p++]='0'; line[p++]='x'; p+=bt_u64_hex(line+p,off); }
    }
    bt_lineinfo li;
    if(g_self.debug_line && debug_line_lookup(pc - g_self.load_bias, &li) && li.file){
        line[p++]=' '; line[p++]='a'; line[p++]='t'; line[p++]=' ';
        const char *q=li.file; while(*q && p<480) line[p++]=*q++;
        line[p++]=':'; p+=bt_u64_dec(line+p, li.line);
    }
    line[p++]='\n';
    fd_write(fd, line, (size_t_)p);
}

void backtrace_symbols_fd(void *const *buf, int n, int fd){
    bt_init();
    for(int i=0;i<n;i++) print_frame(fd, i, (uint64_t)(uintptr_t)buf[i]);
}

char **backtrace_symbols(void *const *buf, int n){
    bt_init();
    // Allocate one block: n pointers + formatted strings.
    size_t_ need = (size_t_)n*sizeof(char*);
    char tmp[512];
    // First pass: measure.
    size_t_ textlen=0;
    for(int i=0;i<n;i++){
        uint64_t pc=(uint64_t)(uintptr_t)buf[i];
        int p=0; p+=bt_u64_hex(tmp+p,pc); // approximate; real format below
        uint64_t off=0; const char *nm=sym_lookup(pc,&off);
        (void)nm;(void)p;
        textlen += 256;
    }
    char *block = malloc(need + textlen);
    if(!block) return 0;
    char **res = (char**)block;
    char *strp = block + need;
    for(int i=0;i<n;i++){
        uint64_t pc=(uint64_t)(uintptr_t)buf[i];
        char *start=strp; int p=0;
        start[p++]='0'; start[p++]='x'; p+=bt_u64_hex(start+p,pc);
        uint64_t off=0; const char *nm=sym_lookup(pc,&off);
        if(nm){ start[p++]=' '; start[p++]='('; const char *q=nm; while(*q&&p<200) start[p++]=*q++;
            if(off){ start[p++]='+'; start[p++]='0'; start[p++]='x'; p+=bt_u64_hex(start+p,off);} start[p++]=')'; }
        bt_lineinfo li;
        if(g_self.debug_line && debug_line_lookup(pc-g_self.load_bias,&li)&&li.file){
            start[p++]=' '; start[p++]='a'; start[p++]='t'; start[p++]=' ';
            const char *q=li.file; while(*q&&p<240) start[p++]=*q++;
            start[p++]=':'; p+=bt_u64_dec(start+p,li.line);
        }
        start[p++]=0;
        res[i]=start; strp=start+p;
    }
    return res;
}

// --------------------------------------------------------------------------
// Crash handler.
// --------------------------------------------------------------------------
// We register via sigaction with SA_SIGINFO so we can recover the faulting PC
// from the ucontext, seeding the unwind at the exact crash site.
#define SA_SIGINFO 0x00000004u
#define SA_RESTART 0x10000000u

struct cm_sa { void (*h)(int); unsigned long mask[16]; int flags; void (*restorer)(void); };
extern int sigaction(int, const void *, void *);

#if defined(__x86_64__)
// x86_64 mcontext gregs indices (glibc sys/ucontext.h REG_* order):
//   R8..R15=0..7, RDI=8 RSI=9 RBP=10 RBX=11 RDX=12 RAX=13 RCX=14 RSP=15 RIP=16.
#  define MC_RIP 16
#  define MC_RBP 10
#  define MC_RSP 15
#elif defined(__aarch64__)
// aarch64 mcontext: { fault_address; regs[31]; sp; pc; pstate; ... } after a
// 32-byte ucontext head + sigset; we index relative to mcontext_t.
#endif

static void crash_seed_from_ctx(void *ucontext, bt_regs *r){
    // ucontext_t layout (Linux): { unsigned long flags; ucontext *link;
    //   stack_t uc_stack(24B); mcontext_t uc_mcontext; ... }
    uint8_t *uc = (uint8_t*)ucontext;
#if defined(__x86_64__)
    // uc_mcontext at offset 40; gregs[] are the first 23 longs of mcontext.
    uint64_t *gregs = (uint64_t*)(uc + 40);
    r->pc = gregs[MC_RIP]; r->fp = gregs[MC_RBP]; r->sp = gregs[MC_RSP];
    r->has_lr = 0;
#elif defined(__aarch64__)
    // uc_mcontext at offset 176 (after sigcontext head). Layout:
    //   __u64 fault_address; __u64 regs[31]; __u64 sp; __u64 pc; __u64 pstate;
    uint64_t *mc = (uint64_t*)(uc + 176);
    // mc[0]=fault_address, mc[1..31]=x0..x30, mc[32]=sp, mc[33]=pc
    r->fp = mc[1+29]; r->pc = mc[33]; r->sp = mc[32];
    r->lr = mc[1+30]; r->has_lr = 1;   // x30/LR live at the crash site (leaf safe)
#endif
}

static const char *signame(int sig){
    switch(sig){
        case 4:  return "SIGILL";
        case 6:  return "SIGABRT";
        case 7:  return "SIGBUS";
        case 8:  return "SIGFPE";
        case 11: return "SIGSEGV";
        default: return "signal";
    }
}

static volatile int g_in_crash = 0;

static void crash_handler(int sig, void *info, void *ucontext){
    (void)info;
    if(g_in_crash){ // nested fault: bail to default
        sc3(SYS_tgkill, sc0(SYS_getpid), sc0(SYS_gettid), sig);
        return;
    }
    g_in_crash = 1;
    bt_init();
    char hdr[128]; int p=0;
    const char *s1="\n*** cm: caught "; const char *q=s1; while(*q) hdr[p++]=*q++;
    const char *sn=signame(sig); q=sn; while(*q) hdr[p++]=*q++;
    const char *s2=" — backtrace:\n"; q=s2; while(*q) hdr[p++]=*q++;
    fd_write(2, hdr, (size_t_)p);

    bt_regs r;
    if(ucontext) crash_seed_from_ctx(ucontext, &r);
    else { __cm_bt_capture(&r); r.has_lr = 0; }
    bt_set_stack_window(r.sp);

    int idx=0;
    // Print the crash frame itself.
    if(r.pc){ print_frame(2, idx++, r.pc); }
    for(int guard=0; guard<1024; guard++){
        if(unwind_step(&r)!=0) break;
        if(r.pc==0) break;
        print_frame(2, idx++, r.pc);
        if(r.fp==0) break;
    }
    fd_puts(2, "*** end backtrace ***\n");
    // Re-raise with default disposition to get the real exit status / core.
    struct cm_sa dfl; for(int i=0;i<16;i++) dfl.mask[i]=0;
    dfl.h=(void(*)(int))0 /*SIG_DFL*/; dfl.flags=0; dfl.restorer=0;
    sigaction(sig, &dfl, 0);
    sc3(SYS_tgkill, sc0(SYS_getpid), sc0(SYS_gettid), sig);
}

void __cm_install_crash_handler(void){
    bt_init();
    struct cm_sa sa; for(int i=0;i<16;i++) sa.mask[i]=0;
    sa.h = (void(*)(int))(void*)crash_handler;   // SA_SIGINFO 3-arg form
    sa.flags = (int)(SA_SIGINFO | SA_RESTART);
    sa.restorer = 0;
    int sigs[5] = {11/*SEGV*/, 6/*ABRT*/, 4/*ILL*/, 8/*FPE*/, 7/*BUS*/};
    for(int i=0;i<5;i++) sigaction(sigs[i], &sa, 0);
}

// --------------------------------------------------------------------------
// DWARF .debug_line minimal interpreter (DWARF v2..v5). Maps a link address to
// {file, line}. Single compilation-unit programs (the cm -g output). Best-effort:
// returns 0 if the format is unrecognized.
// --------------------------------------------------------------------------
static uint64_t dl_u(const uint8_t **p, int n){ uint64_t v=0; for(int i=0;i<n;i++) v|=(uint64_t)(*(*p)++)<<(8*i); return v; }
static uint64_t dl_uleb(const uint8_t **p){ uint64_t r=0;int s=0;uint8_t b; do{b=*(*p)++;r|=(uint64_t)(b&0x7f)<<s;s+=7;}while(b&0x80); return r; }
static int64_t dl_sleb(const uint8_t **p){ int64_t r=0;int s=0;uint8_t b; do{b=*(*p)++;r|=(int64_t)(b&0x7f)<<s;s+=7;}while(b&0x80); if(s<64&&(b&0x40))r|=-(int64_t)1<<s; return r; }

// DWARF5: read/skip one form value at *p. If the form yields a string and the
// caller wants it, return the string pointer via *str (else 0). Handles the
// forms gcc/clang emit in line-table dir/file entries. is_64 selects offset size.
static const char *dl_read_form(const uint8_t **p, uint64_t form, int is_64){
    const char *str = 0;
    switch(form){
        case 0x08: str=(const char*)*p; while(**p) (*p)++; (*p)++; break; // DW_FORM_string
        case 0x1f: { // DW_FORM_line_strp (offset into .debug_line_str)
            uint64_t off = dl_u(p, is_64?8:4);
            if(g_self.debug_line_str && off < g_self.debug_line_str_len)
                str = g_self.debug_line_str + off;
        } break;
        case 0x0e: { // DW_FORM_strp (offset into .debug_str)
            uint64_t off = dl_u(p, is_64?8:4);
            if(g_self.debug_str && off < g_self.debug_str_len)
                str = g_self.debug_str + off;
        } break;
        case 0x0b: dl_u(p,1); break;           // DW_FORM_data1
        case 0x05: dl_u(p,2); break;           // DW_FORM_data2
        case 0x06: dl_u(p,4); break;           // DW_FORM_data4
        case 0x07: dl_u(p,8); break;           // DW_FORM_data8
        case 0x1e: *p += 16; break;            // DW_FORM_data16 (MD5)
        case 0x0f: dl_uleb(p); break;          // DW_FORM_udata
        case 0x0d: dl_sleb(p); break;          // DW_FORM_sdata
        case 0x09: { uint64_t n=dl_uleb(p); *p+=n; } break; // DW_FORM_block
        default: dl_uleb(p); break;            // best-effort
    }
    return str;
}

static int debug_line_lookup(uint64_t link_addr, bt_lineinfo *out){
    const uint8_t *p = g_self.debug_line;
    const uint8_t *end = p + g_self.debug_line_len;
    out->file=0; out->line=0;
    while(p < end){
        const uint8_t *unit = p;
        uint64_t ulen = dl_u(&p,4);
        if(ulen==0xffffffffu) return 0;      // 64-bit DWARF unsupported here
        const uint8_t *unit_end = p + ulen;
        if(unit_end>end) unit_end=end;
        uint16_t ver = (uint16_t)dl_u(&p,2);
        if(ver>=5){ p+=2; /*address_size, seg_sel_size*/ }
        uint64_t hlen = dl_u(&p,4);
        const uint8_t *prog = p + hlen;
        uint8_t min_inst = *p++;
        if(ver>=4) p++; // max_ops_per_inst
        uint8_t default_is_stmt = *p++; (void)default_is_stmt;
        int8_t line_base = (int8_t)*p++;
        uint8_t line_range = *p++;
        uint8_t opcode_base = *p++;
        const uint8_t *std_oplens = p; p += (opcode_base-1);

        // file table — we just need the primary file name for a frame.
        const char *first_file = 0;
        if(ver<=4){
            // include_directories: sequence of NUL-terminated strings, end with empty.
            while(p<prog && *p){ while(*p) p++; p++; }
            if(p<prog) p++;
            // file_names: name, dir_idx(uleb), mtime(uleb), size(uleb); end empty.
            while(p<prog && *p){
                const char *nm=(const char*)p; if(!first_file) first_file=nm;
                while(*p) p++; p++;
                dl_uleb(&p); dl_uleb(&p); dl_uleb(&p);
            }
        } else {
            // DWARF5 directory_entry_format + file_name_entry_format tables.
            // directory table (we skip its contents but must consume them).
            uint8_t dfc = *p++;            // directory_entry_format_count
            uint64_t dform_ct[8], dform_fm[8];
            for(int i=0;i<dfc && i<8;i++){ dform_ct[i]=dl_uleb(&p); dform_fm[i]=dl_uleb(&p); }
            uint64_t dcount = dl_uleb(&p);
            for(uint64_t i=0;i<dcount;i++)
                for(int j=0;j<dfc && j<8;j++){ (void)dform_ct[j]; dl_read_form(&p, dform_fm[j], 0); }
            // file_name table.
            uint8_t ffc = *p++;            // file_name_entry_format_count
            uint64_t fform_ct[8], fform_fm[8];
            for(int i=0;i<ffc && i<8;i++){ fform_ct[i]=dl_uleb(&p); fform_fm[i]=dl_uleb(&p); }
            uint64_t fcount = dl_uleb(&p);
            for(uint64_t i=0;i<fcount;i++){
                const char *path=0;
                for(int j=0;j<ffc && j<8;j++){
                    const char *sv = dl_read_form(&p, fform_fm[j], 0);
                    if(fform_ct[j]==1 /*DW_LNCT_path*/) path=sv;  // file name
                }
                if(!first_file && path) first_file=path;  // index 0 = primary CU file
            }
            p = prog;
        }

        // Run the line program.
        uint64_t addr=0; uint32_t file=1, line2=1; const char *cur_file=first_file;
        const uint8_t *ip = prog;
        uint64_t prev_addr=0; uint32_t prev_line=0; const char *prev_file=0; int have_prev=0;
        while(ip < unit_end){
            uint8_t op = *ip++;
            if(op==0){
                uint64_t l = dl_uleb(&ip); const uint8_t *nx = ip + l; uint8_t sub=*ip++;
                if(sub==1){ // end_sequence
                    if(have_prev && link_addr>=prev_addr && link_addr<addr){
                        out->file=prev_file?prev_file:first_file; out->line=prev_line; return 1; }
                    addr=0; file=1; line2=1; have_prev=0;
                } else if(sub==2){ // set_address
                    addr = dl_u(&ip,8);
                } else { /*unknown ext*/ }
                ip=nx;
            } else if(op<opcode_base){
                switch(op){
                    case 1: // copy
                        if(have_prev && link_addr>=prev_addr && link_addr<addr){
                            out->file=prev_file?prev_file:first_file; out->line=prev_line; return 1; }
                        prev_addr=addr; prev_line=line2; prev_file=cur_file; have_prev=1;
                        break;
                    case 2: addr += dl_uleb(&ip)*min_inst; break;       // advance_pc
                    case 3: line2 = (uint32_t)((int64_t)line2 + dl_sleb(&ip)); break; // advance_line
                    case 4: file = (uint32_t)dl_uleb(&ip); (void)file; break;  // set_file
                    case 5: dl_uleb(&ip); break;                         // set_column
                    case 6: break;                                       // negate_stmt
                    case 7: break;                                       // basic_block
                    case 8: addr += ((255-opcode_base)/line_range)*min_inst; break; // const_add_pc
                    case 9: addr += dl_u(&ip,2); break;                  // fixed_advance_pc
                    case 10: case 11: case 12: break;
                    default: { // skip operands per std_oplens
                        int nargs = std_oplens[op-1];
                        for(int a=0;a<nargs;a++) dl_uleb(&ip);
                    } break;
                }
            } else { // special opcode
                uint8_t adj = op - opcode_base;
                addr += (adj/line_range)*min_inst;
                line2 = (uint32_t)((int64_t)line2 + line_base + (adj%line_range));
                if(have_prev && link_addr>=prev_addr && link_addr<addr){
                    out->file=prev_file?prev_file:first_file; out->line=prev_line; return 1; }
                prev_addr=addr; prev_line=line2; prev_file=cur_file; have_prev=1;
            }
        }
        p = unit_end;
        (void)unit;
    }
    return 0;
}
