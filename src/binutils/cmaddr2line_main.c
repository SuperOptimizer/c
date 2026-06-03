// cmaddr2line_main.c — address -> file:line (rivals addr2line), docs/08 §8.8.
//
// Maps a runtime/section address to file:line[:column] + function name using
// DWARF line tables + .symtab. The DWARF line-program reader is shared with 07's
// debug-info reader (not yet wired through the MC layer); until then this does
// the .symtab-driven half: it resolves the enclosing FUNC symbol (with -f) and
// reports "??:0" for the line when no debug line info is present — the documented
// best-effort path. Reads addresses from argv or stdin. Bimodal (ELF + CMO).

#if defined(__APPLE__)
#  define _DARWIN_C_SOURCE 1
#else
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cm_arena.h"
#include "cm_bytesink.h"
#include "cm_textout.h"

#include "cm_bintool.h"

typedef struct {
    const char *exe;
    bool show_func;     // -f
    bool basenames;     // -s
    bool pretty;        // -p
    bool show_addr;     // -a
} a2l_opts;

// ---------------------------------------------------------------------------
// Minimal DWARF .debug_line reader (DWARF v4, with v5 header skip). Resolves a
// .text address to file:line by running the line-number program after applying
// the section's relocations (so a relocatable .o yields correct addresses too).
// Shares the producer's view of the format (cm_dwarf.c). Best-effort: on any
// malformed/unsupported construct it returns false and the caller falls back to
// "??:0".
// ---------------------------------------------------------------------------
typedef struct { const uint8_t *p, *end; bool err; } dr;

static uint8_t  dr_u8(dr *d)  { if (d->p >= d->end) { d->err = true; return 0; } return *d->p++; }
static uint16_t dr_u16(dr *d) { uint16_t v = dr_u8(d); v |= (uint16_t)dr_u8(d) << 8; return v; }
static uint32_t dr_u32(dr *d) { uint32_t v = 0; for (int i = 0; i < 4; i++) v |= (uint32_t)dr_u8(d) << (i*8); return v; }
static uint64_t dr_u64(dr *d) { uint64_t v = 0; for (int i = 0; i < 8; i++) v |= (uint64_t)dr_u8(d) << (i*8); return v; }
static uint64_t dr_uleb(dr *d) {
    uint64_t r = 0; int s = 0; uint8_t b;
    do { b = dr_u8(d); r |= (uint64_t)(b & 0x7F) << s; s += 7; } while (b & 0x80);
    return r;
}
static int64_t dr_sleb(dr *d) {
    int64_t r = 0; int s = 0; uint8_t b;
    do { b = dr_u8(d); r |= (int64_t)(b & 0x7F) << s; s += 7; } while (b & 0x80);
    if (s < 64 && (b & 0x40)) r |= -(int64_t)1 << s;
    return r;
}
static const char *dr_cstr(dr *d) {
    const char *s = (const char *)d->p;
    while (d->p < d->end && *d->p) d->p++;
    if (d->p >= d->end) { d->err = true; return ""; }
    d->p++;   // skip NUL
    return s;
}

// One resolved row.
typedef struct { uint64_t addr; uint32_t file, line, col; bool end_seq; } a2l_row;

// Apply .debug_line relocations into a private mutable copy so set_address bytes
// hold the final value (sym->value + addend). Returns the patched buffer.
static uint8_t *patch_line(const cm_obj *o, const cm_section *ls, cm_arena *arena) {
    uint8_t *buf = cm_arena_alloc(arena, ls->size ? ls->size : 1, 8);
    memcpy(buf, ls->data, ls->size);
    for (size_t i = 0; i < ls->nreloc; i++) {
        const cm_reloc *r = &ls->relocs[i];
        if (r->sym >= o->nsym) continue;
        const cm_symbol *s = &o->syms[r->sym];
        uint64_t base = 0;
        if (s->section < o->nsec) base = o->secs[s->section].vaddr; // 0 for .o
        uint64_t val = base + s->value + (uint64_t)r->addend;
        if (r->kind == CM_REL_ABS64 && r->offset + 8 <= ls->size)
            for (int b = 0; b < 8; b++) buf[r->offset + b] = (uint8_t)(val >> (b*8));
        else if ((r->kind == CM_REL_ABS32 || r->kind == CM_REL_ABS32S) &&
                 r->offset + 4 <= ls->size)
            for (int b = 0; b < 4; b++) buf[r->offset + b] = (uint8_t)(val >> (b*8));
    }
    return buf;
}

