// cmld_dynamic.c — cmld dynamic output (M8a, docs/09 §6).
//
// Emits ET_DYN images: shared objects (-shared) and dynamic executables / PIE
// (PT_INTERP + PT_DYNAMIC). Builds .dynsym/.dynstr, .gnu.hash, .rela.dyn
// (RELATIVE/GLOB_DAT), .rela.plt (JUMP_SLOT), .plt/.got.plt/.got, .dynamic, and
// the dynamic program headers. The static link path (cmld_link.c) is untouched.
//
// Layout invariant (as in the static emitter): file_off == vaddr for every byte
// of the RX/RO prefix; the RW group starts on a fresh page and also keeps
// file_off == vaddr so p_offset/p_vaddr are page-congruent. Image base = 0; the
// loader/kernel chooses the actual load address.
//
// Determinism: dynsym ordered (null, then exported sorted by gnu-hash bucket then
// name, then imports by name); rela.dyn = [RELATIVE by r_offset][GLOB_DAT by
// (symidx, r_offset)]; rela.plt by PLT slot. No timestamps.

#include "cmld.h"
#include "cmld_int.h"

#include <stdio.h>
#include <string.h>

#include "cm_elf.h"
#include "cm_io.h"
#include "cm_reloc.h"
#include "cm_vector.h"

#define CM_DYN_PAGE      UINT64_C(0x1000)
#define CM_DYN_MAXPHDR   12
#define CM_DYN_DEFAULT_INTERP "/lib/cmld.so.1"

// ---------------------------------------------------------------------------
// gnu.hash: the standard ELF symbol hash (djb2 variant).
// ---------------------------------------------------------------------------
static uint32_t gnu_hash(const char *s) {
    uint32_t h = 5381;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        h = (h << 5) + h + *p;   // h*33 + c
    return h;
}

// ---------------------------------------------------------------------------
// Little-endian emit helpers over a byte vector.
// ---------------------------------------------------------------------------
static void put_u16(cm_vec *v, uint16_t x) {
    CM_VEC_PUSH(v, uint8_t, (uint8_t)x); CM_VEC_PUSH(v, uint8_t, (uint8_t)(x >> 8));
}
static void put_u32(cm_vec *v, uint32_t x) {
    for (int i = 0; i < 4; i++) CM_VEC_PUSH(v, uint8_t, (uint8_t)(x >> (8 * i)));
}
static void put_u64(cm_vec *v, uint64_t x) {
    for (int i = 0; i < 8; i++) CM_VEC_PUSH(v, uint8_t, (uint8_t)(x >> (8 * i)));
}
static void pad_to(cm_vec *v, uint64_t off) {
    while (v->len < off) CM_VEC_PUSH(v, uint8_t, 0);
}

// ===========================================================================
// Shared-object reader: extract exported defined dynamic symbols + soname.
// ===========================================================================
static uint16_t rd16(const uint8_t *p){return (uint16_t)(p[0]|(p[1]<<8));}
static uint32_t rd32(const uint8_t *p){return (uint32_t)(p[0]|(p[1]<<8)|(p[2]<<16)|((uint32_t)p[3]<<24));}
static uint64_t rd64(const uint8_t *p){uint64_t v=0; for(int i=0;i<8;i++) v|=(uint64_t)p[i]<<(8*i); return v;}

cm_status cm_ld_read_shared(const uint8_t *buf, size_t len, const char *path,
                            cm_arena *arena, cm_obj **out_obj,
                            const char **out_soname) {
    *out_obj = nullptr; *out_soname = nullptr;
    if (len < sizeof(Elf64_Ehdr)) return CM_ERR_PARSE;
    if (!(buf[0]==0x7f && buf[1]=='E' && buf[2]=='L' && buf[3]=='F')) return CM_ERR_PARSE;
    uint16_t e_type = rd16(buf + 16);
    if (e_type != ET_DYN) return CM_ERR_PARSE;
    uint16_t e_machine = rd16(buf + 18);
    uint64_t e_shoff = rd64(buf + 40);
    uint16_t e_shnum = rd16(buf + 60);
    cm_arch arch = (e_machine == EM_AARCH64) ? CM_ARCH_AARCH64 : CM_ARCH_X86_64;

    // Locate .dynsym + .dynstr via section headers (most reliable). Fall back to
    // PT_DYNAMIC scan would be nicer but section headers exist in normal .so's.
    const uint8_t *sh = buf + e_shoff;
    uint64_t dynsym_off = 0, dynsym_sz = 0, dynstr_off = 0, dynstr_sz = 0;
    if ((uint64_t)e_shnum * sizeof(Elf64_Shdr) + e_shoff <= len) {
        for (uint16_t i = 0; i < e_shnum; i++) {
            const uint8_t *s = sh + (uint64_t)i * sizeof(Elf64_Shdr);
            uint32_t t = rd32(s + 4);
            if (t == SHT_DYNSYM) {
                dynsym_off = rd64(s + 24); dynsym_sz = rd64(s + 32);
                uint32_t link = rd32(s + 40);
                if (link < e_shnum) {
                    const uint8_t *ls = sh + (uint64_t)link * sizeof(Elf64_Shdr);
                    dynstr_off = rd64(ls + 24); dynstr_sz = rd64(ls + 32);
                }
            }
        }
    }
    if (!dynsym_off || !dynstr_off) return CM_ERR_PARSE;
    if (dynsym_off + dynsym_sz > len || dynstr_off + dynstr_sz > len)
        return CM_ERR_PARSE;
    const char *dynstr = (const char *)(buf + dynstr_off);

    // SONAME from .dynamic (find PT_DYNAMIC).
    const char *soname = nullptr;
    {
        uint64_t e_phoff = rd64(buf + 32);
        uint16_t e_phnum = rd16(buf + 56);
        for (uint16_t i = 0; i < e_phnum; i++) {
            const uint8_t *p = buf + e_phoff + (uint64_t)i * sizeof(Elf64_Phdr);
            if (rd32(p) != PT_DYNAMIC) continue;
            uint64_t poff = rd64(p + 8), psz = rd64(p + 32);
            // .dynamic file offset: for a .so, p_offset is the file location.
            if (poff + psz > len) break;
            const uint8_t *d = buf + poff;
            for (uint64_t k = 0; k + 16 <= psz; k += 16) {
                int64_t tag = (int64_t)rd64(d + k);
                uint64_t val = rd64(d + k + 8);
                if (tag == DT_NULL) break;
                if (tag == DT_SONAME && val < dynstr_sz)
                    soname = cm_arena_strdup(arena, dynstr + val);
            }
            break;
        }
    }
    if (!soname) {
        const char *bn = strrchr(path, '/');
        soname = cm_arena_strdup(arena, bn ? bn + 1 : path);
    }
    *out_soname = soname;

    cm_obj *o = cm_obj_new(arena, arch, CM_OBJ_DYN);
    o->format = CM_FMT_ELF;
    size_t n = (size_t)(dynsym_sz / sizeof(Elf64_Sym));
    const uint8_t *ds = buf + dynsym_off;
    for (size_t i = 1; i < n; i++) {   // skip index 0 (null)
        const uint8_t *e = ds + i * sizeof(Elf64_Sym);
        uint32_t st_name = rd32(e);
        uint8_t  st_info = e[4];
        uint16_t st_shndx = rd16(e + 6);
        if (st_shndx == SHN_UNDEF) continue;        // imports of the .so
        uint8_t bind = (uint8_t)(st_info >> 4);
        if (bind != STB_GLOBAL && bind != STB_WEAK) continue;
        if (st_name >= dynstr_sz) continue;
        const char *nm = dynstr + st_name;
        if (!nm[0]) continue;
        cm_symbol sym; memset(&sym, 0, sizeof sym);
        sym.name = cm_arena_strdup(arena, nm);
        sym.section = CM_SHN_ABS;     // placeholder; resolution uses from_shared
        sym.value = 0;
        sym.bind = (bind == STB_WEAK) ? CM_BIND_WEAK : CM_BIND_GLOBAL;
        sym.type = CM_SYM_NOTYPE;
        sym.is_defined = true;
        (void)cm_obj_add_symbol(o, &sym);
    }
    *out_obj = o;
    return CM_OK;
}

