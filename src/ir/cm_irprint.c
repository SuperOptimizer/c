// cm_irprint.c — CMIR textual printer + round-trip parser (docs/05 §10).
#include "cm_irprint.h"

#include <stdlib.h>
#include <string.h>

#include "cm_textout.h"

// ===========================================================================
// PRINTER
// ===========================================================================

static void p_type(cm_bytes *o, const cm_type *t);

static void p_str(cm_bytes *o, const char *s) { cm_text_puts(o, s); }

static void p_type(cm_bytes *o, const cm_type *t) {
    switch (t->kind) {
        case CM_TY_VOID: p_str(o, "void"); break;
        case CM_TY_INT:  cm_text_putc(o, 'i'); cm_text_u64(o, t->u.i.bits); break;
        case CM_TY_FLOAT:p_str(o, cm_fpkind_name(t->u.f.fp)); break;
        case CM_TY_PTR:
            p_str(o, "ptr");
            if (t->u.ptr.addrspace) { p_str(o, " addrspace("); cm_text_u64(o, t->u.ptr.addrspace); cm_text_putc(o, ')'); }
            break;
        case CM_TY_ARRAY:
            cm_text_putc(o, '['); cm_text_u64(o, t->u.arr.n); p_str(o, " x ");
            p_type(o, t->u.arr.elt); cm_text_putc(o, ']');
            break;
        case CM_TY_VECTOR:
            cm_text_putc(o, '<'); cm_text_u64(o, t->u.vec.n); p_str(o, " x ");
            p_type(o, t->u.vec.elt); cm_text_putc(o, '>');
            break;
        case CM_TY_STRUCT:
            if (t->u.st.name) { cm_text_putc(o, '%'); p_str(o, t->u.st.name); break; }
            if (t->u.st.packed) p_str(o, "<{ "); else p_str(o, "{ ");
            for (uint32_t i = 0; i < t->u.st.nfields; i++) {
                if (i) p_str(o, ", ");
                p_type(o, t->u.st.fields[i]);
            }
            if (t->u.st.packed) p_str(o, " }>"); else p_str(o, " }");
            break;
        case CM_TY_FUNC:
            p_type(o, t->u.fn.ret); p_str(o, " (");
            for (uint32_t i = 0; i < t->u.fn.nparams; i++) {
                if (i) p_str(o, ", ");
                p_type(o, t->u.fn.params[i]);
            }
            if (t->u.fn.variadic) { if (t->u.fn.nparams) p_str(o, ", "); p_str(o, "..."); }
            cm_text_putc(o, ')');
            break;
    }
}

// Print a value reference (not its definition): %id / @name / constant literal.
static void p_valref(cm_bytes *o, const cm_value *v) {
    switch (v->kind) {
        case CM_VAL_CONST_INT: cm_apint_to_decimal(v->u.cint, o); break;
        case CM_VAL_CONST_FP: {
            // §10.4 lossless hex form: 0x + 64-bit hex of the working bits.
            p_str(o, "0x"); cm_text_hex_u64(o, v->u.cfp.bits64, 16);
            break;
        }
        case CM_VAL_CONST_NULL:   p_str(o, "null"); break;
        case CM_VAL_CONST_UNDEF:  p_str(o, "undef"); break;
        case CM_VAL_CONST_POISON: p_str(o, "poison"); break;
        case CM_VAL_GLOBAL: cm_text_putc(o, '@'); p_str(o, v->u.global->name); break;
        case CM_VAL_INST: case CM_VAL_ARG: case CM_VAL_BLOCKPARAM:
            cm_text_putc(o, '%'); cm_text_u64(o, v->id); break;
        default: cm_text_putc(o, '%'); cm_text_u64(o, v->id); break;
    }
}

static void p_block_label(cm_bytes *o, const cm_block *b) {
    if (b->name) p_str(o, b->name);
    else { cm_text_putc(o, 'b'); cm_text_u64(o, b->id); }
}

static void p_flags(cm_bytes *o, uint32_t f) {
    if (f & CM_FLAG_NUW) p_str(o, " nuw");
    if (f & CM_FLAG_NSW) p_str(o, " nsw");
    if (f & CM_FLAG_EXACT) p_str(o, " exact");
    if (f & CM_FLAG_INBOUNDS) p_str(o, " inbounds");
}

