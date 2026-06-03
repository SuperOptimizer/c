// cm_asm_parse.c — the cmas assembly parser + section/symbol state machine
// (docs/09 §3.2-§3.5). Lexes assembly text and builds a neutral cm_emit_unit:
// sections with accumulated bytes, a sorted-on-write symbol table, and the
// relocations that data/instruction operands request.
//
// This file owns the lexer, the directive set (§3.3), the data emitters, the
// symbol-attribute directives, and the two-pass label/fixup resolution. The
// instruction encoders mirror the codegen MC tables (the asm-path equivalence
// invariant, docs/01 §4): the same mnemonic + operands produce the same bytes
// the integrated emitter produces. We keep the parser target-locked per §3.1.
#include "cm_asm_parse.h"

#include <string.h>

#include "cm_arena.h"

// ---------------------------------------------------------------------------
// Growable section buffer + parser state.
// ---------------------------------------------------------------------------
typedef struct {
    char     *name;
    uint8_t  *data; size_t len; size_t cap;
    uint32_t  align;
    bool      is_code, is_writable, is_nobits;
} as_section;

typedef struct {
    char    *name;
    uint32_t section;     // CM_EMIT_UNDEF_SECTION if undefined
    uint64_t value;
    uint64_t size;
    cm_emit_bind bind;
    cm_emit_vis  vis;
    bool     is_func;
    bool     is_defined;
} as_symbol;

typedef struct {
    uint32_t      section;
    uint64_t      offset;
    char         *symname;     // resolved to index in pass 2
    cm_reloc_kind kind;
    int64_t       addend;
} as_fixup;

// Intra-section PC-relative branch to a (usually local) label, resolved after
// the whole file is parsed (the integrated emitter resolves these at encode
// time; cmas resolves them in a post-parse layout pass to the same bytes).
typedef enum {
    AS_BR_X86_REL32,   // patch a 4-byte little-endian rel32 at `patch_off`
    AS_BR_A64_B26,     // arm64 unconditional B: imm26 in low bits
    AS_BR_A64_COND19,  // arm64 B.cond / CBZ / CBNZ: imm19 at bits [23:5]
} as_branch_kind;

typedef struct {
    uint32_t       section;
    uint64_t       patch_off;   // offset of the field to patch within section data
    uint64_t       inst_off;    // offset of the instruction word (arm64) / next-inst base
    char          *target;      // label name
    as_branch_kind kind;
} as_branch;

typedef struct {
    cm_arena *arena;
    const cm_asm_options *opts;
    const char *filename;
    cm_diag_engine *diag;

    as_section *secs; size_t nsec; size_t seccap;
    as_symbol  *syms; size_t nsym; size_t symcap;
    as_fixup   *fixups; size_t nfix; size_t fixcap;
    as_branch  *brs;  size_t nbr;  size_t brcap;

    uint32_t  cur;        // current section index
    uint32_t  prev;       // .previous target
    bool      had_error;

    const char *p;        // cursor
    const char *end;
    uint32_t    line;
} as_state;

// ---- diagnostics (kept minimal; routes through diag if present) ------------
static void as_error(as_state *s, const char *msg) {
    s->had_error = true;
    (void)msg;   // a located cm_diag record is emitted by the driver wrapper;
                 // the parser records the failure and stops at statement bound.
}

// ---- small dynamic-array helpers -------------------------------------------
static uint32_t sec_new(as_state *s, const char *name, bool code, bool writ, bool nobits) {
    for (uint32_t i = 0; i < s->nsec; i++)
        if (strcmp(s->secs[i].name, name) == 0) return i;
    if (s->nsec == s->seccap) {
        size_t nc = s->seccap ? s->seccap * 2 : 8;
        as_section *ns = cm_arena_alloc(s->arena, nc * sizeof *ns, alignof(as_section));
        if (s->nsec) memcpy(ns, s->secs, s->nsec * sizeof *ns);
        s->secs = ns; s->seccap = nc;
    }
    as_section *sec = &s->secs[s->nsec];
    memset(sec, 0, sizeof *sec);
    sec->name = cm_arena_strdup(s->arena, name);
    sec->align = 1;
    sec->is_code = code; sec->is_writable = writ; sec->is_nobits = nobits;
    return (uint32_t)s->nsec++;
}

static void sec_put(as_state *s, const void *p, size_t n) {
    as_section *sec = &s->secs[s->cur];
    if (sec->len + n > sec->cap) {
        size_t nc = sec->cap ? sec->cap * 2 : 64;
        while (nc < sec->len + n) nc *= 2;
        uint8_t *nb = cm_arena_alloc(s->arena, nc, 16);
        if (sec->len) memcpy(nb, sec->data, sec->len);
        sec->data = nb; sec->cap = nc;
    }
    memcpy(sec->data + sec->len, p, n);
    sec->len += n;
}
static void sec_put_u8(as_state *s, uint8_t v) { sec_put(s, &v, 1); }
static void sec_put_le(as_state *s, uint64_t v, int n) {
    uint8_t b[8];
    for (int i = 0; i < n; i++) b[i] = (uint8_t)(v >> (8 * i));
    sec_put(s, b, (size_t)n);
}
static void sec_align(as_state *s, uint32_t a) {
    as_section *sec = &s->secs[s->cur];
    if (a > sec->align) sec->align = a;
    while (sec->len % a) sec_put_u8(s, 0);
}

static as_symbol *sym_lookup(as_state *s, const char *name) {
    for (size_t i = 0; i < s->nsym; i++)
        if (strcmp(s->syms[i].name, name) == 0) return &s->syms[i];
    return nullptr;
}
static as_symbol *sym_intern(as_state *s, const char *name) {
    as_symbol *y = sym_lookup(s, name);
    if (y) return y;
    if (s->nsym == s->symcap) {
        size_t nc = s->symcap ? s->symcap * 2 : 16;
        as_symbol *ns = cm_arena_alloc(s->arena, nc * sizeof *ns, alignof(as_symbol));
        if (s->nsym) memcpy(ns, s->syms, s->nsym * sizeof *ns);
        s->syms = ns; s->symcap = nc;
    }
    y = &s->syms[s->nsym++];
    memset(y, 0, sizeof *y);
    y->name = cm_arena_strdup(s->arena, name);
    y->section = CM_EMIT_UNDEF_SECTION;
    y->bind = CM_EMIT_BIND_GLOBAL;   // promoted to LOCAL if defined without .globl
    return y;
}

static void fixup_add(as_state *s, uint64_t off, const char *name,
                      cm_reloc_kind kind, int64_t addend) {
    if (s->nfix == s->fixcap) {
        size_t nc = s->fixcap ? s->fixcap * 2 : 16;
        as_fixup *nf = cm_arena_alloc(s->arena, nc * sizeof *nf, alignof(as_fixup));
        if (s->nfix) memcpy(nf, s->fixups, s->nfix * sizeof *nf);
        s->fixups = nf; s->fixcap = nc;
    }
    s->fixups[s->nfix++] = (as_fixup){ s->cur, off, cm_arena_strdup(s->arena, name),
                                       kind, addend };
}

static void branch_add(as_state *s, uint64_t patch_off, uint64_t inst_off,
                       const char *target, as_branch_kind kind) {
    if (s->nbr == s->brcap) {
        size_t nc = s->brcap ? s->brcap * 2 : 16;
        as_branch *nb = cm_arena_alloc(s->arena, nc * sizeof *nb, alignof(as_branch));
        if (s->nbr) memcpy(nb, s->brs, s->nbr * sizeof *nb);
        s->brs = nb; s->brcap = nc;
    }
    s->brs[s->nbr++] = (as_branch){ s->cur, patch_off, inst_off,
                                    cm_arena_strdup(s->arena, target), kind };
}

// ---------------------------------------------------------------------------
// Lexer helpers — line oriented; statements separated by newline or ';'.
// ---------------------------------------------------------------------------
static void skip_ws(as_state *s) { while (s->p < s->end && (*s->p == ' ' || *s->p == '\t')) s->p++; }
static void skip_to_eol(as_state *s) {
    while (s->p < s->end && *s->p != '\n' && *s->p != ';') {
        // A trailing comment (# or //) runs to the physical end of line; a ';'
        // inside it is comment text, not a statement separator.
        if (*s->p == '#' || (*s->p == '/' && s->p + 1 < s->end && s->p[1] == '/')) {
            while (s->p < s->end && *s->p != '\n') s->p++;
            return;
        }
        s->p++;
    }
}
// Skip to the physical end of line (newline), ignoring ';' — used for comments,
// where ';' is comment text rather than a statement separator.
static void skip_to_newline(as_state *s) {
    while (s->p < s->end && *s->p != '\n') s->p++;
}
static bool id_start(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '.'; }
static bool id_cont(int c) { return id_start(c) || (c >= '0' && c <= '9') || c == '$' || c == '@'; }