// ===========================================================================
// Dynamic image emit.
// ===========================================================================

// A dynamic symbol slot in .dynsym (deterministic order).
typedef struct {
    const char *name;
    uint32_t    name_off;   // .dynstr offset
    uint64_t    value;      // st_value (vaddr, 0 for imports)
    uint64_t    size;
    uint8_t     info;       // st_info
    uint16_t    shndx;      // SHN_UNDEF for imports, 1 (synthetic) for defs
    bool        is_import;  // undefined here, resolved from a .so
    uint32_t    hash;       // gnu_hash(name) for exports
} dynsym_ent;

// A dynamic relocation to emit.
typedef struct {
    uint64_t offset;
    uint32_t type;
    uint32_t symidx;   // .dynsym index (0 for RELATIVE)
    int64_t  addend;
} dynrel;

// PLT/import-function entry.
typedef struct {
    const char *name;
    uint32_t    dynsym;   // .dynsym index of the import
    uint64_t    gotplt_va;
} plt_ent;

// String-table builder.
typedef struct { cm_vec buf; } strtab;
static void strtab_init(strtab *t, cm_arena *a) {
    cm_vec_init(&t->buf, sizeof(uint8_t), a);
    CM_VEC_PUSH(&t->buf, uint8_t, 0);   // index 0 = ""
}
static uint32_t strtab_add(strtab *t, const char *s) {
    uint32_t off = (uint32_t)t->buf.len;
    for (const char *p = s; *p; p++) CM_VEC_PUSH(&t->buf, uint8_t, (uint8_t)*p);
    CM_VEC_PUSH(&t->buf, uint8_t, 0);
    return off;
}

static int cmp_export(const void *a, const void *b, void *u);
static uint32_t g_nbuckets;   // passed to comparator via global (single-threaded build)

// Comparator: exports sorted by (gnu-hash bucket, name).
static int cmp_export(const void *a, const void *b, void *u) {
    (void)u;
    const dynsym_ent *x = a, *y = b;
    uint32_t bx = x->hash % g_nbuckets, by = y->hash % g_nbuckets;
    if (bx != by) return bx < by ? -1 : 1;
    return strcmp(x->name, y->name);
}

static uint64_t next_pow2(uint64_t n) {
    uint64_t p = 1; while (p < n) p <<= 1; return p;
}