static void p_inst(cm_bytes *o, const cm_inst *i, cm_ir_print_opts opts) {
    (void)opts;
    p_str(o, "  ");
    if (i->result) { p_valref(o, i->result); p_str(o, " = "); }

    switch (i->op) {
        case CM_OP_ICMP:
            p_str(o, "icmp "); p_str(o, cm_icmp_pred_name(i->x.icmp.pred)); cm_text_putc(o, ' ');
            p_type(o, i->operands[0]->type); cm_text_putc(o, ' ');
            p_valref(o, i->operands[0]); p_str(o, ", "); p_valref(o, i->operands[1]);
            break;
        case CM_OP_FCMP:
            p_str(o, "fcmp "); p_str(o, cm_fcmp_pred_name(i->x.fcmp.pred)); cm_text_putc(o, ' ');
            p_type(o, i->operands[0]->type); cm_text_putc(o, ' ');
            p_valref(o, i->operands[0]); p_str(o, ", "); p_valref(o, i->operands[1]);
            break;
        case CM_OP_TRUNC: case CM_OP_ZEXT: case CM_OP_SEXT: case CM_OP_FPTRUNC:
        case CM_OP_FPEXT: case CM_OP_FPTOUI: case CM_OP_FPTOSI: case CM_OP_UITOFP:
        case CM_OP_SITOFP: case CM_OP_PTRTOINT: case CM_OP_INTTOPTR:
        case CM_OP_BITCAST: case CM_OP_ADDRSPACECAST:
            p_str(o, cm_opcode_name(i->op)); cm_text_putc(o, ' ');
            p_type(o, i->operands[0]->type); cm_text_putc(o, ' ');
            p_valref(o, i->operands[0]); p_str(o, " to "); p_type(o, i->x.cast.to);
            break;
        case CM_OP_ALLOCA:
            p_str(o, "alloca "); p_type(o, i->x.alloca_.elt);
            if (i->x.alloca_.count) { p_str(o, ", "); p_type(o, i->x.alloca_.count->type);
                cm_text_putc(o, ' '); p_valref(o, i->x.alloca_.count); }
            p_str(o, ", align "); cm_text_u64(o, i->x.alloca_.align);
            break;
        case CM_OP_LOAD:
            p_str(o, "load "); p_type(o, i->x.mem.ty); p_str(o, ", ptr ");
            p_valref(o, i->operands[0]); p_str(o, ", align "); cm_text_u64(o, i->x.mem.align);
            if (i->flags & CM_FLAG_VOLATILE) p_str(o, " volatile");
            break;
        case CM_OP_STORE:
            p_str(o, "store "); p_type(o, i->x.mem.ty); cm_text_putc(o, ' ');
            p_valref(o, i->operands[0]); p_str(o, ", ptr "); p_valref(o, i->operands[1]);
            p_str(o, ", align "); cm_text_u64(o, i->x.mem.align);
            if (i->flags & CM_FLAG_VOLATILE) p_str(o, " volatile");
            break;
        case CM_OP_GEP:
            p_str(o, "getelementptr"); if (i->flags & CM_FLAG_INBOUNDS) p_str(o, " inbounds");
            cm_text_putc(o, ' '); p_type(o, i->x.gep.elt); p_str(o, ", ptr ");
            p_valref(o, i->operands[0]);
            for (uint32_t k = 1; k < i->num_operands; k++) {
                p_str(o, ", "); p_type(o, i->operands[k]->type); cm_text_putc(o, ' ');
                p_valref(o, i->operands[k]);
            }
            break;
        case CM_OP_SELECT:
            p_str(o, "select i1 "); p_valref(o, i->operands[0]); p_str(o, ", ");
            p_type(o, i->operands[1]->type); cm_text_putc(o, ' '); p_valref(o, i->operands[1]);
            p_str(o, ", "); p_type(o, i->operands[2]->type); cm_text_putc(o, ' ');
            p_valref(o, i->operands[2]);
            break;
        case CM_OP_CALL: {
            const cm_type *fnty = i->x.call.fnty;
            p_str(o, "call "); p_type(o, fnty->u.fn.ret); cm_text_putc(o, ' ');
            p_valref(o, i->operands[0]); cm_text_putc(o, '(');
            for (uint32_t k = 1; k < i->num_operands; k++) {
                if (k > 1) p_str(o, ", ");
                p_type(o, i->operands[k]->type); cm_text_putc(o, ' '); p_valref(o, i->operands[k]);
            }
            cm_text_putc(o, ')');
            break;
        }
        case CM_OP_PHI:
            p_str(o, "phi "); p_type(o, i->result->type); cm_text_putc(o, ' ');
            for (uint32_t k = 0; k < i->x.phi.nedges; k++) {
                if (k) p_str(o, ", ");
                p_str(o, "[ "); p_valref(o, i->x.phi.edges[k].value);
                p_str(o, ", %"); p_block_label(o, i->x.phi.edges[k].pred); p_str(o, " ]");
            }
            break;
        case CM_OP_RET:
            if (i->num_operands) { p_str(o, "ret "); p_type(o, i->operands[0]->type);
                cm_text_putc(o, ' '); p_valref(o, i->operands[0]); }
            else p_str(o, "ret void");
            break;
        case CM_OP_BR:
            p_str(o, "br label %"); p_block_label(o, i->x.br.dest);
            break;
        case CM_OP_CONDBR:
            p_str(o, "br i1 "); p_valref(o, i->operands[0]);
            p_str(o, ", label %"); p_block_label(o, i->x.condbr.t);
            p_str(o, ", label %"); p_block_label(o, i->x.condbr.f);
            break;
        case CM_OP_SWITCH:
            p_str(o, "switch "); p_type(o, i->operands[0]->type); cm_text_putc(o, ' ');
            p_valref(o, i->operands[0]); p_str(o, ", label %");
            p_block_label(o, i->x.sw.default_dest); p_str(o, " [");
            for (uint32_t k = 0; k < i->x.sw.ncases; k++) {
                p_str(o, " "); p_type(o, i->x.sw.cases[k].cval->type); cm_text_putc(o, ' ');
                p_valref(o, i->x.sw.cases[k].cval); p_str(o, ", label %");
                p_block_label(o, i->x.sw.cases[k].dest);
            }
            p_str(o, " ]");
            break;
        case CM_OP_UNREACHABLE:
            p_str(o, "unreachable");
            break;
        case CM_OP_INLINE_ASM: {
            p_str(o, "inlineasm");
            const cm_ir_asm *a = i->x.asm_;
            if (a && a->is_volatile) p_str(o, " volatile");
            for (uint32_t k = 0; k < i->num_operands; k++) {
                p_str(o, k ? ", " : " ");
                p_valref(o, i->operands[k]);
            }
            break;
        }
        default:
            // binary integer / float ops
            p_str(o, cm_opcode_name(i->op));
            p_flags(o, i->flags);
            cm_text_putc(o, ' ');
            p_type(o, i->result ? i->result->type : i->operands[0]->type);
            cm_text_putc(o, ' ');
            p_valref(o, i->operands[0]);
            if (i->num_operands > 1) { p_str(o, ", "); p_valref(o, i->operands[1]); }
            break;
    }
    cm_text_putc(o, '\n');
}

static void p_linkage(cm_bytes *o, cm_linkage l) {
    switch (l) {
        case CM_LINK_INTERNAL: p_str(o, "internal "); break;
        case CM_LINK_PRIVATE:  p_str(o, "private "); break;
        case CM_LINK_WEAK:     p_str(o, "weak "); break;
        case CM_LINK_LINKONCE: p_str(o, "linkonce "); break;
        case CM_LINK_COMMON:   p_str(o, "common "); break;
        case CM_LINK_APPENDING:p_str(o, "appending "); break;
        case CM_LINK_EXTERNAL: break;
    }
}

// The COMPLETE assumption-flag name table, in canonical ascending-bit order
// (§10.2 / docs/05 §12.1). Both the printer and the round-trip parser MUST use
// the full set — omitting flags here silently drops them from --dump-cmir and
// makes the print->parse->print round-trip lossy for the higher-numbered UB
// assumptions (e.g. delete-null-deref, int-div-nonneg-ok at -O2).
#define CM_UB_NAME_TABLE \
    X(CM_UB_STRICT_OVERFLOW,        "strict-overflow") \
    X(CM_UB_STRICT_ALIASING,        "strict-aliasing") \
    X(CM_UB_FINITE_MATH,            "finite-math") \
    X(CM_UB_ASSOC_MATH,             "assoc-math") \
    X(CM_UB_RECIP_MATH,             "recip-math") \
    X(CM_UB_NO_SIGNED_ZEROS,        "no-signed-zeros") \
    X(CM_UB_NO_TRAPPING_MATH,       "no-trapping-math") \
    X(CM_UB_STRICT_RESTRICT,        "strict-restrict") \
    X(CM_UB_STRICT_ENUMS,           "strict-enums") \
    X(CM_UB_STRICT_BOOL,            "strict-bool") \
    X(CM_UB_NULL_UB,                "null-ub") \
    X(CM_UB_PTR_OVERFLOW,           "ptr-overflow") \
    X(CM_UB_FLOAT_CAST_OVF,         "float-cast-ovf") \
    X(CM_UB_INFINITE_LOOPS_UB,      "infinite-loops-ub") \
    X(CM_UB_DELETE_NULL_DEREF,      "delete-null-deref") \
    X(CM_UB_NO_STRICT_ALIGN_VIOL,   "no-strict-align-viol") \
    X(CM_UB_DEFINED_OOB_NONE,       "defined-oob-none") \
    X(CM_UB_INT_DIV_NONNEG_OK,      "int-div-nonneg-ok") \
    X(CM_UB_NO_SIGNALING_NAN,       "no-signaling-nan") \
    X(CM_UB_NO_OBJECT_LIFETIME_UB,  "no-object-lifetime-ub") \
    X(CM_UB_C11_FORWARD_PROGRESS,   "c11-forward-progress")

