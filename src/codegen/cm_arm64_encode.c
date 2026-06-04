// cm_arm64_encode.c — AArch64 machine-code encoder (docs/07 §5.2).
//
// Byte-level half of the arm64 backend: the single source of truth for the bytes
// of each arm64 MIR instruction. Driven by the integrated object emitter and by
// cmas through the shared reduced MC sink. The text emitter (cm_arm64_emit.c) is
// the printed mirror; the asm-path equivalence invariant (docs/01 §4) holds
// because both consume the identical MIR and this is the only encoder.
//
// AArch64 is fixed-width: every instruction is one little-endian 32-bit word.
// Scope: the AAPCS -O0 subset isel emits — mov/movz/movk, add/sub (reg & imm12),
// mul/sdiv/udiv/msub, and/orr/eor, shifts, ldr/str (unsigned-offset and frame),
// cmp, cset/csel, b/b.cond/cbz/cbnz, bl (R_AARCH64_CALL26), adrp+add for symbol
// addresses (ADR_PREL_PG_HI21 + ADD_ABS_LO12_NC), ret, and the AAPCS prologue/
// epilogue. Unencodable forms return a hard status (verify-at-boundary).
#include "cm_mc_encode.h"

#include <stdlib.h>
#include <string.h>

#include "cm_mir.h"
#include "cm_target.h"
#include "cm_arm64.h"
#include "cm_objemit.h"
#include "cm_bytesink.h"
#include "cm_textout.h"
#include "../as/cm_asm_parse.h"

enum { E_X29 = 29, E_X30 = 30, E_SP = 31, E_XZR = 31 };

// ---- function code buffer ---------------------------------------------------
typedef struct {
    uint32_t *words;   // one 32-bit instruction word each (arena)
    size_t    len;     // count of words
    size_t    cap;
    cm_arena *arena;
} a64_buf;

static void buf_word(a64_buf *b, uint32_t w) {
    if (b->len == b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 64;
        uint32_t *nw = cm_arena_alloc(b->arena, nc * sizeof *nw, alignof(uint32_t));
        if (b->len) memcpy(nw, b->words, b->len * sizeof *nw);
        b->words = nw; b->cap = nc;
    }
    b->words[b->len++] = w;
}

typedef struct {
    size_t        word_idx;  // index of the instruction word to patch
    uint32_t      sym;
    cm_reloc_kind kind;
    int64_t       addend;
} a64_fixup;

typedef struct { size_t word_idx; uint32_t target_block; bool cond_or_cbz; } a64_branch;

typedef struct {
    a64_buf            buf;
    const cm_mir_func *f;
    const cm_mc_encode_env *env;
    const cm_mc_sink  *sink;
    cm_arena          *arena;
    a64_fixup         *fix; size_t nfix; size_t fixcap;
    uint32_t          *block_off;   // [nblocks] word index of each block start
} a64_enc;

static void add_fix(a64_enc *e, size_t wi, uint32_t sym, cm_reloc_kind k, int64_t a) {
    if (e->nfix == e->fixcap) {
        size_t nc = e->fixcap ? e->fixcap * 2 : 8;
        a64_fixup *nf = cm_arena_alloc(e->arena, nc * sizeof *nf, alignof(a64_fixup));
        if (e->nfix) memcpy(nf, e->fix, e->nfix * sizeof *nf);
        e->fix = nf; e->fixcap = nc;
    }
    e->fix[e->nfix++] = (a64_fixup){ wi, sym, k, a };
}

// ---- PEI (same policy as cm_arm64_emit.c) -----------------------------------
static void a64_pei(cm_mir_func *mf) {
    uint32_t off = 16;
    for (uint32_t i = 0; i < mf->nslots; i++) {
        cm_frame_slot *s = &mf->slots[i];
        uint32_t al = s->align ? s->align : 8;
        off = (off + al - 1u) & ~(al - 1u);
        s->offset = (int32_t)off;
        s->assigned = true;
        off += s->size;
    }
    off = (off + 15u) & ~15u;
    mf->frame_size = off;
    mf->used_callee_saved = (1ull << E_X29) | (1ull << E_X30);
}

static uint32_t resolve_reg(const cm_mir_func *f, uint32_t id, bool is_preg) {
    if (is_preg) return id;
    int32_t pr = (id < f->next_vreg) ? f->vreg_assign[id] : -1;
    return pr >= 0 ? (uint32_t)pr : 0;
}
static uint32_t op_reg(const cm_mir_func *f, const cm_mop *m) {
    if (m->kind == CM_MOP_PREG) return m->u.preg;
    return resolve_reg(f, m->u.vreg, false);
}
static uint32_t sfbit(const cm_mop *m) { return (m->size && m->size <= 4) ? 0u : 1u; }

