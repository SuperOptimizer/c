// cm_ehframe.c — the .eh_frame / .eh_frame_hdr (DWARF CFI) producer.
//
// Reconstructs Call Frame Information from the backend's deterministic prologue
// (see cm_x86_encode.c enc_prologue / cm_arm64_encode.c). One CIE + one FDE per
// function; the FDE's CFA / saved-register / return-address rules advance in
// lock-step with the prologue's encoded instruction boundaries.
//
// Encoding choices (match gcc/clang -O0 .eh_frame for C, no LSDA/personality):
//   CIE augmentation "zR": one byte 'R' encoding => FDE pointers are
//   DW_EH_PE_pcrel|sdata4. CIE return_address_register = 16 (x86 RA col) /
//   30 (arm64 x30/LR). code_alignment_factor 1; data_alignment_factor -8 (x86)
//   / -8 (arm64).  No "P"/"L" (no personality / language-specific data).
//
// .eh_frame_hdr (version 1): a sorted binary-search table {initial_loc, fde}
// using DW_EH_PE_datarel|sdata4. The datarel value (target - hdr_base) is
// produced via a PC32 reloc with addend = the slot's byte offset within
// .eh_frame_hdr (see the long comment at build_eh_frame_hdr).
#include "cm_ehframe.h"

#include <string.h>

#include "cm_arena.h"
#include "cm_target.h"   // CM_ARCH_*
#include "cm_reloc.h"

// ---- growable byte buffer (arena) ------------------------------------------
typedef struct { uint8_t *data; size_t len, cap; cm_arena *arena; } ehbuf;

static void eh_reserve(ehbuf *b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2 : 256;
    while (nc < b->len + extra) nc *= 2;
    uint8_t *nb = cm_arena_alloc(b->arena, nc, 16);
    if (b->len) memcpy(nb, b->data, b->len);
    b->data = nb; b->cap = nc;
}
static void eh_u8(ehbuf *b, uint8_t v) { eh_reserve(b, 1); b->data[b->len++] = v; }
static void eh_u16(ehbuf *b, uint16_t v){ eh_u8(b,(uint8_t)v); eh_u8(b,(uint8_t)(v>>8)); }
static void eh_u32(ehbuf *b, uint32_t v){ for (int i=0;i<4;i++) eh_u8(b,(uint8_t)(v>>(i*8))); }
static void eh_str(ehbuf *b, const char *s){ size_t n=strlen(s)+1; eh_reserve(b,n); memcpy(b->data+b->len,s,n); b->len+=n; }
static void eh_uleb(ehbuf *b, uint64_t v){ do { uint8_t c=v&0x7Fu; v>>=7; if(v) c|=0x80u; eh_u8(b,c);} while(v); }
static void eh_sleb(ehbuf *b, int64_t v){ bool more=true; while(more){ uint8_t c=(uint8_t)(v&0x7F); v>>=7; if((v==0&&!(c&0x40))||(v==-1&&(c&0x40))) more=false; else c|=0x80u; eh_u8(b,c);} }

// ---- DWARF CFA opcodes -----------------------------------------------------
#define DW_CFA_advance_loc      0x40   // low 6 bits = delta (code units)
#define DW_CFA_offset           0x80   // low 6 bits = reg; uleb factored offset
#define DW_CFA_advance_loc1     0x02
#define DW_CFA_advance_loc2     0x03
#define DW_CFA_def_cfa          0x0c
#define DW_CFA_def_cfa_register 0x0d
#define DW_CFA_def_cfa_offset   0x0e
#define DW_CFA_nop              0x00

// DW_EH_PE encodings.
#define DW_EH_PE_omit     0xff
#define DW_EH_PE_uleb128  0x01
#define DW_EH_PE_sdata4   0x0b
#define DW_EH_PE_pcrel    0x10
#define DW_EH_PE_datarel  0x30

// DWARF register numbers.
//   x86-64: RA column 16; rbp = 6, rsp = 7.
//   arm64 : x0..x30 = 0..30 (LR/x30 = 30, FP/x29 = 29), sp = 31.
#define X86_RA_COL   16u
#define X86_DW_RBP    6u
#define X86_DW_RSP    7u
#define ARM_RA_COL   30u
#define ARM_DW_X29   29u
#define ARM_DW_SP    31u