static void p_assumptions(cm_bytes *o, cm_ub_set s) {
    // Fixed canonical order: ascending bit (§10.2).
    static const struct { cm_ub_assumption bit; const char *name; } tbl[] = {
        #define X(BIT, NAME) { BIT, NAME },
        CM_UB_NAME_TABLE
        #undef X
    };
    p_str(o, "module assumptions = {");
    bool first = true;
    for (size_t k = 0; k < sizeof tbl / sizeof tbl[0]; k++) {
        if (!cm_ub_has(s, tbl[k].bit)) continue;
        p_str(o, first ? " " : ", "); first = false;
        p_str(o, tbl[k].name); p_str(o, "=on");
    }
    p_str(o, first ? "}\n" : " }\n");
}

void cm_ir_print(const cm_module *m, cm_bytes *o, cm_ir_print_opts opts) {
    p_str(o, "; cmir 1\n");
    p_str(o, "target triple = \""); p_str(o, m->triple ? m->triple : ""); p_str(o, "\"\n");
    p_str(o, "target datalayout = \""); p_str(o, m->datalayout ? m->datalayout : ""); p_str(o, "\"\n");
    p_assumptions(o, m->assumptions);

    for (const cm_global *g = m->globals; g; g = g->next) {
        cm_text_putc(o, '@'); p_str(o, g->name); p_str(o, " = ");
        p_linkage(o, g->linkage);
        p_str(o, g->is_constant ? "constant " : "global ");
        p_type(o, g->type);
        if (g->init) { cm_text_putc(o, ' '); p_valref(o, g->init); }
        if (g->align) { p_str(o, ", align "); cm_text_u64(o, g->align); }
        cm_text_putc(o, '\n');
    }
    if (m->globals) cm_text_putc(o, '\n');

    for (const cm_func *f = m->funcs; f; f = f->next) {
        const cm_type *ft = f->type;
        p_str(o, f->is_definition ? "define " : "declare ");
        p_linkage(o, f->linkage);
        p_type(o, ft->u.fn.ret); p_str(o, " @"); p_str(o, f->name); cm_text_putc(o, '(');
        for (uint32_t k = 0; k < f->nparams; k++) {
            if (k) p_str(o, ", ");
            p_type(o, ft->u.fn.params[k]);
            if (f->is_definition) { p_str(o, " %"); cm_text_u64(o, f->params[k]->id); }
        }
        if (ft->u.fn.variadic) { if (f->nparams) p_str(o, ", "); p_str(o, "..."); }
        cm_text_putc(o, ')');
        if (!f->is_definition) { cm_text_putc(o, '\n'); continue; }
        p_str(o, " {\n");
        for (uint32_t bi = 0; bi < f->nblocks; bi++) {
            const cm_block *b = f->blocks[bi];
            if (bi) cm_text_putc(o, '\n');
            p_block_label(o, b); p_str(o, ":\n");
            for (const cm_inst *i = b->first; i; i = i->next)
                p_inst(o, i, opts);
        }
        p_str(o, "}\n");
    }
}

// ===========================================================================
// PARSER  (recursive-descent; total; produces the same module the builder does)
// ===========================================================================

typedef struct {
    const char *s;
    size_t      n;
    size_t      pos;
    cm_arena   *arena;
    cm_module  *m;
    cm_diag_engine *diag;
    bool        failed;
    // per-function symbol tables (small linear maps; deterministic)
    cm_func    *cur_func;
    // value id -> cm_value*  (parser-assigned ids dense)
    cm_value  **valmap; uint32_t valmap_cap;
    // block name -> cm_block* ; we two-pass so forward refs resolve
} P;

static void p_fail(P *p, const char *msg) {
    if (!p->failed && p->diag) {
        cm_diag_builder b = cm_diag_engine_begin(p->diag, CM_SEV_ERROR, 0, 0, false,
                                                 CM_LOC_NONE,
                                                 (cm_strview){ .ptr = msg, .len = strlen(msg) });
        (void)cm_diag_engine_emit(p->diag, &b);
    }
    p->failed = true;
}

static bool at_end(P *p) { return p->pos >= p->n; }
static char peek(P *p) { return at_end(p) ? '\0' : p->s[p->pos]; }

static void skip_ws_line(P *p) {
    // skip spaces/tabs, and ; comments to end of line, but not newlines.
    for (;;) {
        char c = peek(p);
        if (c == ' ' || c == '\t' || c == '\r') { p->pos++; continue; }
        if (c == ';') { while (!at_end(p) && p->s[p->pos] != '\n') p->pos++; continue; }
        break;
    }
}
static void skip_ws_all(P *p) {
    for (;;) {
        char c = peek(p);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { p->pos++; continue; }
        if (c == ';') { while (!at_end(p) && p->s[p->pos] != '\n') p->pos++; continue; }
        break;
    }
}

// Match `kw` after skipping inter-token whitespace (incl. newlines/comments).
// On a NON-match the position is restored so a failed probe never consumes the
// skipped whitespace (which would otherwise cross line boundaries).
static bool eat_str(P *p, const char *kw) {
    size_t save = p->pos;
    skip_ws_all(p);
    size_t len = strlen(kw);
    if (p->pos + len > p->n || memcmp(p->s + p->pos, kw, len) != 0) {
        p->pos = save;
        return false;
    }
    p->pos += len;
    return true;
}

// Same, but only skips same-line whitespace: a trailing optional flag probe
// (e.g. "volatile") must not reach onto the next line.
static bool eat_kw_line(P *p, const char *kw) {
    size_t save = p->pos;
    // inline same-line skip (spaces/tabs/CR + comments to EOL but not the EOL).
    for (;;) {
        char c = peek(p);
        if (c == ' ' || c == '\t' || c == '\r') { p->pos++; continue; }
        break;
    }
    size_t len = strlen(kw);
    if (p->pos + len > p->n || memcmp(p->s + p->pos, kw, len) != 0) {
        p->pos = save;
        return false;
    }
    p->pos += len;
    return true;
}