cm_status cm_ld_emit_dynamic(ld_ctx *c, const cm_ld_options *opts,
                             const char *entry) {
    cm_arena *arena = c->arena;
    ld_input *inputs = (ld_input *)c->inputs.data;
    size_t ninput = c->inputs.len;
    bool is_exe = !opts->shared;   // dynamic exe (incl. PIE) vs shared object

    // ---- collect placed sections (real, non-TLS, allocatable) by class ----
    cm_vec placed; cm_vec_init(&placed, sizeof(placed_sec), arena);
    for (int cls = LD_CLASS_TEXT; cls <= LD_CLASS_BSS; cls++) {
        for (size_t ii = 0; ii < ninput; ii++) {
            if (inputs[ii].is_shared) continue;
            cm_obj *o = inputs[ii].obj;
            for (size_t s = 0; s < o->nsec; s++) {
                const cm_section *sec = &o->secs[s];
                if (cm_ld_section_class(sec) != (ld_class)cls) continue;
                if (sec->size == 0 && cls != LD_CLASS_BSS) continue;
                placed_sec ps = { .input = ii, .sec = s, .cls = (ld_class)cls,
                                  .size = sec->size,
                                  .align = sec->align ? sec->align : 1 };
                cm_vec_push_value(&placed, &ps);
            }
        }
    }
    placed_sec *parr = (placed_sec *)placed.data;
    size_t np = placed.len;

    // ---- TLS block layout (initial-exec / local-exec) ---------------------
    // Collect .tdata then .tbss into one TLS template. Each TLS section's
    // block-relative offset is stored in sec_vaddr (interpreted as a TLS offset
    // for SHF_TLS sections). c->tls_size/filesz/align describe the PT_TLS image.
    // A local-exec TPOFF32 to a symbol at block offset n resolves to n-tls_size
    // (x86-64 variant II: TP at the end of the block). The PT_TLS p_vaddr is the
    // file location of the .tdata template; the loader copies it per thread.
    c->tls_size = 0; c->tls_align = 1; c->tls_filesz = 0; c->tls_vaddr = 0;
    {
        uint64_t toff = 0;
        for (int pass = 0; pass < 2; pass++) {
            for (size_t ii = 0; ii < ninput; ii++) {
                if (inputs[ii].is_shared) continue;
                cm_obj *o = inputs[ii].obj;
                for (size_t s = 0; s < o->nsec; s++) {
                    cm_section *sec = &o->secs[s];
                    if (!(sec->flags & CM_SEC_F_TLS)) continue;
                    bool nobits = (sec->kind == CM_SEC_NOBITS);
                    if ((pass == 0) == nobits) continue;  // pass0=.tdata, pass1=.tbss
                    uint64_t al = sec->align ? sec->align : 1;
                    if (al > c->tls_align) c->tls_align = al;
                    toff = (toff + al - 1) & ~(al - 1);
                    inputs[ii].sec_vaddr[s] = toff;     // TLS block-relative
                    inputs[ii].sec_placed[s] = true;
                    if (!nobits && toff + sec->size > c->tls_filesz)
                        c->tls_filesz = toff + sec->size;
                    toff += sec->size;
                }
            }
        }
        c->tls_size = toff;
    }
    bool has_tls = c->tls_size != 0;

    // ---- determine imports (refs that resolve into a .so) -----------------
    // Walk every gsym: those marked from_shared are imports. Also collect the
    // PLT set (imports referenced by a CALL/PLT32) vs GLOB_DAT (data refs).
    // For the first gate we treat ALL function imports as PLT (JUMP_SLOT) and
    // all data imports as GLOB_DAT. We classify by reloc kind during the GOT
    // pre-pass below.

    // ---- GOT pre-pass: intern slots for GOTPCREL refs (x86-64). -----------
    // Mark slots whose target is a shared import as dynamic (GLOB_DAT).
    for (size_t i = 0; i < np; i++) {
        ld_input *in = &inputs[parr[i].input];
        cm_section *sec = &in->obj->secs[parr[i].sec];
        if (c->arch != CM_ARCH_X86_64) break;
        for (size_t r = 0; r < sec->nreloc; r++) {
            const cm_reloc *rr = &sec->relocs[r];
            if (rr->kind != CM_REL_X86_64_REX_GOTPCRELX &&
                rr->kind != CM_REL_X86_64_GOTPCRELX &&
                rr->kind != CM_REL_GOTPCREL) continue;
            if (rr->sym >= in->obj->nsym) { return CM_ERR_VERIFY; }
            size_t slot = cm_ld_got_intern(c, parr[i].input, rr->sym);
            const cm_symbol *sy = &in->obj->syms[rr->sym];
            if (sy->name && sy->name[0]) {
                ld_gsym *g = cm_ld_gsym_find(c, sy->name);
                if (g && g->from_shared)
                    CM_VEC_AT(&c->got, ld_got_slot, slot).is_dynamic = true;
            }
        }
    }

    // ---- PLT set: imported functions called via PLT32 ----------------------
    cm_vec plts; cm_vec_init(&plts, sizeof(plt_ent), arena);
    for (size_t i = 0; i < np; i++) {
        ld_input *in = &inputs[parr[i].input];
        cm_section *sec = &in->obj->secs[parr[i].sec];
        for (size_t r = 0; r < sec->nreloc; r++) {
            const cm_reloc *rr = &sec->relocs[r];
            bool is_call = (rr->kind == CM_REL_PLT32 ||
                            rr->kind == CM_REL_AARCH64_CALL26 ||
                            rr->kind == CM_REL_AARCH64_JUMP26);
            if (!is_call) continue;
            if (rr->sym >= in->obj->nsym) continue;
            const cm_symbol *sy = &in->obj->syms[rr->sym];
            if (!sy->name || !sy->name[0]) continue;
            ld_gsym *g = cm_ld_gsym_find(c, sy->name);
            if (!g || !g->from_shared) continue;
            bool found = false;
            for (size_t k = 0; k < plts.len; k++)
                if (strcmp(CM_VEC_AT(&plts, plt_ent, k).name, sy->name) == 0) { found = true; break; }
            if (found) continue;
            plt_ent pe = { .name = sy->name, .dynsym = 0, .gotplt_va = 0 };
            cm_vec_push_value(&plts, &pe);
        }
    }
    plt_ent *parr_plt = (plt_ent *)plts.data;
    size_t nplt = plts.len;

    // ---- build .dynstr + .dynsym ------------------------------------------
    strtab dynstr; strtab_init(&dynstr, arena);

    // Exports: defined globals in real inputs (for -shared and exe-exported).
    cm_vec exports; cm_vec_init(&exports, sizeof(dynsym_ent), arena);
    cm_vec imports; cm_vec_init(&imports, sizeof(dynsym_ent), arena);

    CM_VEC_FOREACH(&c->gsyms, ld_gsym, g) {
        if (g->from_shared) continue;
        if (!g->defined) continue;
        if (g->is_common) continue;  // commons become local .bss; not exported here for simplicity
        // visibility: skip hidden
        ld_input *gi = &inputs[g->input];
        const cm_symbol *gs = &gi->obj->syms[g->sym];
        if (gs->vis == CM_VIS_HIDDEN || gs->vis == CM_VIS_INTERNAL) continue;
        // For a -shared object, export all defined globals. For an exe, exporting
        // is optional (dynsym still needs imports); export defined globals too.
        dynsym_ent e; memset(&e, 0, sizeof e);
        e.name = g->name;
        e.hash = gnu_hash(g->name);
        e.is_import = false;
        e.info = (uint8_t)(((g->bind == CM_BIND_WEAK ? STB_WEAK : STB_GLOBAL) << 4) |
                           (gs->type == CM_SYM_FUNC ? STT_FUNC : STT_OBJECT));
        e.size = gs->size;
        cm_vec_push_value(&exports, &e);
    }

    // Imports: undefined refs resolved from a .so (from_shared gsyms that are
    // actually referenced). Include both data (GLOB_DAT) and function (PLT).
    CM_VEC_FOREACH(&c->gsyms, ld_gsym, g) {
        if (!g->from_shared) continue;
        dynsym_ent e; memset(&e, 0, sizeof e);
        e.name = g->name;
        e.hash = gnu_hash(g->name);
        e.is_import = true;
        e.info = (uint8_t)((STB_GLOBAL << 4) | STT_NOTYPE);
        e.shndx = SHN_UNDEF;
        cm_vec_push_value(&imports, &e);
    }

    // Sort exports by gnu-hash bucket then name; imports by name.
    size_t nexp = exports.len, nimp = imports.len;
    g_nbuckets = (uint32_t)next_pow2(nexp ? nexp : 1);
    dynsym_ent *exp = (dynsym_ent *)exports.data;
    dynsym_ent *imp = (dynsym_ent *)imports.data;
    for (size_t i = 0; i + 1 < nexp; i++)
        for (size_t j = 0; j + 1 < nexp - i; j++)
            if (cmp_export(&exp[j], &exp[j+1], nullptr) > 0) {
                dynsym_ent t = exp[j]; exp[j] = exp[j+1]; exp[j+1] = t;
            }
    // imports: stable by name
    for (size_t i = 0; i + 1 < nimp; i++)
        for (size_t j = 0; j + 1 < nimp - i; j++)
            if (strcmp(imp[j].name, imp[j+1].name) > 0) {
                dynsym_ent t = imp[j]; imp[j] = imp[j+1]; imp[j+1] = t;
            }

    // .dynsym layout: [0]=null, then imports (UNDEF locals-after-null), then
    // exports. gnu.hash's symoffset = first export index. (Imports must precede
    // the hashed exports.)
    size_t ndsym = 1 + nimp + nexp;
    dynsym_ent *dsym = CM_ARENA_NEW_N(arena, dynsym_ent, ndsym);
    memset(dsym, 0, sizeof(dynsym_ent) * ndsym);
    uint32_t symoffset = (uint32_t)(1 + nimp);
    for (size_t i = 0; i < nimp; i++) dsym[1 + i] = imp[i];
    for (size_t i = 0; i < nexp; i++) dsym[symoffset + i] = exp[i];
    // intern names into dynstr
    for (size_t i = 1; i < ndsym; i++)
        dsym[i].name_off = strtab_add(&dynstr, dsym[i].name);

    // index of a name in dsym (for reloc symidx)
    #define DSYM_INDEX(NM, OUT) do { (OUT) = 0; \
        for (size_t _i = 1; _i < ndsym; _i++) \
            if (strcmp(dsym[_i].name, (NM)) == 0) { (OUT) = (uint32_t)_i; break; } } while (0)

    // ---- DT_NEEDED + DT_SONAME strings ------------------------------------
    cm_vec needed_off; cm_vec_init(&needed_off, sizeof(uint32_t), arena);
    for (size_t ii = 0; ii < ninput; ii++) {
        if (!inputs[ii].is_shared || !inputs[ii].soname) continue;
        // dedup
        bool dup = false;
        for (size_t jj = 0; jj < ii; jj++)
            if (inputs[jj].is_shared && inputs[jj].soname &&
                strcmp(inputs[jj].soname, inputs[ii].soname) == 0) { dup = true; break; }
        if (dup) continue;
        uint32_t off = strtab_add(&dynstr, inputs[ii].soname);
        cm_vec_push_value(&needed_off, &off);
    }
    uint32_t soname_off = 0;
    if (opts->shared && opts->soname) soname_off = strtab_add(&dynstr, opts->soname);

    // ===================================================================
    // LAYOUT. base = 0. Order: ehdr|phdrs|.interp|.gnu.hash|.dynsym|.dynstr|
    // .rela.dyn|.rela.plt|.plt|[text|rodata] (RX/RO) ; then page → RW:
    // [data]|.got|.got.plt|.dynamic|[bss]|commons.
    // ===================================================================
    uint64_t base = 0;
    uint64_t hdrsz = sizeof(Elf64_Ehdr) + (uint64_t)CM_DYN_MAXPHDR * sizeof(Elf64_Phdr);
    uint64_t va = base + hdrsz;

    // .interp (exe only)
    const char *interp = opts->dynamic_linker ? opts->dynamic_linker : CM_DYN_DEFAULT_INTERP;
    uint64_t interp_va = 0, interp_sz = 0;
    if (is_exe) {
        interp_sz = strlen(interp) + 1;
        interp_va = va;
        va += interp_sz;
    }

    // .gnu.hash sizing: header(16) + bloom(1 word) + buckets(nbuckets*4) +
    // chain(nexp*4).
    uint64_t bloom_size = 1;   // one 64-bit bloom word (simple, valid)
    uint64_t gnuhash_sz = 16 + bloom_size * 8 + (uint64_t)g_nbuckets * 4 + (uint64_t)nexp * 4;
    va = (va + 7) & ~UINT64_C(7);
    uint64_t gnuhash_va = va; va += gnuhash_sz;

    // .dynsym
    va = (va + 7) & ~UINT64_C(7);
    uint64_t dynsym_va = va; uint64_t dynsym_sz = ndsym * sizeof(Elf64_Sym);
    va += dynsym_sz;

    // .dynstr
    uint64_t dynstr_va = va; uint64_t dynstr_sz = dynstr.buf.len;
    va += dynstr_sz;

    // .rela.dyn / .rela.plt sizes depend on reloc counts — count first.
    // RELATIVE: local absolute (R_X86_64_64) refs in PIE/.so. GLOB_DAT: dynamic
    // GOT slots. JUMP_SLOT: one per PLT entry. We tally GLOB_DAT/RELATIVE after
    // GOT addresses are known, but we can count now.
    size_t n_globdat = 0, n_got_local = 0;
    for (size_t i = 0; i < c->got.len; i++) {
        if (CM_VEC_AT(&c->got, ld_got_slot, i).is_dynamic) n_globdat++;
        else n_got_local++;   // local GOT slots become RELATIVE relocs
    }
    // RELATIVE relocs: count R_X86_64_64 / abs64 referencing a local def, plus
    // the local GOT slots (load-biased absolute addresses).
    size_t n_relative = n_got_local;
    for (size_t i = 0; i < np; i++) {
        ld_input *in = &inputs[parr[i].input];
        cm_section *sec = &in->obj->secs[parr[i].sec];
        if (sec->kind == CM_SEC_NOBITS) continue;
        for (size_t r = 0; r < sec->nreloc; r++) {
            const cm_reloc *rr = &sec->relocs[r];
            if (rr->kind != CM_REL_ABS64) continue;
            const cm_symbol *sy = &in->obj->syms[rr->sym];
            // only local/defined-here become RELATIVE; shared imports → GLOB_DAT path
            if (sy->name && sy->name[0]) {
                ld_gsym *g = cm_ld_gsym_find(c, sy->name);
                if (g && g->from_shared) continue;  // would need GLOB_DAT (rare for data)
            }
            n_relative++;
        }
    }
    size_t n_reladyn = n_relative + n_globdat;
    uint64_t reladyn_va = va; uint64_t reladyn_sz = n_reladyn * sizeof(Elf64_Rela);
    va += reladyn_sz;
    uint64_t relaplt_va = va; uint64_t relaplt_sz = nplt * sizeof(Elf64_Rela);
    va += relaplt_sz;

    // .plt: PLT0 (16 bytes) + 16 bytes/entry (x86-64).
    va = (va + 15) & ~UINT64_C(15);
    uint64_t plt_va = va;
    uint64_t plt_sz = nplt ? (16 + nplt * 16) : 0;
    va += plt_sz;

    // text/rodata payloads (RX/RO group continues, file_off==vaddr).
    int last_cls = -1;
    for (size_t i = 0; i < np; i++) {
        if (parr[i].cls != LD_CLASS_RODATA && parr[i].cls != LD_CLASS_TEXT) continue;
        uint64_t al = parr[i].align ? parr[i].align : 1;
        va = (va + al - 1) & ~(al - 1);
        parr[i].vaddr = va;
        inputs[parr[i].input].sec_vaddr[parr[i].sec] = va;
        inputs[parr[i].input].sec_placed[parr[i].sec] = true;
        va += parr[i].size;
        last_cls = (int)parr[i].cls;
    }
    (void)last_cls;
    uint64_t ro_end = va;   // end of RX/RO group

    // ---- RW group: fresh page ----
    va = (ro_end + CM_DYN_PAGE - 1) & ~(CM_DYN_PAGE - 1);
    uint64_t rw_start = va;

    // TLS template (.tdata) goes first in the RW group (file-backed). Only the
    // .tdata bytes (tls_filesz) are file-backed; .tbss is memsz-only.
    uint64_t tls_vaddr = 0;
    if (has_tls) {
        uint64_t al = c->tls_align ? c->tls_align : 1;
        va = (va + al - 1) & ~(al - 1);
        tls_vaddr = va;
        c->tls_vaddr = tls_vaddr;
        va += c->tls_filesz;   // only file-backed bytes occupy file space
    }

    // data sections
    for (size_t i = 0; i < np; i++) {
        if (parr[i].cls != LD_CLASS_DATA) continue;
        uint64_t al = parr[i].align ? parr[i].align : 1;
        va = (va + al - 1) & ~(al - 1);
        parr[i].vaddr = va;
        inputs[parr[i].input].sec_vaddr[parr[i].sec] = va;
        inputs[parr[i].input].sec_placed[parr[i].sec] = true;
        va += parr[i].size;
    }

    // .got (data GOT slots: GLOB_DAT imports + local refs)
    va = (va + 7) & ~UINT64_C(7);
    uint64_t got_va = va;
    uint64_t got_sz = c->got.len * 8;
    c->got_base = got_va;
    for (size_t i = 0; i < c->got.len; i++)
        CM_VEC_AT(&c->got, ld_got_slot, i).vaddr = got_va + (uint64_t)i * 8;
    va += got_sz;

    // .got.plt: GOT[0]=&_DYNAMIC, GOT[1]=0(link_map), GOT[2]=0(resolver), then
    // one slot per PLT entry.
    va = (va + 7) & ~UINT64_C(7);
    uint64_t gotplt_va = va;
    uint64_t gotplt_sz = nplt ? (3 + nplt) * 8 : 0;
    for (size_t k = 0; k < nplt; k++)
        parr_plt[k].gotplt_va = gotplt_va + (3 + k) * 8;
    va += gotplt_sz;

    // .dynamic
    va = (va + 7) & ~UINT64_C(7);
    uint64_t dynamic_va = va;
    c->dynamic_va = dynamic_va;
    // count entries (computed at emit; reserve generously, then size exact).
    // We'll build the entry list now (addresses known except sizes set above).

    // bss: place after .dynamic. We size .dynamic by building it.
    // Build .dynamic entries.
    typedef struct { int64_t tag; uint64_t val; } dyn_ent;
    cm_vec dynv; cm_vec_init(&dynv, sizeof(dyn_ent), arena);
    #define DPUSH(T, V) do { dyn_ent _d = { (T), (uint64_t)(V) }; cm_vec_push_value(&dynv, &_d); } while (0)
    for (size_t i = 0; i < needed_off.len; i++)
        DPUSH(DT_NEEDED, CM_VEC_AT(&needed_off, uint32_t, i));
    if (opts->shared && soname_off) DPUSH(DT_SONAME, soname_off);
    DPUSH(DT_GNU_HASH, gnuhash_va);
    DPUSH(DT_STRTAB, dynstr_va);
    DPUSH(DT_SYMTAB, dynsym_va);
    DPUSH(DT_STRSZ, dynstr_sz);
    DPUSH(DT_SYMENT, sizeof(Elf64_Sym));
    if (n_reladyn) {
        DPUSH(DT_RELA, reladyn_va);
        DPUSH(DT_RELASZ, reladyn_sz);
        DPUSH(DT_RELAENT, sizeof(Elf64_Rela));
        if (n_relative) DPUSH(DT_RELACOUNT, n_relative);
    }
    if (nplt) {
        DPUSH(DT_JMPREL, relaplt_va);
        DPUSH(DT_PLTRELSZ, relaplt_sz);
        DPUSH(DT_PLTREL, DT_RELA);
        DPUSH(DT_PLTGOT, gotplt_va);
    }
    if (is_exe) DPUSH(DT_DEBUG, 0);
    {
        uint64_t flags1 = 0, flags = 0;
        if (opts->pie) flags1 |= DF_1_PIE;
        if (opts->bind_now) { flags |= DF_BIND_NOW; flags1 |= DF_1_NOW; }
        if (flags) DPUSH(DT_FLAGS, flags);
        if (flags1) DPUSH(DT_FLAGS_1, flags1);
    }
    DPUSH(DT_NULL, 0);
    uint64_t dynamic_sz = dynv.len * sizeof(Elf64_Dyn);
    va += dynamic_sz;

    // bss + commons (NOBITS tail of RW)
    uint64_t bss_hi = va;
    for (size_t i = 0; i < np; i++) {
        if (parr[i].cls != LD_CLASS_BSS) continue;
        uint64_t al = parr[i].align ? parr[i].align : 1;
        va = (va + al - 1) & ~(al - 1);
        parr[i].vaddr = va;
        inputs[parr[i].input].sec_vaddr[parr[i].sec] = va;
        inputs[parr[i].input].sec_placed[parr[i].sec] = true;
        va += parr[i].size;
    }
    // commons
    CM_VEC_FOREACH(&c->gsyms, ld_gsym, g) {
        if (!g->is_common) continue;
        uint64_t al = g->common_align ? g->common_align : 1;
        va = (va + al - 1) & ~(al - 1);
        g->common_addr = va; g->defined = true;
        va += g->common_size;
    }
    bss_hi = va;
    uint64_t rw_file_end = dynamic_va + dynamic_sz;  // last file-backed RW byte
    uint64_t rw_mem_end = bss_hi;

    // ---- fill GOT slot values (S) now addresses are known -----------------
    for (size_t i = 0; i < c->got.len; i++) {
        ld_got_slot *s = &CM_VEC_AT(&c->got, ld_got_slot, i);
        if (s->is_dynamic) { s->value = 0; continue; }  // GLOB_DAT fills at load
        uint64_t S = 0;
        const cm_symbol *bs = &inputs[s->input].obj->syms[s->sym];
        if (!cm_ld_resolve_symbol_value(c, inputs, s->input, bs, &S)) {
            if (bs->bind != CM_BIND_WEAK) {
                cm_ld_err("undefined symbol '%s'", (bs->name && bs->name[0]) ? bs->name : "<anon>");
                return CM_ERR_VERIFY;
            }
            S = 0;
        }
        s->value = S;
    }

    // ---- assign PLT dynsym indices ----------------------------------------
    for (size_t k = 0; k < nplt; k++)
        DSYM_INDEX(parr_plt[k].name, parr_plt[k].dynsym);

    // ---- fill export st_value (now that layout assigned every vaddr) -------
    for (size_t i = symoffset; i < ndsym; i++) {
        ld_gsym *g = cm_ld_gsym_find(c, dsym[i].name);
        if (!g || !g->defined || g->from_shared) continue;
        uint64_t S = 0;
        const cm_symbol *gs = &inputs[g->input].obj->syms[g->sym];
        if (cm_ld_resolve_symbol_value(c, inputs, g->input, gs, &S))
            dsym[i].value = S;
    }

    // ---- entry address ----------------------------------------------------
    // Dynamic exes require a defined entry. Shared objects normally have none,
    // but a .so that is itself a program interpreter (cmld.so) carries one: if
    // the entry symbol is defined, honor it; otherwise leave e_entry = 0.
    uint64_t entry_addr = 0;
    {
        ld_gsym *eg = cm_ld_gsym_find(c, entry);
        if (eg && eg->defined) {
            ld_input *gi = &inputs[eg->input];
            const cm_symbol *es = &gi->obj->syms[eg->sym];
            entry_addr = gi->sec_vaddr[es->section] + es->value;
        } else if (is_exe) {
            cm_ld_err("entry symbol '%s' not defined", entry);
            return CM_ERR_VERIFY;
        }
    }

    // ---- build dynamic relocations ----------------------------------------
    cm_vec rels; cm_vec_init(&rels, sizeof(dynrel), arena);
    // RELATIVE: emitted by patching the section to addend = target vaddr; the
    // loader adds load base. We must zero the in-place field (loader writes
    // base+addend). For PIE/.so an ABS64 reloc to a local def becomes RELATIVE.
    for (size_t i = 0; i < np; i++) {
        ld_input *in = &inputs[parr[i].input];
        cm_section *sec = &in->obj->secs[parr[i].sec];
        if (sec->kind == CM_SEC_NOBITS) continue;
        for (size_t r = 0; r < sec->nreloc; r++) {
            const cm_reloc *rr = &sec->relocs[r];
            if (rr->kind != CM_REL_ABS64) continue;
            const cm_symbol *sy = &in->obj->syms[rr->sym];
            if (sy->name && sy->name[0]) {
                ld_gsym *g = cm_ld_gsym_find(c, sy->name);
                if (g && g->from_shared) continue;
            }
            uint64_t S = 0;
            if (!cm_ld_resolve_symbol_value(c, inputs, parr[i].input, sy, &S))
                continue;
            dynrel d = { .offset = parr[i].vaddr + rr->offset,
                         .type = (c->arch == CM_ARCH_AARCH64) ? R_AARCH64_RELATIVE : R_X86_64_RELATIVE,
                         .symidx = 0,
                         .addend = (int64_t)(S + (uint64_t)rr->addend) };
            cm_vec_push_value(&rels, &d);
        }
    }
    // GOT slots: dynamic imports → GLOB_DAT; local defs in an ET_DYN image →
    // RELATIVE (the slot holds an absolute vaddr that must be load-biased).
    for (size_t i = 0; i < c->got.len; i++) {
        ld_got_slot *s = &CM_VEC_AT(&c->got, ld_got_slot, i);
        if (s->is_dynamic) {
            const cm_symbol *bs = &inputs[s->input].obj->syms[s->sym];
            uint32_t si = 0; DSYM_INDEX(bs->name, si);
            dynrel d = { .offset = s->vaddr,
                         .type = (c->arch == CM_ARCH_AARCH64) ? R_AARCH64_GLOB_DAT : R_X86_64_GLOB_DAT,
                         .symidx = si, .addend = 0 };
            cm_vec_push_value(&rels, &d);
        } else {
            // Local GOT slot: bake the value via a RELATIVE reloc so the loader
            // applies the load bias. The slot's in-image value is left 0.
            dynrel d = { .offset = s->vaddr,
                         .type = (c->arch == CM_ARCH_AARCH64) ? R_AARCH64_RELATIVE : R_X86_64_RELATIVE,
                         .symidx = 0, .addend = (int64_t)s->value };
            cm_vec_push_value(&rels, &d);
            s->value = 0;   // loader fills base + addend
        }
    }
    // sort: RELATIVE (by offset) first, then GLOB_DAT (by symidx, offset).
    dynrel *rarr = (dynrel *)rels.data;
    size_t nrel = rels.len;
    for (size_t i = 0; i + 1 < nrel; i++)
        for (size_t j = 0; j + 1 < nrel - i; j++) {
            dynrel *a = &rarr[j], *b = &rarr[j+1];
            bool ar = (a->symidx == 0), br = (b->symidx == 0);
            int swap = 0;
            if (ar != br) swap = (!ar && br);   // RELATIVE first
            else if (ar) swap = a->offset > b->offset;
            else swap = (a->symidx != b->symidx) ? a->symidx > b->symidx : a->offset > b->offset;
            if (swap) { dynrel t = *a; *a = *b; *b = t; }
        }

    // ---- apply static relocations into section buffers ---------------------
    // For RELATIVE relocs the in-place field is zeroed (loader writes base+addend
    // — we leave addend in the rela). For everything else, reuse the static
    // apply by patching directly. We make writable copies first.
    for (size_t i = 0; i < np; i++) {
        ld_input *in = &inputs[parr[i].input];
        cm_section *sec = &in->obj->secs[parr[i].sec];
        if (sec->kind == CM_SEC_NOBITS || sec->size == 0) continue;
        uint8_t *buf = cm_arena_alloc(arena, sec->size, 16);
        memcpy(buf, sec->data, sec->size);
        for (size_t r = 0; r < sec->nreloc; r++) {
            const cm_reloc *rr = &sec->relocs[r];
            const cm_symbol *sy = &in->obj->syms[rr->sym];
            // RELATIVE/GLOB_DAT-bound ABS64 → leave field for the loader.
            if (rr->kind == CM_REL_ABS64) {
                bool shared_imp = false;
                if (sy->name && sy->name[0]) {
                    ld_gsym *g = cm_ld_gsym_find(c, sy->name);
                    shared_imp = g && g->from_shared;
                }
                if (!shared_imp) {
                    // RELATIVE: write addend in place is conventional but the
                    // loader uses the rela addend; zero the field.
                    if (rr->offset + 8 <= sec->size)
                        cm_ld_put_bytes_le(buf + rr->offset, 0, 8);
                    continue;
                }
            }
            // PLT-bound calls: redirect to the PLT stub.
            bool is_call = (rr->kind == CM_REL_PLT32 ||
                            rr->kind == CM_REL_AARCH64_CALL26 ||
                            rr->kind == CM_REL_AARCH64_JUMP26);
            if (is_call && sy->name && sy->name[0]) {
                ld_gsym *g = cm_ld_gsym_find(c, sy->name);
                if (g && g->from_shared) {
                    // find PLT slot
                    uint64_t stub = 0;
                    for (size_t k = 0; k < nplt; k++)
                        if (strcmp(parr_plt[k].name, sy->name) == 0) {
                            stub = plt_va + 16 + k * 16; break;
                        }
                    if (c->arch == CM_ARCH_X86_64 && rr->offset + 4 <= sec->size) {
                        uint64_t P = parr[i].vaddr + rr->offset;
                        int64_t disp = (int64_t)(stub + (uint64_t)rr->addend - P);
                        cm_ld_put_bytes_le(buf + rr->offset, (uint64_t)disp, 4);
                    }
                    continue;
                }
            }
            // Linker-defined symbol _DYNAMIC: resolve to the .dynamic vaddr.
            // (Referenced by the loader bootstrap stub via PC32 / GOTPCREL.)
            if (sy->name && strcmp(sy->name, "_DYNAMIC") == 0) {
                uint64_t P = parr[i].vaddr + rr->offset;
                uint64_t S = dynamic_va;
                if ((rr->kind == CM_REL_PC32 || rr->kind == CM_REL_PLT32) &&
                    rr->offset + 4 <= sec->size) {
                    int64_t disp = (int64_t)(S + (uint64_t)rr->addend - P);
                    cm_ld_put_bytes_le(buf + rr->offset, (uint64_t)disp, 4);
                    continue;
                }
                if (rr->kind == CM_REL_ABS64 && rr->offset + 8 <= sec->size) {
                    cm_ld_put_bytes_le(buf + rr->offset, S + (uint64_t)rr->addend, 8);
                    continue;
                }
            }
            // Otherwise: standard static application.
            if (cm_ld_apply_reloc_dyn(c, inputs, parr[i].input, parr[i].sec, buf, rr) != CM_OK)
                return CM_ERR_VERIFY;
        }
        sec->data = buf;
    }

    // ===================================================================
    // EMIT
    // ===================================================================
    cm_vec out; cm_vec_init(&out, sizeof(uint8_t), arena);
    uint16_t em = 0; (void)cm_elf_machine_for_arch(c->arch, &em);

    // program headers we will emit (compute first for e_phnum).
    typedef struct { uint32_t type, flags; uint64_t off, va, filesz, memsz, align; } phent;
    phent ph[CM_DYN_MAXPHDR]; size_t nph = 0;
    uint64_t phoff = sizeof(Elf64_Ehdr);
    // PT_PHDR
    ph[nph++] = (phent){ PT_PHDR, PF_R, phoff, base + phoff, 0, 0, 8 };
    // PT_INTERP (exe)
    if (is_exe)
        ph[nph++] = (phent){ PT_INTERP, PF_R, interp_va, interp_va, interp_sz, interp_sz, 1 };
    // PT_LOAD RX/RO (covers headers .. ro_end), perms R+X
    ph[nph++] = (phent){ PT_LOAD, PF_R | PF_X, 0, base, ro_end, ro_end, CM_DYN_PAGE };
    // PT_LOAD RW (rw_start .. rw_mem_end)
    ph[nph++] = (phent){ PT_LOAD, PF_R | PF_W, rw_start, rw_start,
                         rw_file_end - rw_start, rw_mem_end - rw_start, CM_DYN_PAGE };
    // PT_DYNAMIC
    ph[nph++] = (phent){ PT_DYNAMIC, PF_R | PF_W, dynamic_va, dynamic_va,
                         dynamic_sz, dynamic_sz, 8 };
    // PT_TLS (the .tdata/.tbss template). p_filesz = tdata bytes, p_memsz =
    // tdata+tbss. p_align = TLS alignment.
    if (has_tls)
        ph[nph++] = (phent){ PT_TLS, PF_R, tls_vaddr, tls_vaddr,
                             c->tls_filesz, c->tls_size,
                             c->tls_align ? c->tls_align : 1 };
    // backpatch PT_PHDR filesz/memsz
    ph[0].filesz = ph[0].memsz = nph * sizeof(Elf64_Phdr);

    // ---- ehdr ----
    static const uint8_t ident[16] =
        {0x7f,'E','L','F',ELFCLASS64,ELFDATA2LSB,EV_CURRENT,0,0,0,0,0,0,0,0,0};
    for (int i = 0; i < 16; i++) CM_VEC_PUSH(&out, uint8_t, ident[i]);
    put_u16(&out, ET_DYN);
    put_u16(&out, em);
    put_u32(&out, EV_CURRENT);
    put_u64(&out, entry_addr);
    put_u64(&out, phoff);
    put_u64(&out, 0);                 // e_shoff (filled later)
    put_u32(&out, 0);
    put_u16(&out, (uint16_t)sizeof(Elf64_Ehdr));
    put_u16(&out, (uint16_t)sizeof(Elf64_Phdr));
    put_u16(&out, (uint16_t)nph);
    put_u16(&out, (uint16_t)sizeof(Elf64_Shdr));
    put_u16(&out, 0);                 // e_shnum (filled later)
    put_u16(&out, 0);                 // e_shstrndx (filled later)

    // ---- phdrs ----
    for (size_t i = 0; i < nph; i++) {
        put_u32(&out, ph[i].type);
        put_u32(&out, ph[i].flags);
        put_u64(&out, ph[i].off);
        put_u64(&out, ph[i].va);
        put_u64(&out, ph[i].va);     // p_paddr
        put_u64(&out, ph[i].filesz);
        put_u64(&out, ph[i].memsz);
        put_u64(&out, ph[i].align);
    }

    // ---- .interp ----
    if (is_exe) { pad_to(&out, interp_va); for (size_t i = 0; i < interp_sz; i++) CM_VEC_PUSH(&out, uint8_t, (uint8_t)interp[i]); }

    // ---- .gnu.hash ----
    pad_to(&out, gnuhash_va);
    {
        // header
        put_u32(&out, g_nbuckets);       // nbuckets
        put_u32(&out, symoffset);        // symoffset (first hashed sym index)
        put_u32(&out, (uint32_t)bloom_size);  // maskwords (bloom size in words)
        put_u32(&out, 0);                // bloom_shift
        // bloom filter (one 64-bit word). Set bits for every export hash.
        uint64_t bloom = 0;
        for (size_t i = 0; i < nexp; i++) {
            uint32_t h = dsym[symoffset + i].hash;
            bloom |= UINT64_C(1) << (h % 64);
            bloom |= UINT64_C(1) << ((h >> 6) % 64);  // (bloom_shift=0)
        }
        if (nexp == 0) bloom = 0;
        put_u64(&out, bloom);
        // buckets: first symbol index of each bucket (exports are pre-sorted by
        // bucket). 0 = empty.
        uint32_t *bucket = CM_ARENA_NEW_N(arena, uint32_t, g_nbuckets);
        for (uint32_t i = 0; i < g_nbuckets; i++) bucket[i] = 0;
        for (size_t i = 0; i < nexp; i++) {
            uint32_t b = dsym[symoffset + i].hash % g_nbuckets;
            if (bucket[b] == 0) bucket[b] = (uint32_t)(symoffset + i);
        }
        for (uint32_t i = 0; i < g_nbuckets; i++) put_u32(&out, bucket[i]);
        // chain: hash | (last-in-bucket ? 1 : 0)
        for (size_t i = 0; i < nexp; i++) {
            uint32_t h = dsym[symoffset + i].hash & ~UINT32_C(1);
            bool last = (i + 1 == nexp) ||
                ((dsym[symoffset + i].hash % g_nbuckets) != (dsym[symoffset + i + 1].hash % g_nbuckets));
            if (last) h |= 1;
            put_u32(&out, h);
        }
    }

    // ---- .dynsym ----
    pad_to(&out, dynsym_va);
    for (size_t i = 0; i < ndsym; i++) {
        put_u32(&out, i == 0 ? 0 : dsym[i].name_off);  // st_name
        CM_VEC_PUSH(&out, uint8_t, i == 0 ? 0 : dsym[i].info);  // st_info
        CM_VEC_PUSH(&out, uint8_t, 0);                          // st_other
        put_u16(&out, i == 0 ? 0 : (dsym[i].is_import ? SHN_UNDEF : 1));  // st_shndx
        put_u64(&out, i == 0 ? 0 : dsym[i].value);             // st_value
        put_u64(&out, i == 0 ? 0 : dsym[i].size);              // st_size
    }

    // ---- .dynstr ----
    pad_to(&out, dynstr_va);
    for (size_t i = 0; i < dynstr.buf.len; i++)
        CM_VEC_PUSH(&out, uint8_t, CM_VEC_AT(&dynstr.buf, uint8_t, i));

    // ---- .rela.dyn ----
    pad_to(&out, reladyn_va);
    for (size_t i = 0; i < nrel; i++) {
        put_u64(&out, rarr[i].offset);
        put_u64(&out, ((uint64_t)rarr[i].symidx << 32) | rarr[i].type);
        put_u64(&out, (uint64_t)rarr[i].addend);
    }

    // ---- .rela.plt ----
    pad_to(&out, relaplt_va);
    for (size_t k = 0; k < nplt; k++) {
        uint32_t type = (c->arch == CM_ARCH_AARCH64) ? R_AARCH64_JUMP_SLOT : R_X86_64_JUMP_SLOT;
        put_u64(&out, parr_plt[k].gotplt_va);
        put_u64(&out, ((uint64_t)parr_plt[k].dynsym << 32) | type);
        put_u64(&out, 0);
    }

    // ---- .plt (x86-64 PIE PLT) ----
    pad_to(&out, plt_va);
    if (nplt && c->arch == CM_ARCH_X86_64) {
        // PLT0: push GOT[1]; jmp *GOT[2]  (RIP-relative)
        // ff 35 <disp32>           pushq  GOT+8(%rip)
        // ff 25 <disp32>           jmpq  *GOT+16(%rip)
        // 0f 1f 40 00              nop
        uint64_t p = plt_va;
        uint64_t got1 = gotplt_va + 8, got2 = gotplt_va + 16;
        CM_VEC_PUSH(&out, uint8_t, 0xff); CM_VEC_PUSH(&out, uint8_t, 0x35);
        put_u32(&out, (uint32_t)(got1 - (p + 6)));
        CM_VEC_PUSH(&out, uint8_t, 0xff); CM_VEC_PUSH(&out, uint8_t, 0x25);
        put_u32(&out, (uint32_t)(got2 - (p + 12)));
        put_u32(&out, 0x00401f0f);   // 0f 1f 40 00 (nop)
        for (size_t k = 0; k < nplt; k++) {
            uint64_t entry_off = plt_va + 16 + k * 16;
            uint64_t slot = parr_plt[k].gotplt_va;
            // ff 25 <disp32>   jmpq *slot(%rip)
            CM_VEC_PUSH(&out, uint8_t, 0xff); CM_VEC_PUSH(&out, uint8_t, 0x25);
            put_u32(&out, (uint32_t)(slot - (entry_off + 6)));
            // 68 <index>       push k
            CM_VEC_PUSH(&out, uint8_t, 0x68);
            put_u32(&out, (uint32_t)k);
            // e9 <disp32>      jmp PLT0
            CM_VEC_PUSH(&out, uint8_t, 0xe9);
            put_u32(&out, (uint32_t)(plt_va - (entry_off + 16)));
        }
    }

    // ---- text + rodata payloads ----
    for (size_t i = 0; i < np; i++) {
        if (parr[i].cls != LD_CLASS_TEXT && parr[i].cls != LD_CLASS_RODATA) continue;
        cm_section *sec = &inputs[parr[i].input].obj->secs[parr[i].sec];
        if (sec->kind == CM_SEC_NOBITS || sec->size == 0) continue;
        pad_to(&out, parr[i].vaddr);
        for (uint64_t b = 0; b < sec->size; b++) CM_VEC_PUSH(&out, uint8_t, sec->data[b]);
    }

    // ---- RW group: TLS template, data, .got, .got.plt, .dynamic ----
    if (has_tls) {
        // Emit .tdata bytes at tls_vaddr + block-offset (file-backed template).
        for (size_t ii = 0; ii < ninput; ii++) {
            if (inputs[ii].is_shared) continue;
            cm_obj *o = inputs[ii].obj;
            for (size_t s = 0; s < o->nsec; s++) {
                cm_section *sec = &o->secs[s];
                if (!(sec->flags & CM_SEC_F_TLS)) continue;
                if (sec->kind == CM_SEC_NOBITS || sec->size == 0) continue;
                pad_to(&out, tls_vaddr + inputs[ii].sec_vaddr[s]);
                for (uint64_t b = 0; b < sec->size; b++)
                    CM_VEC_PUSH(&out, uint8_t, sec->data[b]);
            }
        }
    }
    for (size_t i = 0; i < np; i++) {
        if (parr[i].cls != LD_CLASS_DATA) continue;
        cm_section *sec = &inputs[parr[i].input].obj->secs[parr[i].sec];
        if (sec->kind == CM_SEC_NOBITS || sec->size == 0) continue;
        pad_to(&out, parr[i].vaddr);
        for (uint64_t b = 0; b < sec->size; b++) CM_VEC_PUSH(&out, uint8_t, sec->data[b]);
    }
    // .got
    pad_to(&out, got_va);
    for (size_t i = 0; i < c->got.len; i++)
        put_u64(&out, CM_VEC_AT(&c->got, ld_got_slot, i).value);
    // .got.plt
    if (nplt) {
        pad_to(&out, gotplt_va);
        put_u64(&out, dynamic_va);   // GOT[0] = &_DYNAMIC
        put_u64(&out, 0);            // GOT[1] = link_map (loader)
        put_u64(&out, 0);            // GOT[2] = resolver (loader)
        for (size_t k = 0; k < nplt; k++)
            put_u64(&out, plt_va + 16 + k * 16 + 6);  // eager: point at push insn
    }
    // .dynamic
    pad_to(&out, dynamic_va);
    for (size_t i = 0; i < dynv.len; i++) {
        dyn_ent *d = &CM_VEC_AT(&dynv, dyn_ent, i);
        put_u64(&out, (uint64_t)d->tag);
        put_u64(&out, d->val);
    }

    // ---- section header table (descriptive) ----
    {
        strtab shstr; strtab_init(&shstr, arena);
        typedef struct { const char *nm; uint32_t type; uint64_t flags, addr, off, size, link, info, align, entsize; } she;
        she sh[24]; size_t nsh = 0;
        uint32_t dynsym_shidx = 0;
        if (is_exe) sh[nsh++] = (she){".interp", SHT_PROGBITS, SHF_ALLOC, interp_va, interp_va, interp_sz, 0,0,1,0};
        uint32_t dynstr_shidx_placeholder = (uint32_t)(nsh + 2);  // approximate; set link below
        sh[nsh++] = (she){".gnu.hash", SHT_GNU_HASH, SHF_ALLOC, gnuhash_va, gnuhash_va, gnuhash_sz, dynsym_shidx, 0, 8, 0};
        size_t gnuhash_i = nsh - 1;
        sh[nsh++] = (she){".dynsym", SHT_DYNSYM, SHF_ALLOC, dynsym_va, dynsym_va, dynsym_sz, 0, symoffset, 8, sizeof(Elf64_Sym)};
        size_t dynsym_i = nsh - 1; (void)dynsym_shidx; (void)dynstr_shidx_placeholder;
        sh[nsh++] = (she){".dynstr", SHT_STRTAB, SHF_ALLOC, dynstr_va, dynstr_va, dynstr_sz, 0,0,1,0};
        size_t dynstr_i = nsh - 1;
        if (n_reladyn) sh[nsh++] = (she){".rela.dyn", SHT_RELA, SHF_ALLOC, reladyn_va, reladyn_va, reladyn_sz, 0,0,8,sizeof(Elf64_Rela)};
        size_t reladyn_i = n_reladyn ? nsh - 1 : 0;
        if (nplt) sh[nsh++] = (she){".rela.plt", SHT_RELA, SHF_ALLOC|SHF_INFO_LINK, relaplt_va, relaplt_va, relaplt_sz, 0,0,8,sizeof(Elf64_Rela)};
        size_t relaplt_i = nplt ? nsh - 1 : 0;
        if (nplt) sh[nsh++] = (she){".plt", SHT_PROGBITS, SHF_ALLOC|SHF_EXECINSTR, plt_va, plt_va, plt_sz, 0,0,16,16};
        // text/rodata as one .text spanning region (descriptive)
        // data
        if (got_sz) sh[nsh++] = (she){".got", SHT_PROGBITS, SHF_ALLOC|SHF_WRITE, got_va, got_va, got_sz, 0,0,8,8};
        if (gotplt_sz) sh[nsh++] = (she){".got.plt", SHT_PROGBITS, SHF_ALLOC|SHF_WRITE, gotplt_va, gotplt_va, gotplt_sz, 0,0,8,8};
        sh[nsh++] = (she){".dynamic", SHT_DYNAMIC, SHF_ALLOC|SHF_WRITE, dynamic_va, dynamic_va, dynamic_sz, 0,0,8,sizeof(Elf64_Dyn)};
        size_t dynamic_i = nsh - 1;
        // link fixups
        sh[gnuhash_i].link = (uint32_t)(dynsym_i + 1);
        sh[dynsym_i].link  = (uint32_t)(dynstr_i + 1);
        if (n_reladyn) sh[reladyn_i].link = (uint32_t)(dynsym_i + 1);
        if (nplt) { sh[relaplt_i].link = (uint32_t)(dynsym_i + 1); }
        sh[dynamic_i].link = (uint32_t)(dynstr_i + 1);

        uint32_t *noff = CM_ARENA_NEW_N(arena, uint32_t, nsh);
        for (size_t i = 0; i < nsh; i++) noff[i] = strtab_add(&shstr, sh[i].nm);
        uint32_t shstr_name = strtab_add(&shstr, ".shstrtab");

        uint64_t shstrtab_off = out.len;
        for (size_t i = 0; i < shstr.buf.len; i++)
            CM_VEC_PUSH(&out, uint8_t, CM_VEC_AT(&shstr.buf, uint8_t, i));
        while (out.len % 8) CM_VEC_PUSH(&out, uint8_t, 0);
        uint64_t shoff = out.len;

        // [0] null
        for (int i = 0; i < (int)sizeof(Elf64_Shdr); i++) CM_VEC_PUSH(&out, uint8_t, 0);
        for (size_t i = 0; i < nsh; i++) {
            put_u32(&out, noff[i]);
            put_u32(&out, sh[i].type);
            put_u64(&out, sh[i].flags);
            put_u64(&out, sh[i].addr);
            put_u64(&out, sh[i].off);
            put_u64(&out, sh[i].size);
            put_u32(&out, (uint32_t)sh[i].link);
            put_u32(&out, (uint32_t)sh[i].info);
            put_u64(&out, sh[i].align);
            put_u64(&out, sh[i].entsize);
        }
        // .shstrtab section
        put_u32(&out, shstr_name);
        put_u32(&out, SHT_STRTAB);
        put_u64(&out, 0); put_u64(&out, 0);
        put_u64(&out, shstrtab_off);
        put_u64(&out, (uint64_t)shstr.buf.len);
        put_u32(&out, 0); put_u32(&out, 0);
        put_u64(&out, 1); put_u64(&out, 0);

        uint16_t shnum = (uint16_t)(nsh + 2);
        uint16_t shstrndx = (uint16_t)(nsh + 1);
        uint8_t *od = (uint8_t *)out.data;
        for (int i = 0; i < 8; i++) od[40 + i] = (uint8_t)(shoff >> (8 * i));
        od[60] = (uint8_t)shnum; od[61] = (uint8_t)(shnum >> 8);
        od[62] = (uint8_t)shstrndx; od[63] = (uint8_t)(shstrndx >> 8);
    }

    cm_status st = cm_write_file_atomic_mode(opts->output_path,
                                             (const uint8_t *)out.data, out.len, 0755);
    if (st != CM_OK) cm_ld_err("cannot write '%s'", opts->output_path);
    return st;
}
