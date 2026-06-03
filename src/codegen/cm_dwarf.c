// cm_dwarf.c — the DWARF debug-info producer (docs/07 debug-info; M8e Phase 1).
//
// Emits DWARF version 4 (chosen for a simpler, well-validated line-program header
// and file table than v5's directory/file format descriptors). Sections produced:
//   .debug_abbrev  — the abbreviation table (compile_unit, subprogram)
//   .debug_info    — one DW_TAG_compile_unit + one DW_TAG_subprogram per function
//   .debug_line    — the line-number program (address rows -> file:line:col)
//   .debug_str     — string pool for DW_AT_name/comp_dir/producer
//
// Determinism: file table is built in first-encounter order over the sorted rows;
// all offsets are computed, never hashed; no timestamps or addresses leak.
#include "cm_dwarf.h"

#include <string.h>

#include "cm_arena.h"
#include "cm_source.h"   // cm_srcmgr_presumed (cm_loc -> file:line:col)
#include "cm_ir.h"       // cm_type (DWARF type DIE graph). NOTE: cm_dwarf.c must
                         // not include cm_object.h (the cm_ir/cm_object seam).

// ---- growable byte buffer (arena) ------------------------------------------
typedef struct {
    uint8_t  *data; size_t len; size_t cap;
    cm_arena *arena;
} dwbuf;

static void dw_reserve(dwbuf *b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2 : 256;
    while (nc < b->len + extra) nc *= 2;
    uint8_t *nb = cm_arena_alloc(b->arena, nc, 16);
    if (b->len) memcpy(nb, b->data, b->len);
    b->data = nb; b->cap = nc;
}
static void dw_u8(dwbuf *b, uint8_t v)  { dw_reserve(b, 1); b->data[b->len++] = v; }
static void dw_u16(dwbuf *b, uint16_t v){ dw_u8(b, (uint8_t)v); dw_u8(b, (uint8_t)(v >> 8)); }
static void dw_u32(dwbuf *b, uint32_t v){ for (int i = 0; i < 4; i++) dw_u8(b, (uint8_t)(v >> (i * 8))); }
static void dw_u64(dwbuf *b, uint64_t v){ for (int i = 0; i < 8; i++) dw_u8(b, (uint8_t)(v >> (i * 8))); }
static void dw_bytes(dwbuf *b, const void *p, size_t n) {
    dw_reserve(b, n); memcpy(b->data + b->len, p, n); b->len += n;
}
static void dw_str(dwbuf *b, const char *s) { dw_bytes(b, s, strlen(s) + 1); }

static void dw_uleb(dwbuf *b, uint64_t v) {
    do {
        uint8_t byte = v & 0x7Fu; v >>= 7;
        if (v) byte |= 0x80u;
        dw_u8(b, byte);
    } while (v);
}
static void dw_sleb(dwbuf *b, int64_t v) {
    bool more = true;
    while (more) {
        uint8_t byte = (uint8_t)(v & 0x7F); v >>= 7;
        if ((v == 0 && !(byte & 0x40)) || (v == -1 && (byte & 0x40))) more = false;
        else byte |= 0x80u;
        dw_u8(b, byte);
    }
}

// ---- .debug_str pool (deduplicated, deterministic) -------------------------
typedef struct { dwbuf buf; } strpool;

static uint32_t str_add(strpool *p, const char *s) {
    if (!s) s = "";
    // Linear scan for an existing identical string (small pools; deterministic).
    size_t off = 0;
    while (off < p->buf.len) {
        const char *cand = (const char *)p->buf.data + off;
        if (strcmp(cand, s) == 0) return (uint32_t)off;
        off += strlen(cand) + 1;
    }
    uint32_t at = (uint32_t)p->buf.len;
    dw_str(&p->buf, s);
    return at;
}

// A DW_FORM_strp reference: a 4-byte slot in .debug_info that must be relocated
// against the .debug_str section symbol (addend = the string's pool offset). The
// LINKER concatenates/merges .debug_str across inputs, so a raw offset is only
// valid before linking; gdb rejects unrelocated strp ("pointing outside of
// .debug_str"). We therefore record every strp site and emit ABS32 relocs.
typedef struct {
    uint64_t *off;     // .debug_info byte offsets of each 4-byte strp slot
    int64_t  *addend;  // .debug_str offset of the referenced string
    size_t    n, cap;
    cm_arena *arena;
} strpfix;

// Emit a DW_FORM_strp value (4 bytes) for string `s`, recording a fixup.
static void emit_strp(dwbuf *b, strpool *sp, strpfix *sf, const char *s) {
    uint32_t so = str_add(sp, s);
    if (sf->n == sf->cap) {
        size_t nc = sf->cap ? sf->cap * 2 : 32;
        uint64_t *no = cm_arena_alloc(sf->arena, nc * sizeof *no, alignof(uint64_t));
        int64_t  *na = cm_arena_alloc(sf->arena, nc * sizeof *na, alignof(int64_t));
        if (sf->n) { memcpy(no, sf->off, sf->n * sizeof *no);
                     memcpy(na, sf->addend, sf->n * sizeof *na); }
        sf->off = no; sf->addend = na; sf->cap = nc;
    }
    sf->off[sf->n] = b->len;
    sf->addend[sf->n] = (int64_t)so;
    sf->n++;
    dw_u32(b, so);
}

// ---- DWARF constants we use ------------------------------------------------
#define DW_TAG_array_type       0x01
#define DW_TAG_enumeration_type 0x04
#define DW_TAG_formal_parameter 0x05
#define DW_TAG_member           0x0d
#define DW_TAG_pointer_type     0x0f
#define DW_TAG_compile_unit     0x11
#define DW_TAG_structure_type   0x13
#define DW_TAG_subroutine_type  0x15
#define DW_TAG_typedef          0x16
#define DW_TAG_variable         0x34
#define DW_TAG_base_type        0x24
#define DW_TAG_const_type       0x26
#define DW_TAG_enumerator       0x28
#define DW_TAG_subrange_type    0x21
#define DW_TAG_subprogram       0x2e
#define DW_TAG_unspecified_parameters 0x18