static bool is_id_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
}

// Read an identifier-like token into arena, return its NUL string (or null).
static const char *read_ident(P *p) {
    skip_ws_line(p);
    size_t start = p->pos;
    while (!at_end(p) && is_id_char(p->s[p->pos])) p->pos++;
    if (p->pos == start) return nullptr;
    size_t len = p->pos - start;
    char *out = cm_arena_alloc(p->arena, len + 1, 1);
    memcpy(out, p->s + start, len);
    out[len] = '\0';
    return out;
}

static bool read_u64(P *p, uint64_t *out) {
    skip_ws_line(p);
    size_t start = p->pos;
    uint64_t v = 0;
    while (!at_end(p) && p->s[p->pos] >= '0' && p->s[p->pos] <= '9') {
        v = v * 10u + (uint64_t)(p->s[p->pos] - '0'); p->pos++;
    }
    if (p->pos == start) return false;
    *out = v;
    return true;
}

static bool read_i64(P *p, int64_t *out) {
    skip_ws_line(p);
    bool neg = false;
    if (peek(p) == '-') { neg = true; p->pos++; }
    uint64_t v;
    if (!read_u64(p, &v)) return false;
    *out = neg ? -(int64_t)v : (int64_t)v;
    return true;
}

// ---- type parsing ---------------------------------------------------------
static const cm_type *parse_type(P *p);

static const cm_type *parse_type(P *p) {
    skip_ws_all(p);
    char c = peek(p);
    if (c == 'v' && eat_str(p, "void")) return cm_ty_void(p->m);
    if (c == 'i' && p->pos + 1 < p->n && p->s[p->pos+1] >= '0' && p->s[p->pos+1] <= '9') {
        p->pos++; uint64_t bits;
        if (!read_u64(p, &bits)) { p_fail(p, "expected integer width"); return nullptr; }
        return cm_ty_int(p->m, (uint32_t)bits);
    }
    if (eat_str(p, "ptr")) {
        // optional addrspace(N)
        size_t save = p->pos;
        if (eat_str(p, "addrspace")) {
            (void)eat_str(p, "(");
            uint64_t as; (void)read_u64(p, &as); (void)eat_str(p, ")");
            return cm_ty_ptr(p->m, (uint32_t)as);
        }
        p->pos = save;
        return cm_ty_ptr(p->m, 0);
    }
    // floats
    static const struct { const char *kw; cm_fpkind k; } fps[] = {
        { "bf16", CM_FP_BF16 }, { "f16", CM_FP_F16 }, { "f32", CM_FP_F32 },
        { "f64", CM_FP_F64 }, { "f80", CM_FP_F80 }, { "f128", CM_FP_F128 },
    };
    for (size_t k = 0; k < sizeof fps / sizeof fps[0]; k++)
        if (eat_str(p, fps[k].kw)) return cm_ty_float(p->m, fps[k].k);
    if (c == '[') {
        p->pos++; uint64_t n; (void)read_u64(p, &n); (void)eat_str(p, "x");
        const cm_type *elt = parse_type(p); (void)eat_str(p, "]");
        return cm_ty_array(p->m, elt, n);
    }
    p_fail(p, "expected type");
    return nullptr;
}

// ---- value-id map ---------------------------------------------------------
static void valmap_set(P *p, uint32_t id, cm_value *v) {
    if (id >= p->valmap_cap) {
        uint32_t nc = p->valmap_cap ? p->valmap_cap * 2u : 64u;
        while (id >= nc) nc *= 2u;
        cm_value **nm = CM_ARENA_NEW_N(p->arena, cm_value *, nc);
        memset(nm, 0, nc * sizeof *nm);
        if (p->valmap_cap) memcpy(nm, p->valmap, p->valmap_cap * sizeof *nm);
        p->valmap = nm; p->valmap_cap = nc;
    }
    p->valmap[id] = v;
}
static cm_value *valmap_get(P *p, uint32_t id) {
    return id < p->valmap_cap ? p->valmap[id] : nullptr;
}

// ---- operand value parsing (typed) ----------------------------------------
// Parse a value of known type `t`: %id, @name, or a constant literal.
static const cm_value *parse_value(P *p, const cm_type *t) {
    skip_ws_line(p);
    char c = peek(p);
    if (c == '%') {
        p->pos++; uint64_t id;
        if (!read_u64(p, &id)) { p_fail(p, "expected value id"); return nullptr; }
        cm_value *v = valmap_get(p, (uint32_t)id);
        if (!v) {
            // Forward reference (e.g. a phi operand naming a value defined in a
            // later block on a back-edge). Create a placeholder bound to this id;
            // the real definition patches it IN PLACE via BIND, so this pointer
            // resolves once parsing reaches the def. Without this, mem2reg's
            // loop-carried phis (the first phis in the toolchain) could not
            // round-trip. Type is the operand's expected type `t`.
            v = CM_ARENA_NEW(p->arena, cm_value);
            *v = (cm_value){ .kind = CM_VAL_INST, .type = t, .id = (uint32_t)id };
            valmap_set(p, (uint32_t)id, v);
        }
        return v;
    }
    if (c == '@') {
        const char *nm = (p->pos++, read_ident(p));
        if (!nm) { p_fail(p, "expected global name"); return nullptr; }
        // find/create a function-or-global referent
        for (cm_func *f = p->m->funcs; f; f = f->next)
            if (strcmp(f->name, nm) == 0) {
                cm_value *r = CM_ARENA_NEW(p->arena, cm_value);
                *r = (cm_value){ .kind = CM_VAL_GLOBAL, .type = cm_ty_ptr(p->m, 0), .name = nm };
                cm_global *gstub = CM_ARENA_NEW(p->arena, cm_global);
                *gstub = (cm_global){ .module = p->m, .name = nm, .type = f->type };
                r->u.global = gstub;
                return r;
            }
        for (cm_global *g = p->m->globals; g; g = g->next)
            if (strcmp(g->name, nm) == 0) return cm_global_ref(p->m, g);
        // forward/extern symbol stub
        cm_global *gstub = CM_ARENA_NEW(p->arena, cm_global);
        *gstub = (cm_global){ .module = p->m, .name = nm, .type = t };
        return cm_global_ref(p->m, gstub);
    }
    if (eat_str(p, "null"))   return cm_const_null(p->m, t);
    if (eat_str(p, "undef"))  return cm_undef(p->m, t);
    if (eat_str(p, "poison")) return cm_poison(p->m, t);
    // integer constant
    int64_t iv;
    if (read_i64(p, &iv)) {
        uint16_t w = (t && t->kind == CM_TY_INT) ? (uint16_t)t->u.i.bits : 64u;
        return cm_const_int(p->m, t, cm_apint_from_i64(iv, w, true));
    }
    p_fail(p, "expected value");
    return nullptr;
}