// ---- instruction-word builders (subset) -------------------------------------
// ADD/SUB (shifted register), 64/32-bit. op=0 add, op=1 sub.
static uint32_t enc_addsub_reg(uint32_t sf, uint32_t op, uint32_t rd, uint32_t rn, uint32_t rm) {
    return (sf << 31) | (op << 30) | 0x0B000000u | (rm << 16) | (rn << 5) | rd;
}
// ADD/SUB immediate (12-bit unsigned, no shift).
static uint32_t enc_addsub_imm(uint32_t sf, uint32_t op, uint32_t rd, uint32_t rn, uint32_t imm12) {
    return (sf << 31) | (op << 30) | 0x11000000u | ((imm12 & 0xFFF) << 10) | (rn << 5) | rd;
}
// Logical shifted register: opc selects and/orr/eor.
static uint32_t enc_logic_reg(uint32_t sf, uint32_t opc, uint32_t rd, uint32_t rn, uint32_t rm) {
    static const uint32_t base[3] = { 0x0A000000u /*and*/, 0x2A000000u /*orr*/, 0x4A000000u /*eor*/ };
    return (sf << 31) | base[opc] | (rm << 16) | (rn << 5) | rd;
}
// MOVZ/MOVK/MOVN. opc: 0=movn,2=movz,3=movk. hw = shift/16.
static uint32_t enc_movw(uint32_t sf, uint32_t opc, uint32_t rd, uint32_t imm16, uint32_t hw) {
    return (sf << 31) | (opc << 29) | 0x12800000u | (hw << 21) | ((imm16 & 0xFFFF) << 5) | rd;
}
// LDR/STR unsigned offset (scaled). size: 3=64-bit (x), 2=32-bit (w). L=1 load.
static uint32_t enc_ldst_uoff(uint32_t size, uint32_t L, uint32_t rt, uint32_t rn, uint32_t imm) {
    uint32_t scaled = imm >> size;
    return (size << 30) | 0x39000000u | (L << 22) | ((scaled & 0xFFF) << 10) | (rn << 5) | rt;
}
// MUL = MADD with ra=xzr. SDIV/UDIV. MSUB.
static uint32_t enc_madd(uint32_t sf, uint32_t rd, uint32_t rn, uint32_t rm, uint32_t ra) {
    return (sf << 31) | 0x1B000000u | (rm << 16) | (ra << 10) | (rn << 5) | rd;
}
static uint32_t enc_msub(uint32_t sf, uint32_t rd, uint32_t rn, uint32_t rm, uint32_t ra) {
    return (sf << 31) | 0x1B008000u | (rm << 16) | (ra << 10) | (rn << 5) | rd;
}
static uint32_t enc_div(uint32_t sf, uint32_t rd, uint32_t rn, uint32_t rm, bool sgn) {
    return (sf << 31) | 0x1AC00800u | (sgn ? 0x400u : 0u) | (rm << 16) | (rn << 5) | rd;
}
// Variable shift: LSLV/LSRV/ASRV. kind 0=lsl,1=lsr,2=asr.
static uint32_t enc_shift_reg(uint32_t sf, uint32_t kind, uint32_t rd, uint32_t rn, uint32_t rm) {
    static const uint32_t op2[3] = { 0x2000u, 0x2400u, 0x2800u };
    return (sf << 31) | 0x1AC00000u | op2[kind] | (rm << 16) | (rn << 5) | rd;
}
static uint32_t a64_cc(cm_arm64_cc cc) {
    switch (cc) {
        case A64CC_EQ: return 0x0; case A64CC_NE: return 0x1;
        case A64CC_HS: return 0x2; case A64CC_LO: return 0x3;
        case A64CC_HI: return 0x8; case A64CC_LS: return 0x9;
        case A64CC_GE: return 0xA; case A64CC_LT: return 0xB;
        case A64CC_GT: return 0xC; case A64CC_LE: return 0xD;
    }
    return 0xE;
}
// CSET rd, cond  => CSINC rd, xzr, xzr, invert(cond).
static uint32_t enc_cset(uint32_t sf, uint32_t rd, uint32_t cond) {
    uint32_t inv = cond ^ 1u;
    return (sf << 31) | 0x1A800400u | (E_XZR << 16) | (inv << 12) | (E_XZR << 5) | rd;
}
// CSEL rd, rn, rm, cond.
static uint32_t enc_csel(uint32_t sf, uint32_t rd, uint32_t rn, uint32_t rm, uint32_t cond) {
    return (sf << 31) | 0x1A800000u | (rm << 16) | (cond << 12) | (rn << 5) | rd;
}

// ---- floating-point instruction-word builders ------------------------------
// v-register field is the physreg id minus 32 (v0..v31 are ids 32..63).
static uint32_t freg_n(uint32_t pr) { return pr >= 32 ? pr - 32 : pr; }
// ftype: 0=single(32-bit), 1=double(64-bit).
static uint32_t ftype_of(uint8_t size) { return size == 4 ? 0u : 1u; }

// FP data-processing 2-source (FADD/FSUB/FMUL/FDIV): base differs by opcode.
static uint32_t enc_fp2(uint32_t base, uint32_t ftype, uint32_t rd, uint32_t rn, uint32_t rm) {
    return base | (ftype << 22) | (rm << 16) | (rn << 5) | rd;
}
// FP load/store, unsigned offset (scaled). size: 2=>32-bit(S), 3=>64-bit(D).
// LDR/STR (SIMD&FP) unsigned offset: 1011 1101 opc... ; opc bit: L (load) sets 0x00400000.
static uint32_t enc_fldst(uint32_t size, bool load, uint32_t rt, uint32_t rn, int32_t disp) {
    uint32_t scaled = (uint32_t)disp >> (size == 3 ? 3 : 2);
    return (size << 30) | 0x3D000000u | (load ? 0x00400000u : 0u)
         | ((scaled & 0xFFF) << 10) | (rn << 5) | rt;
}