#define DW_CHILDREN_no   0x00
#define DW_CHILDREN_yes  0x01

#define DW_AT_name        0x03
#define DW_AT_byte_size   0x0b
#define DW_AT_encoding    0x3e
#define DW_AT_comp_dir    0x1b
#define DW_AT_producer    0x25
#define DW_AT_language    0x13
#define DW_AT_low_pc      0x11
#define DW_AT_high_pc     0x12
#define DW_AT_stmt_list   0x10
#define DW_AT_external    0x3f
#define DW_AT_decl_file   0x3a
#define DW_AT_decl_line   0x3b
#define DW_AT_type        0x49
#define DW_AT_location    0x02
#define DW_AT_frame_base  0x40
#define DW_AT_data_member_location 0x38
#define DW_AT_upper_bound 0x2f
#define DW_AT_count       0x37
#define DW_AT_const_value 0x1c
#define DW_AT_prototyped  0x27

#define DW_FORM_addr      0x01
#define DW_FORM_data1     0x0b
#define DW_FORM_data2     0x05
#define DW_FORM_data4     0x06
#define DW_FORM_data8     0x07
#define DW_FORM_sdata     0x0d
#define DW_FORM_strp      0x0e
#define DW_FORM_sec_offset 0x17
#define DW_FORM_flag      0x0c
#define DW_FORM_flag_present 0x19
#define DW_FORM_udata     0x0f
#define DW_FORM_ref4      0x13
#define DW_FORM_exprloc   0x18

#define DW_ATE_address    0x01
#define DW_ATE_boolean    0x02
#define DW_ATE_float      0x04
#define DW_ATE_signed     0x05
#define DW_ATE_signed_char 0x06
#define DW_ATE_unsigned   0x07
#define DW_ATE_unsigned_char 0x08

#define DW_OP_fbreg       0x91
#define DW_OP_reg6        0x56   // x86-64 rbp
#define DW_OP_reg29       0x9d   // ... (we emit DW_OP_regN via 0x50 + N for N<32)
#define DW_OP_regx        0x90

#define DW_LANG_C11       0x1d

// Abbrev codes (Phase 2). Stable, deterministic.
enum {
    AB_CU = 1, AB_SUBPROG, AB_SUBPROG_VOID, AB_FORMAL, AB_VAR,
    AB_BASE, AB_PTR, AB_PTR_VOID, AB_ARRAY, AB_SUBRANGE,
    AB_STRUCT, AB_MEMBER, AB_CONST, AB_TYPEDEF, AB_SUBROUTINE,
    AB_ENUM, AB_ENUMERATOR, AB_SUBROUTINE_VOID,
};

// Line-program standard opcodes
#define DW_LNS_copy             0x01
#define DW_LNS_advance_pc       0x02
#define DW_LNS_advance_line     0x03
#define DW_LNS_set_file         0x04
#define DW_LNS_set_column       0x05
#define DW_LNS_negate_stmt      0x06
#define DW_LNS_const_add_pc     0x08
#define DW_LNS_fixed_advance_pc 0x09
// Extended opcodes
#define DW_LNE_end_sequence     0x01
#define DW_LNE_set_address      0x02

// ---- file table (distinct presumed filenames, first-encounter order) -------
typedef struct {
    const char **names; size_t n; size_t cap;
    cm_arena    *arena;
} filetab;

// Returns the 1-based DWARF v4 file index for `name`, adding it if new.
static uint32_t file_index(filetab *ft, const char *name) {
    if (!name) name = "<unknown>";
    for (size_t i = 0; i < ft->n; i++)
        if (strcmp(ft->names[i], name) == 0) return (uint32_t)(i + 1);
    if (ft->n == ft->cap) {
        size_t nc = ft->cap ? ft->cap * 2 : 8;
        const char **nn = cm_arena_alloc(ft->arena, nc * sizeof *nn, alignof(const char *));
        if (ft->n) memcpy(nn, ft->names, ft->n * sizeof *nn);
        ft->names = nn; ft->cap = nc;
    }
    ft->names[ft->n++] = name;
    return (uint32_t)ft->n;
}

// ===========================================================================
// .debug_abbrev
// ===========================================================================
static void ab_attr(dwbuf *b, uint64_t at, uint64_t form) { dw_uleb(b, at); dw_uleb(b, form); }
static void ab_begin(dwbuf *b, uint64_t code, uint64_t tag, uint8_t children) {
    dw_uleb(b, code); dw_uleb(b, tag); dw_u8(b, children);
}
static void ab_end(dwbuf *b) { dw_uleb(b, 0); dw_uleb(b, 0); }