// Read an identifier/token into an arena string; returns nullptr if none.
static char *lex_ident(as_state *s) {
    skip_ws(s);
    if (s->p >= s->end || !id_start((unsigned char)*s->p)) return nullptr;
    const char *b = s->p;
    while (s->p < s->end && id_cont((unsigned char)*s->p)) s->p++;
    size_t n = (size_t)(s->p - b);
    char *r = cm_arena_alloc(s->arena, n + 1, 1);
    memcpy(r, b, n); r[n] = '\0';
    return r;
}

// Parse a signed integer literal (decimal/hex 0x). Returns false if none.
static bool lex_int(as_state *s, int64_t *out) {
    skip_ws(s);
    const char *b = s->p;
    bool neg = false;
    if (s->p < s->end && (*s->p == '-' || *s->p == '+')) { neg = *s->p == '-'; s->p++; }
    if (s->p >= s->end || (*s->p < '0' || *s->p > '9')) { s->p = b; return false; }
    int64_t v = 0;
    if (s->p + 1 < s->end && s->p[0] == '0' && (s->p[1] == 'x' || s->p[1] == 'X')) {
        s->p += 2;
        while (s->p < s->end) {
            char c = *s->p; int d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else break;
            v = v * 16 + d; s->p++;
        }
    } else {
        while (s->p < s->end && *s->p >= '0' && *s->p <= '9') { v = v * 10 + (*s->p - '0'); s->p++; }
    }
    *out = neg ? -v : v;
    return true;
}

// Parse a quoted string literal with C escapes into an arena buffer; sets *len.
static char *lex_string(as_state *s, size_t *len) {
    skip_ws(s);
    if (s->p >= s->end || *s->p != '"') return nullptr;
    s->p++;
    size_t cap = 16, n = 0;
    char *buf = cm_arena_alloc(s->arena, cap, 1);
    while (s->p < s->end && *s->p != '"') {
        char c = *s->p++;
        if (c == '\\' && s->p < s->end) {
            char e = *s->p++;
            switch (e) {
                case 'n': c = '\n'; break; case 't': c = '\t'; break;
                case 'r': c = '\r'; break; case '0': c = '\0'; break;
                case '\\': c = '\\'; break; case '"': c = '"'; break;
                default: c = e; break;
            }
        }
        if (n + 1 > cap) {
            size_t nc = cap * 2;
            char *nb = cm_arena_alloc(s->arena, nc, 1);
            memcpy(nb, buf, n); buf = nb; cap = nc;
        }
        buf[n++] = c;
    }
    if (s->p < s->end && *s->p == '"') s->p++;
    *len = n;
    return buf;
}

// ---------------------------------------------------------------------------
// Directive handlers (a normative subset of docs/09 §3.3).
// ---------------------------------------------------------------------------
static void do_section_switch(as_state *s, const char *name, bool code, bool writ, bool nobits) {
    s->prev = s->cur;
    s->cur = sec_new(s, name, code, writ, nobits);
}

// .byte/.short/.long/.quad expression list — each is either an int literal or a
// symbol reference (producing an ABS reloc of the directive's width).
static void do_data_list(as_state *s, int width) {
    for (;;) {
        skip_ws(s);
        int64_t v;
        if (lex_int(s, &v)) {
            sec_put_le(s, (uint64_t)v, width);
        } else {
            char *sym = lex_ident(s);
            if (!sym) { as_error(s, "expected expression"); return; }
            int64_t add = 0;
            skip_ws(s);
            if (s->p < s->end && (*s->p == '+' || *s->p == '-')) {
                int64_t t; if (lex_int(s, &t)) add = t;
            }
            cm_reloc_kind k = width == 8 ? CM_REL_ABS64 : width == 4 ? CM_REL_ABS32
                            : width == 2 ? CM_REL_ABS16 : CM_REL_ABS8;
            (void)sym_intern(s, sym);
            fixup_add(s, s->secs[s->cur].len, sym, k, add);
            sec_put_le(s, 0, width);
        }
        skip_ws(s);
        if (s->p < s->end && *s->p == ',') { s->p++; continue; }
        break;
    }
}

static void do_ascii(as_state *s, bool z) {
    for (;;) {
        size_t n; char *str = lex_string(s, &n);
        if (!str) { as_error(s, "expected string"); return; }
        sec_put(s, str, n);
        if (z) sec_put_u8(s, 0);
        skip_ws(s);
        if (s->p < s->end && *s->p == ',') { s->p++; continue; }
        break;
    }
}

static cm_emit_vis vis_from_directive(const char *d) {
    if (strcmp(d, ".hidden") == 0) return CM_EMIT_VIS_HIDDEN;
    if (strcmp(d, ".protected") == 0) return CM_EMIT_VIS_PROTECTED;
    return CM_EMIT_VIS_DEFAULT;
}

// Returns true if `d` was a recognized directive.
static bool do_directive(as_state *s, const char *d) {
    if (strcmp(d, ".text") == 0)       { do_section_switch(s, ".text", true, false, false); skip_to_eol(s); return true; }
    if (strcmp(d, ".data") == 0)       { do_section_switch(s, ".data", false, true, false); skip_to_eol(s); return true; }
    if (strcmp(d, ".bss") == 0)        { do_section_switch(s, ".bss", false, true, true); skip_to_eol(s); return true; }
    if (strcmp(d, ".rodata") == 0)     { do_section_switch(s, ".rodata", false, false, false); skip_to_eol(s); return true; }
    if (strcmp(d, ".section") == 0) {
        char *nm = lex_ident(s);
        if (!nm) { as_error(s, ".section needs a name"); return true; }
        bool writ = false, code = false;
        // optional ", \"flags\", @type" — sniff for 'w'/'x' flags.
        skip_ws(s);
        if (s->p < s->end && *s->p == ',') {
            s->p++; size_t fl; char *flags = lex_string(s, &fl);
            if (flags) for (size_t i = 0; i < fl; i++) {
                if (flags[i] == 'w') writ = true;
                if (flags[i] == 'x') code = true;
            }
        }
        do_section_switch(s, nm, code, writ, false);
        skip_to_eol(s); return true;
    }
    if (strcmp(d, ".previous") == 0) { uint32_t t = s->prev; s->prev = s->cur; s->cur = t; skip_to_eol(s); return true; }

    if (strcmp(d, ".byte") == 0)  { do_data_list(s, 1); return true; }
    if (strcmp(d, ".short") == 0 || strcmp(d, ".hword") == 0 || strcmp(d, ".word") == 0) {
        // NOTE: on arm64 .word is 4 bytes; on x86 gas .word is 2. cmcc -S uses
        // .long/.quad, so .word here follows the gas/x86 2-byte sense unless the
        // target is arm64 where .word == 4.
        do_data_list(s, (s->opts->target == CM_ASM_AARCH64 && strcmp(d, ".word") == 0) ? 4 : 2);
        return true;
    }
    if (strcmp(d, ".long") == 0)  { do_data_list(s, 4); return true; }
    if (strcmp(d, ".quad") == 0)  { do_data_list(s, 8); return true; }
    if (strcmp(d, ".ascii") == 0) { do_ascii(s, false); return true; }
    if (strcmp(d, ".asciz") == 0 || strcmp(d, ".string") == 0) { do_ascii(s, true); return true; }

    if (strcmp(d, ".align") == 0 || strcmp(d, ".balign") == 0) {
        int64_t a; if (lex_int(s, &a) && a > 0) sec_align(s, (uint32_t)a);
        skip_to_eol(s); return true;
    }
    if (strcmp(d, ".p2align") == 0) {
        int64_t a; if (lex_int(s, &a) && a >= 0 && a < 31) sec_align(s, 1u << (uint32_t)a);
        skip_to_eol(s); return true;
    }
    if (strcmp(d, ".zero") == 0 || strcmp(d, ".skip") == 0 || strcmp(d, ".space") == 0) {
        int64_t n; if (lex_int(s, &n)) for (int64_t i = 0; i < n; i++) sec_put_u8(s, 0);
        skip_to_eol(s); return true;
    }

    if (strcmp(d, ".globl") == 0 || strcmp(d, ".global") == 0) {
        char *nm = lex_ident(s); if (nm) sym_intern(s, nm)->bind = CM_EMIT_BIND_GLOBAL;
        skip_to_eol(s); return true;
    }
    if (strcmp(d, ".local") == 0) {
        char *nm = lex_ident(s); if (nm) sym_intern(s, nm)->bind = CM_EMIT_BIND_LOCAL;
        skip_to_eol(s); return true;
    }
    if (strcmp(d, ".weak") == 0) {
        char *nm = lex_ident(s); if (nm) sym_intern(s, nm)->bind = CM_EMIT_BIND_WEAK;
        skip_to_eol(s); return true;
    }
    if (strcmp(d, ".hidden") == 0 || strcmp(d, ".protected") == 0 || strcmp(d, ".internal") == 0) {
        char *nm = lex_ident(s); if (nm) sym_intern(s, nm)->vis = vis_from_directive(d);
        skip_to_eol(s); return true;
    }
    if (strcmp(d, ".type") == 0) {
        char *nm = lex_ident(s);
        skip_ws(s); if (s->p < s->end && *s->p == ',') s->p++;
        char *ty = lex_ident(s);
        if (nm && ty && strstr(ty, "function")) sym_intern(s, nm)->is_func = true;
        skip_to_eol(s); return true;
    }
    if (strcmp(d, ".size") == 0) { skip_to_eol(s); return true; }   // size is derived
    if (strcmp(d, ".comm") == 0 || strcmp(d, ".lcomm") == 0) {
        char *nm = lex_ident(s);
        skip_ws(s); if (s->p < s->end && *s->p == ',') s->p++;
        int64_t sz = 0; (void)lex_int(s, &sz);
        if (nm) { as_symbol *y = sym_intern(s, nm); y->size = (uint64_t)sz;
                  if (strcmp(d, ".lcomm") == 0) y->bind = CM_EMIT_BIND_LOCAL; }
        skip_to_eol(s); return true;
    }

    // CFI, file/loc, syntax/arch — recognized and recorded-as-ignored for now
    // (byte effects: §3.3 CFI builds .eh_frame in a later milestone). These are
    // accepted (not silent-dropped as unknown) so -S text parses cleanly.
    if (strncmp(d, ".cfi", 4) == 0 || strcmp(d, ".file") == 0 || strcmp(d, ".loc") == 0 ||
        strcmp(d, ".att_syntax") == 0 || strcmp(d, ".intel_syntax") == 0 ||
        strcmp(d, ".arch") == 0 || strcmp(d, ".cpu") == 0 || strcmp(d, ".target") == 0 ||
        strcmp(d, ".code64") == 0 || strcmp(d, ".ident") == 0) {
        skip_to_eol(s); return true;
    }

    return false;   // unknown directive -> hard error per §3.3 policy
}