// Internal X64_* (0..15, see cm_x86.h) -> System V DWARF register number.
static uint8_t x86_dwarf_reg(uint32_t internal) {
    static const uint8_t map[16] = {
        /*RAX*/0, /*RCX*/2, /*RDX*/1, /*RBX*/3, /*RSP*/7, /*RBP*/6, /*RSI*/4, /*RDI*/5,
        /*R8 */8, /*R9 */9, /*R10*/10,/*R11*/11,/*R12*/12,/*R13*/13,/*R14*/14,/*R15*/15 };
    return internal < 16 ? map[internal] : 0;
}

// Per-arch advance helper: code_alignment_factor is 1 (x86) or 4 (arm64), so the
// CFA program operand is `byte_delta / code_align`.
static void cfa_advance(ehbuf *b, uint32_t byte_delta, uint32_t code_align) {
    uint32_t d = byte_delta / code_align;
    if (d == 0) return;
    if (d < 0x40) { eh_u8(b, (uint8_t)(DW_CFA_advance_loc | d)); }
    else if (d < 0x100) { eh_u8(b, DW_CFA_advance_loc1); eh_u8(b, (uint8_t)d); }
    else { eh_u8(b, DW_CFA_advance_loc2); eh_u16(b, (uint16_t)d); }
}

// Length of a single x86 push (REX.B prefix for r8..r15).
static uint32_t x86_push_len(uint32_t internal) { return internal >= 8 ? 2u : 1u; }

// Build the per-function CFI program (the FDE body, sans header). data_align is
// negative; saved-register offsets are `(cfa - addr)/(-data_align)`.
static void build_cfi_program(ehbuf *p, const cm_eh_info *info, const cm_eh_func *fn) {
    if (info->arch == CM_ARCH_AARCH64) {
        // Prologue: stp x29,x30,[sp,#-fs]! ; mov x29,sp   (4 bytes each).
        // Initial CIE state: CFA = sp+0, RA in x30 (no rule needed).
        uint32_t fs = fn->frame_size ? fn->frame_size : 16;
        bool large = fs > 504u;
        // data_align = -8 => factored offset = byte_offset_from_cfa / 8.
        if (!large) {
            // After stp (advance 4): CFA = sp + fs; x29 @ cfa-fs, x30 @ cfa-(fs-8).
            cfa_advance(p, 4, 4);
            eh_u8(p, DW_CFA_def_cfa); eh_uleb(p, ARM_DW_SP); eh_uleb(p, fs);
            eh_u8(p, DW_CFA_offset | ARM_DW_X29); eh_uleb(p, fs / 8);
            eh_u8(p, DW_CFA_offset | ARM_RA_COL); eh_uleb(p, (fs - 8) / 8);
            // After mov x29,sp (advance 4): CFA = x29 + fs.
            cfa_advance(p, 4, 4);
            eh_u8(p, DW_CFA_def_cfa_register); eh_uleb(p, ARM_DW_X29);
        } else {
            // sub sp,#lo [; sub sp,#hi<<12]; stp x29,x30,[sp]; mov x29,sp.
            uint32_t ninsn = 0;
            if (fs & 0xFFFu) ninsn++;
            if (fs >> 12)    ninsn++;
            // After the SUB(s): CFA = sp + fs.
            cfa_advance(p, 4 * ninsn, 4);
            eh_u8(p, DW_CFA_def_cfa); eh_uleb(p, ARM_DW_SP); eh_uleb(p, fs);
            // After stp x29,x30,[sp] (advance 4): saves at cfa-fs / cfa-(fs-8).
            cfa_advance(p, 4, 4);
            eh_u8(p, DW_CFA_offset | ARM_DW_X29); eh_uleb(p, fs / 8);
            eh_u8(p, DW_CFA_offset | ARM_RA_COL); eh_uleb(p, (fs - 8) / 8);
            // After mov x29,sp (advance 4): CFA = x29 + fs.
            cfa_advance(p, 4, 4);
            eh_u8(p, DW_CFA_def_cfa_register); eh_uleb(p, ARM_DW_X29);
        }
        return;
    }

    // x86-64. Initial CIE state: CFA = rsp+8, RA @ cfa-8 (set in the CIE program).
    // Prologue bytes: push rbp(1); mov rsp,rbp(3); push csr*(1|2 ea); sub fs,rsp(7).
    // After push rbp (advance 1): CFA = rsp+16, rbp @ cfa-16.
    cfa_advance(p, 1, 1);
    eh_u8(p, DW_CFA_def_cfa_offset); eh_uleb(p, 16);
    eh_u8(p, DW_CFA_offset | X86_DW_RBP); eh_uleb(p, 2);  // 16/8
    // After mov rsp,rbp (advance 3): CFA = rbp + 16.
    cfa_advance(p, 3, 1);
    eh_u8(p, DW_CFA_def_cfa_register); eh_uleb(p, X86_DW_RBP);
    // Each callee-saved push: register saved below rbp. With CFA = rbp+16, the i-th
    // pushed csr lives at rbp - 8*(i+1) = cfa - (16 + 8*(i+1)).
    for (size_t i = 0; i < fn->ncsr; i++) {
        cfa_advance(p, x86_push_len(fn->csr[i]), 1);
        uint8_t dwreg = x86_dwarf_reg(fn->csr[i]);
        uint64_t factored = (16u + 8u * (uint32_t)(i + 1)) / 8u;
        if (dwreg < 0x40) { eh_u8(p, DW_CFA_offset | dwreg); eh_uleb(p, factored); }
        else { eh_u8(p, 0x05 /*DW_CFA_offset_extended*/); eh_uleb(p, dwreg); eh_uleb(p, factored); }
    }
    // The `sub fs,rsp` does not change the (rbp-based) CFA, so no CFI for it.
}