// Run the line program for the first unit and return the best row for `addr`.
static bool dwarf_line_lookup(const cm_obj *o, cm_arena *arena, uint64_t addr,
                              char *file_out, size_t file_cap, uint32_t *line_out) {
    const cm_section *ls = nullptr;
    for (size_t i = 0; i < o->nsec; i++)
        if (strcmp(o->secs[i].name, ".debug_line") == 0) { ls = &o->secs[i]; break; }
    if (!ls || !ls->data || ls->size < 16) return false;

    uint8_t *buf = patch_line(o, ls, arena);
    dr d = { .p = buf, .end = buf + ls->size };

    // file-name table (1-based for v4). Cap at 64 entries.
    const char *files[64]; uint32_t nfiles = 0;

    while (d.p < d.end && !d.err) {
        const uint8_t *unit_start = d.p;
        uint32_t unit_len = dr_u32(&d);
        if (unit_len == 0 || unit_len == 0xFFFFFFFFu) break;   // 64-bit DWARF: unsupported
        const uint8_t *unit_end = d.p + unit_len;
        uint16_t ver = dr_u16(&d);
        if (ver < 2 || ver > 5) break;
        if (ver >= 5) { dr_u8(&d); dr_u8(&d); }   // address_size, seg_sel_size
        uint32_t header_len = dr_u32(&d);
        const uint8_t *prog = d.p + header_len;
        uint8_t min_inst = dr_u8(&d);
        if (ver >= 4) dr_u8(&d);                  // max_ops_per_inst
        uint8_t default_is_stmt = dr_u8(&d); (void)default_is_stmt;
        int8_t line_base = (int8_t)dr_u8(&d);
        uint8_t line_range = dr_u8(&d);
        uint8_t opcode_base = dr_u8(&d);
        uint8_t std_lens[16]; memset(std_lens, 0, sizeof std_lens);
        for (uint8_t i = 1; i < opcode_base && i < 16; i++) std_lens[i] = dr_u8(&d);

        if (ver <= 4) {
            // include_directories
            for (;;) { const char *s = dr_cstr(&d); if (!s[0]) break; }
            // file_names
            for (;;) {
                const char *nm = dr_cstr(&d);
                if (!nm[0]) break;
                (void)dr_uleb(&d); (void)dr_uleb(&d); (void)dr_uleb(&d);
                if (nfiles < 64) files[nfiles++] = nm;
            }
        }
        // (v5 header parsing omitted; our producer emits v4. Fall through to run
        //  the program with whatever file table we have.)

        // ---- run the program ----
        d.p = prog;
        uint64_t a_addr = 0; uint32_t a_file = 1, a_line = 1, a_col = 0;
        a2l_row prev; bool have_prev = false;
        memset(&prev, 0, sizeof prev);

        #define EMIT_ROW(endseq) do { \
            a2l_row cur = { .addr = a_addr, .file = a_file, .line = a_line, \
                            .col = a_col, .end_seq = (endseq) }; \
            if (have_prev && !prev.end_seq && addr >= prev.addr && addr < cur.addr) { \
                uint32_t fi = prev.file ? prev.file - 1 : 0; \
                const char *fn = (fi < nfiles) ? files[fi] : "??"; \
                snprintf(file_out, file_cap, "%s", fn); \
                *line_out = prev.line; \
                return true; \
            } \
            prev = cur; have_prev = true; \
        } while (0)

        while (d.p < unit_end && !d.err) {
            uint8_t op = dr_u8(&d);
            if (op == 0) {
                // extended
                uint64_t len = dr_uleb(&d);
                const uint8_t *next = d.p + len;
                uint8_t sub = dr_u8(&d);
                if (sub == 0x02 /*set_address*/) a_addr = dr_u64(&d);
                else if (sub == 0x01 /*end_sequence*/) {
                    EMIT_ROW(true);
                    a_addr = 0; a_file = 1; a_line = 1; a_col = 0;
                    have_prev = false;
                }
                d.p = next;
            } else if (op < opcode_base) {
                switch (op) {
                    case 0x01: EMIT_ROW(false); break;             // copy
                    case 0x02: a_addr += dr_uleb(&d) * min_inst; break; // advance_pc
                    case 0x03: a_line += (uint32_t)dr_sleb(&d); break;  // advance_line
                    case 0x04: a_file = (uint32_t)dr_uleb(&d); break;   // set_file
                    case 0x05: a_col = (uint32_t)dr_uleb(&d); break;    // set_column
                    case 0x06: break;                              // negate_stmt
                    case 0x07: break;                              // set_basic_block
                    case 0x08: {                                   // const_add_pc
                        uint8_t adj = 255 - opcode_base;
                        a_addr += (adj / line_range) * min_inst; break;
                    }
                    case 0x09: a_addr += dr_u16(&d); break;        // fixed_advance_pc
                    default:
                        for (uint8_t k = 0; k < std_lens[op]; k++) (void)dr_uleb(&d);
                        break;
                }
            } else {
                // special opcode
                uint8_t adj = op - opcode_base;
                a_addr += (adj / line_range) * min_inst;
                a_line += line_base + (adj % line_range);
                EMIT_ROW(false);
            }
        }
        #undef EMIT_ROW
        d.p = unit_end;
        (void)unit_start;
    }
    return false;
}