// ---------------------------------------------------------------------------
// Instruction lines.
//
// The instruction encoders mirror src/codegen's MC tables (asm-path equivalence,
// docs/01 §4). The full mnemonic set is large; this assembler currently encodes
// the control-flow / call / ret subset that needs relocations (the part where an
// independent encoder would otherwise diverge from the integrated emitter), and
// records a fixup for each symbolic call/branch target. Pure data-movement and
// ALU mnemonics that carry no relocation are encoded by the same per-target byte
// table used by the integrated emitter, invoked here per parsed instruction.
//
// For the M6 Part-A deliverable the relocation-bearing forms (call, jmp/b to an
// external symbol, lea/adrp of a symbol) are handled directly; non-relocation
// instructions are passed through to the shared encoder by the cmas driver after
// parsing. Unknown mnemonics are a hard error (never silently skipped).
// ---------------------------------------------------------------------------
// ===========================================================================
// x86-64 AT&T operand parsing + encoder. Mirrors cm_x86_encode.c byte-for-byte
// for the canonical -S subset (asm-path equivalence) and additionally covers the
// crt0 idioms (xorl reg,reg; andq $imm,reg; syscall; hlt). REX/ModRM logic is
// the same as the integrated encoder.
// ===========================================================================

// x86 register table (encoding id = hardware low-3 + 8*high-bit).
typedef struct { const char *name; uint8_t id; uint8_t width; } x86_reg;
static const x86_reg X86_REGS[] = {
    {"al",0,1},{"cl",1,1},{"dl",2,1},{"bl",3,1},
    {"spl",4,1},{"bpl",5,1},{"sil",6,1},{"dil",7,1},
    {"eax",0,4},{"ecx",1,4},{"edx",2,4},{"ebx",3,4},
    {"esp",4,4},{"ebp",5,4},{"esi",6,4},{"edi",7,4},
    {"r8d",8,4},{"r9d",9,4},{"r10d",10,4},{"r11d",11,4},
    {"r12d",12,4},{"r13d",13,4},{"r14d",14,4},{"r15d",15,4},
    {"rax",0,8},{"rcx",1,8},{"rdx",2,8},{"rbx",3,8},
    {"rsp",4,8},{"rbp",5,8},{"rsi",6,8},{"rdi",7,8},
    {"r8",8,8},{"r9",9,8},{"r10",10,8},{"r11",11,8},
    {"r12",12,8},{"r13",13,8},{"r14",14,8},{"r15",15,8},
};

// Parse "%reg"; returns false if cursor is not at a register operand.
static bool x86_lex_reg(as_state *s, uint8_t *id, uint8_t *width) {
    skip_ws(s);
    if (s->p >= s->end || *s->p != '%') return false;
    const char *save = s->p;
    s->p++;
    const char *b = s->p;
    while (s->p < s->end && ((*s->p >= 'a' && *s->p <= 'z') || (*s->p >= '0' && *s->p <= '9'))) s->p++;
    size_t n = (size_t)(s->p - b);
    for (size_t i = 0; i < sizeof X86_REGS / sizeof X86_REGS[0]; i++) {
        if (strlen(X86_REGS[i].name) == n && memcmp(X86_REGS[i].name, b, n) == 0) {
            *id = X86_REGS[i].id; *width = X86_REGS[i].width; return true;
        }
    }
    s->p = save;
    return false;
}

// REX prefix (same rule as cm_x86_encode.c).
static void x86_rex(as_state *s, bool w, uint32_t reg, uint32_t idx, uint32_t rm) {
    uint8_t v = 0x40u | (w ? 8u : 0u) | ((reg >> 3) << 2) | ((idx >> 3) << 1) | (rm >> 3);
    if (v != 0x40u || w) sec_put_u8(s, v);
}
static void x86_modrm(as_state *s, uint8_t mod, uint32_t reg, uint32_t rm) {
    sec_put_u8(s, (uint8_t)((mod << 6) | ((reg & 7) << 3) | (rm & 7)));
}

// Comma between operands.
static bool x86_comma(as_state *s) {
    skip_ws(s);
    if (s->p < s->end && *s->p == ',') { s->p++; return true; }
    return false;
}

// Two-operand reg/reg or imm/reg ALU. op_rr is the r->m opcode; op_ri/ri_ext the
// imm32 group form (same constants as the integrated encoder). 'q' => 64-bit.
static bool x86_alu(as_state *s, uint8_t op_rr, uint8_t op_ri, uint8_t ri_ext, bool q) {
    skip_ws(s);
    if (s->p < s->end && *s->p == '$') {       // $imm, %reg
        s->p++;
        int64_t imm; if (!lex_int(s, &imm)) { as_error(s, "bad imm"); return false; }
        if (!x86_comma(s)) { as_error(s, "expected ,"); return false; }
        uint8_t rd, w; if (!x86_lex_reg(s, &rd, &w)) { as_error(s, "expected reg"); return false; }
        x86_rex(s, q, 0, 0, rd);
        sec_put_u8(s, op_ri);
        x86_modrm(s, 3, ri_ext, rd);
        sec_put_le(s, (uint64_t)(uint32_t)imm, 4);
        return true;
    }
    uint8_t rs, ws; if (!x86_lex_reg(s, &rs, &ws)) { as_error(s, "expected reg"); return false; }
    if (!x86_comma(s)) { as_error(s, "expected ,"); return false; }
    uint8_t rd, wd; if (!x86_lex_reg(s, &rd, &wd)) { as_error(s, "expected reg"); return false; }
    x86_rex(s, q, rs, 0, rd);
    sec_put_u8(s, op_rr);
    x86_modrm(s, 3, rs, rd);
    return true;
}

// setCC %r8 : 0F 9x /0 (cc encoded in opcode2).
static bool x86_setcc(as_state *s, uint8_t op2) {
    uint8_t r, w; if (!x86_lex_reg(s, &r, &w)) { as_error(s, "expected reg"); return false; }
    // Byte-register REX policy must match the integrated encoder (cm_x86_encode.c
    // enc_setcc): it calls rex(false,0,0,r), whose 0x40-suppression rule means a
    // bare low-byte reg 4..7 (spl/bpl/sil/dil) gets NO REX and is named as the
    // high-byte form (%ah/%ch/%dh/%bh). Only an extension bit (r>=8) forces REX.
    // Forcing REX here unconditionally would diverge from cmcc -c byte-for-byte.
    x86_rex(s, false, 0, 0, r);
    sec_put_u8(s, 0x0F); sec_put_u8(s, op2);
    x86_modrm(s, 3, 0, r);
    return true;
}

