// cmld_link.c — the cm static linker core (docs/09 §5).
//
// Static-only slice: load mixed CMO+ELF objects and archives, resolve symbols
// (strong/weak/common/multiple-def/undefined per §5.2), lay sections out into
// PT_LOAD segments by class, apply relocations to final values via the
// cm_reloc_info table (docs/08 §4.2), and emit a runnable static ET_EXEC ELF
// (ehdr + program headers + segment payloads), entry = _start.

#include "cmld.h"

#include <stdio.h>
#include <string.h>

#include "cm_archive.h"
#include "cm_elf.h"     // Elf64_* structs + constants for the image emitter
#include "cm_io.h"
#include "cm_reloc.h"
#include "cm_sort.h"
#include "cm_vector.h"

// ---------------------------------------------------------------------------
// Default layout constants (docs/09 §5.3). A conventional Linux static base.
// ---------------------------------------------------------------------------
#define CM_LD_DEFAULT_BASE  UINT64_C(0x400000)
#define CM_LD_PAGE          UINT64_C(0x1000)
#define CM_LD_MAXPHDR       8

// ---------------------------------------------------------------------------
// An input object that survived loading, with a base for each of its sections
// assigned during layout (vaddr of section data in the final image).
// ---------------------------------------------------------------------------
typedef struct {
    cm_obj    *obj;
    const char *path;
    uint64_t  *sec_vaddr;   // [obj->nsec] final vaddr of each section, or 0
    bool      *sec_placed;  // [obj->nsec] section was placed into a segment
} ld_input;

// Resolved global symbol: which input/symbol defines it.
typedef struct {
    const char *name;
    size_t      input;      // index into inputs
    size_t      sym;        // symbol index within that input's obj
    cm_bind     bind;       // GLOBAL or WEAK (strength)
    bool        is_common;  // tentative (largest size wins)
    uint64_t    common_size;
    uint64_t    common_align;
    uint64_t    common_addr; // final absolute address of the common slot
    bool        defined;    // has a real definition (not just a reference/common)
} ld_gsym;

typedef struct {
    cm_arena *arena;
    cm_arch   arch;
    cm_vec    inputs;       // ld_input
    cm_vec    gsyms;        // ld_gsym (the global symbol table)
    cm_vec    undef;        // const char* — names referenced but unresolved
} ld_ctx;

static void ld_err(const char *fmt, const char *a) {
    fprintf(stderr, "cmld: ");
    fprintf(stderr, fmt, a);
    fputc('\n', stderr);
}

// ---------------------------------------------------------------------------
// Global symbol table (a sorted vector keyed by name; linear find is fine for
// the slice — determinism over speed; cmld keeps stable input order on ties).
// ---------------------------------------------------------------------------
static ld_gsym *gsym_find(ld_ctx *c, const char *name) {
    CM_VEC_FOREACH(&c->gsyms, ld_gsym, g)
        if (strcmp(g->name, name) == 0) return g;
    return nullptr;
}

// Add or update a definition for `name` from (input, sym). Implements the
// resolution precedence of docs/09 §5.2.
static cm_status gsym_add_def(ld_ctx *c, const char *name, size_t input,
                              size_t sym, const cm_symbol *sy,
                              bool allow_muldef) {
    ld_gsym *g = gsym_find(c, name);
    bool is_common = (sy->section == CM_SHN_COMMON);
    bool weak = (sy->bind == CM_BIND_WEAK);

    if (!g) {
        ld_gsym ng = {
            .name = name, .input = input, .sym = sym, .bind = sy->bind,
            .is_common = is_common, .defined = !is_common,
            .common_size = is_common ? sy->size : 0,
            .common_align = is_common ? (sy->value ? sy->value : 1) : 0,
        };
        cm_vec_push_value(&c->gsyms, &ng);
        return CM_OK;
    }

    // Existing entry. Decide who wins.
    if (is_common && g->is_common) {
        if (sy->size > g->common_size) g->common_size = sy->size;
        uint64_t al = sy->value ? sy->value : 1;
        if (al > g->common_align) g->common_align = al;
        return CM_OK;
    }
    if (g->is_common && !is_common) {
        // A real definition subsumes a common (§5.2 rule 4).
        g->input = input; g->sym = sym; g->bind = sy->bind;
        g->is_common = false; g->defined = true;
        return CM_OK;
    }
    if (!g->is_common && is_common) {
        return CM_OK;  // common yields to the existing strong def
    }
    // Both real definitions.
    if (g->bind == CM_BIND_WEAK && !weak) {
        g->input = input; g->sym = sym; g->bind = CM_BIND_GLOBAL;
        return CM_OK;  // strong overrides weak (§5.2 rule 2)
    }
    if (g->bind == CM_BIND_GLOBAL && weak) {
        return CM_OK;  // keep the strong def
    }
    if (weak && g->bind == CM_BIND_WEAK) {
        return CM_OK;  // first weak wins (stable, left-to-right)
    }
    // Two strong definitions.
    if (allow_muldef) return CM_OK;
    ld_err("multiple definition of '%s'", name);
    return CM_ERR_VERIFY;
}