// ===========================================================================
// .eh_frame: CIE + per-function FDE.
// ===========================================================================
// Records where each FDE's `initial_location` field sits (for the pcrel reloc to
// .text) and the FDE's offset within .eh_frame (for the .eh_frame_hdr table).
typedef struct { uint64_t init_loc_off; uint64_t fde_off; uint64_t text_off; } fde_site;

static void pad_to_align(ehbuf *b, size_t align, uint8_t fill) {
    while (b->len % align != 0) eh_u8(b, fill);
}

static void build_eh_frame(ehbuf *b, const cm_eh_info *info,
                           fde_site *sites, cm_arena *arena) {
    (void)arena;
    bool a64 = info->arch == CM_ARCH_AARCH64;
    uint8_t ra_col   = a64 ? ARM_RA_COL : X86_RA_COL;
    // code_alignment_factor: 4 on arm64 (fixed 4-byte insns), 1 on x86.
    uint32_t code_align = a64 ? 4u : 1u;
    // data_alignment_factor: -8 (both: 8-byte slots, downward).
    int64_t data_align = -8;

    // ---- CIE ----
    size_t cie_len_pos = b->len;
    eh_u32(b, 0);                 // length placeholder
    size_t cie_after_len = b->len;
    eh_u32(b, 0);                 // CIE_id = 0
    eh_u8(b, 1);                  // version
    eh_str(b, "zR");              // augmentation: 'z' (aug data) + 'R' (FDE enc)
    eh_uleb(b, code_align);       // code_alignment_factor
    eh_sleb(b, data_align);       // data_alignment_factor
    eh_uleb(b, ra_col);           // return_address_register
    // augmentation data: length=1, FDE pointer encoding = pcrel|sdata4.
    eh_uleb(b, 1);
    eh_u8(b, (uint8_t)(DW_EH_PE_pcrel | DW_EH_PE_sdata4));
    // initial CFI program (CIE):
    if (a64) {
        // CFA = sp + 0; RA (x30) is in a register, no save rule yet.
        eh_u8(b, DW_CFA_def_cfa); eh_uleb(b, ARM_DW_SP); eh_uleb(b, 0);
    } else {
        // CFA = rsp + 8; RA @ cfa-8.
        eh_u8(b, DW_CFA_def_cfa); eh_uleb(b, X86_DW_RSP); eh_uleb(b, 8);
        eh_u8(b, DW_CFA_offset | X86_RA_COL); eh_uleb(b, 1);   // 8/8
    }
    pad_to_align(b, 4, DW_CFA_nop);   // CIE aligned to 4 (addr-size aligned ok)
    uint32_t cie_len = (uint32_t)(b->len - cie_after_len);
    b->data[cie_len_pos+0]=(uint8_t)cie_len; b->data[cie_len_pos+1]=(uint8_t)(cie_len>>8);
    b->data[cie_len_pos+2]=(uint8_t)(cie_len>>16); b->data[cie_len_pos+3]=(uint8_t)(cie_len>>24);

    // ---- one FDE per function ----
    for (size_t fi = 0; fi < info->nfunc; fi++) {
        const cm_eh_func *fn = &info->funcs[fi];
        size_t fde_len_pos = b->len;
        sites[fi].fde_off = b->len;
        eh_u32(b, 0);             // length placeholder
        size_t fde_after_len = b->len;
        // CIE_pointer: distance back to the CIE (this offset - cie start), nonzero.
        eh_u32(b, (uint32_t)(fde_after_len - cie_len_pos));
        // initial_location: pcrel sdata4 -> function start (reloc patches this).
        sites[fi].init_loc_off = b->len;
        sites[fi].text_off = fn->text_off;
        eh_u32(b, 0);             // PC-relative to .text+text_off (reloc)
        // address_range: function byte length.
        eh_u32(b, (uint32_t)fn->text_len);
        // augmentation data length (we declared 'z'): 0 bytes (no LSDA).
        eh_uleb(b, 0);
        // CFI program.
        ehbuf prog = { .arena = b->arena };
        build_cfi_program(&prog, info, fn);
        eh_reserve(b, prog.len); memcpy(b->data + b->len, prog.data, prog.len); b->len += prog.len;
        pad_to_align(b, 4, DW_CFA_nop);
        uint32_t fde_len = (uint32_t)(b->len - fde_after_len);
        b->data[fde_len_pos+0]=(uint8_t)fde_len; b->data[fde_len_pos+1]=(uint8_t)(fde_len>>8);
        b->data[fde_len_pos+2]=(uint8_t)(fde_len>>16); b->data[fde_len_pos+3]=(uint8_t)(fde_len>>24);
    }
    // Terminator: a zero-length entry (length = 0) ends .eh_frame.
    eh_u32(b, 0);
}