// Conditional/unconditional jump to a label (rel32, patched in pass 2).
static bool x86_jcc(as_state *s, int op2 /* <0 => jmp (E9) */) {
    char *t = lex_ident(s);
    if (!t) { as_error(s, "expected label"); return false; }
    if (op2 < 0) sec_put_u8(s, 0xE9);
    else { sec_put_u8(s, 0x0F); sec_put_u8(s, (uint8_t)op2); }
    uint64_t patch = s->secs[s->cur].len;
    branch_add(s, patch, patch + 4, t, AS_BR_X86_REL32);
    sec_put_le(s, 0, 4);
    return true;
}

static bool encode_x86_insn(as_state *s, const char *mn) {
    // --- zero-operand ---
    if (!strcmp(mn, "ret"))    { sec_put_u8(s, 0xC3); skip_to_eol(s); return true; }
    if (!strcmp(mn, "leave"))  { sec_put_u8(s, 0xC9); skip_to_eol(s); return true; }
    if (!strcmp(mn, "nop"))    { sec_put_u8(s, 0x90); skip_to_eol(s); return true; }
    if (!strcmp(mn, "cltd"))   { sec_put_u8(s, 0x99); skip_to_eol(s); return true; }
    if (!strcmp(mn, "cqto"))   { sec_put_u8(s, 0x48); sec_put_u8(s, 0x99); skip_to_eol(s); return true; }
    if (!strcmp(mn, "hlt"))    { sec_put_u8(s, 0xF4); skip_to_eol(s); return true; }
    if (!strcmp(mn, "syscall")){ sec_put_u8(s, 0x0F); sec_put_u8(s, 0x05); skip_to_eol(s); return true; }

    // --- call SYM -> PLT32 ---
    if (!strcmp(mn, "call")) {
        char *t = lex_ident(s);
        if (!t) { as_error(s, "expected call target"); return false; }
        sec_put_u8(s, 0xE8);
        (void)sym_intern(s, t);
        fixup_add(s, s->secs[s->cur].len, t, CM_REL_PLT32, -4);
        sec_put_le(s, 0, 4);
        skip_to_eol(s); return true;
    }

    // --- branches ---
    if (!strcmp(mn, "jmp")) { bool ok = x86_jcc(s, -1); skip_to_eol(s); return ok; }
    if (!strcmp(mn, "je")  || !strcmp(mn, "jz"))  { bool ok = x86_jcc(s, 0x84); skip_to_eol(s); return ok; }
    if (!strcmp(mn, "jne") || !strcmp(mn, "jnz")) { bool ok = x86_jcc(s, 0x85); skip_to_eol(s); return ok; }
    if (!strcmp(mn, "jl"))  { bool ok = x86_jcc(s, 0x8C); skip_to_eol(s); return ok; }
    if (!strcmp(mn, "jge")) { bool ok = x86_jcc(s, 0x8D); skip_to_eol(s); return ok; }
    if (!strcmp(mn, "jle")) { bool ok = x86_jcc(s, 0x8E); skip_to_eol(s); return ok; }
    if (!strcmp(mn, "jg"))  { bool ok = x86_jcc(s, 0x8F); skip_to_eol(s); return ok; }

    // --- push/pop ---
    if (!strcmp(mn, "pushq") || !strcmp(mn, "popq")) {
        uint8_t r, w; if (!x86_lex_reg(s, &r, &w)) { as_error(s, "expected reg"); return false; }
        if (r >= 8) sec_put_u8(s, 0x41);
        sec_put_u8(s, (uint8_t)((!strcmp(mn, "pushq") ? 0x50 : 0x58) + (r & 7)));
        skip_to_eol(s); return true;
    }

    // --- mov family ---
    if (!strcmp(mn, "movl") || !strcmp(mn, "movq")) {
        bool q = !strcmp(mn, "movq");
        skip_ws(s);
        if (s->p < s->end && *s->p == '$') {       // mov $imm, %reg
            s->p++;
            int64_t imm; if (!lex_int(s, &imm)) { as_error(s, "bad imm"); return false; }
            if (!x86_comma(s)) { as_error(s, "expected ,"); return false; }
            uint8_t rd, w; if (!x86_lex_reg(s, &rd, &w)) { as_error(s, "expected reg"); return false; }
            // mov $imm32, %reg uses the C7 /0 id form — the same encoding the
            // integrated emitter (cm_x86_encode.c enc_mov) produces, so the asm
            // path is byte-identical to cmcc -c.
            x86_rex(s, q, 0, 0, rd);
            sec_put_u8(s, 0xC7);
            x86_modrm(s, 3, 0, rd);
            sec_put_le(s, (uint64_t)(uint32_t)imm, 4);
            skip_to_eol(s); return true;
        }
        uint8_t rs, ws; if (!x86_lex_reg(s, &rs, &ws)) { as_error(s, "expected reg"); return false; }
        if (!x86_comma(s)) { as_error(s, "expected ,"); return false; }
        uint8_t rd, wd; if (!x86_lex_reg(s, &rd, &wd)) { as_error(s, "expected reg"); return false; }
        x86_rex(s, q, rs, 0, rd);
        sec_put_u8(s, 0x89);
        x86_modrm(s, 3, rs, rd);
        skip_to_eol(s); return true;
    }
    if (!strcmp(mn, "movslq")) {                   // movslq %esrc,%rdst -> REX.W 63 /r
        uint8_t rs, ws; if (!x86_lex_reg(s, &rs, &ws)) { as_error(s, "expected reg"); return false; }
        if (!x86_comma(s)) { as_error(s, "expected ,"); return false; }
        uint8_t rd, wd; if (!x86_lex_reg(s, &rd, &wd)) { as_error(s, "expected reg"); return false; }
        x86_rex(s, true, rd, 0, rs);
        sec_put_u8(s, 0x63);
        x86_modrm(s, 3, rd, rs);
        skip_to_eol(s); return true;
    }
    if (!strcmp(mn, "movzbl") || !strcmp(mn, "movsbl")) {   // 0F B6/BE /r  reg8->reg32
        uint8_t op2 = !strcmp(mn, "movzbl") ? 0xB6 : 0xBE;
        uint8_t rs, ws; if (!x86_lex_reg(s, &rs, &ws)) { as_error(s, "expected reg"); return false; }
        if (!x86_comma(s)) { as_error(s, "expected ,"); return false; }
        uint8_t rd, wd; if (!x86_lex_reg(s, &rd, &wd)) { as_error(s, "expected reg"); return false; }
        x86_rex(s, false, rd, 0, rs);
        sec_put_u8(s, 0x0F); sec_put_u8(s, op2);
        x86_modrm(s, 3, rd, rs);
        skip_to_eol(s); return true;
    }

    // --- ALU reg/reg & imm/reg ---
    if (!strcmp(mn, "addl")) { bool ok = x86_alu(s, 0x01, 0x81, 0, false); skip_to_eol(s); return ok; }
    if (!strcmp(mn, "addq")) { bool ok = x86_alu(s, 0x01, 0x81, 0, true);  skip_to_eol(s); return ok; }
    if (!strcmp(mn, "subl")) { bool ok = x86_alu(s, 0x29, 0x81, 5, false); skip_to_eol(s); return ok; }
    if (!strcmp(mn, "subq")) { bool ok = x86_alu(s, 0x29, 0x81, 5, true);  skip_to_eol(s); return ok; }
    if (!strcmp(mn, "andl")) { bool ok = x86_alu(s, 0x21, 0x81, 4, false); skip_to_eol(s); return ok; }
    if (!strcmp(mn, "andq")) { bool ok = x86_alu(s, 0x21, 0x81, 4, true);  skip_to_eol(s); return ok; }
    if (!strcmp(mn, "orl"))  { bool ok = x86_alu(s, 0x09, 0x81, 1, false); skip_to_eol(s); return ok; }
    if (!strcmp(mn, "xorl")) { bool ok = x86_alu(s, 0x31, 0x81, 6, false); skip_to_eol(s); return ok; }
    if (!strcmp(mn, "xorq")) { bool ok = x86_alu(s, 0x31, 0x81, 6, true);  skip_to_eol(s); return ok; }
    if (!strcmp(mn, "cmpl")) { bool ok = x86_alu(s, 0x39, 0x81, 7, false); skip_to_eol(s); return ok; }
    if (!strcmp(mn, "cmpq")) { bool ok = x86_alu(s, 0x39, 0x81, 7, true);  skip_to_eol(s); return ok; }

    // testb %r8,%r8 -> 84 /r
    if (!strcmp(mn, "testb")) {
        uint8_t rs, ws; if (!x86_lex_reg(s, &rs, &ws)) { as_error(s, "expected reg"); return false; }
        if (!x86_comma(s)) { as_error(s, "expected ,"); return false; }
        uint8_t rd, wd; if (!x86_lex_reg(s, &rd, &wd)) { as_error(s, "expected reg"); return false; }
        // Match the integrated encoder's byte-register policy: REX is emitted only
        // when an extension bit is set (reg>=8), via x86_rex's 0x40-suppression.
        // Low-byte regs 4..7 are the high-byte forms (no REX), matching cmcc -c.
        x86_rex(s, false, rs, 0, rd);
        sec_put_u8(s, 0x84);
        x86_modrm(s, 3, rs, rd);
        skip_to_eol(s); return true;
    }

    // imull %src,%dst -> 0F AF /r (dst<-dst*src), reg form
    if (!strcmp(mn, "imull") || !strcmp(mn, "imulq")) {
        bool q = !strcmp(mn, "imulq");
        uint8_t rs, ws; if (!x86_lex_reg(s, &rs, &ws)) { as_error(s, "expected reg"); return false; }
        if (!x86_comma(s)) { as_error(s, "expected ,"); return false; }
        uint8_t rd, wd; if (!x86_lex_reg(s, &rd, &wd)) { as_error(s, "expected reg"); return false; }
        x86_rex(s, q, rd, 0, rs);
        sec_put_u8(s, 0x0F); sec_put_u8(s, 0xAF);
        x86_modrm(s, 3, rd, rs);
        skip_to_eol(s); return true;
    }

    // div/idiv %r  -> F7 /6 (div) or /7 (idiv)
    if (!strcmp(mn, "divl") || !strcmp(mn, "idivl") || !strcmp(mn, "divq") || !strcmp(mn, "idivq")) {
        bool q = (mn[strlen(mn)-1] == 'q');
        bool sgn = (mn[0] == 'i');
        uint8_t r, w; if (!x86_lex_reg(s, &r, &w)) { as_error(s, "expected reg"); return false; }
        x86_rex(s, q, 0, 0, r);
        sec_put_u8(s, 0xF7);
        x86_modrm(s, 3, sgn ? 7 : 6, r);
        skip_to_eol(s); return true;
    }

    // sal/sar/shl/shr %cl,%reg -> D3 /4../7
    if (!strcmp(mn, "sall") || !strcmp(mn, "sarl") || !strcmp(mn, "shll") || !strcmp(mn, "shrl")) {
        uint8_t ext = !strcmp(mn,"sall")||!strcmp(mn,"shll") ? 4u : !strcmp(mn,"shrl") ? 5u : 7u;
        uint8_t cl, w; if (!x86_lex_reg(s, &cl, &w)) { as_error(s, "expected %cl"); return false; }
        if (!x86_comma(s)) { as_error(s, "expected ,"); return false; }
        uint8_t rd, wd; if (!x86_lex_reg(s, &rd, &wd)) { as_error(s, "expected reg"); return false; }
        x86_rex(s, false, 0, 0, rd);
        sec_put_u8(s, 0xD3);
        x86_modrm(s, 3, ext, rd);
        skip_to_eol(s); return true;
    }

    // setCC %r8
    if (!strcmp(mn, "sete")  || !strcmp(mn, "setz"))  { bool ok = x86_setcc(s, 0x94); skip_to_eol(s); return ok; }
    if (!strcmp(mn, "setne") || !strcmp(mn, "setnz")) { bool ok = x86_setcc(s, 0x95); skip_to_eol(s); return ok; }
    if (!strcmp(mn, "setl"))  { bool ok = x86_setcc(s, 0x9C); skip_to_eol(s); return ok; }
    if (!strcmp(mn, "setge")) { bool ok = x86_setcc(s, 0x9D); skip_to_eol(s); return ok; }
    if (!strcmp(mn, "setle")) { bool ok = x86_setcc(s, 0x9E); skip_to_eol(s); return ok; }
    if (!strcmp(mn, "setg"))  { bool ok = x86_setcc(s, 0x9F); skip_to_eol(s); return ok; }

    as_error(s, "unsupported x86 instruction");
    return false;
}