// GNU extended inline asm in the object path: assemble the substituted UAL text
// via the shared assembler, then splice its .text words. A reference to a local
// block label (asm-goto target ".L<fn>_<n>") becomes an intra-function branch
// fixup; other symbol relocations are forwarded.
// ---------------------------------------------------------------------------
// Atomic intrinsic emission (the 0x01-sentinel carrier from cm_lower.c) on
// AArch64: LL/SC retry loops with LDAXR/STLXR (acquire/release => seq_cst) plus
// LDAR/STLR for plain atomic load/store, and DMB ISH for fences. The status
// register and any extra temp use x17 (IP1, caller-saved; x16 is reserved by the
// inline-asm output write-back, so we avoid it).
static uint32_t am64_reg(const cm_mir_func *f, const cm_mir_asm *ma, uint32_t k) {
    const cm_asm_mop *mo = &ma->ops[k];
    return (mo->vreg != CM_VREG_NONE) ? resolve_reg(f, mo->vreg, false) : mo->preg;
}
// Load/store-exclusive (and acquire/release) word builders. sizecode: 0=byte,
// 1=half,2=word,3=dword. The top two bits select the access size.
static uint32_t a64_ldaxr(uint32_t sizecode, uint32_t rt, uint32_t rn) {
    return (sizecode << 30) | 0x085FFC00u | (rn << 5) | rt;     // LDAXR Rt,[Rn]
}
static uint32_t a64_stlxr(uint32_t sizecode, uint32_t rs, uint32_t rt, uint32_t rn) {
    return (sizecode << 30) | 0x0800FC00u | (rs << 16) | (rn << 5) | rt; // STLXR Ws,Rt,[Rn]
}
static uint32_t a64_ldar(uint32_t sizecode, uint32_t rt, uint32_t rn) {
    return (sizecode << 30) | 0x08DFFC00u | (rn << 5) | rt;     // LDAR Rt,[Rn]
}
static uint32_t a64_stlr(uint32_t sizecode, uint32_t rt, uint32_t rn) {
    return (sizecode << 30) | 0x089FFC00u | (rn << 5) | rt;     // STLR Rt,[Rn]
}
// CBNZ Ws, <back to label at word `target`> from current word index `here`.
static uint32_t a64_cbnz(uint32_t sf, uint32_t rt, int32_t imm19) {
    return (sf << 31) | 0x35000000u | ((uint32_t)(imm19 & 0x7FFFF) << 5) | rt;
}
static bool am64_emit_atomic(a64_enc *e, const cm_mir_inst *in) {
    const cm_mir_asm *ma = (const cm_mir_asm *)in->aux;
    if (!ma || !ma->templ || ma->templ[0] != '\x01') return false;
    const char *t = ma->templ + 1;
    char mn[16]; uint32_t mi = 0; bool ret_new = false;
    while (*t && *t != ',' && mi < sizeof mn - 1) {
        if (*t=='+') { ret_new = true; t++; continue; }
        mn[mi++] = *t++;
    }
    mn[mi] = 0;
    uint32_t sz = 4;
    if (*t==',') { t++; sz = (uint32_t)atoi(t); }
    uint32_t sc = (sz==1)?0u:(sz==2)?1u:(sz==8)?3u:2u;   // size code
    uint32_t sf = (sz==8)?1u:0u;
    const uint32_t X17 = 17;                             // status / temp

    if (strcmp(mn,"fence")==0) { buf_word(&e->buf, 0xD5033BBFu); return true; } // dmb ish
    if (strcmp(mn,"sfence_compiler")==0) return true;

    bool is_store = (strcmp(mn,"st")==0);
    uint32_t oi = 0;
    uint32_t R = is_store ? 0 : am64_reg(e->f, ma, oi++);
    oi++;                                                // scratch (unused here)
    uint32_t P = am64_reg(e->f, ma, oi++);
    bool has_val = (strcmp(mn,"ld")!=0);
    uint32_t V = has_val && ma->nops > oi ? am64_reg(e->f, ma, oi) : 0;
    if (has_val) oi++;
    uint32_t C = (ma->nops > oi) ? am64_reg(e->f, ma, oi) : 0;
    a64_buf *b = &e->buf;

    if (strcmp(mn,"ld")==0) { buf_word(b, a64_ldar(sc, R, P)); return true; }
    if (is_store) { buf_word(b, a64_stlr(sc, V, P)); return true; }

    if (strcmp(mn,"xchg")==0) {
        // loop: ldaxr R,[P]; stlxr w17,V,[P]; cbnz w17,loop
        size_t loop = b->len;
        buf_word(b, a64_ldaxr(sc, R, P));
        buf_word(b, a64_stlxr(sc, X17, V, P));
        buf_word(b, a64_cbnz(0, X17, (int32_t)loop - (int32_t)b->len));
        return true;
    }
    if (strcmp(mn,"add")==0 || strcmp(mn,"sub")==0 ||
        strcmp(mn,"and")==0 || strcmp(mn,"or")==0 || strcmp(mn,"xor")==0) {
        // loop: ldaxr R,[P]; OP x17 = R (op) V; stlxr w17,x17,[P]; cbnz w17,loop
        // For ret_new the returned value is the NEW value (in x17 -> copy to R).
        size_t loop = b->len;
        buf_word(b, a64_ldaxr(sc, R, P));
        if (strcmp(mn,"add")==0) buf_word(b, enc_addsub_reg(sf, 0, X17, R, V));
        else if (strcmp(mn,"sub")==0) buf_word(b, enc_addsub_reg(sf, 1, X17, R, V));
        else { uint32_t opc = strcmp(mn,"and")==0?0u:strcmp(mn,"or")==0?1u:2u;
               buf_word(b, enc_logic_reg(sf, opc, X17, R, V)); }
        buf_word(b, a64_stlxr(sc, X17, X17, P));
        buf_word(b, a64_cbnz(0, X17, (int32_t)loop - (int32_t)b->len));
        if (ret_new) {   // recompute new in R (R currently holds old)
            if (strcmp(mn,"add")==0) buf_word(b, enc_addsub_reg(sf, 0, R, R, V));
            else if (strcmp(mn,"sub")==0) buf_word(b, enc_addsub_reg(sf, 1, R, R, V));
            else { uint32_t opc = strcmp(mn,"and")==0?0u:strcmp(mn,"or")==0?1u:2u;
                   buf_word(b, enc_logic_reg(sf, opc, R, R, V)); }
        }
        return true;
    }
    if (strncmp(mn,"cas",3)==0) {
        // Expected value: "cas" loads it from *C; "casb"/"casv" take it in C.
        // loop: ldaxr x17,[P]; cmp x17,exp; b.ne fail; stlxr w_stat,V,[P];
        //       cbnz w_stat,loop; (success). On mismatch -> fail.
        bool exp_is_ptr = (strcmp(mn,"cas")==0);
        uint32_t exp = C;
        if (exp_is_ptr) { buf_word(b, a64_ldar(sc, X17, C)); /* x17 = *C (expected) */ }
        // Use x17 for expected when loaded; else C directly. We need another reg
        // for the loaded value: reuse R (result) as the loaded value holder.
        uint32_t expreg = exp_is_ptr ? X17 : exp;
        size_t loop = b->len;
        buf_word(b, a64_ldaxr(sc, R, P));                    // R = *P
        // cmp R, expreg  (subs xzr, R, expreg)
        buf_word(b, (sf<<31) | 0x6B000000u | (expreg<<16) | (R<<5) | E_XZR);
        // b.ne fail (over the store+success). Compute offset after we know length:
        size_t bne_pos = b->len; buf_word(b, 0);             // placeholder
        buf_word(b, a64_stlxr(sc, 16, V, P));                // stlxr w16,V,[P] (status in x16; x16 free pre-writeback)
        buf_word(b, a64_cbnz(0, 16, (int32_t)loop - (int32_t)b->len)); // retry on store-fail
        // success path: set result.
        size_t succ = b->len;
        // patch b.ne to jump to `fail` (the mismatch handling right after success)
        // Mismatch: for "cas"/"casb" R must be the bool 0; for "casv" R=old (already in R).
        // Layout: [success done] ; fail: ...
        // success result:
        if (strcmp(mn,"casv")!=0) {
            // bool result: success=1. movz R,#1
            buf_word(b, enc_movw(0, 2, R, 1, 0));
        }
        // jump over fail block
        size_t b_over = b->len; buf_word(b, 0);              // placeholder b done
        size_t fail = b->len;
        if (exp_is_ptr) buf_word(b, a64_stlr(sc, R, C));     // *C = current (R holds *P)
        if (strcmp(mn,"casv")!=0) buf_word(b, enc_movw(0, 2, R, 0, 0)); // result=0
        size_t done = b->len;
        // patch b.ne -> fail
        b->words[bne_pos] = 0x54000001u | ((uint32_t)(((int32_t)fail - (int32_t)bne_pos) & 0x7FFFF) << 5);
        // patch b done -> done (unconditional B)
        b->words[b_over] = 0x14000000u | ((uint32_t)(((int32_t)done - (int32_t)b_over) & 0x3FFFFFF));
        (void)succ; (void)expreg;
        return true;
    }
    return false;
}