static void build_abbrev(dwbuf *b) {
    ab_begin(b, AB_CU, DW_TAG_compile_unit, DW_CHILDREN_yes);
    ab_attr(b, DW_AT_producer, DW_FORM_strp);
    ab_attr(b, DW_AT_language, DW_FORM_data2);
    ab_attr(b, DW_AT_name,     DW_FORM_strp);
    ab_attr(b, DW_AT_comp_dir, DW_FORM_strp);
    ab_attr(b, DW_AT_low_pc,   DW_FORM_addr);
    ab_attr(b, DW_AT_high_pc,  DW_FORM_data8);
    ab_attr(b, DW_AT_stmt_list,DW_FORM_sec_offset);
    ab_end(b);

    ab_begin(b, AB_SUBPROG, DW_TAG_subprogram, DW_CHILDREN_yes);
    ab_attr(b, DW_AT_external,  DW_FORM_flag);
    ab_attr(b, DW_AT_name,      DW_FORM_strp);
    ab_attr(b, DW_AT_decl_file, DW_FORM_udata);
    ab_attr(b, DW_AT_decl_line, DW_FORM_udata);
    ab_attr(b, DW_AT_type,      DW_FORM_ref4);
    ab_attr(b, DW_AT_low_pc,    DW_FORM_addr);
    ab_attr(b, DW_AT_high_pc,   DW_FORM_data8);
    ab_attr(b, DW_AT_frame_base,DW_FORM_exprloc);
    ab_end(b);

    ab_begin(b, AB_SUBPROG_VOID, DW_TAG_subprogram, DW_CHILDREN_yes);
    ab_attr(b, DW_AT_external,  DW_FORM_flag);
    ab_attr(b, DW_AT_name,      DW_FORM_strp);
    ab_attr(b, DW_AT_decl_file, DW_FORM_udata);
    ab_attr(b, DW_AT_decl_line, DW_FORM_udata);
    ab_attr(b, DW_AT_low_pc,    DW_FORM_addr);
    ab_attr(b, DW_AT_high_pc,   DW_FORM_data8);
    ab_attr(b, DW_AT_frame_base,DW_FORM_exprloc);
    ab_end(b);

    ab_begin(b, AB_FORMAL, DW_TAG_formal_parameter, DW_CHILDREN_no);
    ab_attr(b, DW_AT_name,     DW_FORM_strp);
    ab_attr(b, DW_AT_type,     DW_FORM_ref4);
    ab_attr(b, DW_AT_location, DW_FORM_exprloc);
    ab_end(b);

    ab_begin(b, AB_VAR, DW_TAG_variable, DW_CHILDREN_no);
    ab_attr(b, DW_AT_name,     DW_FORM_strp);
    ab_attr(b, DW_AT_type,     DW_FORM_ref4);
    ab_attr(b, DW_AT_location, DW_FORM_exprloc);
    ab_end(b);

    ab_begin(b, AB_BASE, DW_TAG_base_type, DW_CHILDREN_no);
    ab_attr(b, DW_AT_name,      DW_FORM_strp);
    ab_attr(b, DW_AT_encoding,  DW_FORM_data1);
    ab_attr(b, DW_AT_byte_size, DW_FORM_data1);
    ab_end(b);

    ab_begin(b, AB_PTR, DW_TAG_pointer_type, DW_CHILDREN_no);
    ab_attr(b, DW_AT_byte_size, DW_FORM_data1);
    ab_attr(b, DW_AT_type,      DW_FORM_ref4);
    ab_end(b);

    ab_begin(b, AB_PTR_VOID, DW_TAG_pointer_type, DW_CHILDREN_no);
    ab_attr(b, DW_AT_byte_size, DW_FORM_data1);
    ab_end(b);

    ab_begin(b, AB_ARRAY, DW_TAG_array_type, DW_CHILDREN_yes);
    ab_attr(b, DW_AT_type,      DW_FORM_ref4);
    ab_end(b);

    ab_begin(b, AB_SUBRANGE, DW_TAG_subrange_type, DW_CHILDREN_no);
    ab_attr(b, DW_AT_count,     DW_FORM_udata);
    ab_end(b);

    ab_begin(b, AB_STRUCT, DW_TAG_structure_type, DW_CHILDREN_yes);
    ab_attr(b, DW_AT_name,      DW_FORM_strp);
    ab_attr(b, DW_AT_byte_size, DW_FORM_udata);
    ab_end(b);

    ab_begin(b, AB_MEMBER, DW_TAG_member, DW_CHILDREN_no);
    ab_attr(b, DW_AT_name,      DW_FORM_strp);
    ab_attr(b, DW_AT_type,      DW_FORM_ref4);
    ab_attr(b, DW_AT_data_member_location, DW_FORM_udata);
    ab_end(b);

    ab_begin(b, AB_CONST, DW_TAG_const_type, DW_CHILDREN_no);
    ab_attr(b, DW_AT_type,      DW_FORM_ref4);
    ab_end(b);

    ab_begin(b, AB_TYPEDEF, DW_TAG_typedef, DW_CHILDREN_no);
    ab_attr(b, DW_AT_name,      DW_FORM_strp);
    ab_attr(b, DW_AT_type,      DW_FORM_ref4);
    ab_end(b);

    ab_begin(b, AB_SUBROUTINE, DW_TAG_subroutine_type, DW_CHILDREN_no);
    ab_attr(b, DW_AT_prototyped, DW_FORM_flag_present);
    ab_attr(b, DW_AT_type,       DW_FORM_ref4);
    ab_end(b);

    ab_begin(b, AB_SUBROUTINE_VOID, DW_TAG_subroutine_type, DW_CHILDREN_no);
    ab_attr(b, DW_AT_prototyped, DW_FORM_flag_present);
    ab_end(b);

    dw_uleb(b, 0);   // end of abbrev table
}

// ===========================================================================
// .debug_line  (DWARF v4 line-number program)
// ===========================================================================
// Returns the section bytes; appends one DW_LNE_set_address reloc request per
// function start via the sink, against the .text symbol.
typedef struct {
    uint64_t off;        // offset within .debug_line at which a 64-bit address sits
    uint64_t text_off;   // .text addend for that address (function/row start)
} addr_fixup;

static const uint8_t LINE_MIN_INST_LEN   = 1;
static const uint8_t LINE_MAX_OPS        = 1;
static const int8_t  LINE_BASE           = -5;
static const uint8_t LINE_RANGE          = 14;
static const uint8_t LINE_OPCODE_BASE    = 13;