// (M4 slice parser supports the round-trip of builder-produced modules:
// functions, blocks, the integer/cmp/cast/mem/gep/call/phi/select ops and all
// terminators. Aggregate/vector/atomic/fp-const-hex spellings are parsed
// structurally enough to round-trip the conformance subset.)

// forward-declared block resolution
static cm_block *find_block(cm_func *f, const char *name, uint32_t numeric, bool has_num) {
    for (uint32_t i = 0; i < f->nblocks; i++) {
        cm_block *b = f->blocks[i];
        if (has_num && !b->name && b->id == numeric) return b;
        if (!has_num && b->name && strcmp(b->name, name) == 0) return b;
    }
    return nullptr;
}

// Parse "label %name" -> block (must exist; two-pass guarantees it).
static cm_block *parse_label(P *p, cm_func *f) {
    (void)eat_str(p, "label");
    skip_ws_line(p);
    if (peek(p) != '%') { p_fail(p, "expected label"); return nullptr; }
    p->pos++;
    skip_ws_line(p);
    // numeric (bN) or named
    if (peek(p) == 'b' && p->pos+1 < p->n && p->s[p->pos+1] >= '0' && p->s[p->pos+1] <= '9') {
        p->pos++; uint64_t id; (void)read_u64(p, &id);
        return find_block(f, nullptr, (uint32_t)id, true);
    }
    const char *nm = read_ident(p);
    return find_block(f, nm, 0, false);
}

#include "cm_irbuilder.h"