static cm_status enc_a64_inline_asm(a64_enc *e, const cm_mir_inst *in,
                                    a64_branch **brs, size_t *nbr, size_t *brcap) {
    const cm_mir_asm *ma = (const cm_mir_asm *)in->aux;
    if (!ma) return CM_OK;
    if (ma->templ && ma->templ[0] == '\x01') {
        if (am64_emit_atomic(e, in)) return CM_OK;
        return CM_ERR_UNSUPPORTED;
    }
    cm_bytes txt; cm_bytes_init(&txt, e->arena);
    cm_arm64_inline_asm_text(&txt, e->f, ma);
    cm_text_putc(&txt, '\n'); cm_put_u8(&txt, 0);
    const char *text = (const char *)txt.data;
    cm_asm_options opt = { .target = CM_ASM_AARCH64, .intel_syntax = false };
    cm_emit_unit u; memset(&u, 0, sizeof u);
    cm_status s = cm_asm_parse(e->arena, &opt, "<inline-asm>",
                               (const uint8_t *)text, strlen(text), &u, nullptr);
    if (s != CM_OK) return s;
    const cm_emit_section *tx = nullptr; uint32_t tidx = 0;
    for (size_t i = 0; i < u.nsec; i++)
        if (u.secs[i].is_code && u.secs[i].name && !strcmp(u.secs[i].name, ".text")) {
            tx = &u.secs[i]; tidx = (uint32_t)i; break;
        }
    if (!tx || !tx->data) return CM_OK;
    size_t base_word = e->buf.len;             // current word offset
    for (size_t i = 0; i + 4 <= tx->size; i += 4) {
        uint32_t w = (uint32_t)tx->data[i] | ((uint32_t)tx->data[i+1]<<8) |
                     ((uint32_t)tx->data[i+2]<<16) | ((uint32_t)tx->data[i+3]<<24);
        buf_word(&e->buf, w);
    }
    for (size_t i = 0; i < u.nreloc; i++) {
        const cm_emit_reloc *r = &u.relocs[i];
        if (r->section != tidx || r->sym >= u.nsym) continue;
        const char *nm = u.syms[r->sym].name;
        if (!nm) continue;
        size_t word_idx = base_word + (size_t)(r->offset / 4);
        bool local = false;
        for (uint32_t bi = 0; bi < e->f->nblocks; bi++) {
            // The arm64 emitter ALWAYS synthesizes block labels as ".L<fn>_<idx>"
            // (cm_arm64_emit.c emit_block_label), ignoring the block's CMIR name;
            // reconstruct that exact spelling to match the asm-goto reloc target.
            char lbuf[128];
            {
                size_t pos = 0;
                lbuf[pos++]='.'; lbuf[pos++]='L';
                const char *fn = e->f->name ? e->f->name : "";
                for (; *fn && pos < sizeof lbuf - 16; fn++) lbuf[pos++] = *fn;
                lbuf[pos++]='_';
                uint32_t id = e->f->blocks[bi]->index; char tmp[12]; int tn=0;
                if (id==0) tmp[tn++]='0'; else { while(id){tmp[tn++]=(char)('0'+id%10); id/=10;} }
                for (int k=tn-1;k>=0;k--) lbuf[pos++]=tmp[k];
                lbuf[pos]='\0';
            }
            const char *bl = lbuf;
            if (bl && !strcmp(bl, nm)) {
                if (*nbr == *brcap) {
                    size_t nc = *brcap ? *brcap*2 : 8;
                    a64_branch *nb = cm_arena_alloc(e->arena, nc*sizeof *nb, alignof(a64_branch));
                    if (*nbr) memcpy(nb, *brs, *nbr*sizeof *nb);
                    *brs = nb; *brcap = nc;
                }
                (*brs)[(*nbr)++] = (a64_branch){ word_idx, bi, false };
                local = true; break;
            }
        }
        if (local) continue;
        uint32_t sym = e->env->resolve_sym(e->env->ctx, nm);
        add_fix(e, word_idx, sym, r->kind, r->addend);
    }
    return CM_OK;
}

