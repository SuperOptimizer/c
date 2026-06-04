// cm_irserial.c — binary serialize/deserialize of a full CMIR module (M8f LTO).
//
// See cm_irserial.h. The encoding is index-keyed and forward-reference-free for
// types (emitted in dependency order) but allows intra-function forward refs to
// instruction results and blocks (resolved in a second pass at decode time, the
// way the IR itself permits phi/branch forward edges).
//
// LAYOUT (all little-endian; "str" = u32 length + raw bytes, no NUL; "optstr" =
// u8 present-flag then str):
//
//   magic "CMI1" | version u32
//   triple optstr | datalayout optstr | assumptions u32
//   ntypes u32 ; types[]            (each refers only to lower indices)
//   nglobals u32 ; global headers[] (name/type/linkage/...)  — index space G
//   nfuncs u32 ; func headers[]     (name/type/linkage/...)  — index space F
//   global bodies[]                 (initializers; may reference G/F via VALREF)
//   func bodies[]                   (blocks/insts; reference local values + G/F)
//
// A VALREF is a tagged value reference used for every operand:
//   u8 tag, then tag-specific payload.
//     LOCAL   : u32 func-local value id           (INST/ARG/BLOCKPARAM result)
//     CINT    : type-idx u32, apint (width u16, signed u8, nlimbs u16, limbs u64[])
//     CFP     : type-idx u32, apfloat (fmt u8, is_neg u8, cls u8, bits64 u64)
//     CNULL   : type-idx u32
//     CUNDEF  : type-idx u32
//     CPOISON : type-idx u32
//     CAGG    : type-idx u32, n u32, VALREF[n]
//     GLOBAL  : u32 global index G
//     FUNC    : u32 func index F  (a CM_VAL_GLOBAL whose ->global is actually a
//               function symbol is modeled as GLOBAL here; see note below)
//     BLOCKADDR: func-idx u32, block-id u32

#include "cm_irserial.h"

#include <stdio.h>
#include <string.h>

#include "cm_ir.h"
#include "cm_irbuilder.h"
#include "cm_arena.h"

// ===========================================================================
// shared constants
// ===========================================================================
#define IRS_MAGIC 0x31494D43u  // "CMI1" little-endian

enum {
    VR_LOCAL = 0, VR_CINT, VR_CFP, VR_CNULL, VR_CUNDEF, VR_CPOISON,
    VR_CAGG, VR_GLOBAL, VR_BLOCKADDR,
};

// ===========================================================================
// SERIALIZE
// ===========================================================================

// Type-index table: a small linear vector mapping cm_type* -> dense index, in
// dependency order (a type is emitted only after its component types).
typedef struct {
    const cm_type **arr;
    uint32_t        n, cap;
    cm_arena       *a;
} ty_tab;

static uint32_t ty_find(ty_tab *t, const cm_type *ty) {
    for (uint32_t i = 0; i < t->n; i++) if (t->arr[i] == ty) return i;
    return UINT32_MAX;
}

// Register `ty` and (recursively) its components, returning its dense index.
static uint32_t ty_intern(ty_tab *t, const cm_type *ty) {
    uint32_t e = ty_find(t, ty);
    if (e != UINT32_MAX) return e;
    // Ensure components precede us.
    switch (ty->kind) {
        case CM_TY_ARRAY:  (void)ty_intern(t, ty->u.arr.elt); break;
        case CM_TY_VECTOR: (void)ty_intern(t, ty->u.vec.elt); break;
        case CM_TY_STRUCT:
            for (uint32_t i = 0; i < ty->u.st.nfields; i++)
                (void)ty_intern(t, ty->u.st.fields[i]);
            break;
        case CM_TY_FUNC:
            (void)ty_intern(t, ty->u.fn.ret);
            for (uint32_t i = 0; i < ty->u.fn.nparams; i++)
                (void)ty_intern(t, ty->u.fn.params[i]);
            break;
        default: break;
    }
    // Component interning may have already inserted us via a cycle-free path; the
    // IR type graph is acyclic (struct fields are by-pointer but not self-named
    // here), so a re-find after recursion is unnecessary, but cheap-safe:
    e = ty_find(t, ty);
    if (e != UINT32_MAX) return e;
    if (t->n == t->cap) {
        uint32_t nc = t->cap ? t->cap * 2u : 32u;
        const cm_type **na = CM_ARENA_NEW_N(t->a, const cm_type *, nc);
        if (t->n) memcpy(na, t->arr, t->n * sizeof *na);
        t->arr = na; t->cap = nc;
    }
    t->arr[t->n] = ty;
    return t->n++;
}

// Index lookup for functions (BLOCKADDR carries a func index): linear, stable.
static uint32_t func_index(const cm_module *m, const cm_func *f) {
    uint32_t i = 0;
    for (const cm_func *p = m->funcs; p; p = p->next, i++)
        if (p == f) return i;
    return UINT32_MAX;
}

static void put_optstr(cm_bytes *o, const char *s) {
    if (!s) { cm_put_u8(o, 0); return; }
    cm_put_u8(o, 1);
    size_t n = strlen(s);
    cm_put_u32le(o, (uint32_t)n);
    cm_bytes_write(o, s, n);
}

static void put_apint(cm_bytes *o, const cm_apint *v) {
    cm_put_u16le(o, v->width);
    cm_put_u8(o, v->is_signed ? 1u : 0u);
    uint16_t nl = (uint16_t)((v->width + 63u) / 64u);
    if (nl == 0) nl = 1;
    cm_put_u16le(o, nl);
    for (uint16_t i = 0; i < nl; i++) cm_put_u64le(o, v->limbs[i]);
}