static void build_line(dwbuf *b, const cm_dwarf_info *info, filetab *ft,
                       addr_fixup **out_fix, size_t *out_nfix, cm_arena *arena) {
    // First pass over rows resolves presumed positions and populates ft so the
    // header file table is complete before we stream the program.
    typedef struct { uint64_t text_off; uint32_t file, line, col; bool is_stmt; } prow;
    prow *prows = cm_arena_alloc(arena, (info->nrow ? info->nrow : 1) * sizeof *prows,
                                 alignof(prow));
    size_t np = 0;
    for (size_t i = 0; i < info->nrow; i++) {
        cm_pos p = cm_srcmgr_presumed(info->srcmgr, info->rows[i].loc);
        if (p.line == 0) continue;
        prows[np++] = (prow){ .text_off = info->rows[i].text_off,
                              .file = file_index(ft, p.filename),
                              .line = p.line, .col = p.col,
                              .is_stmt = info->rows[i].is_stmt };
    }

    // ---- header ----
    // unit_length (u32) + header. We back-patch unit_length and header_length.
    size_t unit_len_pos = b->len;
    dw_u32(b, 0);                 // unit_length placeholder
    size_t after_len = b->len;
    dw_u16(b, 4);                 // version
    size_t hlen_pos = b->len;
    dw_u32(b, 0);                 // header_length placeholder
    size_t after_hlen = b->len;
    dw_u8(b, LINE_MIN_INST_LEN);  // minimum_instruction_length
    dw_u8(b, LINE_MAX_OPS);       // maximum_operations_per_instruction (v4)
    dw_u8(b, 1);                  // default_is_stmt
    dw_u8(b, (uint8_t)LINE_BASE); // line_base (signed)
    dw_u8(b, LINE_RANGE);         // line_range
    dw_u8(b, LINE_OPCODE_BASE);   // opcode_base
    // standard_opcode_lengths[1..opcode_base-1]
    static const uint8_t std_lens[12] = { 0,1,1,1,1,0,0,0,1,0,0,1 };
    for (int i = 0; i < 12; i++) dw_u8(b, std_lens[i]);
    // include_directories: empty (just terminator)
    dw_u8(b, 0);
    // file_names: name, dir_index(uleb), mtime(uleb), length(uleb); terminator 0
    for (size_t i = 0; i < ft->n; i++) {
        dw_str(b, ft->names[i]);
        dw_uleb(b, 0);   // directory index 0 (comp_dir)
        dw_uleb(b, 0);   // mtime
        dw_uleb(b, 0);   // length
    }
    dw_u8(b, 0);   // end of file_names
    // back-patch header_length (bytes after the header_length field to end of hdr)
    uint32_t hlen = (uint32_t)(b->len - after_hlen);
    b->data[hlen_pos+0] = (uint8_t)hlen;       b->data[hlen_pos+1] = (uint8_t)(hlen >> 8);
    b->data[hlen_pos+2] = (uint8_t)(hlen >> 16); b->data[hlen_pos+3] = (uint8_t)(hlen >> 24);

    // ---- line-number program ----
    // Emit one sequence per function range so each gets its own set_address /
    // end_sequence (clean for llvm-dwarfdump and addr2line). Rows are grouped by
    // the function whose [text_off, text_off+len) contains them.
    addr_fixup *fix = cm_arena_alloc(arena, (info->nfunc ? info->nfunc : 1) * sizeof *fix,
                                     alignof(addr_fixup));
    size_t nfix = 0;

    for (size_t fi = 0; fi < info->nfunc; fi++) {
        const cm_dwarf_func *fn = &info->funcs[fi];
        uint64_t fstart = fn->text_off, fend = fn->text_off + fn->text_len;

        // DW_LNE_set_address <fstart> : extended opcode, len, sub-opcode, addr.
        dw_u8(b, 0);                 // extended opcode marker
        dw_uleb(b, 1 + 8);           // length: sub-opcode + 8-byte address
        dw_u8(b, DW_LNE_set_address);
        fix[nfix++] = (addr_fixup){ .off = b->len, .text_off = fstart };
        dw_u64(b, 0);                // address placeholder (relocated to .text+fstart)

        // Synthetic opening row at low_pc so the whole function body (including the
        // prologue + parameter stores) has line info; without it a debugger that
        // breaks at low_pc finds "no line number information" and reads params
        // before they are spilled to their frame slots. Use the function's decl
        // line/file (resolved from decl_loc), falling back to the first real row.
        cm_pos dpos = cm_srcmgr_presumed(info->srcmgr, fn->decl_loc);
        uint32_t open_file = 1, open_line = 1;
        if (dpos.line && dpos.filename) { open_file = file_index(ft, dpos.filename); open_line = dpos.line; }
        else for (size_t i = 0; i < np; i++)
            if (prows[i].text_off >= fstart && prows[i].text_off < fend) { open_file = prows[i].file; open_line = prows[i].line; break; }

        uint64_t cur_addr = fstart;
        uint32_t cur_line = 1, cur_file = 1, cur_col = 0;
        bool cur_stmt = true;
        bool wrote_any = false;

        // Emit the opening row at fstart.
        if (open_file != cur_file) { dw_u8(b, DW_LNS_set_file); dw_uleb(b, open_file); cur_file = open_file; }
        { int64_t dl = (int64_t)open_line - (int64_t)cur_line;
          if (dl) { dw_u8(b, DW_LNS_advance_line); dw_sleb(b, dl); cur_line = open_line; } }
        dw_u8(b, DW_LNS_copy);
        bool need_prologue_end = true;   // mark the first *statement* row after entry

        for (size_t i = 0; i < np; i++) {
            if (prows[i].text_off < fstart || prows[i].text_off >= fend) continue;
            // set_file
            if (prows[i].file != cur_file) {
                dw_u8(b, DW_LNS_set_file); dw_uleb(b, prows[i].file);
                cur_file = prows[i].file;
            }
            // set_column
            if (prows[i].col != cur_col) {
                dw_u8(b, DW_LNS_set_column); dw_uleb(b, prows[i].col);
                cur_col = prows[i].col;
            }
            if (prows[i].is_stmt != cur_stmt) {
                dw_u8(b, DW_LNS_negate_stmt); cur_stmt = prows[i].is_stmt;
            }
            // advance address
            uint64_t da = prows[i].text_off - cur_addr;
            if (da) { dw_u8(b, DW_LNS_advance_pc); dw_uleb(b, da); cur_addr = prows[i].text_off; }
            // advance line
            int64_t dl = (int64_t)prows[i].line - (int64_t)cur_line;
            if (dl) { dw_u8(b, DW_LNS_advance_line); dw_sleb(b, dl); cur_line = prows[i].line; }
            // Mark the first row at a NEW address (past the prologue) as the
            // prologue end so a debugger breaks after parameter stores.
            if (need_prologue_end && prows[i].text_off > fstart) {
                dw_u8(b, 0x0a /* DW_LNS_set_prologue_end */);
                need_prologue_end = false;
            }
            // append a row
            dw_u8(b, DW_LNS_copy);
            wrote_any = true;
        }
        (void)wrote_any;

        // advance to function end, then end_sequence
        uint64_t da = fend - cur_addr;
        if (da) { dw_u8(b, DW_LNS_advance_pc); dw_uleb(b, da); }
        dw_u8(b, 0); dw_uleb(b, 1); dw_u8(b, DW_LNE_end_sequence);
    }

    // back-patch unit_length (everything after the length field)
    uint32_t ul = (uint32_t)(b->len - after_len);
    b->data[unit_len_pos+0] = (uint8_t)ul;       b->data[unit_len_pos+1] = (uint8_t)(ul >> 8);
    b->data[unit_len_pos+2] = (uint8_t)(ul >> 16); b->data[unit_len_pos+3] = (uint8_t)(ul >> 24);

    *out_fix = fix; *out_nfix = nfix;
    (void)after_len;
}