// ===========================================================================
// .eh_frame_hdr (version 1): binary-search table of {initial_loc, fde}.
// ===========================================================================
// Header:
//   u8  version = 1
//   u8  eh_frame_ptr_enc   = DW_EH_PE_pcrel | sdata4
//   u8  fde_count_enc      = DW_EH_PE_udata4 (0x03? -> use uleb? gcc uses udata4=0x03? )
//   u8  table_enc          = DW_EH_PE_datarel | sdata4
//   s4  eh_frame_ptr       (pcrel to .eh_frame)         [reloc: PC32 -> .eh_frame]
//   u4  fde_count
//   table[fde_count] of { s4 initial_loc, s4 fde }, both datarel to hdr base.
//
// datarel encoding means: value = target_VA - hdr_base_VA. We synthesize this
// with a PC32 reloc (S + A - P) where P = the slot's VA and A = the slot's byte
// offset within .eh_frame_hdr:  result = target_VA + slot_off - (hdr_base + slot_off)
//                                       = target_VA - hdr_base = datarel. QED.
// For eh_frame_ptr (pcrel), A = 0 and the target is the .eh_frame section symbol.
#define DW_EH_PE_udata4 0x03

typedef struct { uint64_t off; uint32_t target_kind; /*0=text,1=eh_frame*/
                 uint64_t text_off; uint64_t fde_off; int64_t addend; } hdr_reloc;