// Encode a value reference (operand or initializer).
static void put_valref(cm_bytes *o, ty_tab *tt, const cm_module *m, const cm_value *v) {
    switch (v->kind) {
        case CM_VAL_INST:
        case CM_VAL_ARG:
        case CM_VAL_BLOCKPARAM:
            cm_put_u8(o, VR_LOCAL);
            cm_put_u32le(o, v->id);
            break;
        case CM_VAL_CONST_INT:
            cm_put_u8(o, VR_CINT);
            cm_put_u32le(o, ty_intern(tt, v->type));
            put_apint(o, &v->u.cint);
            break;
        case CM_VAL_CONST_FP:
            cm_put_u8(o, VR_CFP);
            cm_put_u32le(o, ty_intern(tt, v->type));
            cm_put_u8(o, (uint8_t)v->u.cfp.format);
            cm_put_u8(o, v->u.cfp.is_neg ? 1u : 0u);
            cm_put_u8(o, (uint8_t)v->u.cfp.cls);
            cm_put_u64le(o, v->u.cfp.bits64);
            break;
        case CM_VAL_CONST_NULL:
            cm_put_u8(o, VR_CNULL); cm_put_u32le(o, ty_intern(tt, v->type)); break;
        case CM_VAL_CONST_UNDEF:
            cm_put_u8(o, VR_CUNDEF); cm_put_u32le(o, ty_intern(tt, v->type)); break;
        case CM_VAL_CONST_POISON:
            cm_put_u8(o, VR_CPOISON); cm_put_u32le(o, ty_intern(tt, v->type)); break;
        case CM_VAL_CONST_AGG:
            cm_put_u8(o, VR_CAGG);
            cm_put_u32le(o, ty_intern(tt, v->type));
            cm_put_u32le(o, v->u.agg.n);
            for (uint32_t i = 0; i < v->u.agg.n; i++)
                put_valref(o, tt, m, v->u.agg.elems[i]);
            break;
        case CM_VAL_GLOBAL: {
            // A GLOBAL value points at a cm_global record. Crucially this may be
            // a *stub* global synthesized by the lowerer for a function callee or
            // an external reference (NOT a member of m->globals). So we encode by
            // NAME + the global's pointee type, find-or-synthesize on decode. This
            // also makes cross-module LTO symbol resolution a name match.
            cm_put_u8(o, VR_GLOBAL);
            put_optstr(o, v->u.global ? v->u.global->name : nullptr);
            cm_put_u32le(o, ty_intern(tt, v->u.global ? v->u.global->type : v->type));
            break;
        }
        case CM_VAL_BLOCKADDR: {
            cm_put_u8(o, VR_BLOCKADDR);
            const cm_func *bf = v->u.blockaddr->parent;
            cm_put_u32le(o, func_index(m, bf));
            cm_put_u32le(o, v->u.blockaddr->id);
            break;
        }
    }
}

static void put_loc(cm_bytes *o, cm_loc l) { cm_put_u32le(o, l.raw); }

// Pre-walk: collect every type that appears anywhere so the type table is
// complete (operands' inline constants intern lazily during put_valref, but
// instruction payload types and signatures must also be present; we simply call
// ty_intern eagerly while encoding, and encode the table FIRST — so we run a
// dry-run encode into a throwaway sink to populate the table, then emit for
// real. Simpler and equally deterministic: collect types in a dedicated walk.)
static void collect_type(ty_tab *tt, const cm_type *t) { (void)ty_intern(tt, t); }

static void collect_valref_types(ty_tab *tt, const cm_value *v) {
    switch (v->kind) {
        case CM_VAL_CONST_INT: case CM_VAL_CONST_FP: case CM_VAL_CONST_NULL:
        case CM_VAL_CONST_UNDEF: case CM_VAL_CONST_POISON:
            collect_type(tt, v->type); break;
        case CM_VAL_CONST_AGG:
            collect_type(tt, v->type);
            for (uint32_t i = 0; i < v->u.agg.n; i++)
                collect_valref_types(tt, v->u.agg.elems[i]);
            break;
        case CM_VAL_GLOBAL:
            collect_type(tt, v->u.global ? v->u.global->type : v->type);
            break;
        default: break;  // LOCAL/BLOCKADDR carry no inline type
    }
}

static void collect_inst_types(ty_tab *tt, const cm_inst *in) {
    if (in->result) collect_type(tt, in->result->type);
    for (uint32_t i = 0; i < in->num_operands; i++)
        collect_valref_types(tt, in->operands[i]);
    switch (in->op) {
        case CM_OP_GEP:    collect_type(tt, in->x.gep.elt); break;
        case CM_OP_ALLOCA: collect_type(tt, in->x.alloca_.elt);
                           if (in->x.alloca_.count) collect_valref_types(tt, in->x.alloca_.count);
                           break;
        case CM_OP_LOAD: case CM_OP_STORE: collect_type(tt, in->x.mem.ty); break;
        case CM_OP_TRUNC: case CM_OP_ZEXT: case CM_OP_SEXT:
        case CM_OP_FPTRUNC: case CM_OP_FPEXT: case CM_OP_FPTOUI: case CM_OP_FPTOSI:
        case CM_OP_UITOFP: case CM_OP_SITOFP: case CM_OP_PTRTOINT:
        case CM_OP_INTTOPTR: case CM_OP_BITCAST: case CM_OP_ADDRSPACECAST:
            collect_type(tt, in->x.cast.to); break;
        case CM_OP_CALL:   collect_type(tt, in->x.call.fnty);
                           if (in->x.call.sret) collect_valref_types(tt, in->x.call.sret);
                           break;
        case CM_OP_SWITCH:
            for (uint32_t i = 0; i < in->x.sw.ncases; i++)
                collect_valref_types(tt, in->x.sw.cases[i].cval);
            break;
        case CM_OP_PHI:
            for (uint32_t i = 0; i < in->x.phi.nedges; i++)
                collect_valref_types(tt, in->x.phi.edges[i].value);
            break;
        default: break;
    }
}

static void collect_module_types(ty_tab *tt, const cm_module *m) {
    for (const cm_global *g = m->globals; g; g = g->next) {
        collect_type(tt, g->type);
        if (g->init) collect_valref_types(tt, g->init);
    }
    for (const cm_func *f = m->funcs; f; f = f->next) {
        collect_type(tt, f->type);
        for (uint32_t i = 0; i < f->nparams; i++) collect_type(tt, f->params[i]->type);
        for (uint32_t bi = 0; bi < f->nblocks; bi++) {
            const cm_block *b = f->blocks[bi];
            for (uint32_t pi = 0; pi < b->nparams; pi++)
                collect_type(tt, b->params[pi]->type);
            for (const cm_inst *in = b->first; in; in = in->next)
                collect_inst_types(tt, in);
        }
    }
}

static void put_type(cm_bytes *o, ty_tab *tt, const cm_type *t) {
    cm_put_u8(o, (uint8_t)t->kind);
    switch (t->kind) {
        case CM_TY_VOID: break;
        case CM_TY_INT:   cm_put_u32le(o, t->u.i.bits); break;
        case CM_TY_FLOAT: cm_put_u8(o, (uint8_t)t->u.f.fp); break;
        case CM_TY_PTR:   cm_put_u32le(o, t->u.ptr.addrspace); break;
        case CM_TY_ARRAY:
            cm_put_u32le(o, ty_find(tt, t->u.arr.elt));
            cm_put_u64le(o, t->u.arr.n);
            break;
        case CM_TY_VECTOR:
            cm_put_u32le(o, ty_find(tt, t->u.vec.elt));
            cm_put_u32le(o, t->u.vec.n);
            break;
        case CM_TY_STRUCT:
            put_optstr(o, t->u.st.name);
            cm_put_u8(o, t->u.st.packed ? 1u : 0u);
            cm_put_u32le(o, t->u.st.nfields);
            for (uint32_t i = 0; i < t->u.st.nfields; i++)
                cm_put_u32le(o, ty_find(tt, t->u.st.fields[i]));
            break;
        case CM_TY_FUNC:
            cm_put_u32le(o, ty_find(tt, t->u.fn.ret));
            cm_put_u8(o, t->u.fn.variadic ? 1u : 0u);
            cm_put_u32le(o, t->u.fn.nparams);
            for (uint32_t i = 0; i < t->u.fn.nparams; i++)
                cm_put_u32le(o, ty_find(tt, t->u.fn.params[i]));
            break;
    }
}