// ===========================================================================
// .debug_info  (one CU + type DIE graph + one subprogram per function)
// ===========================================================================
typedef struct {
    uint64_t off;        // offset within .debug_info of an 8-byte address slot
    uint64_t text_off;   // addend into .text
} info_fixup;

// ---- type DIE table: maps a distinct IR cm_type* to its CU-relative offset ---
// Offsets are filled as type DIEs are emitted (in dependency order). A DIE's
// ref4 to a type uses the CU-relative offset = the byte position in `b` of that
// DIE (b->len at emit time, since the CU starts at b offset 0 here).
typedef struct {
    const cm_type **types;   // distinct types, parallel to offs
    uint32_t       *offs;    // CU-relative offset of each type's DIE (0 if not yet emitted)
    bool           *emitted;
    size_t          n, cap;
    cm_arena       *arena;
} typetab;

static size_t tt_find(typetab *tt, const cm_type *ty) {
    for (size_t i = 0; i < tt->n; i++) if (tt->types[i] == ty) return i;
    return (size_t)-1;
}
static size_t tt_intern(typetab *tt, const cm_type *ty) {
    size_t i = tt_find(tt, ty);
    if (i != (size_t)-1) return i;
    if (tt->n == tt->cap) {
        size_t nc = tt->cap ? tt->cap * 2 : 16;
        const cm_type **nt = cm_arena_alloc(tt->arena, nc * sizeof *nt, alignof(const cm_type *));
        uint32_t *no = cm_arena_alloc(tt->arena, nc * sizeof *no, alignof(uint32_t));
        bool *ne = cm_arena_alloc(tt->arena, nc * sizeof *ne, alignof(bool));
        if (tt->n) { memcpy(nt, tt->types, tt->n * sizeof *nt);
                     memcpy(no, tt->offs, tt->n * sizeof *no);
                     memcpy(ne, tt->emitted, tt->n * sizeof *ne); }
        tt->types = nt; tt->offs = no; tt->emitted = ne; tt->cap = nc;
    }
    tt->types[tt->n] = ty; tt->offs[tt->n] = 0; tt->emitted[tt->n] = false;
    return tt->n++;
}

// Collect the transitive closure of types reachable from `ty` into the table.
static void tt_collect(typetab *tt, const cm_type *ty) {
    if (!ty) return;
    if (tt_find(tt, ty) != (size_t)-1) return;
    tt_intern(tt, ty);
    switch (ty->kind) {
        case CM_TY_PTR:    break;   // IR pointers are opaque (no pointee type)
        case CM_TY_ARRAY:  tt_collect(tt, ty->u.arr.elt); break;
        case CM_TY_VECTOR: tt_collect(tt, ty->u.vec.elt); break;
        case CM_TY_STRUCT:
            for (uint32_t i = 0; i < ty->u.st.nfields; i++)
                tt_collect(tt, ty->u.st.fields[i]);
            break;
        case CM_TY_FUNC:
            tt_collect(tt, ty->u.fn.ret);
            for (uint32_t i = 0; i < ty->u.fn.nparams; i++)
                tt_collect(tt, ty->u.fn.params[i]);
            break;
        default: break;
    }
}

// Choose a base-type name + DWARF encoding for an IR integer/float. The IR has
// lost source signedness; integers are emitted as signed (the C default for the
// dominant `int`/`long`), with i1 as boolean and i8 as signed char.
static const char *base_int_name(uint32_t bits) {
    switch (bits) {
        case 1:  return "_Bool";
        case 8:  return "char";
        case 16: return "short";
        case 32: return "int";
        case 64: return "long";
        default: return "int";
    }
}
static const char *base_fp_name(cm_fpkind k) {
    switch (k) {
        case CM_FP_F16: case CM_FP_BF16: return "_Float16";
        case CM_FP_F32: return "float";
        case CM_FP_F64: return "double";
        case CM_FP_F80: return "long double";
        case CM_FP_F128: return "__float128";
    }
    return "double";
}
static uint8_t fp_bytes(cm_fpkind k) {
    switch (k) { case CM_FP_F16: case CM_FP_BF16: return 2; case CM_FP_F32: return 4;
                 case CM_FP_F64: return 8; case CM_FP_F80: case CM_FP_F128: return 16; }
    return 8;
}