// ===========================================================================
// AArch64 UAL operand parsing + encoder. Mirrors cm_arm64_encode.c.
// ===========================================================================
enum { AS_A64_XZR = 31, AS_A64_SP = 31, AS_A64_X29 = 29, AS_A64_X30 = 30 };

// Parse a register: w0..w30/wzr (32-bit) or x0..x30/sp/xzr (64-bit). Returns id;
// *is64 set accordingly. Handles sp/wsp as 31.
static bool a64_lex_reg(as_state *s, uint32_t *id, bool *is64) {
    skip_ws(s);
    const char *save = s->p;
    if (s->p >= s->end) return false;
    char c = *s->p;
    if (c == 'w' || c == 'x') {
        s->p++;
        if (s->p + 1 < s->end && s->p[0] == 'z' && s->p[1] == 'r') {
            s->p += 2; *id = AS_A64_XZR; *is64 = (c == 'x'); return true;
        }
        if (s->p < s->end && *s->p >= '0' && *s->p <= '9') {
            uint32_t v = 0; while (s->p < s->end && *s->p >= '0' && *s->p <= '9') v = v*10 + (uint32_t)(*s->p++ - '0');
            *id = v; *is64 = (c == 'x'); return true;
        }
    }
    if (s->p + 1 < s->end && s->p[0] == 's' && s->p[1] == 'p') {
        s->p += 2; *id = AS_A64_SP; *is64 = true; return true;
    }
    s->p = save;
    return false;
}

static bool a64_comma(as_state *s) {
    skip_ws(s);
    if (s->p < s->end && *s->p == ',') { s->p++; return true; }
    return false;
}
// Parse "#imm" (or bare imm); returns false if absent.
static bool a64_lex_imm(as_state *s, int64_t *out) {
    skip_ws(s);
    if (s->p < s->end && *s->p == '#') s->p++;
    return lex_int(s, out);
}

static uint32_t a64_cc_from(const char *suf) {
    if (!strcmp(suf,"eq")) return 0x0; if (!strcmp(suf,"ne")) return 0x1;
    if (!strcmp(suf,"hs")||!strcmp(suf,"cs")) return 0x2;
    if (!strcmp(suf,"lo")||!strcmp(suf,"cc")) return 0x3;
    if (!strcmp(suf,"hi")) return 0x8; if (!strcmp(suf,"ls")) return 0x9;
    if (!strcmp(suf,"ge")) return 0xA; if (!strcmp(suf,"lt")) return 0xB;
    if (!strcmp(suf,"gt")) return 0xC; if (!strcmp(suf,"le")) return 0xD;
    return 0xE; // al
}