static void put_inst(cm_bytes *o, ty_tab *tt, const cm_module *m, const cm_inst *in) {
    cm_put_u16le(o, (uint16_t)in->op);
    cm_put_u32le(o, in->flags);
    put_loc(o, in->loc);
    // result: present flag + id (type/name live in the result-decl table; the
    // value object is pre-created there). We only need the id to bind it here.
    cm_put_u8(o, in->result ? 1u : 0u);
    if (in->result) cm_put_u32le(o, in->result->id);
    cm_put_u32le(o, in->num_operands);
    for (uint32_t i = 0; i < in->num_operands; i++)
        put_valref(o, tt, m, in->operands[i]);
    // opcode-specific payload
    switch (in->op) {
        case CM_OP_GEP:
            cm_put_u32le(o, ty_find(tt, in->x.gep.elt));
            break;
        case CM_OP_ALLOCA:
            cm_put_u32le(o, ty_find(tt, in->x.alloca_.elt));
            cm_put_u32le(o, in->x.alloca_.align);
            cm_put_u8(o, in->x.alloca_.count ? 1u : 0u);
            if (in->x.alloca_.count) put_valref(o, tt, m, in->x.alloca_.count);
            break;
        case CM_OP_LOAD: case CM_OP_STORE:
            cm_put_u32le(o, ty_find(tt, in->x.mem.ty));
            cm_put_u32le(o, in->x.mem.align);
            break;
        case CM_OP_ICMP: cm_put_u8(o, (uint8_t)in->x.icmp.pred); break;
        case CM_OP_FCMP: cm_put_u8(o, (uint8_t)in->x.fcmp.pred); break;
        case CM_OP_TRUNC: case CM_OP_ZEXT: case CM_OP_SEXT:
        case CM_OP_FPTRUNC: case CM_OP_FPEXT: case CM_OP_FPTOUI: case CM_OP_FPTOSI:
        case CM_OP_UITOFP: case CM_OP_SITOFP: case CM_OP_PTRTOINT:
        case CM_OP_INTTOPTR: case CM_OP_BITCAST: case CM_OP_ADDRSPACECAST:
            cm_put_u32le(o, ty_find(tt, in->x.cast.to)); break;
        case CM_OP_CALL:
            cm_put_u32le(o, ty_find(tt, in->x.call.fnty));
            cm_put_u32le(o, in->x.call.unwind_to ? in->x.call.unwind_to->id : UINT32_MAX);
            cm_put_u8(o, in->x.call.sret ? 1u : 0u);
            if (in->x.call.sret) put_valref(o, tt, m, in->x.call.sret);
            break;
        case CM_OP_BR:
            cm_put_u32le(o, in->x.br.dest->id); break;
        case CM_OP_CONDBR:
            cm_put_u32le(o, in->x.condbr.t->id);
            cm_put_u32le(o, in->x.condbr.f->id);
            break;
        case CM_OP_SWITCH:
            cm_put_u32le(o, in->x.sw.default_dest->id);
            cm_put_u32le(o, in->x.sw.ncases);
            for (uint32_t i = 0; i < in->x.sw.ncases; i++) {
                put_valref(o, tt, m, in->x.sw.cases[i].cval);
                cm_put_u32le(o, in->x.sw.cases[i].dest->id);
            }
            break;
        case CM_OP_PHI:
            cm_put_u32le(o, in->x.phi.nedges);
            for (uint32_t i = 0; i < in->x.phi.nedges; i++) {
                put_valref(o, tt, m, in->x.phi.edges[i].value);
                cm_put_u32le(o, in->x.phi.edges[i].pred->id);
            }
            break;
        case CM_OP_EXTRACTVALUE: case CM_OP_INSERTVALUE:
            cm_put_u32le(o, in->x.agg.n);
            for (uint32_t i = 0; i < in->x.agg.n; i++) cm_put_u32le(o, in->x.agg.indices[i]);
            break;
        default: break;
    }
}

static void put_global_header(cm_bytes *o, ty_tab *tt, const cm_global *g) {
    put_optstr(o, g->name);
    cm_put_u32le(o, ty_find(tt, g->type));
    cm_put_u8(o, (uint8_t)g->linkage);
    cm_put_u8(o, (uint8_t)g->visibility);
    cm_put_u8(o, g->is_constant ? 1u : 0u);
    cm_put_u8(o, g->is_declaration ? 1u : 0u);
    cm_put_u32le(o, g->align);
    put_optstr(o, g->section);          // slice 3b: __attribute__((section))
    cm_put_u8(o, g->used ? 1u : 0u);    // __attribute__((used))
}

static void put_func_header(cm_bytes *o, ty_tab *tt, const cm_func *f) {
    put_optstr(o, f->name);
    cm_put_u32le(o, ty_find(tt, f->type));
    cm_put_u8(o, (uint8_t)f->linkage);
    cm_put_u8(o, (uint8_t)f->visibility);
    cm_put_u8(o, f->is_definition ? 1u : 0u);
    cm_put_u32le(o, f->align);
    cm_put_u8(o, f->has_assumptions ? 1u : 0u);
    cm_put_u32le(o, f->assumptions.bits);
    // slice 3b: section/used/noreturn/inline-hints (packed flags byte + section)
    put_optstr(o, f->section);
    cm_put_u8(o, (uint8_t)((f->used          ? 1u : 0u) |
                           (f->noreturn      ? 2u : 0u) |
                           (f->always_inline ? 4u : 0u) |
                           (f->noinline      ? 8u : 0u) |
                           (f->cold          ? 16u : 0u) |
                           (f->hot           ? 32u : 0u)));
    // params: ids + types + names (count comes from the signature on decode, but
    // we store explicitly for robustness)
    cm_put_u32le(o, f->nparams);
    for (uint32_t i = 0; i < f->nparams; i++) {
        cm_put_u32le(o, f->params[i]->id);
        cm_put_u32le(o, ty_find(tt, f->params[i]->type));
        put_optstr(o, f->params[i]->name);
    }
}

static void put_global_body(cm_bytes *o, ty_tab *tt, const cm_module *m, const cm_global *g) {
    cm_put_u8(o, g->init ? 1u : 0u);
    if (g->init) put_valref(o, tt, m, g->init);
    cm_put_u64le(o, g->init_len);
    if (g->init_bytes && g->init_len)
        cm_bytes_write(o, g->init_bytes, (size_t)g->init_len);
    cm_put_u32le(o, g->n_init_relocs);
    for (uint32_t i = 0; i < g->n_init_relocs; i++) {
        cm_put_u64le(o, g->init_relocs[i].offset);
        put_optstr(o, g->init_relocs[i].target_name);
        cm_put_i64le(o, g->init_relocs[i].addend);
    }
}

