// cmld_link.c — the cm static linker core (docs/09 §5).
//
// Static-only slice: load mixed CMO+ELF objects and archives, resolve symbols
// (strong/weak/common/multiple-def/undefined per §5.2), lay sections out into
// PT_LOAD segments by class, apply relocations to final values via the
// cm_reloc_info table (docs/08 §4.2), and emit a runnable static ET_EXEC ELF
// (ehdr + program headers + segment payloads), entry = _start.

#include "cmld.h"
#include "cmld_int.h"

#include <stdio.h>
#include <string.h>

#include "cm_archive.h"
#include "cm_elf.h"     // Elf64_* structs + constants for the image emitter
#include "cm_io.h"
#include "cm_reloc.h"
#include "cm_sort.h"
#include "cm_vector.h"
#include "cmld_lto.h"   // M8f FULL LTO: merge CMIR + whole-program opt + codegen

// CMIR-in-CMO framing (mirrors cm_cmo.h's cm_cmir_frame; not included to avoid
// pulling the CMIR enum names into the object-side TU). 16-byte header:
//   u32 magic "CMIR" | u16 container_version | u16 ir_version | u64 ir_byte_len
#define CM_LD_CMIR_MAGIC 0x52494D43u
#define CM_LD_CMIR_FRAME 16u