// Parse one instruction line into block `b` using builder `bld`. Returns false on
// a hard parse failure.
static bool parse_inst(P *p, cm_func *f, cm_block *b, cm_builder *bld) {
    (void)b;
    skip_ws_line(p);
    // optional "%id = "
    uint64_t result_id = 0; bool has_result = false;
    if (peek(p) == '%') {
        size_t save = p->pos;
        p->pos++;
        uint64_t id;
        if (read_u64(p, &id)) {
            skip_ws_line(p);
            if (eat_str(p, "=")) { has_result = true; result_id = id; }
            else p->pos = save;
        } else p->pos = save;
    }
    const char *op = read_ident(p);
    if (!op) { p_fail(p, "expected opcode"); return false; }

    // helper macro local: bind produced result value to its parser id. If a
    // forward-reference placeholder already exists for this id (created by an
    // earlier phi operand), patch it IN PLACE so all earlier references resolve
    // to the real definition: copy the new value's fields into the placeholder,
    // repoint the defining instruction's result at the placeholder, and keep the
    // placeholder as the canonical value for this id.
    #define BIND(v) do {                                                        \
        if (has_result && (v)) {                                               \
            cm_value *pre__ = valmap_get(p, (uint32_t)result_id);             \
            if (pre__ && pre__ != (v)) {                                       \
                *pre__ = *(v);                                                  \
                pre__->id = (uint32_t)result_id;                              \
                if (pre__->kind == CM_VAL_INST && pre__->u.inst)             \
                    pre__->u.inst->result = pre__;                            \
                valmap_set(p, (uint32_t)result_id, pre__);                   \
            } else {                                                           \
                (v)->id = (uint32_t)result_id;                                \
                valmap_set(p, (uint32_t)result_id, (v));                      \
            }                                                                  \
        }                                                                      \
    } while (0)

    // ---- terminators ----
    if (strcmp(op, "ret") == 0) {
        skip_ws_line(p);
        if (eat_str(p, "void")) { cm_build_ret(bld, nullptr); return !p->failed; }
        const cm_type *t = parse_type(p);
        const cm_value *v = parse_value(p, t);
        cm_build_ret(bld, v);
        return !p->failed;
    }
    if (strcmp(op, "br") == 0) {
        skip_ws_line(p);
        if (eat_str(p, "i1")) {
            const cm_value *c = parse_value(p, cm_ty_int(p->m, 1));
            (void)eat_str(p, ",");
            cm_block *t = parse_label(p, f); (void)eat_str(p, ",");
            cm_block *fb = parse_label(p, f);
            cm_build_condbr(bld, c, t, fb);
        } else {
            cm_block *d = parse_label(p, f);
            cm_build_br(bld, d);
        }
        return !p->failed;
    }
    if (strcmp(op, "unreachable") == 0) { cm_build_unreachable(bld); return !p->failed; }
    if (strcmp(op, "switch") == 0) {
        const cm_type *t = parse_type(p);
        const cm_value *v = parse_value(p, t); (void)eat_str(p, ",");
        cm_block *def = parse_label(p, f);
        (void)eat_str(p, "[");
        cm_switch_case cases[64]; uint32_t nc = 0;
        for (;;) {
            skip_ws_all(p);
            if (peek(p) == ']') { p->pos++; break; }
            const cm_type *ct = parse_type(p);
            const cm_value *cv = parse_value(p, ct); (void)eat_str(p, ",");
            cm_block *cd = parse_label(p, f);
            if (nc < 64) { cases[nc].cval = cv; cases[nc].dest = cd; nc++; }
        }
        cm_build_switch(bld, v, def, cases, nc);
        return !p->failed;
    }

    // ---- comparisons ----
    if (strcmp(op, "icmp") == 0) {
        const char *pn = read_ident(p);
        static const struct { const char *n; cm_icmp_pred p; } it[] = {
            {"eq",CM_ICMP_EQ},{"ne",CM_ICMP_NE},{"ugt",CM_ICMP_UGT},{"uge",CM_ICMP_UGE},
            {"ult",CM_ICMP_ULT},{"ule",CM_ICMP_ULE},{"sgt",CM_ICMP_SGT},{"sge",CM_ICMP_SGE},
            {"slt",CM_ICMP_SLT},{"sle",CM_ICMP_SLE},
        };
        cm_icmp_pred pred = CM_ICMP_EQ;
        for (size_t k = 0; k < sizeof it/sizeof it[0]; k++) if (pn && strcmp(pn,it[k].n)==0) pred = it[k].p;
        const cm_type *t = parse_type(p);
        const cm_value *x = parse_value(p, t); (void)eat_str(p, ",");
        const cm_value *y = parse_value(p, t);
        cm_value *r = cm_build_icmp(bld, pred, x, y); BIND(r);
        return !p->failed;
    }

    // ---- casts ----
    static const struct { const char *n; cm_opcode op; } casts[] = {
        {"trunc",CM_OP_TRUNC},{"zext",CM_OP_ZEXT},{"sext",CM_OP_SEXT},
        {"fptrunc",CM_OP_FPTRUNC},{"fpext",CM_OP_FPEXT},{"fptoui",CM_OP_FPTOUI},
        {"fptosi",CM_OP_FPTOSI},{"uitofp",CM_OP_UITOFP},{"sitofp",CM_OP_SITOFP},
        {"ptrtoint",CM_OP_PTRTOINT},{"inttoptr",CM_OP_INTTOPTR},
        {"bitcast",CM_OP_BITCAST},{"addrspacecast",CM_OP_ADDRSPACECAST},
    };
    for (size_t k = 0; k < sizeof casts/sizeof casts[0]; k++) {
        if (strcmp(op, casts[k].n) == 0) {
            const cm_type *st = parse_type(p);
            const cm_value *x = parse_value(p, st); (void)eat_str(p, "to");
            const cm_type *dt = parse_type(p);
            cm_value *r = cm_build_cast(bld, casts[k].op, x, dt); BIND(r);
            return !p->failed;
        }
    }

    // ---- memory ----
    if (strcmp(op, "alloca") == 0) {
        const cm_type *et = parse_type(p);
        uint64_t align = 0;
        const cm_value *count = nullptr;
        skip_ws_line(p);
        if (eat_str(p, ",")) {
            skip_ws_line(p);
            if (eat_str(p, "align")) { (void)read_u64(p, &align); }
            else {
                const cm_type *ct = parse_type(p);
                count = parse_value(p, ct);
                (void)eat_str(p, ","); (void)eat_str(p, "align"); (void)read_u64(p, &align);
            }
        }
        cm_value *r = cm_build_alloca(bld, et, count, (uint32_t)align); BIND(r);
        return !p->failed;
    }
    if (strcmp(op, "load") == 0) {
        const cm_type *t = parse_type(p); (void)eat_str(p, ",");
        (void)eat_str(p, "ptr");
        const cm_value *ptr = parse_value(p, cm_ty_ptr(p->m, 0));
        uint64_t align = 0; (void)eat_str(p, ","); (void)eat_str(p, "align"); (void)read_u64(p, &align);
        uint32_t fl = 0; if (eat_kw_line(p, "volatile")) fl |= CM_FLAG_VOLATILE;
        cm_value *r = cm_build_load(bld, t, ptr, (uint32_t)align, fl); BIND(r);
        return !p->failed;
    }
    if (strcmp(op, "store") == 0) {
        const cm_type *t = parse_type(p);
        const cm_value *v = parse_value(p, t); (void)eat_str(p, ",");
        (void)eat_str(p, "ptr");
        const cm_value *ptr = parse_value(p, cm_ty_ptr(p->m, 0));
        uint64_t align = 0; (void)eat_str(p, ","); (void)eat_str(p, "align"); (void)read_u64(p, &align);
        uint32_t fl = 0; if (eat_kw_line(p, "volatile")) fl |= CM_FLAG_VOLATILE;
        cm_build_store(bld, v, ptr, (uint32_t)align, fl);
        return !p->failed;
    }
    if (strcmp(op, "getelementptr") == 0) {
        uint32_t fl = 0; if (eat_str(p, "inbounds")) fl |= CM_FLAG_INBOUNDS;
        const cm_type *et = parse_type(p); (void)eat_str(p, ",");
        (void)eat_str(p, "ptr");
        const cm_value *base = parse_value(p, cm_ty_ptr(p->m, 0));
        const cm_value *idx[16]; uint32_t ni = 0;
        while (eat_str(p, ",")) {
            const cm_type *it = parse_type(p);
            const cm_value *iv = parse_value(p, it);
            if (ni < 16) idx[ni++] = iv;
        }
        cm_value *r = cm_build_gep(bld, et, base, idx, ni, fl); BIND(r);
        return !p->failed;
    }
    if (strcmp(op, "select") == 0) {
        (void)eat_str(p, "i1");
        const cm_value *c = parse_value(p, cm_ty_int(p->m, 1)); (void)eat_str(p, ",");
        const cm_type *tt = parse_type(p);
        const cm_value *tv = parse_value(p, tt); (void)eat_str(p, ",");
        const cm_type *ft = parse_type(p);
        const cm_value *fv = parse_value(p, ft);
        cm_value *r = cm_build_select(bld, c, tv, fv); BIND(r);
        return !p->failed;
    }
    if (strcmp(op, "call") == 0) {
        const cm_type *rt = parse_type(p);
        const cm_value *callee = parse_value(p, cm_ty_ptr(p->m, 0));
        (void)eat_str(p, "(");
        const cm_value *args[32]; const cm_type *argt[32]; uint32_t na = 0;
        skip_ws_line(p);
        if (peek(p) != ')') {
            for (;;) {
                const cm_type *at = parse_type(p);
                const cm_value *av = parse_value(p, at);
                if (na < 32) { argt[na] = at; args[na] = av; na++; }
                skip_ws_line(p);
                if (!eat_str(p, ",")) break;
            }
        }
        (void)eat_str(p, ")");
        const cm_type *fnty = cm_ty_func(p->m, rt, argt, na, false);
        cm_value *r = cm_build_call(bld, fnty, callee, args, na, nullptr); BIND(r);
        return !p->failed;
    }
    if (strcmp(op, "phi") == 0) {
        const cm_type *t = parse_type(p);
        cm_phi_edge edges[64]; uint32_t ne = 0;
        for (;;) {
            skip_ws_line(p);
            if (!eat_str(p, "[")) break;
            const cm_value *v = parse_value(p, t); (void)eat_str(p, ",");
            skip_ws_line(p); if (peek(p) == '%') p->pos++;
            cm_block *pred;
            skip_ws_line(p);
            if (peek(p) == 'b' && p->pos+1<p->n && p->s[p->pos+1]>='0' && p->s[p->pos+1]<='9') {
                p->pos++; uint64_t id; (void)read_u64(p, &id);
                pred = find_block(f, nullptr, (uint32_t)id, true);
            } else { const char *nm = read_ident(p); pred = find_block(f, nm, 0, false); }
            (void)eat_str(p, "]");
            if (ne < 64) { edges[ne].value = v; edges[ne].pred = pred; ne++; }
            skip_ws_line(p);
            if (!eat_str(p, ",")) break;
        }
        cm_value *r = cm_build_phi(bld, t, edges, ne); BIND(r);
        return !p->failed;
    }

    // ---- binary integer / float ----
    static const struct { const char *n; cm_opcode op; bool isfp; } bins[] = {
        {"add",CM_OP_ADD,false},{"sub",CM_OP_SUB,false},{"mul",CM_OP_MUL,false},
        {"udiv",CM_OP_UDIV,false},{"sdiv",CM_OP_SDIV,false},{"urem",CM_OP_UREM,false},
        {"srem",CM_OP_SREM,false},{"and",CM_OP_AND,false},{"or",CM_OP_OR,false},
        {"xor",CM_OP_XOR,false},{"shl",CM_OP_SHL,false},{"lshr",CM_OP_LSHR,false},
        {"ashr",CM_OP_ASHR,false},
        {"fadd",CM_OP_FADD,true},{"fsub",CM_OP_FSUB,true},{"fmul",CM_OP_FMUL,true},
        {"fdiv",CM_OP_FDIV,true},{"frem",CM_OP_FREM,true},
    };
    for (size_t k = 0; k < sizeof bins/sizeof bins[0]; k++) {
        if (strcmp(op, bins[k].n) == 0) {
            uint32_t fl = 0;
            for (;;) {
                skip_ws_line(p);
                if (eat_str(p, "nuw")) fl |= CM_FLAG_NUW;
                else if (eat_str(p, "nsw")) fl |= CM_FLAG_NSW;
                else if (eat_str(p, "exact")) fl |= CM_FLAG_EXACT;
                else break;
            }
            const cm_type *t = parse_type(p);
            const cm_value *x = parse_value(p, t); (void)eat_str(p, ",");
            const cm_value *y = parse_value(p, t);
            const cm_value *ops[2] = { x, y };
            // emit directly through builder binary path
            cm_value *r = nullptr;
            switch (bins[k].op) {
                case CM_OP_ADD: r = cm_build_add(bld,x,y,fl); break;
                case CM_OP_SUB: r = cm_build_sub(bld,x,y,fl); break;
                case CM_OP_MUL: r = cm_build_mul(bld,x,y,fl); break;
                case CM_OP_UDIV:r = cm_build_udiv(bld,x,y,fl); break;
                case CM_OP_SDIV:r = cm_build_sdiv(bld,x,y,fl); break;
                case CM_OP_UREM:r = cm_build_urem(bld,x,y); break;
                case CM_OP_SREM:r = cm_build_srem(bld,x,y); break;
                case CM_OP_AND: r = cm_build_and(bld,x,y); break;
                case CM_OP_OR:  r = cm_build_or(bld,x,y); break;
                case CM_OP_XOR: r = cm_build_xor(bld,x,y); break;
                case CM_OP_SHL: r = cm_build_shl(bld,x,y,fl); break;
                case CM_OP_LSHR:r = cm_build_lshr(bld,x,y,fl); break;
                case CM_OP_ASHR:r = cm_build_ashr(bld,x,y,fl); break;
                case CM_OP_FADD:r = cm_build_fadd(bld,x,y,fl); break;
                case CM_OP_FSUB:r = cm_build_fsub(bld,x,y,fl); break;
                case CM_OP_FMUL:r = cm_build_fmul(bld,x,y,fl); break;
                case CM_OP_FDIV:r = cm_build_fdiv(bld,x,y,fl); break;
                default: break;
            }
            (void)ops;
            BIND(r);
            return !p->failed;
        }
    }

    p_fail(p, "unknown opcode");
    return false;
    #undef BIND
}