static void put_func_body(cm_bytes *o, ty_tab *tt, const cm_module *m, const cm_func *f) {
    cm_put_u8(o, f->is_definition ? 1u : 0u);
    if (!f->is_definition) return;
    cm_put_u32le(o, f->next_value_id);
    cm_put_u32le(o, f->next_block_id);
    cm_put_u32le(o, f->nblocks);
    // First pass: block ids/names/params so the decoder can pre-create all blocks
    // (and block-param values) before wiring branch targets / operands.
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        const cm_block *b = f->blocks[bi];
        cm_put_u32le(o, b->id);
        put_optstr(o, b->name);
        cm_put_u32le(o, b->nparams);
        for (uint32_t pi = 0; pi < b->nparams; pi++) {
            cm_put_u32le(o, b->params[pi]->id);
            cm_put_u32le(o, ty_find(tt, b->params[pi]->type));
            put_optstr(o, b->params[pi]->name);
        }
    }
    // Result-declaration table: every instruction result (id, type, name) up
    // front, so the decoder pre-creates all result VALUES before reading any
    // instruction body. This is what permits forward value references (a phi in
    // a loop header naming a value defined later in the loop body).
    uint32_t nresults = 0;
    for (uint32_t bi = 0; bi < f->nblocks; bi++)
        for (const cm_inst *in = f->blocks[bi]->first; in; in = in->next)
            if (in->result) nresults++;
    cm_put_u32le(o, nresults);
    for (uint32_t bi = 0; bi < f->nblocks; bi++)
        for (const cm_inst *in = f->blocks[bi]->first; in; in = in->next)
            if (in->result) {
                cm_put_u32le(o, in->result->id);
                cm_put_u32le(o, ty_find(tt, in->result->type));
                put_optstr(o, in->result->name);
            }

    // Second pass: instructions per block.
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        const cm_block *b = f->blocks[bi];
        uint32_t ninsts = 0;
        for (const cm_inst *in = b->first; in; in = in->next) ninsts++;
        cm_put_u32le(o, ninsts);
        for (const cm_inst *in = b->first; in; in = in->next)
            put_inst(o, tt, m, in);
    }
    // -g debug locals side table.
    cm_put_u32le(o, f->n_dbg_locals);
    for (uint32_t i = 0; i < f->n_dbg_locals; i++) {
        put_optstr(o, f->dbg_locals[i].name);
        // alloca is an instruction result value -> local id
        cm_put_u32le(o, f->dbg_locals[i].alloca ? f->dbg_locals[i].alloca->id : UINT32_MAX);
        cm_put_u8(o, f->dbg_locals[i].is_param ? 1u : 0u);
        put_loc(o, f->dbg_locals[i].loc);
    }
}

cm_status cm_ir_serialize(const cm_module *m, cm_bytes *out) {
    if (!m || !out) return CM_ERR_INVALID_ARG;
    cm_arena *scratch = m->arena;
    ty_tab tt = { .a = scratch };
    collect_module_types(&tt, m);

    cm_put_u32le(out, IRS_MAGIC);
    cm_put_u32le(out, CM_IRSERIAL_VERSION);
    put_optstr(out, m->triple);
    put_optstr(out, m->datalayout);
    cm_put_u32le(out, m->assumptions.bits);

    // type table
    cm_put_u32le(out, tt.n);
    for (uint32_t i = 0; i < tt.n; i++) put_type(out, &tt, tt.arr[i]);

    // counts
    uint32_t ng = 0, nf = 0;
    for (const cm_global *g = m->globals; g; g = g->next) ng++;
    for (const cm_func *f = m->funcs; f; f = f->next) nf++;

    cm_put_u32le(out, ng);
    for (const cm_global *g = m->globals; g; g = g->next) put_global_header(out, &tt, g);
    cm_put_u32le(out, nf);
    for (const cm_func *f = m->funcs; f; f = f->next) put_func_header(out, &tt, f);

    for (const cm_global *g = m->globals; g; g = g->next) put_global_body(out, &tt, m, g);
    for (const cm_func *f = m->funcs; f; f = f->next) put_func_body(out, &tt, m, f);

    return CM_OK;
}

// ===========================================================================
// DESERIALIZE
// ===========================================================================

typedef struct {
    const uint8_t *p, *end;
    bool           bad;
} rd;

static uint8_t rd_u8(rd *r) {
    if (r->p + 1 > r->end) { r->bad = true; return 0; }
    return *r->p++;
}
static uint16_t rd_u16(rd *r) {
    if (r->p + 2 > r->end) { r->bad = true; return 0; }
    uint16_t v = (uint16_t)(r->p[0] | (r->p[1] << 8)); r->p += 2; return v;
}
static uint32_t rd_u32(rd *r) {
    if (r->p + 4 > r->end) { r->bad = true; return 0; }
    uint32_t v = (uint32_t)r->p[0] | ((uint32_t)r->p[1] << 8)
               | ((uint32_t)r->p[2] << 16) | ((uint32_t)r->p[3] << 24);
    r->p += 4; return v;
}
static uint64_t rd_u64(rd *r) {
    if (r->p + 8 > r->end) { r->bad = true; return 0; }
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)r->p[i] << (8 * i);
    r->p += 8; return v;
}
static int64_t rd_i64(rd *r) { return (int64_t)rd_u64(r); }

static cm_loc rd_loc(rd *r) { return (cm_loc){ .raw = rd_u32(r) }; }

static const char *rd_optstr(rd *r, cm_arena *a) {
    if (rd_u8(r) == 0) return nullptr;
    uint32_t n = rd_u32(r);
    if (r->p + n > r->end) { r->bad = true; return nullptr; }
    char *s = (char *)cm_arena_alloc(a, n + 1u, 1);
    memcpy(s, r->p, n); s[n] = '\0';
    r->p += n;
    return s;
}

static void rd_apint(rd *r, cm_apint *out) {
    *out = (cm_apint){ 0 };
    out->width = rd_u16(r);
    out->is_signed = rd_u8(r) != 0;
    uint16_t nl = rd_u16(r);
    for (uint16_t i = 0; i < nl; i++) {
        uint64_t limb = rd_u64(r);
        if (i < CM_APINT_MAX_LIMBS) out->limbs[i] = limb;
    }
}

// One blob-local symbol rename (original name -> blob-scoped renamed form).
typedef struct { const char *from; const char *to; } cm_lto_rename;