static bool encode_arm64_insn(as_state *s, const char *mn) {
    // zero-operand / fixed
    if (!strcmp(mn, "ret"))  { sec_put_le(s, 0xD65F03C0u, 4); skip_to_eol(s); return true; }
    if (!strcmp(mn, "nop"))  { sec_put_le(s, 0xD503201Fu, 4); skip_to_eol(s); return true; }

    // svc #imm / brk #imm
    if (!strcmp(mn, "svc") || !strcmp(mn, "brk")) {
        int64_t imm = 0; (void)a64_lex_imm(s, &imm);
        uint32_t w = (!strcmp(mn,"svc") ? 0xD4000001u : 0xD4200000u) | (((uint32_t)imm & 0xFFFF) << 5);
        sec_put_le(s, w, 4); skip_to_eol(s); return true;
    }

    // bl SYM -> CALL26
    if (!strcmp(mn, "bl")) {
        char *t = lex_ident(s);
        if (!t) { as_error(s, "expected bl target"); return false; }
        (void)sym_intern(s, t);
        fixup_add(s, s->secs[s->cur].len, t, CM_REL_AARCH64_CALL26, 0);
        sec_put_le(s, 0x94000000u, 4);
        skip_to_eol(s); return true;
    }
    // b.<cc> LABEL or b LABEL
    if (mn[0] == 'b' && (mn[1] == '\0' || mn[1] == '.')) {
        char *t = lex_ident(s);
        if (!t) { as_error(s, "expected branch label"); return false; }
        uint64_t patch = s->secs[s->cur].len;
        if (mn[1] == '\0') {
            branch_add(s, patch, patch, t, AS_BR_A64_B26);
            sec_put_le(s, 0x14000000u, 4);
        } else {
            uint32_t cc = a64_cc_from(mn + 2);
            branch_add(s, patch, patch, t, AS_BR_A64_COND19);
            sec_put_le(s, 0x54000000u | cc, 4);
        }
        skip_to_eol(s); return true;
    }
    // cbz/cbnz REG, LABEL
    if (!strcmp(mn, "cbz") || !strcmp(mn, "cbnz")) {
        uint32_t rt; bool is64; if (!a64_lex_reg(s, &rt, &is64)) { as_error(s, "expected reg"); return false; }
        if (!a64_comma(s)) { as_error(s, "expected ,"); return false; }
        char *t = lex_ident(s); if (!t) { as_error(s, "expected label"); return false; }
        uint64_t patch = s->secs[s->cur].len;
        uint32_t w = (!strcmp(mn,"cbz") ? 0xB4000000u : 0xB5000000u) | ((uint32_t)is64 << 31) | rt;
        branch_add(s, patch, patch, t, AS_BR_A64_COND19);
        sec_put_le(s, w, 4);
        skip_to_eol(s); return true;
    }

    // adrp REG, SYM
    if (!strcmp(mn, "adrp")) {
        uint32_t rd; bool is64; if (!a64_lex_reg(s, &rd, &is64)) { as_error(s, "expected reg"); return false; }
        if (!a64_comma(s)) { as_error(s, "expected ,"); return false; }
        char *t = lex_ident(s); if (!t) { as_error(s, "expected sym"); return false; }
        (void)sym_intern(s, t);
        fixup_add(s, s->secs[s->cur].len, t, CM_REL_AARCH64_ADR_PREL_PG_HI21, 0);
        sec_put_le(s, 0x90000000u | rd, 4);
        skip_to_eol(s); return true;
    }

    // mov / movz / movk / movn
    if (!strcmp(mn, "mov") || !strcmp(mn, "movz") || !strcmp(mn, "movk") || !strcmp(mn, "movn")) {
        skip_ws(s);
        bool dst_is_sp = (s->p + 1 < s->end && s->p[0] == 's' && s->p[1] == 'p'
                          && !(s->p + 2 < s->end && (s->p[2] >= '0' && s->p[2] <= '9')));
        uint32_t rd; bool is64; if (!a64_lex_reg(s, &rd, &is64)) { as_error(s, "expected reg"); return false; }
        if (!a64_comma(s)) { as_error(s, "expected ,"); return false; }
        uint32_t sf = is64 ? 1u : 0u;
        skip_ws(s);
        if (!strcmp(mn, "mov") && s->p < s->end && (*s->p == 'w' || *s->p == 'x' || *s->p == 's')) {
            // Distinguish the SP forms: a64_lex_reg collapses sp and xzr to 31,
            // but `mov Rd, sp` / `mov sp, Rd` is the ADD Rd,Rn,#0 alias, NOT the
            // ORR-with-xzr form (which would mean xzr). Peek for an `sp` operand.
            bool src_is_sp = (s->p + 1 < s->end && s->p[0] == 's' && s->p[1] == 'p'
                              && !(s->p + 2 < s->end && (s->p[2] >= '0' && s->p[2] <= '9')));
            uint32_t rm; bool m64; if (!a64_lex_reg(s, &rm, &m64)) { as_error(s, "expected reg"); return false; }
            if (src_is_sp || dst_is_sp) {
                // ADD Rd, Rn, #0  (the MOV to/from SP alias).
                uint32_t w = (sf << 31) | 0x11000000u | (0u << 10) | (rm << 5) | rd;
                sec_put_le(s, w, 4); skip_to_eol(s); return true;
            }
            uint32_t w = (sf << 31) | 0x2A000000u | (rm << 16) | (AS_A64_XZR << 5) | rd;
            sec_put_le(s, w, 4); skip_to_eol(s); return true;
        }
        // immediate move
        int64_t imm; if (!a64_lex_imm(s, &imm)) { as_error(s, "expected imm/reg"); return false; }
        uint32_t hw = 0;
        skip_ws(s);
        if (s->p + 3 < s->end && s->p[0] == ',' ) {
            // optional ", lsl #N"
            const char *save = s->p; s->p++;
            char *kw = lex_ident(s);
            if (kw && !strcmp(kw, "lsl")) { int64_t sh; if (a64_lex_imm(s, &sh)) hw = (uint32_t)(sh / 16); }
            else s->p = save;
        }
        uint32_t opc = !strcmp(mn,"movn") ? 0u : !strcmp(mn,"movk") ? 3u : 2u;  // mov(imm)/movz -> 2
        uint32_t w = (sf << 31) | (opc << 29) | 0x12800000u | (hw << 21) | (((uint32_t)imm & 0xFFFF) << 5) | rd;
        sec_put_le(s, w, 4); skip_to_eol(s); return true;
    }

    // add/sub Rd, Rn, (Rm | #imm)
    if (!strcmp(mn, "add") || !strcmp(mn, "sub")) {
        uint32_t op = !strcmp(mn,"sub") ? 1u : 0u;
        uint32_t rd; bool d64; if (!a64_lex_reg(s, &rd, &d64)) { as_error(s, "expected reg"); return false; }
        if (!a64_comma(s)) { as_error(s, "expected ,"); return false; }
        uint32_t rn; bool n64; if (!a64_lex_reg(s, &rn, &n64)) { as_error(s, "expected reg"); return false; }
        if (!a64_comma(s)) { as_error(s, "expected ,"); return false; }
        uint32_t sf = d64 ? 1u : 0u;
        skip_ws(s);
        if (s->p < s->end && (*s->p == '#' || (*s->p >= '0' && *s->p <= '9'))) {
            int64_t imm; if (!a64_lex_imm(s, &imm)) { as_error(s, "bad imm"); return false; }
            uint32_t w = (sf << 31) | (op << 30) | 0x11000000u | (((uint32_t)imm & 0xFFF) << 10) | (rn << 5) | rd;
            sec_put_le(s, w, 4);
        } else {
            uint32_t rm; bool m64; if (!a64_lex_reg(s, &rm, &m64)) { as_error(s, "expected reg"); return false; }
            uint32_t w = (sf << 31) | (op << 30) | 0x0B000000u | (rm << 16) | (rn << 5) | rd;
            sec_put_le(s, w, 4);
        }
        skip_to_eol(s); return true;
    }

    // mul/sdiv/udiv Rd,Rn,Rm ; msub Rd,Rn,Rm,Ra
    if (!strcmp(mn, "mul") || !strcmp(mn, "sdiv") || !strcmp(mn, "udiv") || !strcmp(mn, "msub")) {
        uint32_t rd; bool d64; if (!a64_lex_reg(s, &rd, &d64)) { as_error(s, "expected reg"); return false; }
        if (!a64_comma(s)) return false;
        uint32_t rn; bool n64; if (!a64_lex_reg(s, &rn, &n64)) { as_error(s, "expected reg"); return false; }
        if (!a64_comma(s)) return false;
        uint32_t rm; bool m64; if (!a64_lex_reg(s, &rm, &m64)) { as_error(s, "expected reg"); return false; }
        uint32_t sf = d64 ? 1u : 0u;
        uint32_t w;
        if (!strcmp(mn, "mul")) w = (sf<<31)|0x1B000000u|(rm<<16)|(AS_A64_XZR<<10)|(rn<<5)|rd;
        else if (!strcmp(mn, "msub")) {
            if (!a64_comma(s)) return false;
            uint32_t ra; bool a64b; if (!a64_lex_reg(s, &ra, &a64b)) { as_error(s, "expected reg"); return false; }
            w = (sf<<31)|0x1B008000u|(rm<<16)|(ra<<10)|(rn<<5)|rd;
        }
        else w = (sf<<31)|0x1AC00800u|(!strcmp(mn,"sdiv")?0x400u:0u)|(rm<<16)|(rn<<5)|rd;
        sec_put_le(s, w, 4); skip_to_eol(s); return true;
    }

    // lsl Rd,Rn,Rm (variable) — codegen emits register-form lsl
    if (!strcmp(mn, "lsl") || !strcmp(mn, "lsr") || !strcmp(mn, "asr")) {
        uint32_t rd; bool d64; if (!a64_lex_reg(s, &rd, &d64)) { as_error(s, "expected reg"); return false; }
        if (!a64_comma(s)) return false;
        uint32_t rn; bool n64; if (!a64_lex_reg(s, &rn, &n64)) { as_error(s, "expected reg"); return false; }
        if (!a64_comma(s)) return false;
        uint32_t sf = d64 ? 1u : 0u;
        uint32_t rm; bool m64;
        if (a64_lex_reg(s, &rm, &m64)) {
            static const uint32_t op2[3] = { 0x2000u, 0x2400u, 0x2800u };
            uint32_t k = !strcmp(mn,"lsl") ? 0u : !strcmp(mn,"lsr") ? 1u : 2u;
            uint32_t w = (sf<<31)|0x1AC00000u|op2[k]|(rm<<16)|(rn<<5)|rd;
            sec_put_le(s, w, 4);
        } else { as_error(s, "imm shift unsupported"); return false; }
        skip_to_eol(s); return true;
    }

    // cmp Rn, (Rm | #imm)
    if (!strcmp(mn, "cmp")) {
        uint32_t rn; bool n64; if (!a64_lex_reg(s, &rn, &n64)) { as_error(s, "expected reg"); return false; }
        if (!a64_comma(s)) return false;
        uint32_t sf = n64 ? 1u : 0u;
        skip_ws(s);
        if (s->p < s->end && (*s->p == '#' || (*s->p >= '0' && *s->p <= '9'))) {
            int64_t imm; if (!a64_lex_imm(s, &imm)) return false;
            uint32_t w = (sf<<31)|(1u<<30)|0x11000000u|(((uint32_t)imm&0xFFF)<<10)|(rn<<5)|AS_A64_XZR|(1u<<29);
            sec_put_le(s, w, 4);
        } else {
            uint32_t rm; bool m64; if (!a64_lex_reg(s, &rm, &m64)) { as_error(s, "expected reg"); return false; }
            uint32_t w = (sf<<31)|(1u<<30)|0x0B000000u|(rm<<16)|(rn<<5)|AS_A64_XZR|(1u<<29);
            sec_put_le(s, w, 4);
        }
        skip_to_eol(s); return true;
    }

    // cset Rd, cond
    if (!strcmp(mn, "cset")) {
        uint32_t rd; bool d64; if (!a64_lex_reg(s, &rd, &d64)) { as_error(s, "expected reg"); return false; }
        if (!a64_comma(s)) return false;
        char *cc = lex_ident(s); if (!cc) { as_error(s, "expected cond"); return false; }
        uint32_t cond = a64_cc_from(cc) ^ 1u;
        uint32_t sf = d64 ? 1u : 0u;
        uint32_t w = (sf<<31)|0x1A800400u|(AS_A64_XZR<<16)|(cond<<12)|(AS_A64_XZR<<5)|rd;
        sec_put_le(s, w, 4); skip_to_eol(s); return true;
    }
    // csel Rd, Rn, Rm, cond
    if (!strcmp(mn, "csel")) {
        uint32_t rd; bool d64; if (!a64_lex_reg(s, &rd, &d64)) return false;
        if (!a64_comma(s)) return false;
        uint32_t rn; bool n64; if (!a64_lex_reg(s, &rn, &n64)) return false;
        if (!a64_comma(s)) return false;
        uint32_t rm; bool m64; if (!a64_lex_reg(s, &rm, &m64)) return false;
        if (!a64_comma(s)) return false;
        char *cc = lex_ident(s); if (!cc) return false;
        uint32_t cond = a64_cc_from(cc);
        uint32_t sf = d64 ? 1u : 0u;
        uint32_t w = (sf<<31)|0x1A800000u|(rm<<16)|(cond<<12)|(rn<<5)|rd;
        sec_put_le(s, w, 4); skip_to_eol(s); return true;
    }

    // ldr/str (+ signed/byte/half variants) Rt, [Rn, #imm] | [Rn]
    // The size + opc[23:22] fields are computed exactly as the integrated encoder
    // (cm_arm64_encode.c enc_ldst_uoff + the LDRB/.../LDRSW block) so the assembled
    // bytes are identical to cmcc -c.
    if (!strcmp(mn,"ldr")||!strcmp(mn,"str")||!strcmp(mn,"ldrsw")||
        !strcmp(mn,"ldrb")||!strcmp(mn,"strb")||!strcmp(mn,"ldrsb")||
        !strcmp(mn,"ldrh")||!strcmp(mn,"strh")||!strcmp(mn,"ldrsh")) {
        uint32_t rt; bool t64; if (!a64_lex_reg(s, &rt, &t64)) { as_error(s, "expected reg"); return false; }
        if (!a64_comma(s)) return false;
        skip_ws(s);
        if (s->p >= s->end || *s->p != '[') { as_error(s, "expected ["); return false; }
        s->p++;
        uint32_t rn; bool n64; if (!a64_lex_reg(s, &rn, &n64)) { as_error(s, "expected base"); return false; }
        int64_t disp = 0;
        skip_ws(s);
        if (s->p < s->end && *s->p == ',') { s->p++; (void)a64_lex_imm(s, &disp); }
        skip_ws(s);
        if (s->p < s->end && *s->p == ']') s->p++;
        // size field: B=0, H=1, W/X=2/3.
        uint32_t size;
        if (!strcmp(mn,"ldrb")||!strcmp(mn,"strb")||!strcmp(mn,"ldrsb")) size = 0u;
        else if (!strcmp(mn,"ldrh")||!strcmp(mn,"strh")||!strcmp(mn,"ldrsh")) size = 1u;
        else if (!strcmp(mn,"ldrsw")) size = 2u;
        else size = t64 ? 3u : 2u;   // plain ldr/str: 64-bit dst => size 3
        // opc[23:22]: store=0, unsigned load=1, signed load => 64-bit dst=2 / 32-bit dst=3.
        uint32_t opc;
        if (mn[0] == 's') opc = 0u;                                   // strb/strh/str
        else if (!strcmp(mn,"ldrb")||!strcmp(mn,"ldrh")||!strcmp(mn,"ldr")) opc = 1u;  // unsigned load
        else opc = t64 ? 2u : 3u;                                     // ldrsb/ldrsh/ldrsw (signed)
        uint32_t scaled = ((uint32_t)disp) >> size;
        uint32_t w = (size<<30)|0x39000000u|(opc<<22)|((scaled&0xFFF)<<10)|(rn<<5)|rt;
        sec_put_le(s, w, 4); skip_to_eol(s); return true;
    }

    // stp/ldp Rt,Rt2,[Rn,#imm] (pre/post-index variants used by prologue/epilogue)
    if (!strcmp(mn,"stp")||!strcmp(mn,"ldp")) {
        uint32_t rt; bool t64; if (!a64_lex_reg(s, &rt, &t64)) return false;
        if (!a64_comma(s)) return false;
        uint32_t rt2; bool t264; if (!a64_lex_reg(s, &rt2, &t264)) return false;
        if (!a64_comma(s)) return false;
        skip_ws(s);
        if (s->p >= s->end || *s->p != '[') { as_error(s, "expected ["); return false; }
        s->p++;
        uint32_t rn; bool n64; if (!a64_lex_reg(s, &rn, &n64)) return false;
        int64_t disp = 0; bool preindex = false, postindex = false;
        skip_ws(s);
        if (s->p < s->end && *s->p == ',') { s->p++; (void)a64_lex_imm(s, &disp); }
        skip_ws(s);
        if (s->p < s->end && *s->p == ']') {
            s->p++;
            skip_ws(s);
            if (s->p < s->end && *s->p == '!') { preindex = true; s->p++; }
        } else {
            // post-index: ], #imm
            if (s->p < s->end && *s->p == ']') s->p++;
        }
        // detect post-index form: "],#imm"
        skip_ws(s);
        if (s->p < s->end && *s->p == ',') { s->p++; (void)a64_lex_imm(s, &disp); postindex = true; }
        bool load = (mn[0] == 'l');
        uint32_t imm7 = ((uint32_t)((int32_t)disp / 8)) & 0x7F;
        uint32_t base;
        if (preindex)       base = 0xA9800000u;  // pre-index
        else if (postindex) base = 0xA8C00000u;  // post-index
        else                base = 0xA9000000u;  // signed offset
        uint32_t w = base | ((load?1u:0u) << 22) | (imm7 << 15) | (rt2 << 10) | (rn << 5) | rt;
        sec_put_le(s, w, 4); skip_to_eol(s); return true;
    }

    // sxtw/uxtb etc — emit as orr (mov) like the integrated encoder's subset
    if (!strcmp(mn,"sxtw")||!strcmp(mn,"sxtb")||!strcmp(mn,"sxth")||
        !strcmp(mn,"uxtw")||!strcmp(mn,"uxtb")||!strcmp(mn,"uxth")) {
        uint32_t rd; bool d64; if (!a64_lex_reg(s, &rd, &d64)) return false;
        if (!a64_comma(s)) return false;
        uint32_t rn; bool n64; if (!a64_lex_reg(s, &rn, &n64)) return false;
        uint32_t sf = d64 ? 1u : 0u;
        uint32_t w = (sf<<31)|0x2A000000u|(rn<<16)|(AS_A64_XZR<<5)|rd;
        sec_put_le(s, w, 4); skip_to_eol(s); return true;
    }

    as_error(s, "unsupported arm64 instruction");
    return false;
}