// ---- header parsing -------------------------------------------------------
static bool parse_quoted(P *p, const char **out) {
    skip_ws_line(p);
    if (peek(p) != '"') return false;
    p->pos++;
    size_t start = p->pos;
    while (!at_end(p) && p->s[p->pos] != '"') p->pos++;
    size_t len = p->pos - start;
    char *s = cm_arena_alloc(p->arena, len + 1, 1);
    memcpy(s, p->s + start, len); s[len] = '\0';
    if (peek(p) == '"') p->pos++;
    *out = s;
    return true;
}

static cm_ub_set parse_assumptions(P *p) {
    cm_ub_set s = { 0 };
    (void)eat_str(p, "{");
    static const struct { cm_ub_assumption bit; const char *name; } tbl[] = {
        #define X(BIT, NAME) { BIT, NAME },
        CM_UB_NAME_TABLE
        #undef X
    };
    for (;;) {
        skip_ws_all(p);
        if (peek(p) == '}') { p->pos++; break; }
        const char *nm = read_ident(p);
        if (!nm) { p->pos++; continue; }
        (void)eat_str(p, "=");
        const char *val = read_ident(p);
        bool on = val && strcmp(val, "on") == 0;
        for (size_t k = 0; k < sizeof tbl/sizeof tbl[0]; k++)
            if (strcmp(nm, tbl[k].name) == 0 && on) s.bits |= (uint32_t)tbl[k].bit;
        skip_ws_line(p);
        if (peek(p) == ',') p->pos++;
    }
    return s;
}

// First pass over a function body: discover all block labels and create blocks,
// so forward branch/phi references resolve. Returns the body's start position.
static void prescan_blocks(P *p, cm_func *f, size_t body_start, size_t body_end) {
    size_t save = p->pos;
    p->pos = body_start;
    while (p->pos < body_end) {
        skip_ws_all(p);
        if (p->pos >= body_end) break;
        // a label is an identifier at the start of a line followed by ':'
        size_t line_start = p->pos;
        // find end of token
        size_t q = p->pos;
        while (q < body_end && is_id_char(p->s[q])) q++;
        if (q > line_start && q < body_end && p->s[q] == ':') {
            size_t len = q - line_start;
            char *nm = cm_arena_alloc(p->arena, len + 1, 1);
            memcpy(nm, p->s + line_start, len); nm[len] = '\0';
            // numeric bN labels: store nameless with matching id
            bool numeric = (nm[0] == 'b' && nm[1] >= '0' && nm[1] <= '9');
            cm_block *b = cm_block_create(f, numeric ? nullptr : nm);
            if (numeric) b->id = (uint32_t)strtoul(nm + 1, nullptr, 10);
            p->pos = q + 1;
        } else {
            // skip to end of line
            while (p->pos < body_end && p->s[p->pos] != '\n') p->pos++;
        }
    }
    p->pos = save;
}