static void build_eh_frame_hdr(ehbuf *b, const cm_eh_info *info, const fde_site *sites,
                               hdr_reloc *hrel, size_t *out_nhrel) {
    size_t nh = 0;
    eh_u8(b, 1);   // version
    eh_u8(b, (uint8_t)(DW_EH_PE_pcrel | DW_EH_PE_sdata4));   // eh_frame_ptr_enc
    eh_u8(b, DW_EH_PE_udata4);                                // fde_count_enc
    eh_u8(b, (uint8_t)(DW_EH_PE_datarel | DW_EH_PE_sdata4));  // table_enc
    // eh_frame_ptr: pcrel -> .eh_frame + 0.
    hrel[nh++] = (hdr_reloc){ .off = b->len, .target_kind = 1, .addend = 0 };
    eh_u32(b, 0);
    eh_u32(b, (uint32_t)info->nfunc);   // fde_count
    // table entries (already sorted: funcs come in text_off order).
    for (size_t fi = 0; fi < info->nfunc; fi++) {
        // initial_location: datarel -> function start.
        hrel[nh++] = (hdr_reloc){ .off = b->len, .target_kind = 0,
                                  .text_off = sites[fi].text_off, .addend = (int64_t)b->len };
        eh_u32(b, 0);
        // fde address: datarel -> the FDE within .eh_frame.
        hrel[nh++] = (hdr_reloc){ .off = b->len, .target_kind = 2,
                                  .fde_off = sites[fi].fde_off, .addend = (int64_t)b->len };
        eh_u32(b, 0);
    }
    *out_nhrel = nh;
}

// ===========================================================================
// entry point
// ===========================================================================
cm_status cm_ehframe_emit(cm_arena *arena, const cm_eh_info *info,
                          const cm_dwarf_sink *sink) {
    if (!arena || !info || !sink) return CM_ERR_INVALID_ARG;
    if (info->nfunc == 0) return CM_OK;

    fde_site *sites = cm_arena_alloc(arena, info->nfunc * sizeof *sites, alignof(fde_site));

    ehbuf eh = { .arena = arena };
    build_eh_frame(&eh, info, sites, arena);

    ehbuf hdr = { .arena = arena };
    hdr_reloc *hrel = cm_arena_alloc(arena, (1 + 2 * info->nfunc) * sizeof *hrel,
                                     alignof(hdr_reloc));
    size_t nhrel = 0;
    build_eh_frame_hdr(&hdr, info, sites, hrel, &nhrel);

    // Register sections (ALLOC read-only => all emit flags false).
    cm_emit_section s;
    memset(&s, 0, sizeof s);
    s.name = ".eh_frame"; s.data = eh.data; s.size = eh.len; s.align = 8;
    uint32_t sec_eh = sink->add_section(sink->ctx, &s);

    memset(&s, 0, sizeof s);
    s.name = ".eh_frame_hdr"; s.data = hdr.data; s.size = hdr.len; s.align = 4;
    uint32_t sec_hdr = sink->add_section(sink->ctx, &s);

    uint32_t text_sym = sink->sym_for_text(sink->ctx);
    uint32_t eh_secsym = sink->sym_for_section(sink->ctx, sec_eh);

    // x86-64 uses PC32 (R_X86_64_PC32); aarch64 uses PREL32 (R_AARCH64_PREL32).
    cm_reloc_kind pcrel = (info->arch == CM_ARCH_AARCH64)
                            ? CM_REL_AARCH64_PREL32 : CM_REL_PC32;

    // FDE initial_location relocs: pcrel sdata4 -> .text + text_off.
    for (size_t fi = 0; fi < info->nfunc; fi++)
        sink->add_reloc(sink->ctx, sec_eh, sites[fi].init_loc_off, text_sym,
                        pcrel, (int64_t)sites[fi].text_off);

    // .eh_frame_hdr relocs (see build_eh_frame_hdr for the datarel trick).
    for (size_t i = 0; i < nhrel; i++) {
        const hdr_reloc *hr = &hrel[i];
        if (hr->target_kind == 1) {
            // eh_frame_ptr: pcrel -> .eh_frame section symbol + 0.
            sink->add_reloc(sink->ctx, sec_hdr, hr->off, eh_secsym, pcrel, 0);
        } else if (hr->target_kind == 0) {
            // table initial_loc: datarel via PC32 -> .text + text_off, addend slot_off.
            sink->add_reloc(sink->ctx, sec_hdr, hr->off, text_sym, pcrel,
                            (int64_t)hr->text_off + hr->addend);
        } else {
            // table fde ptr: datarel via PC32 -> .eh_frame section symbol + fde_off.
            sink->add_reloc(sink->ctx, sec_hdr, hr->off, eh_secsym, pcrel,
                            (int64_t)hr->fde_off + hr->addend);
        }
    }

    return CM_OK;
}