// Size/alignment of an IR type (standard C natural layout; LP64 both targets).
static void dw_type_size_align(const cm_type *ty, uint64_t *psz, uint64_t *pal) {
    uint64_t sz = 0, al = 1;
    switch (ty->kind) {
        case CM_TY_VOID:  sz = 0; al = 1; break;
        case CM_TY_INT:   sz = (ty->u.i.bits + 7u) / 8u; al = sz ? sz : 1;
                          if (al > 8) al = 8; break;
        case CM_TY_FLOAT: sz = fp_bytes(ty->u.f.fp); al = sz; break;
        case CM_TY_PTR:
        case CM_TY_FUNC:  sz = 8; al = 8; break;
        case CM_TY_ARRAY: { uint64_t es, ea; dw_type_size_align(ty->u.arr.elt, &es, &ea);
                            sz = es * ty->u.arr.n; al = ea; break; }
        case CM_TY_VECTOR:{ uint64_t es, ea; dw_type_size_align(ty->u.vec.elt, &es, &ea);
                            sz = es * ty->u.vec.n; al = sz ? sz : ea; break; }
        case CM_TY_STRUCT: {
            uint64_t off = 0, ma = 1;
            for (uint32_t i = 0; i < ty->u.st.nfields; i++) {
                uint64_t ms, mal; dw_type_size_align(ty->u.st.fields[i], &ms, &mal);
                if (!ty->u.st.packed && mal > 1) off = (off + mal - 1) & ~(mal - 1);
                if (mal > ma) ma = mal;
                off += ms;
            }
            al = ty->u.st.packed ? 1 : ma;
            sz = ty->u.st.packed ? off : ((off + ma - 1) & ~(ma - 1));
            break;
        }
    }
    if (al == 0) al = 1;
    *psz = sz; *pal = al;
}

// Emit a 4-byte ref to type `ty` (CU-relative). Assumes `ty` already has an
// assigned offset (types are emitted before any DIE referencing them).
static void emit_type_ref(dwbuf *b, typetab *tt, const cm_type *ty) {
    size_t i = tt_find(tt, ty);
    dw_u32(b, (i != (size_t)-1) ? tt->offs[i] : 0);
}

// Emit one type's DIE (post-order: dependencies first). Records its offset.
static void emit_type_die(dwbuf *b, typetab *tt, strpool *sp, strpfix *sf, size_t idx) {
    if (tt->emitted[idx]) return;
    const cm_type *ty = tt->types[idx];
    // Ensure dependencies are emitted first so their refs resolve.
    switch (ty->kind) {
        case CM_TY_ARRAY:  { size_t e = tt_find(tt, ty->u.arr.elt); if (e!=(size_t)-1) emit_type_die(b,tt,sp,sf,e); } break;
        case CM_TY_VECTOR: { size_t e = tt_find(tt, ty->u.vec.elt); if (e!=(size_t)-1) emit_type_die(b,tt,sp,sf,e); } break;
        case CM_TY_STRUCT: for (uint32_t i=0;i<ty->u.st.nfields;i++){ size_t e=tt_find(tt,ty->u.st.fields[i]); if(e!=(size_t)-1) emit_type_die(b,tt,sp,sf,e);} break;
        case CM_TY_FUNC:   { if(ty->u.fn.ret){size_t e=tt_find(tt,ty->u.fn.ret); if(e!=(size_t)-1) emit_type_die(b,tt,sp,sf,e);} } break;
        default: break;
    }
    if (tt->emitted[idx]) return;   // a cycle could have emitted us; guard
    tt->offs[idx] = (uint32_t)b->len;
    tt->emitted[idx] = true;
    switch (ty->kind) {
        case CM_TY_VOID:
            // No standalone void DIE; void is represented by the ABSENCE of a
            // type ref. We should not reach here (void is filtered out before
            // interning), but emit a 0-byte base to stay valid if we do.
            dw_uleb(b, AB_BASE);
            emit_strp(b, sp, sf, "void"); dw_u8(b, DW_ATE_unsigned); dw_u8(b, 0);
            break;
        case CM_TY_INT: {
            uint32_t bits = ty->u.i.bits;
            uint8_t enc = (bits == 1) ? DW_ATE_boolean
                        : (bits == 8) ? DW_ATE_signed_char : DW_ATE_signed;
            uint8_t bytes = (uint8_t)((bits + 7u) / 8u);
            if (bytes == 0) bytes = 1;
            dw_uleb(b, AB_BASE);
            emit_strp(b, sp, sf, base_int_name(bits));
            dw_u8(b, enc); dw_u8(b, bytes);
            break;
        }
        case CM_TY_FLOAT:
            dw_uleb(b, AB_BASE);
            emit_strp(b, sp, sf, base_fp_name(ty->u.f.fp));
            dw_u8(b, DW_ATE_float); dw_u8(b, fp_bytes(ty->u.f.fp));
            break;
        case CM_TY_PTR:
            // Opaque pointer (no pointee type in IR): void*.
            dw_uleb(b, AB_PTR_VOID);
            dw_u8(b, 8);
            break;
        case CM_TY_VECTOR:
        case CM_TY_ARRAY: {
            const cm_type *elt = (ty->kind == CM_TY_ARRAY) ? ty->u.arr.elt : ty->u.vec.elt;
            uint64_t n = (ty->kind == CM_TY_ARRAY) ? ty->u.arr.n : ty->u.vec.n;
            dw_uleb(b, AB_ARRAY);
            emit_type_ref(b, tt, elt);
            // child: subrange with count
            dw_uleb(b, AB_SUBRANGE);
            dw_uleb(b, n);
            dw_u8(b, 0);   // end of array children
            break;
        }
        case CM_TY_STRUCT: {
            // Compute member offsets (standard C layout: natural alignment).
            dw_uleb(b, AB_STRUCT);
            emit_strp(b, sp, sf, ty->u.st.name ? ty->u.st.name : "");
            // byte_size + member offsets via a simple layout pass.
            // (Recompute below; need byte_size before children — emit a pass.)
            // We compute offsets inline:
            // First, total size.
            // NOTE: this mirrors the IR struct layout (packed honored).
            // Compute then patch is awkward; instead compute up front.
            // -- compute --
            uint64_t off = 0, maxalign = 1, sz;
            // temp arrays on stack via VLA-free loop: we just stream members.
            // We need byte_size first, so do a measuring pass.
            for (uint32_t i = 0; i < ty->u.st.nfields; i++) {
                const cm_type *m = ty->u.st.fields[i];
                uint64_t ms, ma; dw_type_size_align(m, &ms, &ma);
                if (!ty->u.st.packed && ma > 1) off = (off + ma - 1) & ~(ma - 1);
                if (ma > maxalign) maxalign = ma;
                off += ms;
            }
            sz = ty->u.st.packed ? off : ((off + maxalign - 1) & ~(maxalign - 1));
            dw_uleb(b, sz);
            // members
            uint64_t coff = 0;
            for (uint32_t i = 0; i < ty->u.st.nfields; i++) {
                const cm_type *m = ty->u.st.fields[i];
                uint64_t ms, ma; dw_type_size_align(m, &ms, &ma);
                if (!ty->u.st.packed && ma > 1) coff = (coff + ma - 1) & ~(ma - 1);
                dw_uleb(b, AB_MEMBER);
                emit_strp(b, sp, sf, "");   // IR has no member names
                emit_type_ref(b, tt, m);
                dw_uleb(b, coff);
                coff += ms;
            }
            dw_u8(b, 0);   // end of struct children
            break;
        }
        case CM_TY_FUNC:
            if (ty->u.fn.ret && ty->u.fn.ret->kind != CM_TY_VOID) {
                dw_uleb(b, AB_SUBROUTINE);
                emit_type_ref(b, tt, ty->u.fn.ret);
            } else {
                dw_uleb(b, AB_SUBROUTINE_VOID);
            }
            break;
    }
}