cm_ir_parse_result cm_ir_parse(cm_arena *a, const char *src, size_t len, cm_diag_engine *diag) {
    P pp = { .s = src, .n = len, .pos = 0, .arena = a, .diag = diag };
    P *p = &pp;

    // header: the version line begins with ';' which the comment-skipper would
    // otherwise consume, so match it literally without skip_ws_all.
    {
        const char *vl = "; cmir 1";
        size_t vlen = strlen(vl);
        // allow leading blank lines/whitespace but not comments
        while (p->pos < p->n && (p->s[p->pos] == ' ' || p->s[p->pos] == '\t' ||
                                 p->s[p->pos] == '\r' || p->s[p->pos] == '\n')) p->pos++;
        if (p->pos + vlen > p->n || memcmp(p->s + p->pos, vl, vlen) != 0) {
            p_fail(p, "expected '; cmir 1' version line");
            return (cm_ir_parse_result){ nullptr };
        }
        p->pos += vlen;
    }
    const char *triple = "", *datalayout = "";
    cm_ub_set assumptions = { 0 };

    for (;;) {
        skip_ws_all(p);
        if (at_end(p)) break;
        if (eat_str(p, "target triple")) { (void)eat_str(p, "="); (void)parse_quoted(p, &triple); continue; }
        if (eat_str(p, "target datalayout")) { (void)eat_str(p, "="); (void)parse_quoted(p, &datalayout); continue; }
        if (eat_str(p, "module assumptions")) { (void)eat_str(p, "="); assumptions = parse_assumptions(p); continue; }
        break;
    }

    p->m = cm_module_new(a, triple, datalayout, assumptions);

    // top-level items
    for (;;) {
        skip_ws_all(p);
        if (at_end(p) || p->failed) break;

        // globals
        if (peek(p) == '@') {
            p->pos++;
            const char *nm = read_ident(p);
            (void)eat_str(p, "=");
            cm_linkage link = CM_LINK_EXTERNAL;
            if (eat_str(p, "internal")) link = CM_LINK_INTERNAL;
            else if (eat_str(p, "private")) link = CM_LINK_PRIVATE;
            else if (eat_str(p, "weak")) link = CM_LINK_WEAK;
            bool isconst = false;
            if (eat_str(p, "constant")) isconst = true; else (void)eat_str(p, "global");
            const cm_type *gt = parse_type(p);
            cm_global *g = cm_global_create(p->m, nm, gt, link, isconst);
            // optional initializer + align: skip to end of line conservatively
            skip_ws_line(p);
            if (peek(p) != '\n' && peek(p) != ';' && !at_end(p)) {
                // try to read an initializer value (best effort)
                size_t save = p->pos;
                if (peek(p) != ',') {
                    const cm_value *iv = parse_value(p, gt);
                    if (!p->failed) g->init = iv; else { p->failed = false; p->pos = save; }
                }
                skip_ws_line(p);
                if (eat_str(p, ",")) { (void)eat_str(p, "align"); uint64_t al; if (read_u64(p,&al)) g->align=(uint32_t)al; }
            }
            continue;
        }

        bool is_def = false;
        if (eat_str(p, "define")) is_def = true;
        else if (eat_str(p, "declare")) is_def = false;
        else { p_fail(p, "expected define/declare/global"); break; }

        cm_linkage link = CM_LINK_EXTERNAL;
        if (eat_str(p, "internal")) link = CM_LINK_INTERNAL;
        else if (eat_str(p, "private")) link = CM_LINK_PRIVATE;
        else if (eat_str(p, "weak")) link = CM_LINK_WEAK;

        const cm_type *ret = parse_type(p);
        skip_ws_line(p);
        if (peek(p) != '@') { p_fail(p, "expected @funcname"); break; }
        p->pos++;
        const char *fname = read_ident(p);
        (void)eat_str(p, "(");
        // parse params
        const cm_type *ptypes[64]; uint64_t pids[64]; uint32_t np = 0; bool variadic = false;
        skip_ws_line(p);
        if (peek(p) != ')') {
            for (;;) {
                skip_ws_line(p);
                if (eat_str(p, "...")) { variadic = true; break; }
                const cm_type *pt = parse_type(p);
                skip_ws_line(p);
                uint64_t pid = 0; bool has_pid = false;
                if (peek(p) == '%') { p->pos++; if (read_u64(p, &pid)) has_pid = true; }
                if (np < 64) { ptypes[np] = pt; pids[np] = has_pid ? pid : np; np++; }
                skip_ws_line(p);
                if (!eat_str(p, ",")) break;
            }
        }
        (void)eat_str(p, ")");

        const cm_type *fnty = cm_ty_func(p->m, ret, ptypes, np, variadic);
        cm_func *f = cm_func_create(p->m, fname, fnty, link, is_def);
        p->cur_func = f;

        if (!is_def) continue;

        (void)eat_str(p, "{");
        // find matching closing brace for body bounds
        size_t body_start = p->pos;
        size_t depth = 1, q = p->pos, body_end = p->n;
        while (q < p->n) {
            char c = p->s[q];
            if (c == ';') { while (q < p->n && p->s[q] != '\n') q++; continue; }
            if (c == '{') depth++;
            else if (c == '}') { depth--; if (depth == 0) { body_end = q; break; } }
            q++;
        }

        // reset per-function value map; bind params to their ids
        p->valmap = nullptr; p->valmap_cap = 0;
        for (uint32_t k = 0; k < np; k++) {
            f->params[k]->id = (uint32_t)pids[k];
            valmap_set(p, (uint32_t)pids[k], f->params[k]);
        }
        if (np) {
            uint32_t maxid = 0;
            for (uint32_t k = 0; k < np; k++) if (pids[k] > maxid) maxid = (uint32_t)pids[k];
            f->next_value_id = maxid + 1;
        }

        prescan_blocks(p, f, body_start, body_end);

        // second pass: parse instructions per block
        cm_builder *bld = cm_builder_new(f);
        p->pos = body_start;
        cm_block *cur = nullptr;
        while (p->pos < body_end && !p->failed) {
            skip_ws_all(p);
            if (p->pos >= body_end) break;
            // label?
            size_t line_start = p->pos, qq = p->pos;
            while (qq < body_end && is_id_char(p->s[qq])) qq++;
            if (qq > line_start && qq < body_end && p->s[qq] == ':') {
                size_t l = qq - line_start;
                char *nm = cm_arena_alloc(p->arena, l + 1, 1);
                memcpy(nm, p->s + line_start, l); nm[l] = '\0';
                bool numeric = (nm[0] == 'b' && nm[1] >= '0' && nm[1] <= '9');
                cur = numeric ? find_block(f, nullptr, (uint32_t)strtoul(nm+1,nullptr,10), true)
                              : find_block(f, nm, 0, false);
                cm_builder_set_insert(bld, cur);
                p->pos = qq + 1;
                continue;
            }
            if (!cur) { p_fail(p, "instruction outside a block"); break; }
            if (!parse_inst(p, f, cur, bld)) break;
            // advance to next line
            while (p->pos < body_end && p->s[p->pos] != '\n') p->pos++;
        }

        p->pos = body_end;
        (void)eat_str(p, "}");
    }

    if (p->failed) return (cm_ir_parse_result){ nullptr };
    return (cm_ir_parse_result){ p->m };
}