// Decode-time context.
typedef struct {
    cm_module      *m;
    cm_arena       *a;
    const cm_type **types;  uint32_t ntypes;
    cm_global     **globals; uint32_t nglobals;
    cm_func       **funcs;   uint32_t nfuncs;
    // per-function decode state (set while decoding a func body):
    cm_func        *cur;
    cm_value      **vmap;    // id -> value (size cur->next_value_id)
    uint32_t        vmap_n;
    cm_block      **bmap;    // block-id -> block (dense by id)
    uint32_t        bmap_n;
    // LTO merge: when nonzero, file-local (internal/private) symbols from THIS
    // blob are renamed "<name>.L<tag>" so per-TU statics keep distinct identities
    // in the combined module. Both the records (renamed at header decode) and the
    // by-name references created from this blob follow consistently, because the
    // rename map below is consulted at EVERY by-name resolution within the blob.
    uint32_t        local_tag;
    cm_lto_rename  *lmap;  // local-rename map
    uint32_t        lmap_n;
} dctx;

// If `name` is a file-local symbol renamed for THIS blob, return the renamed
// form; else return `name`. Consulted at every by-name reference resolution so
// callee/data stubs synthesized by name bind to the renamed local record.
static const char *dctx_local_name(dctx *d, const char *name) {
    if (!d->local_tag || !name) return name;
    for (uint32_t i = 0; i < d->lmap_n; i++)
        if (strcmp(d->lmap[i].from, name) == 0) return d->lmap[i].to;
    return name;
}

static bool linkage_is_local(cm_linkage l) {
    return l == CM_LINK_INTERNAL || l == CM_LINK_PRIVATE;
}

// Record a blob-local rename "<name>.L<tag>" and return the renamed string. The
// map (capacity-bounded by the blob's local-symbol count, set by the caller) is
// consulted by dctx_local_name for every by-name reference within the blob.
static const char *dctx_add_local_rename(dctx *d, const char *name) {
    if (!name) return name;
    char suffix[24];
    int sl = snprintf(suffix, sizeof suffix, ".L%u", d->local_tag);
    size_t nl = strlen(name);
    char *p = cm_arena_alloc(d->a, nl + (size_t)sl + 1, 1);
    memcpy(p, name, nl); memcpy(p + nl, suffix, (size_t)sl + 1);
    d->lmap[d->lmap_n].from = name;
    d->lmap[d->lmap_n].to = p;
    d->lmap_n++;
    return p;
}

static const cm_type *dctx_type(dctx *d, uint32_t idx) {
    return idx < d->ntypes ? d->types[idx] : nullptr;
}

// Forward-decl: a placeholder value for an as-yet-undecoded local result. We
// pre-create result values when reading instruction headers so operands that
// reference later results resolve; but to keep it simple we make a single pass
// per function: first create all result/param/block-param values (registering
// them in vmap by id), then a second pass fills operands. Implemented below.

static const cm_value *rd_valref(rd *r, dctx *d) {
    uint8_t tag = rd_u8(r);
    switch (tag) {
        case VR_LOCAL: {
            uint32_t id = rd_u32(r);
            if (id < d->vmap_n && d->vmap[id]) return d->vmap[id];
            r->bad = true; return nullptr;
        }
        case VR_CINT: {
            const cm_type *t = dctx_type(d, rd_u32(r));
            cm_apint v; rd_apint(r, &v);
            return cm_const_int(d->m, t, v);
        }
        case VR_CFP: {
            const cm_type *t = dctx_type(d, rd_u32(r));
            cm_apfloat v = { 0 };
            v.format = (cm_apfloat_format)rd_u8(r);
            v.is_neg = rd_u8(r) != 0;
            v.cls = (cm_fp_class)rd_u8(r);
            v.bits64 = rd_u64(r);
            return cm_const_fp(d->m, t, v);
        }
        case VR_CNULL:   { const cm_type *t = dctx_type(d, rd_u32(r)); return cm_const_null(d->m, t); }
        case VR_CUNDEF:  { const cm_type *t = dctx_type(d, rd_u32(r)); return cm_undef(d->m, t); }
        case VR_CPOISON: { const cm_type *t = dctx_type(d, rd_u32(r)); return cm_poison(d->m, t); }
        case VR_CAGG: {
            const cm_type *t = dctx_type(d, rd_u32(r));
            uint32_t n = rd_u32(r);
            const cm_value **elems = n ? CM_ARENA_NEW_N(d->a, const cm_value *, n) : nullptr;
            for (uint32_t i = 0; i < n; i++) elems[i] = rd_valref(r, d);
            cm_value *v = CM_ARENA_NEW(d->a, cm_value);
            // Set the const-const-qualified `elems` field via the compound literal
            // (assigning to it after the fact is rejected by cm's stricter
            // qualifier rule). `n` is set the same way.
            *v = (cm_value){ .kind = CM_VAL_CONST_AGG, .type = t, .loc = CM_LOC_NONE,
                             .u = { .agg = { .elems = elems, .n = n } } };
            return v;
        }
        case VR_GLOBAL: {
            const char *name = rd_optstr(r, d->a);
            // LTO merge: if this references a file-local symbol of the current
            // blob, substitute its blob-scoped renamed form so the reference
            // binds to the renamed record / stub (self-consistent within blob).
            name = dctx_local_name(d, name);
            const cm_type *gt = dctx_type(d, rd_u32(r));
            // Find a registered module global by name (the common case for data
            // references). If absent, this is a lowerer stub (function callee or
            // external decl) — synthesize a matching stub global, mirroring
            // cm_lower.c's cm_func_ref so codegen sees an identical value shape.
            if (name) {
                for (uint32_t i = 0; i < d->nglobals; i++)
                    if (d->globals[i]->name && strcmp(d->globals[i]->name, name) == 0)
                        return cm_global_ref(d->m, d->globals[i]);
                // LTO merge: a data reference may target a global contributed by
                // an earlier-merged blob. Resolve against the module's existing
                // globals so the combined module shares one record per name.
                for (cm_global *g = d->m->globals; g; g = g->next)
                    if (g->name && strcmp(g->name, name) == 0)
                        return cm_global_ref(d->m, g);
            }
            cm_global *stub = CM_ARENA_NEW(d->a, cm_global);
            *stub = (cm_global){ .module = d->m, .name = name, .type = gt,
                                 .linkage = CM_LINK_EXTERNAL };
            return cm_global_ref(d->m, stub);
        }
        case VR_BLOCKADDR: {
            uint32_t fi = rd_u32(r); uint32_t bid = rd_u32(r);
            (void)fi; (void)bid;
            // Block-address references target the CURRENT function's blocks in
            // practice (no cross-function blockaddr in CMIR); resolve within cur.
            cm_block *b = (bid < d->bmap_n) ? d->bmap[bid] : nullptr;
            cm_value *v = CM_ARENA_NEW(d->a, cm_value);
            *v = (cm_value){ .kind = CM_VAL_BLOCKADDR, .type = cm_ty_ptr(d->m, 0),
                             .loc = CM_LOC_NONE };
            v->u.blockaddr = b;
            return v;
        }
        default: r->bad = true; return nullptr;
    }
}