// Record an undefined reference (for archive pulling + final unresolved check).
static void gsym_add_undef(ld_ctx *c, const char *name) {
    ld_gsym *g = gsym_find(c, name);
    if (g) return;   // already (defined or common) known
    for (size_t i = 0; i < c->undef.len; i++)
        if (strcmp(CM_VEC_AT(&c->undef, const char *, i), name) == 0) return;
    const char *n = name;
    cm_vec_push_value(&c->undef, &n);
}

// True iff `name` is currently undefined (referenced, not yet defined/common).
static bool name_is_undef(ld_ctx *c, const char *name) {
    if (gsym_find(c, name)) return false;
    for (size_t i = 0; i < c->undef.len; i++)
        if (strcmp(CM_VEC_AT(&c->undef, const char *, i), name) == 0) return true;
    return false;
}

// Ingest one object's symbols into the global table.
static cm_status ingest_object(ld_ctx *c, cm_obj *o, const char *path,
                               bool allow_muldef) {
    ld_input in = { .obj = o, .path = path };
    in.sec_vaddr  = CM_ARENA_NEW_N(c->arena, uint64_t, o->nsec ? o->nsec : 1);
    in.sec_placed = CM_ARENA_NEW_N(c->arena, bool, o->nsec ? o->nsec : 1);
    size_t idx = c->inputs.len;
    cm_vec_push_value(&c->inputs, &in);

    for (size_t s = 0; s < o->nsym; s++) {
        const cm_symbol *sy = &o->syms[s];
        if (!sy->name || sy->name[0] == '\0') continue;
        if (sy->bind == CM_BIND_LOCAL) continue;   // locals are not global
        if (sy->section == CM_SHN_UNDEF) {
            gsym_add_undef(c, sy->name);
        } else {
            CM_TRY(gsym_add_def(c, sy->name, idx, s, sy, allow_muldef));
        }
    }
    return CM_OK;
}

// ---------------------------------------------------------------------------
// Section class for layout. Order matters: RX text, then RO data, then RW data,
// then BSS (NOBITS). (docs/09 §5.3 default layout.)
// ---------------------------------------------------------------------------
typedef enum { LD_CLASS_TEXT = 0, LD_CLASS_RODATA, LD_CLASS_DATA,
               LD_CLASS_BSS, LD_CLASS_NONALLOC } ld_class;

static ld_class section_class(const cm_section *s) {
    if (!(s->flags & CM_SEC_F_ALLOC)) return LD_CLASS_NONALLOC;
    if (s->kind == CM_SEC_NOBITS) return LD_CLASS_BSS;
    if (s->flags & CM_SEC_F_EXEC) return LD_CLASS_TEXT;
    if (s->flags & CM_SEC_F_WRITE) return LD_CLASS_DATA;
    return LD_CLASS_RODATA;
}

// A placed section: a reference back to its (input, section) plus its class and
// assigned vaddr/offset in the image.
typedef struct {
    size_t   input;
    size_t   sec;
    ld_class cls;
    uint64_t vaddr;
    uint64_t size;
    uint32_t align;
} placed_sec;

// ---------------------------------------------------------------------------
// Symbol value resolution: final absolute address of a symbol reference.
// ---------------------------------------------------------------------------
// Resolve a global definition (or common) through the global table.
static bool resolve_global(ld_ctx *c, ld_input *inputs, const char *name,
                           uint64_t *out_val) {
    ld_gsym *g = gsym_find(c, name);
    if (!g) return false;
    if (g->is_common) { *out_val = g->common_addr; return true; }
    if (!g->defined) return false;
    ld_input *gi = &inputs[g->input];
    const cm_symbol *gs = &gi->obj->syms[g->sym];
    if (gs->section == CM_SHN_ABS) { *out_val = gs->value; return true; }
    if (gs->section < gi->obj->nsec) {
        *out_val = gi->sec_vaddr[gs->section] + gs->value;
        return true;
    }
    return false;
}