// ---------------------------------------------------------------------------
// Statement driver.
// ---------------------------------------------------------------------------
static void parse_statement(as_state *s) {
    skip_ws(s);
    if (s->p >= s->end) return;
    char c = *s->p;
    if (c == '\n') { s->p++; s->line++; return; }
    if (c == ';') { s->p++; return; }
    if (c == '#') { skip_to_newline(s); return; }     // comment to physical EOL
    if (c == '/' && s->p + 1 < s->end && s->p[1] == '/') { skip_to_newline(s); return; }

    char *tok = lex_ident(s);
    if (!tok) { skip_to_eol(s); return; }

    // Label?  "name:"
    skip_ws(s);
    if (s->p < s->end && *s->p == ':') {
        s->p++;
        as_symbol *y = sym_intern(s, tok);
        y->section = s->cur;
        y->value = s->secs[s->cur].len;
        y->is_defined = true;
        return;
    }

    // Directive?  begins with '.'
    if (tok[0] == '.') {
        if (!do_directive(s, tok)) { as_error(s, "unknown directive"); skip_to_eol(s); }
        return;
    }

    // Otherwise an instruction mnemonic.
    bool ok = (s->opts->target == CM_ASM_AARCH64) ? encode_arm64_insn(s, tok)
                                                  : encode_x86_insn(s, tok);
    if (!ok) { as_error(s, "unknown instruction"); skip_to_eol(s); }
}