// Allocate a fresh value of `kind` in the module arena (mirrors cm_ir.c's
// internal cm__val_new, which is static there).
static cm_value *val_new(dctx *d, cm_valkind k, const cm_type *t) {
    cm_value *v = CM_ARENA_NEW(d->a, cm_value);
    *v = (cm_value){ .kind = k, .type = t, .id = 0, .name = nullptr, .loc = CM_LOC_NONE };
    return v;
}

static void vmap_put(dctx *d, uint32_t id, cm_value *v) {
    if (id < d->vmap_n) d->vmap[id] = v;
}

static const cm_type *rd_type_into(rd *r, dctx *d, cm_typekind kind) {
    switch (kind) {
        case CM_TY_VOID:  return cm_ty_void(d->m);
        case CM_TY_INT:   return cm_ty_int(d->m, rd_u32(r));
        case CM_TY_FLOAT: return cm_ty_float(d->m, (cm_fpkind)rd_u8(r));
        case CM_TY_PTR:   return cm_ty_ptr(d->m, rd_u32(r));
        case CM_TY_ARRAY: {
            const cm_type *elt = dctx_type(d, rd_u32(r));
            uint64_t n = rd_u64(r);
            return cm_ty_array(d->m, elt, n);
        }
        case CM_TY_VECTOR: {
            const cm_type *elt = dctx_type(d, rd_u32(r));
            uint32_t n = rd_u32(r);
            return cm_ty_vec(d->m, elt, n);
        }
        case CM_TY_STRUCT: {
            const char *name = rd_optstr(r, d->a);
            bool packed = rd_u8(r) != 0;
            uint32_t nf = rd_u32(r);
            const cm_type **fields = nf ? CM_ARENA_NEW_N(d->a, const cm_type *, nf) : nullptr;
            for (uint32_t i = 0; i < nf; i++) fields[i] = dctx_type(d, rd_u32(r));
            return cm_ty_struct(d->m, fields, nf, packed, name);
        }
        case CM_TY_FUNC: {
            const cm_type *ret = dctx_type(d, rd_u32(r));
            bool variadic = rd_u8(r) != 0;
            uint32_t np = rd_u32(r);
            const cm_type **params = np ? CM_ARENA_NEW_N(d->a, const cm_type *, np) : nullptr;
            for (uint32_t i = 0; i < np; i++) params[i] = dctx_type(d, rd_u32(r));
            return cm_ty_func(d->m, ret, params, np, variadic);
        }
    }
    r->bad = true; return nullptr;
}

// Append an instruction onto a block's intrusive list, registering its result.
static cm_inst *inst_append(dctx *d, cm_block *b, cm_inst *in) {
    (void)d;
    in->parent = b;
    in->prev = b->last; in->next = nullptr;
    if (b->last) b->last->next = in; else b->first = in;
    b->last = in;
    return in;
}

static void rd_inst(rd *r, dctx *d, cm_block *b) {
    cm_inst *in = CM_ARENA_NEW(d->a, cm_inst);
    memset(in, 0, sizeof *in);
    in->op = (cm_opcode)rd_u16(r);
    in->flags = rd_u32(r);
    in->loc = rd_loc(r);
    if (rd_u8(r)) {  // has result — value was pre-created in the result table
        uint32_t id = rd_u32(r);
        cm_value *res = (id < d->vmap_n) ? d->vmap[id] : nullptr;
        if (!res) { r->bad = true; return; }
        res->u.inst = in;   // wire the result -> defining instruction back-pointer
        in->result = res;
    }
    uint32_t nop = rd_u32(r);
    in->num_operands = nop;
    if (nop) {
        const cm_value **ops = CM_ARENA_NEW_N(d->a, const cm_value *, nop);
        for (uint32_t i = 0; i < nop; i++) ops[i] = rd_valref(r, d);
        in->operands = ops;
    }
    switch (in->op) {
        case CM_OP_GEP:
            in->x.gep.elt = dctx_type(d, rd_u32(r));
            break;
        case CM_OP_ALLOCA:
            in->x.alloca_.elt = dctx_type(d, rd_u32(r));
            in->x.alloca_.align = rd_u32(r);
            in->x.alloca_.count = rd_u8(r) ? rd_valref(r, d) : nullptr;
            break;
        case CM_OP_LOAD: case CM_OP_STORE:
            in->x.mem.ty = dctx_type(d, rd_u32(r));
            in->x.mem.align = rd_u32(r);
            break;
        case CM_OP_ICMP: in->x.icmp.pred = (cm_icmp_pred)rd_u8(r); break;
        case CM_OP_FCMP: in->x.fcmp.pred = (cm_fcmp_pred)rd_u8(r); break;
        case CM_OP_TRUNC: case CM_OP_ZEXT: case CM_OP_SEXT:
        case CM_OP_FPTRUNC: case CM_OP_FPEXT: case CM_OP_FPTOUI: case CM_OP_FPTOSI:
        case CM_OP_UITOFP: case CM_OP_SITOFP: case CM_OP_PTRTOINT:
        case CM_OP_INTTOPTR: case CM_OP_BITCAST: case CM_OP_ADDRSPACECAST:
            in->x.cast.to = dctx_type(d, rd_u32(r)); break;
        case CM_OP_CALL: {
            in->x.call.fnty = dctx_type(d, rd_u32(r));
            uint32_t uw = rd_u32(r);
            in->x.call.unwind_to = (uw != UINT32_MAX && uw < d->bmap_n) ? d->bmap[uw] : nullptr;
            in->x.call.sret = rd_u8(r) ? rd_valref(r, d) : nullptr;
            break;
        }
        case CM_OP_BR: {
            uint32_t id = rd_u32(r);
            in->x.br.dest = (id < d->bmap_n) ? d->bmap[id] : nullptr;
            break;
        }
        case CM_OP_CONDBR: {
            uint32_t t = rd_u32(r), f = rd_u32(r);
            in->x.condbr.t = (t < d->bmap_n) ? d->bmap[t] : nullptr;
            in->x.condbr.f = (f < d->bmap_n) ? d->bmap[f] : nullptr;
            break;
        }
        case CM_OP_SWITCH: {
            uint32_t dd = rd_u32(r);
            in->x.sw.default_dest = (dd < d->bmap_n) ? d->bmap[dd] : nullptr;
            uint32_t nc = rd_u32(r);
            in->x.sw.ncases = nc;
            cm_switch_case *cases = nc ? CM_ARENA_NEW_N(d->a, cm_switch_case, nc) : nullptr;
            for (uint32_t i = 0; i < nc; i++) {
                cases[i].cval = rd_valref(r, d);
                uint32_t did = rd_u32(r);
                cases[i].dest = (did < d->bmap_n) ? d->bmap[did] : nullptr;
            }
            const cm_switch_case *ccases = cases;
            in->x.sw.cases = ccases;
            break;
        }
        case CM_OP_PHI: {
            uint32_t ne = rd_u32(r);
            in->x.phi.nedges = ne;
            cm_phi_edge *edges = ne ? CM_ARENA_NEW_N(d->a, cm_phi_edge, ne) : nullptr;
            for (uint32_t i = 0; i < ne; i++) {
                edges[i].value = rd_valref(r, d);
                uint32_t pid = rd_u32(r);
                edges[i].pred = (pid < d->bmap_n) ? d->bmap[pid] : nullptr;
            }
            const cm_phi_edge *cedges = edges;
            in->x.phi.edges = cedges;
            break;
        }
        case CM_OP_EXTRACTVALUE: case CM_OP_INSERTVALUE: {
            uint32_t n = rd_u32(r);
            in->x.agg.n = n;
            uint32_t *idx = n ? CM_ARENA_NEW_N(d->a, uint32_t, n) : nullptr;
            for (uint32_t i = 0; i < n; i++) idx[i] = rd_u32(r);
            const uint32_t *cidx = idx;
            in->x.agg.indices = cidx;
            break;
        }
        default: break;
    }
    inst_append(d, b, in);
}