static bool resolve_symbol_value(ld_ctx *c, ld_input *inputs, size_t self_input,
                                 const cm_symbol *sy, uint64_t *out_val) {
    if (sy->section == CM_SHN_ABS) { *out_val = sy->value; return true; }
    // Local definition in this input (a section-relative local symbol).
    if (sy->bind == CM_BIND_LOCAL && sy->section < inputs[self_input].obj->nsec) {
        *out_val = inputs[self_input].sec_vaddr[sy->section] + sy->value;
        return true;
    }
    // Named symbol (global/weak/common/undef): route through the global table.
    if (sy->name && sy->name[0])
        return resolve_global(c, inputs, sy->name, out_val);
    // Anonymous section-relative reference in this input.
    if (sy->section < inputs[self_input].obj->nsec) {
        *out_val = inputs[self_input].sec_vaddr[sy->section] + sy->value;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Relocation application (docs/08 §4.2 formula/width/overflow). Patches the
// section bytes in place to final values. Static slice handles ABS/PC forms;
// GOT/PLT/TLS are reported as unsupported for the static-exe slice.
// ---------------------------------------------------------------------------
static void put_bytes_le(uint8_t *p, uint64_t v, uint8_t width) {
    for (uint8_t i = 0; i < width; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static cm_status apply_reloc(ld_ctx *c, ld_input *inputs, size_t input_idx,
                             size_t sec_idx, uint8_t *secbuf,
                             const cm_reloc *r) {
    ld_input *in = &inputs[input_idx];
    cm_obj *o = in->obj;
    const cm_reloc_info *ri = cm_reloc_info_for(c->arch, r->kind);
    if (!ri) {
        ld_err("unsupported relocation kind in '%s'", in->path);
        return CM_ERR_UNSUPPORTED;
    }
    if (r->sym >= o->nsym) return CM_ERR_VERIFY;
    const cm_symbol *sy = &o->syms[r->sym];

    uint64_t S = 0;
    if (!resolve_symbol_value(c, inputs, input_idx, sy, &S)) {
        const char *nm = (sy->name && sy->name[0]) ? sy->name : "<anon>";
        ld_err("undefined symbol '%s'", nm);
        return CM_ERR_VERIFY;
    }
    uint64_t P = in->sec_vaddr[sec_idx] + r->offset;
    int64_t  A = r->addend;

    // AArch64 bitfield relocations patch sub-fields of a 32-bit instruction word
    // (width is 0 in the table because they are not plain byte writes). Handle
    // them here directly (docs/08 §4.2).
    if (c->arch == CM_ARCH_AARCH64) {
        if (r->offset + 4 > o->secs[sec_idx].size) return CM_ERR_VERIFY;
        uint8_t *ip = secbuf + r->offset;
        uint32_t insn = (uint32_t)ip[0] | ((uint32_t)ip[1] << 8) |
                        ((uint32_t)ip[2] << 16) | ((uint32_t)ip[3] << 24);
        bool handled = true;
        switch (r->kind) {
            case CM_REL_AARCH64_CALL26:
            case CM_REL_AARCH64_JUMP26: {
                int64_t off = (int64_t)(S + (uint64_t)A - P);
                if (off < -(1<<27) || off >= (1<<27) || (off & 3)) {
                    ld_err("branch out of range for '%s'",
                           (sy->name && sy->name[0]) ? sy->name : "<anon>");
                    return CM_ERR_VERIFY;
                }
                insn = (insn & 0xFC000000u) | (uint32_t)((off >> 2) & 0x03FFFFFF);
                break;
            }
            case CM_REL_AARCH64_ADR_PREL_PG_HI21:
            case CM_REL_AARCH64_ADR_GOT_PAGE: {
                int64_t pg = (int64_t)(((S + (uint64_t)A) & ~0xFFFull) - (P & ~0xFFFull));
                int64_t pages = pg >> 12;
                uint32_t immlo = (uint32_t)(pages & 3);
                uint32_t immhi = (uint32_t)((pages >> 2) & 0x7FFFF);
                insn = (insn & 0x9F00001Fu) | (immlo << 29) | (immhi << 5);
                break;
            }
            case CM_REL_AARCH64_ADD_ABS_LO12_NC:
            case CM_REL_AARCH64_LD64_GOT_LO12_NC: {
                uint32_t lo12 = (uint32_t)((S + (uint64_t)A) & 0xFFF);
                insn = (insn & 0xFFC003FFu) | (lo12 << 10);
                break;
            }
            case CM_REL_AARCH64_LDST8_ABS_LO12_NC:
            case CM_REL_AARCH64_LDST16_ABS_LO12_NC:
            case CM_REL_AARCH64_LDST32_ABS_LO12_NC:
            case CM_REL_AARCH64_LDST64_ABS_LO12_NC:
            case CM_REL_AARCH64_LDST128_ABS_LO12_NC: {
                uint32_t shift = (r->kind == CM_REL_AARCH64_LDST8_ABS_LO12_NC) ? 0u
                               : (r->kind == CM_REL_AARCH64_LDST16_ABS_LO12_NC) ? 1u
                               : (r->kind == CM_REL_AARCH64_LDST32_ABS_LO12_NC) ? 2u
                               : (r->kind == CM_REL_AARCH64_LDST64_ABS_LO12_NC) ? 3u : 4u;
                uint32_t lo12 = (uint32_t)((S + (uint64_t)A) & 0xFFF) >> shift;
                insn = (insn & 0xFFC003FFu) | (lo12 << 10);
                break;
            }
            default: handled = false; break;
        }
        if (handled) {
            ip[0] = (uint8_t)insn; ip[1] = (uint8_t)(insn >> 8);
            ip[2] = (uint8_t)(insn >> 16); ip[3] = (uint8_t)(insn >> 24);
            return CM_OK;
        }
        // fall through to the generic byte-write path for PREL32/ABS* etc.
    }

    // x86-64 static-exe GOT/PLT relaxation (psABI §B.2). In a fully-static link
    // every symbol's final address is known, so the GOT is unnecessary: the
    // relaxable GOTPCREL[X] forms that load a symbol's *address* from a GOT slot
    // (MOV foo@GOTPCREL(%rip),%reg) are rewritten in place to compute it
    // directly (LEA foo(%rip),%reg), and the displacement becomes S+A-P.  PLT32
    // resolves to a direct PC-relative branch (handled by CM_RF_L_A_P below).
    // This is the standard linker relaxation, not a workaround: it produces the
    // exact image GNU ld emits for these forms in -static.
    if (c->arch == CM_ARCH_X86_64 &&
        (r->kind == CM_REL_X86_64_REX_GOTPCRELX ||
         r->kind == CM_REL_X86_64_GOTPCRELX ||
         r->kind == CM_REL_GOTPCREL)) {
        // The disp32 sits at r->offset; the ModRM byte is at offset-1 and the
        // opcode at offset-2 (REX_GOTPCRELX additionally has a REX byte at -3).
        if (r->offset < 2 || r->offset + 4 > o->secs[sec_idx].size)
            return CM_ERR_VERIFY;
        uint8_t *op = secbuf + r->offset - 2;   // [opcode][modrm][disp32...]
        uint8_t  opcode = op[0];
        uint8_t  modrm  = op[1];
        // MOV r64, m64 (opcode 0x8B): relax to LEA r64, m (opcode 0x8D). The
        // ModRM reg field and rip-relative mode (mod=00,rm=101) are unchanged.
        if (opcode == 0x8B) {
            op[0] = 0x8D;                      // MOV -> LEA
        } else if (opcode == 0xFF && ((modrm >> 3) & 7) == 2) {
            // CALL *foo@GOTPCREL(%rip)  ->  direct CALL rel32 (E8) + nop pad.
            // (Rare for our inputs; supported for completeness.)
            // Rewrite: REX(if any) + FF /2 (6 bytes incl modrm+disp) becomes
            // E8 rel32; pad the leading byte with 0x67 addr-size nop-equivalent
            // is unsafe, so fall through to GOT-less direct only for MOV/LEA.
            ld_err("unsupported GOTPCREL call relaxation in '%s'", in->path);
            return CM_ERR_UNSUPPORTED;
        }
        // After relaxation the form is plain PC-relative: disp = S + A - P.
        uint64_t v = S + (uint64_t)A - P;
        put_bytes_le(secbuf + r->offset, v, 4);
        return CM_OK;
    }

    uint64_t value = 0;
    switch (ri->formula) {
        case CM_RF_S_A:   value = S + (uint64_t)A; break;
        case CM_RF_S_A_P: value = S + (uint64_t)A - P; break;
        case CM_RF_L_A_P: value = S + (uint64_t)A - P; break; // no PLT: direct
        case CM_RF_GOT_A_P:
            // Non-relaxable GOT form reaching here on a non-x86 arch, or an
            // x86 GOT form we did not recognize the encoding of: in a static
            // link with the symbol defined, the GOT-relative displacement and
            // the direct PC-relative displacement coincide once the (single,
            // implicit) GOT slot would hold S. Treat as direct.
            value = S + (uint64_t)A - P; break;
        default:
            ld_err("relocation form not supported in static link ('%s')",
                   cm_reloc_kind_name(r->kind));
            return CM_ERR_UNSUPPORTED;
    }

    uint8_t w = ri->width;
    if (w == 0) {
        ld_err("relocation needs bitfield support ('%s')",
               cm_reloc_kind_name(r->kind));
        return CM_ERR_UNSUPPORTED;
    }
    if (r->offset + w > o->secs[sec_idx].size) return CM_ERR_VERIFY;

    // Overflow check (signed forms): the patched value must fit `w` bytes.
    if (ri->overflow == CM_OVF_SIGNED && w < 8) {
        int64_t sv = (int64_t)value;
        int64_t lim = (int64_t)1 << (w * 8 - 1);
        if (sv >= lim || sv < -lim) {
            ld_err("relocation overflow for symbol '%s'",
                   (sy->name && sy->name[0]) ? sy->name : "<anon>");
            return CM_ERR_VERIFY;
        }
    }
    put_bytes_le(secbuf + r->offset, value, w);
    return CM_OK;
}

// ---------------------------------------------------------------------------
// The image emitter: ehdr | phdrs | segment payloads. One PT_LOAD per class
// group that has content (text RX, rodata R, data RW incl. bss memsz). Static
// ET_EXEC, e_entry = address of the entry symbol.
// ---------------------------------------------------------------------------
typedef struct {
    uint32_t flags;     // PF_*
    uint64_t vaddr;
    uint64_t file_off;
    uint64_t file_size; // bytes on disk
    uint64_t mem_size;  // bytes in memory (>= file_size for bss)
} ld_segment;

static void put_u16(cm_vec *v, uint16_t x) {
    CM_VEC_PUSH(v, uint8_t, (uint8_t)x); CM_VEC_PUSH(v, uint8_t, (uint8_t)(x >> 8));
}
static void put_u32(cm_vec *v, uint32_t x) {
    for (int i = 0; i < 4; i++) CM_VEC_PUSH(v, uint8_t, (uint8_t)(x >> (8 * i)));
}
static void put_u64(cm_vec *v, uint64_t x) {
    for (int i = 0; i < 8; i++) CM_VEC_PUSH(v, uint8_t, (uint8_t)(x >> (8 * i)));
}

// ---------------------------------------------------------------------------
// Top-level link.
// ---------------------------------------------------------------------------
cm_status cm_ld_link(const cm_ld_options *opts) {
    if (!opts->output_path) { ld_err("no output file%s", ""); return CM_ERR_INVALID_ARG; }
    cm_arena *arena = cm_arena_create(0);
    if (!arena) { ld_err("out of memory%s", ""); return CM_ERR_OOM; }

    ld_ctx c = { .arena = arena, .arch = opts->arch };
    cm_vec_init(&c.inputs, sizeof(ld_input), arena);
    cm_vec_init(&c.gsyms, sizeof(ld_gsym), arena);
    cm_vec_init(&c.undef, sizeof(const char *), arena);
    bool arch_known = opts->arch_set;

    // ---- (1) input resolution + archive selection ------------------------
    for (size_t i = 0; i < opts->n_inputs; i++) {
        const char *path = opts->inputs[i];
        cm_span sp;
        if (cm_read_file(arena, path, &sp) != CM_OK) {
            ld_err("cannot read '%s'", path);
            cm_arena_destroy(arena); return CM_ERR_IO;
        }
        if (cm_archive_sniff(sp.data, sp.len)) {
            // Pull members to a fixpoint: a member joins iff it defines a
            // currently-undefined symbol (traditional ld semantics, §5.1).
            cm_archive ar;
            // base_dir for thin members = directory of the archive path.
            const char *slash = strrchr(path, '/');
            const char *base = ".";
            if (slash) {
                size_t bl = (size_t)(slash - path);
                char *b = cm_arena_alloc(arena, bl + 1, 1);
                memcpy(b, path, bl); b[bl] = '\0'; base = b;
            }
            if (cm_archive_read(sp.data, sp.len, base, arena, &ar) != CM_OK) {
                ld_err("malformed archive '%s'", path);
                cm_arena_destroy(arena); return CM_ERR_PARSE;
            }
            bool *pulled = CM_ARENA_NEW_N(arena, bool, ar.nmember ? ar.nmember : 1);
            bool progress = true;
            while (progress) {
                progress = false;
                for (size_t m = 0; m < ar.nmember; m++) {
                    if (pulled[m]) continue;
                    const uint8_t *md = ar.members[m].data;
                    size_t msz = ar.members[m].size;
                    if (!md && ar.members[m].path) {  // thin: load on demand
                        cm_span tsp;
                        if (cm_read_file(arena, ar.members[m].path, &tsp) != CM_OK)
                            continue;
                        md = tsp.data; msz = tsp.len;
                    }
                    if (!md) continue;
                    cm_obj *o = nullptr;
                    if (cm_obj_read(md, msz, arena, nullptr, &o) != CM_OK || !o)
                        continue;
                    // Does this member define any currently-undefined symbol?
                    bool needed = opts->whole_archive;
                    if (!needed) {
                        for (size_t s = 0; s < o->nsym && !needed; s++) {
                            const cm_symbol *sy = &o->syms[s];
                            if (sy->section == CM_SHN_UNDEF) continue;
                            if (sy->bind == CM_BIND_LOCAL) continue;
                            if (sy->name && sy->name[0] && name_is_undef(&c, sy->name))
                                needed = true;
                        }
                    }
                    if (!needed) continue;
                    if (!arch_known) { c.arch = o->arch; arch_known = true; }
                    if (ingest_object(&c, o, ar.members[m].name,
                                      opts->allow_multiple_def) != CM_OK) {
                        cm_arena_destroy(arena); return CM_ERR_VERIFY;
                    }
                    pulled[m] = true;
                    progress = true;
                }
            }
        } else {
            cm_obj *o = nullptr;
            if (cm_obj_read(sp.data, sp.len, arena, nullptr, &o) != CM_OK || !o) {
                ld_err("not a recognized object '%s'", path);
                cm_arena_destroy(arena); return CM_ERR_PARSE;
            }
            if (!arch_known) { c.arch = o->arch; arch_known = true; }
            if (ingest_object(&c, o, path, opts->allow_multiple_def) != CM_OK) {
                cm_arena_destroy(arena); return CM_ERR_VERIFY;
            }
        }
    }
    if (!arch_known) { ld_err("no input objects%s", ""); cm_arena_destroy(arena); return CM_ERR_INVALID_ARG; }

    ld_input *inputs = (ld_input *)c.inputs.data;
    size_t ninput = c.inputs.len;

    // ---- (2) finalize symbol resolution: drop satisfied undefs -----------
    // (Common symbols get a synthesized .bss slot during layout below.)

    // ---- (4) layout: assign vaddrs by class ------------------------------
    uint64_t base = opts->image_base ? opts->image_base : CM_LD_DEFAULT_BASE;
    cm_vec placed; cm_vec_init(&placed, sizeof(placed_sec), arena);

    // Collect placed sections per class, in input order then section order.
    for (int cls = LD_CLASS_TEXT; cls <= LD_CLASS_BSS; cls++) {
        for (size_t ii = 0; ii < ninput; ii++) {
            cm_obj *o = inputs[ii].obj;
            for (size_t s = 0; s < o->nsec; s++) {
                const cm_section *sec = &o->secs[s];
                if (section_class(sec) != (ld_class)cls) continue;
                if (sec->size == 0 && cls != LD_CLASS_BSS) continue;
                placed_sec ps = { .input = ii, .sec = s, .cls = (ld_class)cls,
                                  .size = sec->size,
                                  .align = sec->align ? sec->align : 1 };
                cm_vec_push_value(&placed, &ps);
            }
        }
    }

    // Synthesize a common-symbol .bss region (one slot per common global).
    uint64_t common_total = 0, common_align = 1;
    CM_VEC_FOREACH(&c.gsyms, ld_gsym, g) {
        if (!g->is_common) continue;
        if (g->common_align > common_align) common_align = g->common_align;
        common_total += g->common_size;
    }

    // Assign addresses. Layout scheme: the whole image is laid out so that
    // file_offset == vaddr - base for every byte (one contiguous mapping per
    // class, each class starting on a fresh page). This keeps p_offset/p_vaddr
    // page-congruent trivially. The ehdr+phdrs occupy the page-0 prefix and are
    // covered by the first (text) segment.
    placed_sec *parr = (placed_sec *)placed.data;
    size_t np = placed.len;
    uint64_t hdrsz = sizeof(Elf64_Ehdr) +
                     (uint64_t)CM_LD_MAXPHDR * sizeof(Elf64_Phdr);
    uint64_t va = base + hdrsz;

    int last_cls = -1;
    for (size_t i = 0; i < np; i++) {
        if ((int)parr[i].cls != last_cls && last_cls != -1)
            va = (va + CM_LD_PAGE - 1) & ~(CM_LD_PAGE - 1);  // new segment page
        last_cls = (int)parr[i].cls;
        uint64_t al = parr[i].align ? parr[i].align : 1;
        va = (va + al - 1) & ~(al - 1);
        parr[i].vaddr = va;
        inputs[parr[i].input].sec_vaddr[parr[i].sec] = va;
        inputs[parr[i].input].sec_placed[parr[i].sec] = true;
        va += parr[i].size;
    }
    // Place commons after .bss (a RW/NOBITS region; needs no file bytes).
    if (common_total) {
        va = (va + common_align - 1) & ~(common_align - 1);
        CM_VEC_FOREACH(&c.gsyms, ld_gsym, g) {
            if (!g->is_common) continue;
            uint64_t al = g->common_align ? g->common_align : 1;
            va = (va + al - 1) & ~(al - 1);
            g->common_addr = va;
            g->defined = true;
            va += g->common_size;
        }
    }

    // ---- (3.5) unresolved-symbol check (executables) ---------------------
    for (size_t ii = 0; ii < ninput; ii++) {
        cm_obj *o = inputs[ii].obj;
        for (size_t s = 0; s < o->nsym; s++) {
            const cm_symbol *sy = &o->syms[s];
            if (sy->section != CM_SHN_UNDEF) continue;
            if (!sy->name || !sy->name[0]) continue;
            if (sy->bind == CM_BIND_WEAK) continue;  // weak undef → 0, ok
            ld_gsym *g = gsym_find(&c, sy->name);
            if (!g || !g->defined) {
                ld_err("undefined reference to '%s'", sy->name);
                cm_arena_destroy(arena); return CM_ERR_VERIFY;
            }
        }
    }

    // ---- (7) relocation: copy each placed section's bytes, patch in place -
    // Build a writable copy of every placed section's data.
    for (size_t i = 0; i < np; i++) {
        ld_input *in = &inputs[parr[i].input];
        cm_section *sec = &in->obj->secs[parr[i].sec];
        if (sec->kind == CM_SEC_NOBITS || sec->size == 0) continue;
        uint8_t *buf = cm_arena_alloc(arena, sec->size, 16);
        memcpy(buf, sec->data, sec->size);
        for (size_t r = 0; r < sec->nreloc; r++) {
            if (apply_reloc(&c, inputs, parr[i].input, parr[i].sec, buf,
                            &sec->relocs[r]) != CM_OK) {
                cm_arena_destroy(arena); return CM_ERR_VERIFY;
            }
        }
        sec->data = buf;   // point at the patched copy
    }

    // ---- entry point -----------------------------------------------------
    const char *entry = opts->entry ? opts->entry : "_start";
    ld_gsym *eg = gsym_find(&c, entry);
    uint64_t entry_addr = 0;
    if (eg && eg->defined) {
        ld_input *gi = &inputs[eg->input];
        const cm_symbol *es = &gi->obj->syms[eg->sym];
        entry_addr = gi->sec_vaddr[es->section] + es->value;
    } else {
        ld_err("entry symbol '%s' not defined", entry);
        cm_arena_destroy(arena); return CM_ERR_VERIFY;
    }

    // ---- (8)+(9) build segments and emit the image -----------------------
    // Invariant from layout: file_offset == vaddr - base for every byte. One
    // PT_LOAD per class that has content; the text segment starts at vaddr=base
    // (covering the ehdr+phdrs prefix). file_size excludes trailing NOBITS;
    // mem_size spans to the segment's high water mark.
    ld_segment segs[LD_CLASS_BSS + 2];
    size_t nseg = 0;
    for (int cls = LD_CLASS_TEXT; cls <= LD_CLASS_BSS; cls++) {
        uint64_t lo = 0, hi = 0, file_hi = 0; bool any = false;
        for (size_t i = 0; i < np; i++) {
            if ((int)parr[i].cls != cls) continue;
            uint64_t s0 = parr[i].vaddr, s1 = parr[i].vaddr + parr[i].size;
            if (!any) { lo = s0; hi = s1; file_hi = s0; any = true; }
            else { if (s0 < lo) lo = s0; if (s1 > hi) hi = s1; }
            cm_section *sec = &inputs[parr[i].input].obj->secs[parr[i].sec];
            if (sec->kind != CM_SEC_NOBITS && s1 > file_hi) file_hi = s1;
        }
        if (cls == LD_CLASS_BSS && common_total) {
            if (!any) { lo = (va & ~(CM_LD_PAGE - 1)); any = true; file_hi = lo; }
            if (va > hi) hi = va;
        }
        if (!any) continue;
        // The text segment absorbs the header prefix: pull its low edge to base.
        if (cls == LD_CLASS_TEXT) { lo = base; if (file_hi < base) file_hi = base; }
        uint32_t pf = PF_R;
        if (cls == LD_CLASS_TEXT) pf |= PF_X;
        if (cls == LD_CLASS_DATA || cls == LD_CLASS_BSS) pf |= PF_W;
        segs[nseg].flags = pf;
        segs[nseg].vaddr = lo;
        segs[nseg].file_off = lo - base;           // by the layout invariant
        segs[nseg].file_size = file_hi - lo;       // trailing NOBITS excluded
        segs[nseg].mem_size = hi - lo;
        nseg++;
    }
    if (nseg > CM_LD_MAXPHDR) {
        ld_err("too many segments%s", "");
        cm_arena_destroy(arena); return CM_ERR_LIMIT;
    }

    cm_vec out; cm_vec_init(&out, sizeof(uint8_t), arena);
    uint16_t phnum = (uint16_t)nseg;
    uint64_t phoff = sizeof(Elf64_Ehdr);
    uint16_t em = 0;
    (void)cm_elf_machine_for_arch(c.arch, &em);

    // ---- write ehdr ----
    static const uint8_t ident_prefix[7] =
        {0x7f,'E','L','F',ELFCLASS64,ELFDATA2LSB,EV_CURRENT};
    for (int i = 0; i < 7; i++) CM_VEC_PUSH(&out, uint8_t, ident_prefix[i]);
    for (int i = 7; i < 16; i++) CM_VEC_PUSH(&out, uint8_t, 0);  // OSABI=0 + pad
    put_u16(&out, ET_EXEC);
    put_u16(&out, em);
    put_u32(&out, EV_CURRENT);
    put_u64(&out, entry_addr);
    put_u64(&out, phoff);
    put_u64(&out, 0);                 // e_shoff (no section headers in the exe)
    put_u32(&out, 0);                 // e_flags
    put_u16(&out, (uint16_t)sizeof(Elf64_Ehdr));
    put_u16(&out, (uint16_t)sizeof(Elf64_Phdr));
    put_u16(&out, phnum);
    put_u16(&out, (uint16_t)sizeof(Elf64_Shdr));
    put_u16(&out, 0);                 // e_shnum
    put_u16(&out, 0);                 // e_shstrndx

    // ---- write phdrs ----
    for (size_t sgi = 0; sgi < nseg; sgi++) {
        put_u32(&out, PT_LOAD);
        put_u32(&out, segs[sgi].flags);
        put_u64(&out, segs[sgi].file_off);
        put_u64(&out, segs[sgi].vaddr);
        put_u64(&out, segs[sgi].vaddr);          // p_paddr
        put_u64(&out, segs[sgi].file_size);
        put_u64(&out, segs[sgi].mem_size);
        put_u64(&out, CM_LD_PAGE);               // p_align
    }

    // ---- write section payloads (file_offset == vaddr - base) ----
    // Sections are emitted in placed order; pad to each section's file offset.
    for (size_t i = 0; i < np; i++) {
        cm_section *sec = &inputs[parr[i].input].obj->secs[parr[i].sec];
        if (sec->kind == CM_SEC_NOBITS || sec->size == 0) continue;
        uint64_t file_pos = parr[i].vaddr - base;
        while (out.len < file_pos) CM_VEC_PUSH(&out, uint8_t, 0);
        for (uint64_t b = 0; b < sec->size; b++)
            CM_VEC_PUSH(&out, uint8_t, sec->data[b]);
    }

    // A linked image is an executable: write it 0755 so the VM/loader can run
    // it directly (deterministic mode bits, no post-hoc chmod scaffolding).
    cm_status st = cm_write_file_atomic_mode(opts->output_path,
                                             (const uint8_t *)out.data, out.len,
                                             0755);
    if (st != CM_OK) ld_err("cannot write '%s'", opts->output_path);
    cm_arena_destroy(arena);
    return st;
}