// If `o` carries a serialized-CMIR section (CM_SEC_CMIR, an LTO object), point
// *ir/*ir_len at the IR blob (past the 16-byte frame) and return true. The blob
// is owned by the object's arena (lives for the link). Returns false for plain
// machine-code objects.
static bool obj_cmir_blob(const cm_obj *o, const uint8_t **ir, size_t *ir_len) {
    for (size_t s = 0; s < o->nsec; s++) {
        const cm_section *sec = &o->secs[s];
        if (sec->kind != CM_SEC_CMIR || !sec->data) continue;
        if (sec->size < CM_LD_CMIR_FRAME) continue;
        const uint8_t *p = sec->data;
        uint32_t magic = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        if (magic != CM_LD_CMIR_MAGIC) continue;
        uint64_t len = 0;
        for (int b = 0; b < 8; b++) len |= (uint64_t)p[8 + b] << (8 * b);
        if (len > sec->size - CM_LD_CMIR_FRAME) continue;
        *ir = p + CM_LD_CMIR_FRAME;
        *ir_len = (size_t)len;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Default layout constants (docs/09 §5.3). A conventional Linux static base.
// ---------------------------------------------------------------------------
#define CM_LD_DEFAULT_BASE  UINT64_C(0x400000)
#define CM_LD_PAGE          UINT64_C(0x1000)
#define CM_LD_MAXPHDR       8

// (ld_input / ld_gsym / ld_got_slot / ld_ctx / ld_class / placed_sec now live in
// cmld_int.h, shared with the dynamic-output emitter cmld_dynamic.c.)

// Intern a GOT slot for the symbol identified by (input, sym). Dedups by that
// identity so all GOTPCREL[X] references to the same symbol share one 8-byte
// slot (as lld does). The slot's contents `value`=S and its own `vaddr` are
// filled in once layout has assigned final addresses. Returns the slot index.
size_t cm_ld_got_intern(ld_ctx *c, size_t input, size_t sym) {
    for (size_t i = 0; i < c->got.len; i++) {
        ld_got_slot *s = &CM_VEC_AT(&c->got, ld_got_slot, i);
        if (s->input == input && s->sym == sym) return i;
    }
    ld_got_slot ns = { .input = input, .sym = sym, .value = 0, .vaddr = 0 };
    cm_vec_push_value(&c->got, &ns);
    return c->got.len - 1;
}
#define got_intern cm_ld_got_intern

// Find the GOT slot already interned for (input, sym). Must exist (interned in
// the GOT pre-pass). Returns the slot index, or SIZE_MAX if absent.
size_t cm_ld_got_find(ld_ctx *c, size_t input, size_t sym) {
    for (size_t i = 0; i < c->got.len; i++) {
        ld_got_slot *s = &CM_VEC_AT(&c->got, ld_got_slot, i);
        if (s->input == input && s->sym == sym) return i;
    }
    return SIZE_MAX;
}
#define got_find cm_ld_got_find

void cm_ld_err(const char *fmt, const char *a) {
    fprintf(stderr, "cmld: ");
    fprintf(stderr, fmt, a);
    fputc('\n', stderr);
}
#define ld_err cm_ld_err

// ---------------------------------------------------------------------------
// Global symbol table (a sorted vector keyed by name; linear find is fine for
// the slice — determinism over speed; cmld keeps stable input order on ties).
// ---------------------------------------------------------------------------
ld_gsym *cm_ld_gsym_find(ld_ctx *c, const char *name) {
    CM_VEC_FOREACH(&c->gsyms, ld_gsym, g)
        if (strcmp(g->name, name) == 0) return g;
    return nullptr;
}
#define gsym_find cm_ld_gsym_find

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
ld_class cm_ld_section_class(const cm_section *s) {
    if (!(s->flags & CM_SEC_F_ALLOC)) return LD_CLASS_NONALLOC;
    // TLS sections (.tdata/.tbss) form a separate TLS block, not part of the
    // process-wide data/bss segments. They are laid out at block-relative
    // offsets and referenced only by TLS relocations (local-exec TPOFF here).
    if (s->flags & CM_SEC_F_TLS) return LD_CLASS_TLS;
    if (s->kind == CM_SEC_NOBITS) return LD_CLASS_BSS;
    if (s->flags & CM_SEC_F_EXEC) return LD_CLASS_TEXT;
    if (s->flags & CM_SEC_F_WRITE) return LD_CLASS_DATA;
    return LD_CLASS_RODATA;
}
#define section_class cm_ld_section_class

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

bool cm_ld_resolve_symbol_value(ld_ctx *c, ld_input *inputs, size_t self_input,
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
#define resolve_symbol_value cm_ld_resolve_symbol_value

// ---------------------------------------------------------------------------
// Relocation application (docs/08 §4.2 formula/width/overflow). Patches the
// section bytes in place to final values. Static slice handles ABS/PC forms;
// GOT/PLT/TLS are reported as unsupported for the static-exe slice.
// ---------------------------------------------------------------------------
void cm_ld_put_bytes_le(uint8_t *p, uint64_t v, uint8_t width) {
    for (uint8_t i = 0; i < width; i++) p[i] = (uint8_t)(v >> (8 * i));
}
#define put_bytes_le cm_ld_put_bytes_le

cm_status cm_ld_apply_reloc_dyn(ld_ctx *c, ld_input *inputs, size_t input_idx,
                                size_t sec_idx, uint8_t *secbuf,
                                const cm_reloc *r);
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

    // x86-64 GOTPCREL[X]: resolve via a real GOT slot (psABI §B.2). cmld builds
    // a .got region whose slots hold each referenced symbol's final absolute
    // address S; the reference (MOV/CMP/ADD/TEST/CALL/JMP ... foo@GOTPCREL(%rip))
    // is left byte-for-byte unchanged and the disp32 is patched to the
    // PC-relative distance to the slot: GOT_slot - P + A. This is correct for
    // EVERY opcode the assembler may decorate with GOTPCREL[X] (the old code
    // only relaxed MOV 0x8B and corrupted every other form — cmp 0x3B, add 0x03,
    // test, and the indirect CALL/JMP FF /2,/4 — by writing S+A-P while leaving a
    // GOT-load instruction in place). It matches exactly what lld emits.
    if (c->arch == CM_ARCH_X86_64 &&
        (r->kind == CM_REL_X86_64_REX_GOTPCRELX ||
         r->kind == CM_REL_X86_64_GOTPCRELX ||
         r->kind == CM_REL_GOTPCREL)) {
        if (r->offset + 4 > o->secs[sec_idx].size) return CM_ERR_VERIFY;
        size_t slot = got_find(c, input_idx, r->sym);
        if (slot == SIZE_MAX) { ld_err("internal: missing GOT slot in '%s'", in->path);
                                return CM_ERR_VERIFY; }
        uint64_t slot_va = CM_VEC_AT(&c->got, ld_got_slot, slot).vaddr;
        uint64_t v = slot_va + (uint64_t)A - P;   // GOT - P + A
        put_bytes_le(secbuf + r->offset, v, 4);
        return CM_OK;
    }

    // TLS local-exec: R_X86_64_TPOFF32. S is the symbol's offset within the TLS
    // block (TLS sections were laid out at block-relative offsets). On x86-64
    // (variant II) the thread pointer points at the END of the TLS block, so a
    // variable at block offset n lives at %fs:(n - tls_size). The reloc writes
    // that signed 32-bit thread-pointer offset directly (no instruction rewrite).
    if (c->arch == CM_ARCH_X86_64 && r->kind == CM_REL_TPOFF) {
        if (r->offset + 4 > o->secs[sec_idx].size) return CM_ERR_VERIFY;
        int64_t tpoff = (int64_t)(S + (uint64_t)A) - (int64_t)c->tls_size;
        put_bytes_le(secbuf + r->offset, (uint64_t)tpoff, 4);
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

// Exported wrapper so the dynamic emitter can reuse the static reloc engine for
// the relocs it does not divert to dynamic relocs (PC-relative, GOTPCREL, etc.).
cm_status cm_ld_apply_reloc_dyn(ld_ctx *c, ld_input *inputs, size_t input_idx,
                                size_t sec_idx, uint8_t *secbuf,
                                const cm_reloc *r) {
    return apply_reloc(c, inputs, input_idx, sec_idx, secbuf, r);
}

// ---------------------------------------------------------------------------
// The image emitter: ehdr | phdrs | segment payloads. One PT_LOAD per class
// group that has content (text RX, rodata R, data RW incl. bss memsz). Static
// ET_EXEC, e_entry = address of the entry symbol.
// ---------------------------------------------------------------------------
typedef struct {
    uint32_t type;      // PT_* (PT_LOAD unless a special segment like GNU_EH_FRAME)
    uint32_t flags;     // PF_*
    uint64_t vaddr;
    uint64_t file_off;
    uint64_t file_size; // bytes on disk
    uint64_t mem_size;  // bytes in memory (>= file_size for bss)
    uint64_t align;     // p_align
} ld_segment;

#ifndef PT_GNU_EH_FRAME
#define PT_GNU_EH_FRAME 0x6474e550u
#endif

// A section-header descriptor for the emitted executable. cmld writes a proper
// section table (NULL + one section per loaded class + .got + .shstrtab) so that
// readers which key off section headers (e.g. cmreadelf) parse the image exactly
// as they parse a linker like lld's output. Purely descriptive: the program
// headers remain the load-bearing structure for execution.
typedef struct {
    const char *name;
    uint32_t    type;     // SHT_*
    uint64_t    flags;    // SHF_*
    uint64_t    addr;     // vaddr
    uint64_t    offset;   // file offset (0 for NOBITS at its notional position)
    uint64_t    size;
    uint64_t    align;
} ld_shdr;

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
    cm_vec_init(&c.got, sizeof(ld_got_slot), arena);
    c.got_base = 0;
    bool arch_known = opts->arch_set;

    // M8f FULL LTO: CMIR-bearing inputs are collected here (in stable input/
    // archive order) instead of being ingested as machine code. After the input
    // pass we merge them, run the whole-program pipeline, codegen one native
    // object, and ingest THAT. Mixed links (some LTO, some native .o) just work:
    // the native objects ingest normally; the LTO part becomes one more object.
    cm_vec lto_inputs; cm_vec_init(&lto_inputs, sizeof(cm_lto_input), arena);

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
                    const uint8_t *ir; size_t irl;
                    if (obj_cmir_blob(o, &ir, &irl)) {
                        cm_lto_input li = { .ir = ir, .ir_len = irl,
                                            .path = ar.members[m].name };
                        cm_vec_push_value(&lto_inputs, &li);
                    } else if (ingest_object(&c, o, ar.members[m].name,
                                      opts->allow_multiple_def) != CM_OK) {
                        cm_arena_destroy(arena); return CM_ERR_VERIFY;
                    }
                    pulled[m] = true;
                    progress = true;
                }
            }
        } else if (sp.len >= 20 && sp.data[0] == 0x7f && sp.data[1] == 'E' &&
                   sp.data[2] == 'L' && sp.data[3] == 'F' &&
                   sp.data[16] == (uint8_t)ET_DYN && sp.data[17] == 0) {
            // A shared object (.so) input: a symbol provider. Read its exported
            // dynsyms; record DT_NEEDED; do NOT pull its sections.
            cm_obj *so = nullptr; const char *soname = nullptr;
            if (cm_ld_read_shared(sp.data, sp.len, path, arena, &so, &soname) != CM_OK) {
                ld_err("malformed shared object '%s'", path);
                cm_arena_destroy(arena); return CM_ERR_PARSE;
            }
            if (!arch_known) { c.arch = so->arch; arch_known = true; }
            ld_input in = { .obj = so, .path = path, .is_shared = true,
                            .soname = soname };
            in.sec_vaddr = CM_ARENA_NEW_N(arena, uint64_t, 1);
            in.sec_placed = CM_ARENA_NEW_N(arena, bool, 1);
            size_t sidx = c.inputs.len;
            cm_vec_push_value(&c.inputs, &in);
            for (size_t s = 0; s < so->nsym; s++) {
                const cm_symbol *sy = &so->syms[s];
                if (!sy->name || !sy->name[0]) continue;
                ld_gsym *g = gsym_find(&c, sy->name);
                if (g && g->defined) continue;     // local def wins over the .so
                if (!g) {
                    ld_gsym ng = { .name = sy->name, .input = sidx, .sym = s,
                                   .bind = sy->bind, .defined = true,
                                   .from_shared = true };
                    cm_vec_push_value(&c.gsyms, &ng);
                } else {  // an undef ref now satisfied by the shared def
                    g->input = sidx; g->sym = s; g->bind = sy->bind;
                    g->defined = true; g->from_shared = true;
                }
            }
        } else {
            cm_obj *o = nullptr;
            if (cm_obj_read(sp.data, sp.len, arena, nullptr, &o) != CM_OK || !o) {
                ld_err("not a recognized object '%s'", path);
                cm_arena_destroy(arena); return CM_ERR_PARSE;
            }
            if (!arch_known) { c.arch = o->arch; arch_known = true; }
            const uint8_t *ir; size_t irl;
            if (obj_cmir_blob(o, &ir, &irl)) {
                cm_lto_input li = { .ir = ir, .ir_len = irl, .path = path };
                cm_vec_push_value(&lto_inputs, &li);
            } else if (ingest_object(&c, o, path, opts->allow_multiple_def) != CM_OK) {
                cm_arena_destroy(arena); return CM_ERR_VERIFY;
            }
        }
    }

    // ---- (1b) FULL LTO: merge collected CMIR + whole-program opt + codegen --
    // Produce one native relocatable object from all CMIR inputs and ingest it
    // like any machine-code .o. Inputs are already in stable order (input/archive
    // order); the merge + pipeline are single-threaded ⇒ byte-deterministic.
    if (lto_inputs.len) {
        if (!arch_known) { c.arch = opts->arch; arch_known = opts->arch_set; }
        uint8_t opt = (uint8_t)(opts->lto_opt_level <= 3 ? opts->lto_opt_level : 3);

        // Build the "keep externally visible" set for whole-program
        // internalization: every symbol a NATIVE (non-LTO) input still leaves
        // undefined (so the LTO part must export it), plus the link entry. For a
        // shared-object output every defined symbol is part of the ABI, so we add
        // nothing to internalize beyond decls (handled by passing the full def
        // set as kept) — modelled here by leaving `keep` to subsume all names via
        // a sentinel: for -shared we pass a NULL keep with n_keep encoding "keep
        // all" is not expressible, so we instead add every LTO-defined external
        // name. Simplest: for -shared, skip internalization by keeping nothing
        // The "keep externally visible" set = every name a NATIVE input leaves
        // undefined (the LTO part must export it) + the link entry.
        cm_vec keep; cm_vec_init(&keep, sizeof(const char *), arena);
        for (size_t u = 0; u < c.undef.len; u++) {
            const char *nm = CM_VEC_AT(&c.undef, const char *, u);
            cm_vec_push_value(&keep, &nm);
        }
        const char *entry = opts->entry ? opts->entry : "_start";
        cm_vec_push_value(&keep, &entry);

        const uint8_t *obj_data = nullptr; size_t obj_len = 0;
        // For -shared/-pie every defined symbol is part of the ABI, so suppress
        // internalization entirely via the n_keep==SIZE_MAX "keep all" sentinel
        // (keepv unused then). Otherwise pass the undef+entry keep set. Both the
        // pointer and the count are chosen once (cm rejects reassigning a
        // const-qualified pointer, so no post-hoc mutation).
        bool keep_all = (opts->shared || opts->pie);
        const char *const *keepv = keep_all ? nullptr
                                            : (const char *const *)keep.data;
        size_t n_keep = keep_all ? (size_t)-1 : keep.len;
        cm_status lst = cm_lto_codegen(arena, (uint8_t)c.arch, opt,
                                       (const cm_lto_input *)lto_inputs.data,
                                       lto_inputs.len, keepv, n_keep,
                                       &obj_data, &obj_len);
        if (lst != CM_OK) { cm_arena_destroy(arena); return lst; }
        cm_obj *lo = nullptr;
        if (cm_obj_read(obj_data, obj_len, arena, nullptr, &lo) != CM_OK || !lo) {
            ld_err("LTO: synthesized object is malformed%s", "");
            cm_arena_destroy(arena); return CM_ERR_PARSE;
        }
        if (ingest_object(&c, lo, "<lto>", opts->allow_multiple_def) != CM_OK) {
            cm_arena_destroy(arena); return CM_ERR_VERIFY;
        }
    }
    if (!arch_known) { ld_err("no input objects%s", ""); cm_arena_destroy(arena); return CM_ERR_INVALID_ARG; }

    ld_input *inputs = (ld_input *)c.inputs.data;
    size_t ninput = c.inputs.len;

    // ---- dynamic dispatch (M8a) ------------------------------------------
    // -shared, -pie, or any shared (.so) input ⇒ dynamic output. The static
    // path below is left byte-for-byte unchanged when none of these apply.
    bool any_shared = false;
    for (size_t ii = 0; ii < ninput; ii++) if (inputs[ii].is_shared) any_shared = true;
    if (opts->shared || opts->pie || any_shared) {
        const char *entry = opts->entry ? opts->entry : "_start";
        cm_status dst = cm_ld_emit_dynamic(&c, opts, entry);
        cm_arena_destroy(arena);
        return dst;
    }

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

    // ---- (4.5) TLS block layout (local-exec model) -----------------------
    // Collect TLS sections (.tdata then .tbss) into one block. Each TLS section
    // gets a block-relative offset stored in sec_vaddr (interpreted as a TLS
    // offset for TLS sections). The thread pointer points at the END of the
    // block (x86-64 variant II); a local-exec TPOFF32 to a symbol at block
    // offset n resolves to n - tls_size. .tdata bytes are file-backed in the
    // image as the TLS init template; .tbss contributes zero bytes.
    c.tls_size = 0; c.tls_align = 1; c.tls_filesz = 0; c.tls_vaddr = 0;
    {
        uint64_t toff = 0;
        // .tdata (file-backed TLS) first, then .tbss (zero TLS).
        for (int pass = 0; pass < 2; pass++) {
            for (size_t ii = 0; ii < ninput; ii++) {
                cm_obj *o = inputs[ii].obj;
                for (size_t s = 0; s < o->nsec; s++) {
                    cm_section *sec = &o->secs[s];
                    if (!(sec->flags & CM_SEC_F_TLS)) continue;
                    bool nobits = (sec->kind == CM_SEC_NOBITS);
                    if ((pass == 0) == nobits) continue;  // pass0=.tdata, pass1=.tbss
                    uint64_t al = sec->align ? sec->align : 1;
                    if (al > c.tls_align) c.tls_align = al;
                    toff = (toff + al - 1) & ~(al - 1);
                    inputs[ii].sec_vaddr[s] = toff;       // TLS block-relative
                    inputs[ii].sec_placed[s] = true;
                    if (!nobits && toff + sec->size > c.tls_filesz)
                        c.tls_filesz = toff + sec->size;
                    toff += sec->size;
                }
            }
        }
        c.tls_size = toff;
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

    // ---- (6.5) GOT construction ------------------------------------------
    // Pre-pass: walk every relocation and intern an 8-byte GOT slot for each
    // distinct symbol referenced by a GOTPCREL[X] reloc. This runs AFTER layout
    // (so each symbol's final address S is known) and BEFORE relocation
    // application (which reads each slot's vaddr). The slots form a file-backed
    // RW region; its address comes after the data sections and before the BSS
    // tail so no NOBITS gap bloats the file. Each slot's contents = S.
    for (size_t i = 0; i < np; i++) {
        ld_input *in = &inputs[parr[i].input];
        cm_section *sec = &in->obj->secs[parr[i].sec];
        if (c.arch != CM_ARCH_X86_64) break;
        for (size_t r = 0; r < sec->nreloc; r++) {
            const cm_reloc *rr = &sec->relocs[r];
            if (rr->kind != CM_REL_X86_64_REX_GOTPCRELX &&
                rr->kind != CM_REL_X86_64_GOTPCRELX &&
                rr->kind != CM_REL_GOTPCREL) continue;
            if (rr->sym >= in->obj->nsym) { cm_arena_destroy(arena); return CM_ERR_VERIFY; }
            (void)got_intern(&c, parr[i].input, rr->sym);
        }
    }
    // Fill each slot's contents (S) now that all addresses are assigned.
    for (size_t i = 0; i < c.got.len; i++) {
        ld_got_slot *s = &CM_VEC_AT(&c.got, ld_got_slot, i);
        uint64_t S = 0;
        if (!resolve_symbol_value(&c, inputs, s->input,
                                  &inputs[s->input].obj->syms[s->sym], &S)) {
            const cm_symbol *bs = &inputs[s->input].obj->syms[s->sym];
            if (bs->bind != CM_BIND_WEAK) {  // weak-undef → 0 is legal
                ld_err("undefined symbol '%s'",
                       (bs->name && bs->name[0]) ? bs->name : "<anon>");
                cm_arena_destroy(arena); return CM_ERR_VERIFY;
            }
            S = 0;
        }
        s->value = S;
    }
    // Assign the GOT region a page-aligned vaddr after the BSS/common tail. The
    // GOT is file-backed (it holds addresses), so it gets its own PT_LOAD with a
    // compact file offset chosen at emit time (it cannot follow the global
    // file_off==vaddr-base invariant without zero-padding across the NOBITS gap).
    uint64_t got_size = (uint64_t)c.got.len * 8;
    if (c.got.len) {
        va = (va + CM_LD_PAGE - 1) & ~(CM_LD_PAGE - 1);
        c.got_base = va;
        for (size_t i = 0; i < c.got.len; i++)
            CM_VEC_AT(&c.got, ld_got_slot, i).vaddr = va + (uint64_t)i * 8;
        va += got_size;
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
    ld_segment segs[LD_CLASS_BSS + 3];
    size_t nseg = 0;
    // Section descriptors mirror the loaded class regions; NULL + up to 4 class
    // sections + .got + .shstrtab.
    ld_shdr shd[LD_CLASS_BSS + 5];
    size_t nshd = 0;
    static const char *cls_name[LD_CLASS_BSS + 1] = {
        ".text", ".rodata", ".data", ".bss"
    };

    // CFI: locate the merged .eh_frame / .eh_frame_hdr extents within the RODATA
    // region so we can give them their own (named) output section headers + a
    // PT_GNU_EH_FRAME program header. Unwinders (and gdb/llvm-dwarfdump) key off
    // these names; the bytes are otherwise indistinguishable in .rodata.
    uint64_t ehf_lo = 0, ehf_hi = 0; bool ehf_any = false;
    uint64_t ehh_lo = 0, ehh_hi = 0; bool ehh_any = false;
    for (size_t i = 0; i < np; i++) {
        const cm_section *sec = &inputs[parr[i].input].obj->secs[parr[i].sec];
        if (!sec->name) continue;
        uint64_t s0 = parr[i].vaddr, s1 = parr[i].vaddr + parr[i].size;
        if (strcmp(sec->name, ".eh_frame") == 0) {
            if (!ehf_any) { ehf_lo = s0; ehf_hi = s1; ehf_any = true; }
            else { if (s0 < ehf_lo) ehf_lo = s0; if (s1 > ehf_hi) ehf_hi = s1; }
        } else if (strcmp(sec->name, ".eh_frame_hdr") == 0) {
            if (!ehh_any) { ehh_lo = s0; ehh_hi = s1; ehh_any = true; }
            else { if (s0 < ehh_lo) ehh_lo = s0; if (s1 > ehh_hi) ehh_hi = s1; }
        }
    }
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
        segs[nseg].type = PT_LOAD;
        segs[nseg].flags = pf;
        segs[nseg].vaddr = lo;
        segs[nseg].file_off = lo - base;           // by the layout invariant
        segs[nseg].file_size = file_hi - lo;       // trailing NOBITS excluded
        segs[nseg].mem_size = hi - lo;
        segs[nseg].align = CM_LD_PAGE;
        nseg++;

        // Mirror this class region as a section header.
        uint64_t shf = SHF_ALLOC;
        if (cls == LD_CLASS_TEXT) shf |= SHF_EXECINSTR;
        if (cls == LD_CLASS_DATA || cls == LD_CLASS_BSS) shf |= SHF_WRITE;
        shd[nshd].name   = cls_name[cls];
        shd[nshd].type   = (cls == LD_CLASS_BSS) ? SHT_NOBITS : SHT_PROGBITS;
        shd[nshd].flags  = shf;
        shd[nshd].addr   = lo;
        shd[nshd].offset = lo - base;
        shd[nshd].size   = hi - lo;     // memory extent (NOBITS spans full bss)
        shd[nshd].align  = CM_LD_PAGE;
        nshd++;
    }

    // Named CFI section headers (descriptive; the bytes already live in .rodata's
    // PT_LOAD). Emitting them lets gdb/llvm-dwarfdump/backtrace find unwind info.
    if (ehf_any) {
        shd[nshd].name = ".eh_frame"; shd[nshd].type = SHT_PROGBITS;
        shd[nshd].flags = SHF_ALLOC; shd[nshd].addr = ehf_lo;
        shd[nshd].offset = ehf_lo - base; shd[nshd].size = ehf_hi - ehf_lo;
        shd[nshd].align = 8; nshd++;
    }
    if (ehh_any) {
        shd[nshd].name = ".eh_frame_hdr"; shd[nshd].type = SHT_PROGBITS;
        shd[nshd].flags = SHF_ALLOC; shd[nshd].addr = ehh_lo;
        shd[nshd].offset = ehh_lo - base; shd[nshd].size = ehh_hi - ehh_lo;
        shd[nshd].align = 4; nshd++;
    }

    // The GOT is its own RW PT_LOAD. Its file offset is the page-aligned end of
    // the section payloads (which the payload writer ends at file_hi-base for the
    // highest loaded section). got_base is page-aligned, so this keeps p_offset
    // and p_vaddr page-congruent without padding across the preceding NOBITS gap.
    uint64_t got_file_off = 0;
    if (c.got.len) {
        // Highest loaded-section file end: largest (vaddr+size - base) over
        // non-NOBITS placed sections.
        uint64_t payload_end = 0;
        for (size_t i = 0; i < np; i++) {
            cm_section *sec = &inputs[parr[i].input].obj->secs[parr[i].sec];
            if (sec->kind == CM_SEC_NOBITS || sec->size == 0) continue;
            uint64_t e = parr[i].vaddr + parr[i].size - base;
            if (e > payload_end) payload_end = e;
        }
        got_file_off = (payload_end + CM_LD_PAGE - 1) & ~(CM_LD_PAGE - 1);
        segs[nseg].type = PT_LOAD;
        segs[nseg].flags = PF_R | PF_W;
        segs[nseg].vaddr = c.got_base;
        segs[nseg].file_off = got_file_off;
        segs[nseg].file_size = got_size;
        segs[nseg].mem_size = got_size;
        segs[nseg].align = CM_LD_PAGE;
        nseg++;

        shd[nshd].name   = ".got";
        shd[nshd].type   = SHT_PROGBITS;
        shd[nshd].flags  = SHF_ALLOC | SHF_WRITE;
        shd[nshd].addr   = c.got_base;
        shd[nshd].offset = got_file_off;
        shd[nshd].size   = got_size;
        shd[nshd].align  = 8;
        nshd++;
    }
    // PT_GNU_EH_FRAME -> .eh_frame_hdr, so the runtime unwinder (dl_iterate_phdr /
    // backtrace) and gdb can find the binary-search FDE index.
    if (ehh_any) {
        segs[nseg].type = PT_GNU_EH_FRAME;
        segs[nseg].flags = PF_R;
        segs[nseg].vaddr = ehh_lo;
        segs[nseg].file_off = ehh_lo - base;
        segs[nseg].file_size = ehh_hi - ehh_lo;
        segs[nseg].mem_size = ehh_hi - ehh_lo;
        segs[nseg].align = 4;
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
        put_u32(&out, segs[sgi].type);
        put_u32(&out, segs[sgi].flags);
        put_u64(&out, segs[sgi].file_off);
        put_u64(&out, segs[sgi].vaddr);
        put_u64(&out, segs[sgi].vaddr);          // p_paddr
        put_u64(&out, segs[sgi].file_size);
        put_u64(&out, segs[sgi].mem_size);
        put_u64(&out, segs[sgi].align);          // p_align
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

    // ---- write GOT payload at its compact (page-aligned) file offset ----
    // Each slot is an 8-byte little-endian absolute address (the symbol's S).
    if (c.got.len) {
        while (out.len < got_file_off) CM_VEC_PUSH(&out, uint8_t, 0);
        for (size_t i = 0; i < c.got.len; i++) {
            uint64_t sv = CM_VEC_AT(&c.got, ld_got_slot, i).value;
            put_u64(&out, sv);
        }
    }

    // ---- write the section header table + .shstrtab ----------------------
    // A descriptive section table (NULL + class sections + .got + .shstrtab) so
    // that section-header-based readers parse the image like lld's output. The
    // program headers above remain the load-bearing structure for execution.
    {
        // Build .shstrtab: leading NUL, then each section name, then ".shstrtab".
        cm_vec shstr; cm_vec_init(&shstr, sizeof(uint8_t), arena);
        CM_VEC_PUSH(&shstr, uint8_t, 0);
        uint32_t name_off[LD_CLASS_BSS + 5];
        for (size_t i = 0; i < nshd; i++) {
            name_off[i] = (uint32_t)shstr.len;
            for (const char *p = shd[i].name; *p; p++) CM_VEC_PUSH(&shstr, uint8_t, (uint8_t)*p);
            CM_VEC_PUSH(&shstr, uint8_t, 0);
        }
        uint32_t shstr_name = (uint32_t)shstr.len;
        for (const char *p = ".shstrtab"; *p; p++) CM_VEC_PUSH(&shstr, uint8_t, (uint8_t)*p);
        CM_VEC_PUSH(&shstr, uint8_t, 0);

        // Emit .shstrtab payload; record its file offset.
        uint64_t shstrtab_off = out.len;
        for (size_t i = 0; i < shstr.len; i++)
            CM_VEC_PUSH(&out, uint8_t, CM_VEC_AT(&shstr, uint8_t, i));

        // Section header table must be 8-byte aligned.
        while (out.len % 8) CM_VEC_PUSH(&out, uint8_t, 0);
        uint64_t shoff = out.len;
        uint16_t shnum = (uint16_t)(nshd + 2);          // +NULL +.shstrtab
        uint16_t shstrndx = (uint16_t)(nshd + 1);

        // [0] NULL section header.
        for (int i = 0; i < (int)sizeof(Elf64_Shdr); i++) CM_VEC_PUSH(&out, uint8_t, 0);
        // [1..nshd] the loaded sections.
        for (size_t i = 0; i < nshd; i++) {
            put_u32(&out, name_off[i]);
            put_u32(&out, shd[i].type);
            put_u64(&out, shd[i].flags);
            put_u64(&out, shd[i].addr);
            put_u64(&out, shd[i].offset);
            put_u64(&out, shd[i].size);
            put_u32(&out, 0);                 // sh_link
            put_u32(&out, 0);                 // sh_info
            put_u64(&out, shd[i].align);
            put_u64(&out, 0);                 // sh_entsize
        }
        // [shstrndx] the .shstrtab section header.
        put_u32(&out, shstr_name);
        put_u32(&out, SHT_STRTAB);
        put_u64(&out, 0);                     // flags
        put_u64(&out, 0);                     // addr (non-alloc)
        put_u64(&out, shstrtab_off);
        put_u64(&out, (uint64_t)shstr.len);
        put_u32(&out, 0);
        put_u32(&out, 0);
        put_u64(&out, 1);                     // align
        put_u64(&out, 0);

        // Backpatch e_shoff / e_shnum / e_shstrndx in the ehdr.
        uint8_t *od = (uint8_t *)out.data;
        for (int i = 0; i < 8; i++) od[40 + i] = (uint8_t)(shoff >> (8 * i));  // e_shoff
        od[60] = (uint8_t)shnum; od[61] = (uint8_t)(shnum >> 8);               // e_shnum
        od[62] = (uint8_t)shstrndx; od[63] = (uint8_t)(shstrndx >> 8);         // e_shstrndx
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