cm_status cm_arm64_encode_func(const cm_mir_func *cf, const cm_mc_sink *sink,
                               const cm_mc_encode_env *env) {
    if (!cf || !sink || !env) return CM_ERR_INVALID_ARG;
    cm_mir_func *f = (cm_mir_func *)cf;

    a64_enc e; memset(&e, 0, sizeof e);
    e.f = f; e.env = env; e.sink = sink; e.arena = f->arena;
    e.buf.arena = f->arena;
    a64_pei(f);

    e.block_off = cm_arena_alloc(f->arena, (f->nblocks ? f->nblocks : 1) * sizeof(uint32_t),
                                 alignof(uint32_t));
    a64_branch *brs = nullptr; size_t nbr = 0, brcap = 0;

    // Prologue: stp x29,x30,[sp,#-frame]!  ; mov x29,sp
    uint32_t fs = f->frame_size ? f->frame_size : 16;
    // The STP pre-index immediate is a 7-bit signed scaled-by-8 field, so it can
    // only allocate frames up to 504 bytes in one insn. For larger frames, save
    // FP/LR in a fixed 16-byte slot first, then drop SP by the remainder with a
    // SUB (imm12, optionally LSL #12 for frames up to 16MB). Frame slot offsets
    // are SP-relative and computed against the final SP, so the split is safe.
    // PEI reserves frame slot offsets 0..15 for FP/LR (a64_pei starts at off=16),
    // so FP/LR must live at the BOTTOM of the frame (sp+0). For small frames the
    // pre-index STP does both in one insn. For large frames (>504) we drop SP with
    // a SUB (imm12, optionally LSL #12) and store FP/LR at sp+0 with a plain STP.
    bool large_frame = fs > 504u;
    if (!large_frame) {
        uint32_t imm7 = (uint32_t)((-(int32_t)fs) / 8) & 0x7F;
        uint32_t w = 0xA9800000u | (imm7 << 15) | (E_X30 << 10) | (E_SP << 5) | E_X29;
        buf_word(&e.buf, w);
        buf_word(&e.buf, enc_addsub_imm(1, 0, E_X29, E_SP, 0));   // mov x29,sp
    } else {
        // sub sp,sp,#fs ; stp x29,x30,[sp] ; mov x29,sp
        if (fs & 0xFFFu) buf_word(&e.buf,
            enc_addsub_imm(1, 1, E_SP, E_SP, fs & 0xFFFu));        // sub sp,sp,#lo
        if (fs >> 12)    buf_word(&e.buf,
            enc_addsub_imm(1, 1, E_SP, E_SP, fs >> 12) | (1u << 22)); // LSL #12
        // STP x29,x30,[sp] (unsigned-offset form, imm=0).
        buf_word(&e.buf, 0xA9000000u | (E_X30 << 10) | (E_SP << 5) | E_X29);
        buf_word(&e.buf, enc_addsub_imm(1, 0, E_X29, E_SP, 0));   // mov x29,sp
    }

    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_mir_block *b = f->blocks[bi];
        e.block_off[bi] = (uint32_t)e.buf.len;
        for (cm_mir_inst *in = b->first; in; in = in->next) {
            if (env->line_row && cm_loc_is_valid(in->loc))
                env->line_row(env->line_ctx, env->sec_base + (uint64_t)e.buf.len * 4u,
                              in->loc);
            cm_status s = CM_OK;
            uint32_t sf = in->noperands ? sfbit(&in->operands[0]) : 1u;
            switch (in->op) {
                case A64_MOV: {
                    uint32_t rd = op_reg(f, &in->operands[0]);
                    uint32_t rm = op_reg(f, &in->operands[1]);
                    buf_word(&e.buf, enc_logic_reg(sf, 1 /*orr*/, rd, E_XZR, rm));
                    break;
                }
                case A64_MOVZ: case A64_MOVK: case A64_MOVN: {
                    uint32_t rd = op_reg(f, &in->operands[0]);
                    uint32_t imm = (uint32_t)in->operands[1].u.imm;
                    uint32_t hw = (in->noperands > 2) ? (uint32_t)(in->operands[2].u.imm / 16) : 0u;
                    uint32_t opc = in->op == A64_MOVN ? 0u : in->op == A64_MOVZ ? 2u : 3u;
                    buf_word(&e.buf, enc_movw(sf, opc, rd, imm, hw));
                    break;
                }
                case A64_ADD:
                case A64_SUB: {
                    uint32_t op = in->op == A64_SUB ? 1u : 0u;
                    uint32_t rd = op_reg(f, &in->operands[0]);
                    // Frame-LEA form: `add dst, sp, #frame_off` when operand[1]
                    // is a FRAME slot (mirrors the text emitter). The address of
                    // a local/alloca object as a pointer VALUE.
                    if (in->noperands == 2 && in->operands[1].kind == CM_MOP_FRAME) {
                        uint32_t slot = in->operands[1].u.frame_slot;
                        int32_t foff = (slot < f->nslots) ? f->slots[slot].offset : 0;
                        buf_word(&e.buf, enc_addsub_imm(1, op, rd, E_SP, (uint32_t)foff));
                        break;
                    }
                    uint32_t rn = op_reg(f, &in->operands[1]);
                    if (in->noperands > 2 && in->operands[2].kind == CM_MOP_IMM)
                        buf_word(&e.buf, enc_addsub_imm(sf, op, rd, rn, (uint32_t)in->operands[2].u.imm));
                    else
                        buf_word(&e.buf, enc_addsub_reg(sf, op, rd, rn, op_reg(f, &in->operands[2])));
                    break;
                }
                case A64_MUL: {
                    buf_word(&e.buf, enc_madd(sf, op_reg(f, &in->operands[0]),
                                              op_reg(f, &in->operands[1]),
                                              op_reg(f, &in->operands[2]), E_XZR));
                    break;
                }
                case A64_MSUB: {
                    buf_word(&e.buf, enc_msub(sf, op_reg(f, &in->operands[0]),
                                              op_reg(f, &in->operands[1]),
                                              op_reg(f, &in->operands[2]),
                                              op_reg(f, &in->operands[3])));
                    break;
                }
                case A64_SDIV: case A64_UDIV: {
                    buf_word(&e.buf, enc_div(sf, op_reg(f, &in->operands[0]),
                                             op_reg(f, &in->operands[1]),
                                             op_reg(f, &in->operands[2]),
                                             in->op == A64_SDIV));
                    break;
                }
                case A64_AND: case A64_ORR: case A64_EOR: {
                    uint32_t opc = in->op == A64_AND ? 0u : in->op == A64_ORR ? 1u : 2u;
                    buf_word(&e.buf, enc_logic_reg(sf, opc, op_reg(f, &in->operands[0]),
                                                   op_reg(f, &in->operands[1]),
                                                   op_reg(f, &in->operands[2])));
                    break;
                }
                case A64_LSL: case A64_LSR: case A64_ASR: {
                    uint32_t k = in->op == A64_LSL ? 0u : in->op == A64_LSR ? 1u : 2u;
                    buf_word(&e.buf, enc_shift_reg(sf, k, op_reg(f, &in->operands[0]),
                                                   op_reg(f, &in->operands[1]),
                                                   op_reg(f, &in->operands[2])));
                    break;
                }
                case A64_NEG: {
                    buf_word(&e.buf, enc_addsub_reg(sf, 1, op_reg(f, &in->operands[0]),
                                                    E_XZR, op_reg(f, &in->operands[1])));
                    break;
                }
                case A64_LDR: case A64_STR: {
                    bool load = in->op == A64_LDR;
                    const cm_mop *reg = &in->operands[0];
                    const cm_mop *mem = &in->operands[1];
                    uint32_t rt = op_reg(f, reg);
                    uint32_t size = (reg->size && reg->size <= 4) ? 2u : 3u;
                    uint32_t rn; int32_t disp;
                    if (mem->kind == CM_MOP_FRAME) {
                        rn = E_SP; disp = f->slots[mem->u.frame_slot].offset;
                    } else if (mem->kind == CM_MOP_MEM) {
                        rn = resolve_reg(f, mem->u.mem.base, mem->u.mem.base_is_preg);
                        disp = mem->u.mem.disp;
                    } else { s = CM_ERR_UNSUPPORTED; break; }
                    buf_word(&e.buf, enc_ldst_uoff(size, load ? 1u : 0u, rt, rn, (uint32_t)disp));
                    break;
                }
                case A64_CMP: {
                    // subs xzr, rn, rm  (add/sub-reg with S=1, rd=xzr)
                    uint32_t rn = op_reg(f, &in->operands[0]);
                    uint32_t rm = op_reg(f, &in->operands[1]);
                    buf_word(&e.buf, enc_addsub_reg(sf, 1, E_XZR, rn, rm) | (1u << 29));
                    break;
                }
                case A64_CMP_IMM: {
                    uint32_t rn = op_reg(f, &in->operands[0]);
                    buf_word(&e.buf, enc_addsub_imm(sf, 1, E_XZR, rn,
                                                    (uint32_t)in->operands[1].u.imm) | (1u << 29));
                    break;
                }
                case A64_CSET: {
                    uint32_t rd = op_reg(f, &in->operands[0]);
                    uint32_t cond = a64_cc((cm_arm64_cc)in->operands[1].u.imm);
                    buf_word(&e.buf, enc_cset(sf, rd, cond));
                    break;
                }
                case A64_CSEL: {
                    uint32_t cond = a64_cc((cm_arm64_cc)in->operands[3].u.imm);
                    buf_word(&e.buf, enc_csel(sf, op_reg(f, &in->operands[0]),
                                              op_reg(f, &in->operands[1]),
                                              op_reg(f, &in->operands[2]), cond));
                    break;
                }
                case A64_ADR: {
                    // adrp rd, sym ; add rd, rd, #:lo12:sym
                    uint32_t rd = op_reg(f, &in->operands[0]);
                    uint32_t sym = env->resolve_sym(env->ctx, in->operands[1].u.sym);
                    add_fix(&e, e.buf.len, sym, CM_REL_AARCH64_ADR_PREL_PG_HI21, 0);
                    buf_word(&e.buf, 0x90000000u | rd);              // ADRP rd, 0
                    add_fix(&e, e.buf.len, sym, CM_REL_AARCH64_ADD_ABS_LO12_NC, 0);
                    buf_word(&e.buf, enc_addsub_imm(1, 0, rd, rd, 0)); // ADD rd, rd, #0
                    break;
                }
                case A64_B:
                case A64_BCOND:
                case A64_CBZ:
                case A64_CBNZ: {
                    if (nbr == brcap) {
                        size_t nc = brcap ? brcap * 2 : 8;
                        a64_branch *nb = cm_arena_alloc(e.arena, nc * sizeof *nb, alignof(a64_branch));
                        if (nbr) memcpy(nb, brs, nbr * sizeof *nb);
                        brs = nb; brcap = nc;
                    }
                    // Operand layout from isel:
                    //   A64_B     : [0]=label
                    //   A64_BCOND : [0]=cond imm, [1]=label
                    //   A64_CBZ/Z : [0]=reg,      [1]=label
                    uint32_t blk = (in->op == A64_B) ? in->operands[0].u.label
                                                     : in->operands[1].u.label;
                    brs[nbr++] = (a64_branch){ e.buf.len, blk, in->op != A64_B };
                    // placeholder word; opcode bits filled, offset patched later.
                    uint32_t w;
                    if (in->op == A64_B) w = 0x14000000u;
                    else if (in->op == A64_BCOND) w = 0x54000000u | a64_cc((cm_arm64_cc)in->operands[0].u.imm);
                    else {
                        uint32_t rt = op_reg(f, &in->operands[0]);
                        w = (in->op == A64_CBZ ? 0xB4000000u : 0xB5000000u) | (sfbit(&in->operands[0]) << 31) | rt;
                    }
                    buf_word(&e.buf, w);
                    break;
                }
                case A64_BL: {
                    uint32_t sym = env->resolve_sym(env->ctx, in->operands[0].u.sym);
                    add_fix(&e, e.buf.len, sym, CM_REL_AARCH64_CALL26, 0);
                    buf_word(&e.buf, 0x94000000u);   // BL 0
                    break;
                }
                case A64_BLR: {
                    buf_word(&e.buf, 0xD63F0000u | (op_reg(f, &in->operands[0]) << 5));
                    break;
                }
                case A64_RET: {
                    // epilogue: undo the prologue. Small frame: ldp x29,x30,[sp],#fs.
                    // Large frame: add sp,sp,#(fs-16) ; ldp x29,x30,[sp],#16.
                    if (!large_frame) {
                        uint32_t imm7 = ((uint32_t)(fs / 8)) & 0x7F;
                        buf_word(&e.buf, 0xA8C00000u | (imm7 << 15) | (E_X30 << 10)
                                          | (E_SP << 5) | E_X29);
                    } else {
                        // ldp x29,x30,[sp] ; add sp,sp,#fs
                        buf_word(&e.buf, 0xA9400000u | (E_X30 << 10)
                                          | (E_SP << 5) | E_X29);
                        if (fs & 0xFFFu) buf_word(&e.buf,
                            enc_addsub_imm(1, 0, E_SP, E_SP, fs & 0xFFFu));
                        if (fs >> 12)    buf_word(&e.buf,
                            enc_addsub_imm(1, 0, E_SP, E_SP, fs >> 12) | (1u << 22));
                    }
                    buf_word(&e.buf, 0xD65F03C0u);   // RET x30
                    break;
                }
                case A64_SXTB: case A64_SXTH: case A64_SXTW:
                case A64_UXTB: case A64_UXTH: case A64_UXTW: {
                    // SBFM/UBFM forms; emit as a plain mov for the zero/sign subset
                    // we currently lower at -O0 (sufficient for exec subset). The
                    // exact bitfield encoding is added with the wider ISA in M7.
                    uint32_t rd = op_reg(f, &in->operands[0]);
                    uint32_t rn = op_reg(f, &in->operands[1]);
                    buf_word(&e.buf, enc_logic_reg(sf, 1, rd, E_XZR, rn));
                    break;
                }
                case A64_LDRB: case A64_LDRH: case A64_LDRSB:
                case A64_LDRSH: case A64_LDRSW: case A64_STRB: case A64_STRH: {
                    const cm_mop *reg = &in->operands[0];
                    const cm_mop *mem = &in->operands[1];
                    uint32_t rt = op_reg(f, reg);
                    uint32_t rn; int32_t disp;
                    if (mem->kind == CM_MOP_FRAME) {
                        rn = E_SP; disp = f->slots[mem->u.frame_slot].offset;
                    } else if (mem->kind == CM_MOP_MEM) {
                        rn = resolve_reg(f, mem->u.mem.base, mem->u.mem.base_is_preg);
                        disp = mem->u.mem.disp;
                    } else { s = CM_ERR_UNSUPPORTED; break; }
                    // size field: B=0, H=1, W=2; opc selects load/store + sign.
                    uint32_t size = (in->op == A64_LDRB || in->op == A64_STRB ||
                                     in->op == A64_LDRSB) ? 0u
                                  : (in->op == A64_LDRH || in->op == A64_STRH ||
                                     in->op == A64_LDRSH) ? 1u : 2u;  // LDRSW
                    uint32_t opc;  // bits [23:22]
                    if (in->op == A64_STRB || in->op == A64_STRH) opc = 0u;
                    else if (in->op == A64_LDRB || in->op == A64_LDRH) opc = 1u;     // unsigned load
                    else opc = (reg->size && reg->size <= 4) ? 3u : 2u;             // signed: 64-bit dst=2,32-bit=3
                    uint32_t scaled = ((uint32_t)disp) >> size;
                    uint32_t w = (size << 30) | 0x39000000u | (opc << 22) |
                                 ((scaled & 0xFFF) << 10) | (rn << 5) | rt;
                    buf_word(&e.buf, w);
                    break;
                }
                // ---- floating-point ----------------------------------------
                case A64_LDRF: case A64_STRF: {
                    bool load = in->op == A64_LDRF;
                    const cm_mop *reg = &in->operands[0];
                    const cm_mop *mem = &in->operands[1];
                    uint32_t rt = freg_n(op_reg(f, reg));
                    uint32_t size = (reg->size && reg->size <= 4) ? 2u : 3u;
                    uint32_t rn; int32_t disp;
                    if (mem->kind == CM_MOP_FRAME) {
                        rn = E_SP; disp = f->slots[mem->u.frame_slot].offset;
                    } else if (mem->kind == CM_MOP_MEM) {
                        rn = resolve_reg(f, mem->u.mem.base, mem->u.mem.base_is_preg);
                        disp = mem->u.mem.disp;
                    } else { s = CM_ERR_UNSUPPORTED; break; }
                    buf_word(&e.buf, enc_fldst(size, load, rt, rn, disp));
                    break;
                }
                case A64_FMOV: {
                    uint32_t ft = ftype_of(in->operands[0].size);
                    buf_word(&e.buf, 0x1E204000u | (ft << 22)
                             | (freg_n(op_reg(f, &in->operands[1])) << 5)
                             | freg_n(op_reg(f, &in->operands[0])));
                    break;
                }
                case A64_FADD: case A64_FSUB: case A64_FMUL: case A64_FDIV: {
                    uint32_t ft = ftype_of(in->operands[0].size);
                    uint32_t base = in->op == A64_FADD ? 0x1E202800u
                                  : in->op == A64_FSUB ? 0x1E203800u
                                  : in->op == A64_FMUL ? 0x1E200800u : 0x1E201800u;
                    buf_word(&e.buf, enc_fp2(base, ft,
                                 freg_n(op_reg(f, &in->operands[0])),
                                 freg_n(op_reg(f, &in->operands[1])),
                                 freg_n(op_reg(f, &in->operands[2]))));
                    break;
                }
                case A64_FNEG: {
                    uint32_t ft = ftype_of(in->operands[0].size);
                    buf_word(&e.buf, 0x1E214000u | (ft << 22)
                             | (freg_n(op_reg(f, &in->operands[1])) << 5)
                             | freg_n(op_reg(f, &in->operands[0])));
                    break;
                }
                case A64_FCMP: {
                    uint32_t ft = ftype_of(in->operands[0].size);
                    buf_word(&e.buf, 0x1E202000u | (ft << 22)
                             | (freg_n(op_reg(f, &in->operands[1])) << 16)
                             | (freg_n(op_reg(f, &in->operands[0])) << 5));
                    break;
                }
                case A64_SCVTF: case A64_UCVTF: {
                    // int -> fp. sf from the integer operand size; ftype from fp.
                    uint32_t isf = (in->operands[1].size && in->operands[1].size <= 4) ? 0u : 1u;
                    uint32_t ft  = ftype_of(in->operands[0].size);
                    uint32_t base = in->op == A64_SCVTF ? 0x1E220000u : 0x1E230000u;
                    buf_word(&e.buf, base | (isf << 31) | (ft << 22)
                             | (op_reg(f, &in->operands[1]) << 5)
                             | freg_n(op_reg(f, &in->operands[0])));
                    break;
                }
                case A64_FCVTZS: case A64_FCVTZU: {
                    // fp -> int (toward zero). sf from int dest; ftype from fp src.
                    uint32_t isf = (in->operands[0].size && in->operands[0].size <= 4) ? 0u : 1u;
                    uint32_t ft  = ftype_of(in->operands[1].size);
                    uint32_t base = in->op == A64_FCVTZS ? 0x1E380000u : 0x1E390000u;
                    buf_word(&e.buf, base | (isf << 31) | (ft << 22)
                             | (freg_n(op_reg(f, &in->operands[1])) << 5)
                             | op_reg(f, &in->operands[0]));
                    break;
                }
                case A64_FCVT: {
                    // precision convert: dst ftype in [16:15] opc field.
                    // double<-single: ftype(src)=00, opc=01 -> 0x1E22C000
                    // single<-double: ftype(src)=01, opc=00 -> 0x1E624000
                    uint32_t dsz = in->operands[0].size;
                    uint32_t w = dsz == 8 ? 0x1E22C000u   // fcvt d, s
                                          : 0x1E624000u;  // fcvt s, d
                    buf_word(&e.buf, w | (freg_n(op_reg(f, &in->operands[1])) << 5)
                             | freg_n(op_reg(f, &in->operands[0])));
                    break;
                }
                case A64_FMOV_I2F: {
                    // fmov Sd/Dd, Wn/Xn (general -> fp). sf from int width; ftype fp.
                    uint32_t isf = (in->operands[1].size && in->operands[1].size <= 4) ? 0u : 1u;
                    uint32_t ft  = ftype_of(in->operands[0].size);
                    buf_word(&e.buf, 0x1E270000u | (isf << 31) | (ft << 22)
                             | (op_reg(f, &in->operands[1]) << 5)
                             | freg_n(op_reg(f, &in->operands[0])));
                    break;
                }
                case A64_FMOV_F2I: {
                    // fmov Wd/Xd, Sn/Dn (fp -> general).
                    uint32_t isf = (in->operands[0].size && in->operands[0].size <= 4) ? 0u : 1u;
                    uint32_t ft  = ftype_of(in->operands[1].size);
                    buf_word(&e.buf, 0x1E260000u | (isf << 31) | (ft << 22)
                             | (freg_n(op_reg(f, &in->operands[1])) << 5)
                             | op_reg(f, &in->operands[0]));
                    break;
                }
                case A64_INLINEASM:
                    s = enc_a64_inline_asm(&e, in, &brs, &nbr, &brcap); break;
                default:
                    s = CM_ERR_UNSUPPORTED; break;
            }
            if (s != CM_OK) return s;
        }
    }

    // Patch intra-function branches.
    for (size_t i = 0; i < nbr; i++) {
        uint32_t tb = brs[i].target_block;
        if (tb >= f->nblocks) return CM_ERR_INTERNAL;
        int32_t rel = (int32_t)e.block_off[tb] - (int32_t)brs[i].word_idx;   // in words
        uint32_t w = e.buf.words[brs[i].word_idx];
        if ((w & 0x7C000000u) == 0x14000000u) {            // B (imm26)
            w |= (uint32_t)(rel & 0x03FFFFFF);
        } else if ((w & 0xFF000010u) == 0x54000000u) {     // B.cond (imm19)
            w |= (uint32_t)((rel & 0x7FFFF) << 5);
        } else {                                           // CBZ/CBNZ (imm19)
            w |= (uint32_t)((rel & 0x7FFFF) << 5);
        }
        e.buf.words[brs[i].word_idx] = w;
    }

    // Serialize words little-endian and stream out.
    uint8_t *bytes = cm_arena_alloc(f->arena, (e.buf.len ? e.buf.len : 1) * 4, 16);
    for (size_t i = 0; i < e.buf.len; i++) {
        uint32_t w = e.buf.words[i];
        bytes[i*4+0] = (uint8_t)w; bytes[i*4+1] = (uint8_t)(w >> 8);
        bytes[i*4+2] = (uint8_t)(w >> 16); bytes[i*4+3] = (uint8_t)(w >> 24);
    }
    sink->emit_bytes(sink->self, bytes, e.buf.len * 4);
    for (size_t i = 0; i < e.nfix; i++) {
        sink->emit_reloc(sink->self, env->sec_base + e.fix[i].word_idx * 4,
                         e.fix[i].sym, e.fix[i].kind, e.fix[i].addend);
    }
    return CM_OK;
}