static void build_info(dwbuf *b, const cm_dwarf_info *info, strpool *sp, filetab *ft,
                       strpfix *sf, info_fixup **out_fix, size_t *out_nfix,
                       size_t *out_stmt_list_off, size_t *out_abbrev_off,
                       cm_arena *arena) {
    // count fixups: CU low_pc + per-func low_pc.
    info_fixup *fix = cm_arena_alloc(arena, ((info->nfunc + 1) * 2) * sizeof *fix,
                                     alignof(info_fixup));
    size_t nfix = 0;

    // Collect every type referenced by params/locals + function returns (void is
    // never interned: a missing DW_AT_type means void per DWARF).
    typetab tt = { .arena = arena };
    for (size_t fi = 0; fi < info->nfunc; fi++) {
        const cm_dwarf_func *fn = &info->funcs[fi];
        if (fn->ret_type && fn->ret_type->kind != CM_TY_VOID) tt_collect(&tt, fn->ret_type);
        for (size_t li = 0; li < fn->nlocal; li++)
            if (fn->locals[li].type && fn->locals[li].type->kind != CM_TY_VOID)
                tt_collect(&tt, fn->locals[li].type);
    }

    size_t unit_len_pos = b->len;
    dw_u32(b, 0);            // unit_length placeholder
    size_t after_len = b->len;
    dw_u16(b, 4);            // version
    *out_abbrev_off = b->len; // caller relocates this to .debug_abbrev + 0
    dw_u32(b, 0);            // debug_abbrev_offset (sec_offset; relocated)
    dw_u8(b, 8);             // address_size

    // --- DW_TAG_compile_unit ---
    dw_uleb(b, AB_CU);
    emit_strp(b, sp, sf, info->producer ? info->producer : "cmcc -g");  // DW_AT_producer
    dw_u16(b, DW_LANG_C11);           // DW_AT_language (data2)
    emit_strp(b, sp, sf, info->main_file ? info->main_file : "<stdin>");// DW_AT_name
    emit_strp(b, sp, sf, info->comp_dir ? info->comp_dir : ".");        // DW_AT_comp_dir
    fix[nfix++] = (info_fixup){ .off = b->len, .text_off = 0 };
    dw_u64(b, 0);                     // DW_AT_low_pc (addr -> .text + 0)
    dw_u64(b, info->text_size);       // DW_AT_high_pc (data8 = size)
    *out_stmt_list_off = b->len;      // caller relocates this to .debug_line + 0
    dw_u32(b, 0);                     // DW_AT_stmt_list (sec_offset)

    // --- type DIEs (children of the CU, before subprograms) ---
    for (size_t i = 0; i < tt.n; i++) emit_type_die(b, &tt, sp, sf, i);

    // --- DW_TAG_subprogram per function ---
    for (size_t fi = 0; fi < info->nfunc; fi++) {
        const cm_dwarf_func *fn = &info->funcs[fi];
        cm_pos dp = cm_srcmgr_presumed(info->srcmgr, fn->decl_loc);
        uint32_t dfile = (dp.line && dp.filename) ? file_index(ft, dp.filename) : 1;
        uint32_t dline = dp.line ? dp.line : 0;
        bool has_ret = fn->ret_type && fn->ret_type->kind != CM_TY_VOID;

        dw_uleb(b, has_ret ? AB_SUBPROG : AB_SUBPROG_VOID);
        dw_u8(b, fn->is_external ? 1 : 0);  // DW_AT_external (flag)
        emit_strp(b, sp, sf, fn->name ? fn->name : "");  // DW_AT_name (strp)
        dw_uleb(b, dfile);                  // DW_AT_decl_file (udata)
        dw_uleb(b, dline);                  // DW_AT_decl_line (udata)
        if (has_ret) emit_type_ref(b, &tt, fn->ret_type);  // DW_AT_type (ref4)
        fix[nfix++] = (info_fixup){ .off = b->len, .text_off = fn->text_off };
        dw_u64(b, 0);                       // DW_AT_low_pc (addr)
        dw_u64(b, fn->text_len);            // DW_AT_high_pc (data8 = size)
        // DW_AT_frame_base (exprloc): single DW_OP_regN.
        dw_uleb(b, 1);                      // exprloc length
        dw_u8(b, (uint8_t)(0x50 + info->frame_base_reg));  // DW_OP_reg0 + N

        // children: formal_parameter then variable, in source order.
        for (size_t li = 0; li < fn->nlocal; li++) {
            const cm_dwarf_local *lv = &fn->locals[li];
            if (!lv->type || lv->type->kind == CM_TY_VOID) continue;
            dw_uleb(b, lv->is_param ? AB_FORMAL : AB_VAR);
            emit_strp(b, sp, sf, lv->name ? lv->name : "");
            emit_type_ref(b, &tt, lv->type);
            // DW_AT_location = DW_OP_fbreg <sleb offset>
            dwbuf tmp = { .arena = arena };
            dw_u8(&tmp, DW_OP_fbreg);
            dw_sleb(&tmp, lv->fb_offset);
            dw_uleb(b, tmp.len);
            dw_bytes(b, tmp.data, tmp.len);
        }
        dw_u8(b, 0);   // end of subprogram children
    }

    dw_u8(b, 0);   // end of CU children

    uint32_t ul = (uint32_t)(b->len - after_len);
    b->data[unit_len_pos+0] = (uint8_t)ul;       b->data[unit_len_pos+1] = (uint8_t)(ul >> 8);
    b->data[unit_len_pos+2] = (uint8_t)(ul >> 16); b->data[unit_len_pos+3] = (uint8_t)(ul >> 24);

    *out_fix = fix; *out_nfix = nfix;
}