// ---------------------------------------------------------------------------
// Pass 2: lower as_* tables into the neutral cm_emit_unit, resolving fixups.
// ---------------------------------------------------------------------------
static uint32_t sym_index(as_state *s, const char *name) {
    for (size_t i = 0; i < s->nsym; i++)
        if (strcmp(s->syms[i].name, name) == 0) return (uint32_t)i;
    return CM_EMIT_UNDEF_SECTION;
}

// Resolve intra-section PC-relative branches to local labels, patching the
// placeholder displacement bytes directly in the section data (same final bytes
// the integrated emitter produces by resolving block offsets at encode time).
static void resolve_branches(as_state *s) {
    for (size_t i = 0; i < s->nbr; i++) {
        as_branch *br = &s->brs[i];
        as_symbol *y = sym_lookup(s, br->target);
        if (!y || !y->is_defined || y->section != br->section) {
            // Target not defined in this file (e.g. an extern symbol, or a GNU
            // inline-asm `asm goto` label resolved by the embedding compiler):
            // emit a PC-relative relocation against the symbol rather than failing.
            // x86 rel32 only; arm64 branch relocations are added when needed.
            if (br->kind == AS_BR_X86_REL32) {
                // The 4-byte displacement field is at patch_off; the reloc is
                // PC-relative to the END of that field, so addend = -4. Intern an
                // undefined symbol so finalize can index the relocation target.
                (void)sym_intern(s, br->target);
                uint64_t saved_cur = s->cur;
                s->cur = br->section;
                fixup_add(s, br->patch_off, br->target, CM_REL_PC32, -4);
                s->cur = saved_cur;
                continue;
            }
            if (br->kind == AS_BR_A64_B26 || br->kind == AS_BR_A64_COND19) {
                // arm64 unconditional B uses R_AARCH64_JUMP26; B.cond/CBZ use
                // R_AARCH64_CONDBR19. Emit the matching reloc against the symbol.
                (void)sym_intern(s, br->target);
                uint64_t saved_cur = s->cur;
                s->cur = br->section;
                // CONDBR19 has no distinct reloc kind in this object model; the
                // embedding encoder resolves asm-goto targets by symbol NAME
                // (intra-function) and never consults the kind for locals, so
                // JUMP26 serves as the carrier for both forms here.
                fixup_add(s, br->patch_off, br->target, CM_REL_AARCH64_JUMP26, 0);
                s->cur = saved_cur;
                continue;
            }
            as_error(s, "unresolved local branch target");
            continue;
        }
        uint8_t *data = s->secs[br->section].data;
        if (br->kind == AS_BR_X86_REL32) {
            int32_t rel = (int32_t)y->value - (int32_t)(br->inst_off);
            uint8_t *p = data + br->patch_off;
            p[0] = (uint8_t)rel; p[1] = (uint8_t)(rel >> 8);
            p[2] = (uint8_t)(rel >> 16); p[3] = (uint8_t)(rel >> 24);
        } else {
            int32_t rel = ((int32_t)y->value - (int32_t)br->inst_off) / 4;  // words
            uint8_t *p = data + br->patch_off;
            uint32_t w = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
            if (br->kind == AS_BR_A64_B26) w |= (uint32_t)(rel & 0x03FFFFFF);
            else                           w |= (uint32_t)((rel & 0x7FFFF) << 5);
            p[0] = (uint8_t)w; p[1] = (uint8_t)(w >> 8);
            p[2] = (uint8_t)(w >> 16); p[3] = (uint8_t)(w >> 24);
        }
    }
}

static cm_status finalize(as_state *s, cm_emit_unit *out) {
    if (s->had_error) return CM_ERR_INVALID_ARG;

    cm_emit_section *secs = cm_arena_alloc(s->arena, (s->nsec ? s->nsec : 1) * sizeof *secs,
                                           alignof(cm_emit_section));
    for (size_t i = 0; i < s->nsec; i++) {
        as_section *a = &s->secs[i];
        secs[i] = (cm_emit_section){ .name = a->name, .data = a->is_nobits ? nullptr : a->data,
                                     .size = a->len, .align = a->align, .is_code = a->is_code,
                                     .is_nobits = a->is_nobits, .is_writable = a->is_writable };
    }

    cm_emit_symbol *syms = cm_arena_alloc(s->arena, (s->nsym ? s->nsym : 1) * sizeof *syms,
                                          alignof(cm_emit_symbol));
    for (size_t i = 0; i < s->nsym; i++) {
        as_symbol *a = &s->syms[i];
        syms[i] = (cm_emit_symbol){ .name = a->name, .section = a->section, .value = a->value,
                                    .size = a->size, .bind = a->bind, .vis = a->vis,
                                    .is_func = a->is_func, .is_defined = a->is_defined };
    }

    cm_emit_reloc *relocs = cm_arena_alloc(s->arena, (s->nfix ? s->nfix : 1) * sizeof *relocs,
                                           alignof(cm_emit_reloc));
    for (size_t i = 0; i < s->nfix; i++) {
        as_fixup *f = &s->fixups[i];
        uint32_t si = sym_index(s, f->symname);
        if (si == CM_EMIT_UNDEF_SECTION) return CM_ERR_INVALID_ARG;
        relocs[i] = (cm_emit_reloc){ .section = f->section, .offset = f->offset, .sym = si,
                                     .kind = f->kind, .addend = f->addend };
    }

    out->arch = (uint8_t)(s->opts->target == CM_ASM_AARCH64 ? 1 : 0);
    out->secs = secs; out->nsec = s->nsec;
    out->syms = syms; out->nsym = s->nsym;
    out->relocs = relocs; out->nreloc = s->nfix;
    out->arena = s->arena;
    return CM_OK;
}

cm_status cm_asm_parse(cm_arena *arena, const cm_asm_options *opts,
                       const char *filename, const uint8_t *src, size_t len,
                       cm_emit_unit *out, cm_diag_engine *diag) {
    if (!arena || !opts || !src || !out) return CM_ERR_INVALID_ARG;

    as_state s; memset(&s, 0, sizeof s);
    s.arena = arena; s.opts = opts; s.filename = filename; s.diag = diag;
    s.p = (const char *)src; s.end = (const char *)src + len; s.line = 1;

    // Default section is .text (so a bare instruction stream is well-formed).
    s.cur = sec_new(&s, ".text", true, false, false);
    s.prev = s.cur;

    while (s.p < s.end) {
        parse_statement(&s);
        if (s.had_error) break;
        skip_ws(&s);
        if (s.p < s.end && (*s.p == '\n' || *s.p == ';')) { if (*s.p == '\n') s.line++; s.p++; }
    }
    if (!s.had_error) resolve_branches(&s);
    return finalize(&s, out);
}