// Resolve `addr` to the enclosing defined FUNC/OBJECT symbol, if any.
static const cm_symbol *resolve(const cm_obj *o, uint64_t addr) {
    const cm_symbol *best = nullptr;
    uint64_t best_val = 0;
    for (size_t i = 0; i < o->nsym; i++) {
        const cm_symbol *s = &o->syms[i];
        if (s->name[0] == '\0') continue;
        if (s->section >= o->nsec) continue;        // only section-relative defs
        if (s->type != CM_SYM_FUNC && s->type != CM_SYM_OBJECT) continue;
        uint64_t lo = s->value;
        uint64_t hi = s->value + (s->size ? s->size : 1);
        if (addr >= lo && addr < hi) {
            if (!best || lo >= best_val) { best = s; best_val = lo; }
        }
    }
    return best;
}

static void report(cm_bytes *b, const cm_obj *o, uint64_t addr,
                   const a2l_opts *op, cm_arena *arena) {
    if (op->show_addr) {
        cm_text_puts(b, "0x");
        cm_text_hex_u64(b, addr, 0);
        cm_text_putc(b, op->pretty ? ' ' : '\n');
    }
    const cm_symbol *s = resolve(o, addr);
    if (op->show_func) {
        if (op->pretty) cm_text_puts(b, "");
        cm_text_puts(b, s ? s->name : "??");
        cm_text_putc(b, op->pretty ? ' ' : '\n');
        if (op->pretty) cm_text_puts(b, "at ");
    }
    // DWARF .debug_line lookup; fall back to "??:0" when unavailable.
    char file[1024]; uint32_t line = 0;
    if (dwarf_line_lookup(o, arena, addr, file,
                          sizeof file, &line) && line) {
        const char *shown = file;
        if (op->basenames) {
            const char *slash = strrchr(file, '/');
            if (slash) shown = slash + 1;
        }
        cm_text_puts(b, shown);
        cm_text_putc(b, ':');
        cm_text_u64(b, line);
        cm_text_putc(b, '\n');
    } else {
        cm_text_puts(b, "??:0\n");
    }
}

static void usage(FILE *f) {
    fputs("cmaddr2line — address -> file:line (docs/08 §8.8)\n"
          "usage: cmaddr2line -e FILE [-f] [-s] [-p] [-a] addr...\n", f);
}

int main(int argc, char **argv) {
    cm_arena *arena = cm_arena_create(0);
    if (!arena) { fprintf(stderr, "cmaddr2line: out of memory\n"); return 1; }

    a2l_opts opt = {0};
    cm_bin_fmt_pref pref = CM_BIN_FMT_AUTO;
    const char *addrs[256]; int naddr = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if      (strcmp(a, "-e") == 0 && i + 1 < argc) opt.exe = argv[++i];
        else if (strncmp(a, "-e", 2) == 0 && a[2]) opt.exe = a + 2;
        else if (strcmp(a, "-f") == 0) opt.show_func = true;
        else if (strcmp(a, "-s") == 0) opt.basenames = true;
        else if (strcmp(a, "-p") == 0) opt.pretty = true;
        else if (strcmp(a, "-a") == 0) opt.show_addr = true;
        else if (strcmp(a, "-C") == 0) { /* demangle: C no-op */ }
        else if (strcmp(a, "-i") == 0) { /* inline frames: best-effort */ }
        else if (strcmp(a, "--llvm") == 0) { /* llvm style: accepted */ }
        else if (strcmp(a, "--format=elf") == 0) pref = CM_BIN_FMT_ELF;
        else if (strcmp(a, "--format=cmo") == 0) pref = CM_BIN_FMT_CMO;
        else if (strcmp(a, "--help") == 0) { usage(stdout); return 0; }
        else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "cmaddr2line: unknown option '%s'\n", a); return 2;
        } else if (naddr < 256) addrs[naddr++] = a;
    }
    if (!opt.exe) { fprintf(stderr, "cmaddr2line: missing -e FILE\n"); usage(stderr); return 2; }

    cm_obj *o = nullptr;
    if (cm_bin_load("cmaddr2line", opt.exe, pref, arena, &o) != CM_OK) return 1;

    cm_bytes out; cm_bytes_init(&out, arena);
    if (naddr > 0) {
        for (int i = 0; i < naddr; i++) {
            uint64_t v = (uint64_t)strtoull(addrs[i], nullptr, 0);
            report(&out, o, v, &opt, arena);
        }
    } else {
        // read addresses from stdin
        char line[256];
        while (fgets(line, sizeof line, stdin)) {
            uint64_t v = (uint64_t)strtoull(line, nullptr, 0);
            report(&out, o, v, &opt, arena);
        }
    }
    return cm_bin_emit_stdout(&out) == CM_OK ? 0 : 1;
}