// ===========================================================================
// entry point
// ===========================================================================
cm_status cm_dwarf_emit(cm_arena *arena, const cm_dwarf_info *info,
                        const cm_dwarf_sink *sink) {
    if (!arena || !info || !sink || !info->srcmgr) return CM_ERR_INVALID_ARG;

    filetab ft = { .arena = arena };
    strpool sp = { .buf = { .arena = arena } };

    // .debug_line (also fills the file table the .info decl_file refers to).
    dwbuf line = { .arena = arena };
    addr_fixup *lfix = nullptr; size_t nlfix = 0;
    build_line(&line, info, &ft, &lfix, &nlfix, arena);

    // .debug_info (references the file table for decl_file; must run after line).
    dwbuf inf = { .arena = arena };
    info_fixup *ifix = nullptr; size_t nifix = 0;
    size_t stmt_list_off = 0, abbrev_off = 0;
    strpfix sf = { .arena = arena };
    build_info(&inf, info, &sp, &ft, &sf, &ifix, &nifix, &stmt_list_off,
               &abbrev_off, arena);

    // .debug_abbrev
    dwbuf abb = { .arena = arena };
    build_abbrev(&abb);

    // Ensure .debug_str has at least one byte (some readers expect a leading NUL
    // at offset 0; our pool naturally avoids offset 0 being meaningful, but keep
    // it non-empty for valid section emission).
    if (sp.buf.len == 0) dw_u8(&sp.buf, 0);

    uint32_t text_sym = sink->sym_for_text(sink->ctx);

    // Register sections. Non-ALLOC debug sections (no flags); reloc kind for the
    // 8-byte .text addresses is ABS64, for the 4-byte sec_offset is ABS32.
    cm_emit_section s;

    memset(&s, 0, sizeof s);
    s.name = ".debug_abbrev"; s.data = abb.data; s.size = abb.len; s.align = 1;
    s.is_debug = true;
    uint32_t sec_abbrev = sink->add_section(sink->ctx, &s);

    memset(&s, 0, sizeof s);
    s.name = ".debug_line"; s.data = line.data; s.size = line.len; s.align = 1;
    s.is_debug = true;
    uint32_t sec_line = sink->add_section(sink->ctx, &s);

    memset(&s, 0, sizeof s);
    s.name = ".debug_str"; s.data = sp.buf.data; s.size = sp.buf.len; s.align = 1;
    s.is_debug = true;
    uint32_t sec_str = sink->add_section(sink->ctx, &s); (void)sec_str;

    memset(&s, 0, sizeof s);
    s.name = ".debug_info"; s.data = inf.data; s.size = inf.len; s.align = 1;
    s.is_debug = true;
    uint32_t sec_info = sink->add_section(sink->ctx, &s);

    // Relocations.
    for (size_t i = 0; i < nlfix; i++)
        sink->add_reloc(sink->ctx, sec_line, lfix[i].off, text_sym,
                        CM_REL_ABS64, (int64_t)lfix[i].text_off);
    for (size_t i = 0; i < nifix; i++)
        sink->add_reloc(sink->ctx, sec_info, ifix[i].off, text_sym,
                        CM_REL_ABS64, (int64_t)ifix[i].text_off);
    // stmt_list -> .debug_line + 0, via a SECTION symbol for .debug_line.
    uint32_t line_secsym = sink->sym_for_section(sink->ctx, sec_line);
    sink->add_reloc(sink->ctx, sec_info, stmt_list_off, line_secsym, CM_REL_ABS32, 0);

    // debug_abbrev_offset -> .debug_abbrev + 0. Like stmt_list, this CU-header
    // sec_offset is relative to the (linker-merged) .debug_abbrev section, so it
    // must be relocated; otherwise multi-CU links (e.g. + libc crt) misread our
    // abbrev codes ("abbreviation number N does not exist").
    uint32_t abbrev_secsym = sink->sym_for_section(sink->ctx, sec_abbrev);
    sink->add_reloc(sink->ctx, sec_info, abbrev_off, abbrev_secsym, CM_REL_ABS32, 0);

    // DW_FORM_strp references -> .debug_str + <pool offset>, via the .debug_str
    // section symbol. Required so the linker fixes them up after merging strtabs.
    uint32_t str_secsym = sink->sym_for_section(sink->ctx, sec_str);
    for (size_t i = 0; i < sf.n; i++)
        sink->add_reloc(sink->ctx, sec_info, sf.off[i], str_secsym,
                        CM_REL_ABS32, sf.addend[i]);

    return CM_OK;
}