// Core decode. When `into` is non-null, append into it (LTO merge); otherwise
// create a fresh module. Returns the module via *out.
static cm_status ir_deserialize_core(cm_arena *arena, cm_module *into,
                                     const uint8_t *data, size_t len,
                                     uint32_t local_tag, cm_module **out) {
    if (!arena || !data) return CM_ERR_INVALID_ARG;
    rd rr = { .p = data, .end = data + len, .bad = false };
    rd *r = &rr;

    if (rd_u32(r) != IRS_MAGIC) return CM_ERR_PARSE;
    if (rd_u32(r) != CM_IRSERIAL_VERSION) return CM_ERR_PARSE;

    dctx dd; memset(&dd, 0, sizeof dd);
    dctx *d = &dd;
    d->a = arena;
    d->local_tag = local_tag;

    const char *triple = rd_optstr(r, arena);
    const char *datalayout = rd_optstr(r, arena);
    uint32_t asm_bits = rd_u32(r);
    cm_module *m;
    if (into) {
        m = into;
        // Fold the blob's module-level assumption baseline into the combined
        // module (union of bits) so per-module UB defaults are preserved.
        m->assumptions.bits |= asm_bits;
        (void)triple; (void)datalayout;
    } else {
        m = cm_module_new(arena, triple, datalayout, (cm_ub_set){ .bits = asm_bits });
    }
    d->m = m;

    // types (in dependency order: each refers only to earlier indices)
    d->ntypes = rd_u32(r);
    d->types = d->ntypes ? CM_ARENA_NEW_N(arena, const cm_type *, d->ntypes) : nullptr;
    for (uint32_t i = 0; i < d->ntypes && !r->bad; i++) {
        cm_typekind k = (cm_typekind)rd_u8(r);
        d->types[i] = rd_type_into(r, d, k);
    }
    if (r->bad) return CM_ERR_PARSE;

    // global + func headers (create the records; bodies later)
    d->nglobals = rd_u32(r);
    d->globals = d->nglobals ? CM_ARENA_NEW_N(arena, cm_global *, d->nglobals) : nullptr;
    // (peek nfuncs is not possible without disturbing the stream; size the local
    //  rename map after both counts are known. We allocate it lazily below once
    //  nfuncs is read, but globals come first — so over-allocate to nglobals here
    //  and grow when nfuncs is known.) Simpler: defer all local renaming to a
    //  second mini-pass after both header loops, using the records themselves.
    for (uint32_t i = 0; i < d->nglobals && !r->bad; i++) {
        const char *name = rd_optstr(r, arena);
        const cm_type *t = dctx_type(d, rd_u32(r));
        cm_linkage link = (cm_linkage)rd_u8(r);
        cm_visibility vis = (cm_visibility)rd_u8(r);
        bool is_const = rd_u8(r) != 0;
        bool is_decl = rd_u8(r) != 0;
        uint32_t align = rd_u32(r);
        const char *sec = rd_optstr(r, arena);     // slice 3b
        bool used = rd_u8(r) != 0;
        cm_global *g = cm_global_create(m, name, t, link, is_const);
        g->visibility = vis; g->is_declaration = is_decl; g->align = align;
        g->section = (sec && sec[0]) ? sec : nullptr; g->used = used;
        d->globals[i] = g;
    }
    d->nfuncs = rd_u32(r);
    d->funcs = d->nfuncs ? CM_ARENA_NEW_N(arena, cm_func *, d->nfuncs) : nullptr;
    for (uint32_t i = 0; i < d->nfuncs && !r->bad; i++) {
        const char *name = rd_optstr(r, arena);
        const cm_type *t = dctx_type(d, rd_u32(r));
        cm_linkage link = (cm_linkage)rd_u8(r);
        cm_visibility vis = (cm_visibility)rd_u8(r);
        bool is_def = rd_u8(r) != 0;
        uint32_t align = rd_u32(r);
        bool has_as = rd_u8(r) != 0;
        uint32_t as_bits = rd_u32(r);
        const char *sec = rd_optstr(r, arena);   // slice 3b
        uint8_t fl = rd_u8(r);
        cm_func *f = cm_func_create(m, name, t, link, is_def);
        f->visibility = vis; f->align = align;
        f->has_assumptions = has_as; f->assumptions.bits = as_bits;
        f->section = (sec && sec[0]) ? sec : nullptr;
        f->used          = (fl & 1u)  != 0;
        f->noreturn      = (fl & 2u)  != 0;
        f->always_inline = (fl & 4u)  != 0;
        f->noinline      = (fl & 8u)  != 0;
        f->cold          = (fl & 16u) != 0;
        f->hot           = (fl & 32u) != 0;
        // params: override the signature-materialized ids/names with the stored
        // ones so value ids round-trip exactly.
        uint32_t np = rd_u32(r);
        for (uint32_t pi = 0; pi < np; pi++) {
            uint32_t pid = rd_u32(r);
            (void)dctx_type(d, rd_u32(r));   // type already set by cm_func_create
            const char *pname = rd_optstr(r, arena);
            if (pi < f->nparams) {
                f->params[pi]->id = pid;
                f->params[pi]->name = pname;
            }
        }
        d->funcs[i] = f;
    }
    if (r->bad) return CM_ERR_PARSE;

    // LTO local renaming: when merging (local_tag != 0), rename every file-local
    // (internal/private) func + global from THIS blob to "<name>.L<tag>" and
    // record the original->renamed mapping. Done BEFORE bodies so by-name
    // references decoded below (data refs via the renamed record, callee stubs
    // via dctx_local_name) bind consistently within the blob. External names are
    // left intact (they are the cross-module linkage surface).
    if (d->local_tag) {
        uint32_t cap = d->nglobals + d->nfuncs;
        d->lmap = cap ? CM_ARENA_NEW_N(arena, cm_lto_rename, cap) : nullptr;
        d->lmap_n = 0;
        for (uint32_t i = 0; i < d->nglobals; i++) {
            cm_global *g = d->globals[i];
            if (g->name && g->name[0] && linkage_is_local(g->linkage))
                g->name = dctx_add_local_rename(d, g->name);
        }
        for (uint32_t i = 0; i < d->nfuncs; i++) {
            cm_func *f = d->funcs[i];
            if (f->name && f->name[0] && linkage_is_local(f->linkage))
                f->name = dctx_add_local_rename(d, f->name);
        }
    }

    // global bodies
    for (uint32_t i = 0; i < d->nglobals && !r->bad; i++) {
        cm_global *g = d->globals[i];
        if (rd_u8(r)) g->init = rd_valref(r, d);
        uint64_t ilen = rd_u64(r);
        g->init_len = ilen;
        if (ilen) {
            if (r->p + ilen > r->end) { r->bad = true; break; }
            uint8_t *bytes = (uint8_t *)cm_arena_alloc(arena, (size_t)ilen, 1);
            memcpy(bytes, r->p, (size_t)ilen);
            r->p += ilen;
            const uint8_t *cbytes = bytes;
            g->init_bytes = cbytes;
        }
        uint32_t nr = rd_u32(r);
        g->n_init_relocs = nr;
        if (nr) {
            cm_global_reloc *rl = CM_ARENA_NEW_N(arena, cm_global_reloc, nr);
            for (uint32_t k = 0; k < nr; k++) {
                rl[k].offset = rd_u64(r);
                rl[k].target_name = dctx_local_name(d, rd_optstr(r, arena));
                rl[k].addend = rd_i64(r);
            }
            g->init_relocs = rl;
        }
    }
    if (r->bad) return CM_ERR_PARSE;

    // func bodies
    for (uint32_t i = 0; i < d->nfuncs && !r->bad; i++) {
        cm_func *f = d->funcs[i];
        bool is_def = rd_u8(r) != 0;
        if (!is_def) continue;
        uint32_t next_vid = rd_u32(r);
        uint32_t next_bid = rd_u32(r);
        uint32_t nblocks = rd_u32(r);

        d->cur = f;
        d->vmap_n = next_vid;
        d->vmap = next_vid ? CM_ARENA_NEW_N(arena, cm_value *, next_vid) : nullptr;
        if (d->vmap) memset(d->vmap, 0, next_vid * sizeof *d->vmap);
        // register params in vmap
        for (uint32_t pi = 0; pi < f->nparams; pi++)
            vmap_put(d, f->params[pi]->id, f->params[pi]);
        d->bmap_n = next_bid;
        d->bmap = next_bid ? CM_ARENA_NEW_N(arena, cm_block *, next_bid) : nullptr;
        if (d->bmap) memset(d->bmap, 0, next_bid * sizeof *d->bmap);

        // pass 1: create blocks + block params (so branch/operand refs resolve)
        for (uint32_t bi = 0; bi < nblocks && !r->bad; bi++) {
            uint32_t bid = rd_u32(r);
            const char *bname = rd_optstr(r, arena);
            cm_block *b = cm_block_create(f, bname);
            b->id = bid;
            if (bid < d->bmap_n) d->bmap[bid] = b;
            uint32_t npar = rd_u32(r);
            if (npar) {
                const cm_value **par = CM_ARENA_NEW_N(arena, const cm_value *, npar);
                for (uint32_t pi = 0; pi < npar; pi++) {
                    uint32_t pid = rd_u32(r);
                    const cm_type *pt = dctx_type(d, rd_u32(r));
                    const char *pname = rd_optstr(r, arena);
                    cm_value *pv = val_new(d, CM_VAL_BLOCKPARAM, pt);
                    pv->id = pid; pv->name = pname;
                    pv->u.bparam.block = b; pv->u.bparam.index = pi;
                    par[pi] = pv;
                    vmap_put(d, pid, pv);
                }
                b->params = par; b->nparams = npar;
            }
        }
        // cm_block_create bumped next_block_id; restore the stored value.
        f->next_block_id = next_bid;

        // result-decl table: pre-create every instruction result value (by id)
        // so forward operand references (loop-carried phis) resolve in pass 2.
        uint32_t nresults = rd_u32(r);
        for (uint32_t k = 0; k < nresults && !r->bad; k++) {
            uint32_t id = rd_u32(r);
            const cm_type *t = dctx_type(d, rd_u32(r));
            const char *name = rd_optstr(r, arena);
            cm_value *res = val_new(d, CM_VAL_INST, t);
            res->id = id; res->name = name;
            vmap_put(d, id, res);
        }

        // pass 2: instructions
        for (uint32_t bi = 0; bi < nblocks && !r->bad; bi++) {
            cm_block *b = d->bmap[bi < d->bmap_n ? bi : 0];
            // blocks are stored in f->blocks in creation order == file order
            b = f->blocks[bi];
            uint32_t ninsts = rd_u32(r);
            for (uint32_t k = 0; k < ninsts && !r->bad; k++)
                rd_inst(r, d, b);
        }
        f->next_value_id = next_vid;

        // dbg locals
        uint32_t ndl = rd_u32(r);
        if (ndl) {
            cm_dbg_local *dl = CM_ARENA_NEW_N(arena, cm_dbg_local, ndl);
            for (uint32_t k = 0; k < ndl; k++) {
                dl[k].name = rd_optstr(r, arena);
                uint32_t aid = rd_u32(r);
                const cm_value *av = nullptr;
                if (aid != UINT32_MAX) {
                    av = (aid < d->vmap_n) ? d->vmap[aid] : nullptr;
                    if (!av) {
                        // The alloca this -g local named was promoted away by the
                        // optimizer (mem2reg), leaving a dangling debug id. Keep a
                        // minimal placeholder value carrying that id so the table
                        // round-trips byte-identically; codegen ignores it.
                        cm_value *ph = val_new(d, CM_VAL_INST, cm_ty_ptr(d->m, 0));
                        ph->id = aid;
                        av = ph;
                    }
                }
                dl[k].alloca = av;
                dl[k].is_param = rd_u8(r) != 0;
                dl[k].loc = rd_loc(r);
            }
            f->dbg_locals = dl; f->n_dbg_locals = ndl; f->cap_dbg_locals = ndl;
        }
    }

    if (r->bad) return CM_ERR_PARSE;
    if (out) *out = m;
    return CM_OK;
}

cm_status cm_ir_deserialize(cm_arena *arena, const uint8_t *data, size_t len,
                            cm_module **out) {
    if (!out) return CM_ERR_INVALID_ARG;
    return ir_deserialize_core(arena, nullptr, data, len, 0u, out);
}

cm_status cm_ir_deserialize_into(cm_arena *arena, cm_module *into,
                                 const uint8_t *data, size_t len,
                                 uint32_t local_tag) {
    if (!into) return CM_ERR_INVALID_ARG;
    return ir_deserialize_core(arena, into, data, len, local_tag, nullptr);
}
