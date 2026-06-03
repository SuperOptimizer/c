// cm_ir.c — CMIR core data model implementation (docs/05).
#include "cm_ir.h"

#include <string.h>

// --------------------------------------------------------------------------
// small helpers
// --------------------------------------------------------------------------
static char *cm__strdup(cm_arena *a, const char *s) {
    return s ? cm_arena_strdup(a, s) : nullptr;
}

static uint64_t cm__fnv(const void *p, size_t n, uint64_t h) {
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211u; }
    return h;
}

// --------------------------------------------------------------------------
// fp kind
// --------------------------------------------------------------------------
bool cm_fpkind_is_f80(cm_fpkind k) { return k == CM_FP_F80; }

const char *cm_fpkind_name(cm_fpkind k) {
    switch (k) {
        case CM_FP_F16:  return "f16";
        case CM_FP_BF16: return "bf16";
        case CM_FP_F32:  return "f32";
        case CM_FP_F64:  return "f64";
        case CM_FP_F80:  return "f80";
        case CM_FP_F128: return "f128";
    }
    return "f?";
}

// --------------------------------------------------------------------------
// type interning
// --------------------------------------------------------------------------
static uint64_t cm__type_hash(const cm_type *t) {
    uint64_t h = 1469598103934665603u;
    uint8_t k = (uint8_t)t->kind;
    h = cm__fnv(&k, 1, h);
    switch (t->kind) {
        case CM_TY_VOID: break;
        case CM_TY_INT:   h = cm__fnv(&t->u.i.bits, sizeof t->u.i.bits, h); break;
        case CM_TY_FLOAT: { uint8_t f = (uint8_t)t->u.f.fp; h = cm__fnv(&f, 1, h); } break;
        case CM_TY_PTR:   h = cm__fnv(&t->u.ptr.addrspace, sizeof t->u.ptr.addrspace, h); break;
        case CM_TY_ARRAY:
            h = cm__fnv(&t->u.arr.elt, sizeof t->u.arr.elt, h);
            h = cm__fnv(&t->u.arr.n, sizeof t->u.arr.n, h);
            break;
        case CM_TY_VECTOR:
            h = cm__fnv(&t->u.vec.elt, sizeof t->u.vec.elt, h);
            h = cm__fnv(&t->u.vec.n, sizeof t->u.vec.n, h);
            break;
        case CM_TY_STRUCT:
            // Named structs are identity-by-name; literal by field list.
            if (t->u.st.name) {
                h = cm__fnv(t->u.st.name, strlen(t->u.st.name), h);
            } else {
                for (uint32_t i = 0; i < t->u.st.nfields; i++)
                    h = cm__fnv(&t->u.st.fields[i], sizeof t->u.st.fields[i], h);
                uint8_t p = t->u.st.packed ? 1u : 0u;
                h = cm__fnv(&p, 1, h);
            }
            break;
        case CM_TY_FUNC:
            h = cm__fnv(&t->u.fn.ret, sizeof t->u.fn.ret, h);
            for (uint32_t i = 0; i < t->u.fn.nparams; i++)
                h = cm__fnv(&t->u.fn.params[i], sizeof t->u.fn.params[i], h);
            { uint8_t v = t->u.fn.variadic ? 1u : 0u; h = cm__fnv(&v, 1, h); }
            break;
    }
    return h;
}

static bool cm__type_eq(const cm_type *a, const cm_type *b) {
    if (a->kind != b->kind) return false;
    switch (a->kind) {
        case CM_TY_VOID:  return true;
        case CM_TY_INT:   return a->u.i.bits == b->u.i.bits;
        case CM_TY_FLOAT: return a->u.f.fp == b->u.f.fp;
        case CM_TY_PTR:   return a->u.ptr.addrspace == b->u.ptr.addrspace;
        case CM_TY_ARRAY: return a->u.arr.elt == b->u.arr.elt && a->u.arr.n == b->u.arr.n;
        case CM_TY_VECTOR:return a->u.vec.elt == b->u.vec.elt && a->u.vec.n == b->u.vec.n;
        case CM_TY_STRUCT:
            if (a->u.st.name || b->u.st.name) {
                if (!a->u.st.name || !b->u.st.name) return false;
                return strcmp(a->u.st.name, b->u.st.name) == 0;
            }
            if (a->u.st.nfields != b->u.st.nfields || a->u.st.packed != b->u.st.packed)
                return false;
            for (uint32_t i = 0; i < a->u.st.nfields; i++)
                if (a->u.st.fields[i] != b->u.st.fields[i]) return false;
            return true;
        case CM_TY_FUNC:
            if (a->u.fn.ret != b->u.fn.ret) return false;
            if (a->u.fn.nparams != b->u.fn.nparams) return false;
            if (a->u.fn.variadic != b->u.fn.variadic) return false;
            for (uint32_t i = 0; i < a->u.fn.nparams; i++)
                if (a->u.fn.params[i] != b->u.fn.params[i]) return false;
            return true;
    }
    return false;
}

// Look up `proto` in the table; intern (copy) if absent. `proto` is a stack
// template; copied (with any owned arrays) into the arena on first sight.
static const cm_type *cm__type_intern(cm_module *m, const cm_type *proto) {
    uint64_t h = cm__type_hash(proto);
    uint32_t bi = (uint32_t)(h & (m->type_nbuckets - 1u));
    for (const cm_type *t = m->type_buckets[bi]; t; t = t->intern_next)
        if (cm__type_eq(t, proto)) return t;

    cm_type *nt = CM_ARENA_NEW(m->arena, cm_type);
    *nt = *proto;
    nt->intern_next = m->type_buckets[bi];
    m->type_buckets[bi] = nt;
    m->type_count++;
    return nt;
}

const cm_type *cm_ty_void(cm_module *m) {
    cm_type p = { .kind = CM_TY_VOID, .u = {}, .intern_next = nullptr };
    return cm__type_intern(m, &p);
}
const cm_type *cm_ty_int(cm_module *m, uint32_t bits) {
    cm_type p = { .kind = CM_TY_INT, .u = { .i = { .bits = bits } }, .intern_next = nullptr };
    return cm__type_intern(m, &p);
}
const cm_type *cm_ty_float(cm_module *m, cm_fpkind k) {
    cm_type p = { .kind = CM_TY_FLOAT, .u = { .f = { .fp = k } }, .intern_next = nullptr };
    return cm__type_intern(m, &p);
}
const cm_type *cm_ty_ptr(cm_module *m, uint32_t addrspace) {
    cm_type p = { .kind = CM_TY_PTR, .u = { .ptr = { .addrspace = addrspace } }, .intern_next = nullptr };
    return cm__type_intern(m, &p);
}
const cm_type *cm_ty_array(cm_module *m, const cm_type *elt, uint64_t n) {
    cm_type p = { .kind = CM_TY_ARRAY, .u = { .arr = { .elt = elt, .n = n } }, .intern_next = nullptr };
    return cm__type_intern(m, &p);
}
const cm_type *cm_ty_vec(cm_module *m, const cm_type *elt, uint32_t n) {
    cm_type p = { .kind = CM_TY_VECTOR, .u = { .vec = { .elt = elt, .n = n } }, .intern_next = nullptr };
    return cm__type_intern(m, &p);
}
const cm_type *cm_ty_struct(cm_module *m, const cm_type *const *fields,
                            uint32_t nfields, bool packed, const char *name) {
    const cm_type **own = nullptr;
    if (nfields) {
        own = CM_ARENA_NEW_N(m->arena, const cm_type *, nfields);
        memcpy(own, fields, nfields * sizeof *own);
    }
    cm_type p = {
        .kind = CM_TY_STRUCT,
        .u = { .st = { .fields = own, .nfields = nfields, .packed = packed,
                       .name = cm__strdup(m->arena, name) } },
        .intern_next = nullptr,
    };
    return cm__type_intern(m, &p);
}
const cm_type *cm_ty_func(cm_module *m, const cm_type *ret,
                          const cm_type *const *params, uint32_t nparams, bool variadic) {
    const cm_type **own = nullptr;
    if (nparams) {
        own = CM_ARENA_NEW_N(m->arena, const cm_type *, nparams);
        memcpy(own, params, nparams * sizeof *own);
    }
    cm_type p = {
        .kind = CM_TY_FUNC,
        .u = { .fn = { .ret = ret, .params = own, .nparams = nparams, .variadic = variadic } },
        .intern_next = nullptr,
    };
    return cm__type_intern(m, &p);
}

// --------------------------------------------------------------------------
// opcode metadata
// --------------------------------------------------------------------------
const char *cm_opcode_name(cm_opcode op) {
    switch (op) {
        case CM_OP_INVALID:        return "<invalid>";
        case CM_OP_ADD:            return "add";
        case CM_OP_SUB:            return "sub";
        case CM_OP_MUL:            return "mul";
        case CM_OP_UDIV:           return "udiv";
        case CM_OP_SDIV:           return "sdiv";
        case CM_OP_UREM:           return "urem";
        case CM_OP_SREM:           return "srem";
        case CM_OP_AND:            return "and";
        case CM_OP_OR:             return "or";
        case CM_OP_XOR:            return "xor";
        case CM_OP_SHL:            return "shl";
        case CM_OP_LSHR:           return "lshr";
        case CM_OP_ASHR:           return "ashr";
        case CM_OP_FADD:           return "fadd";
        case CM_OP_FSUB:           return "fsub";
        case CM_OP_FMUL:           return "fmul";
        case CM_OP_FDIV:           return "fdiv";
        case CM_OP_FREM:           return "frem";
        case CM_OP_FNEG:           return "fneg";
        case CM_OP_ICMP:           return "icmp";
        case CM_OP_FCMP:           return "fcmp";
        case CM_OP_TRUNC:          return "trunc";
        case CM_OP_ZEXT:           return "zext";
        case CM_OP_SEXT:           return "sext";
        case CM_OP_FPTRUNC:        return "fptrunc";
        case CM_OP_FPEXT:          return "fpext";
        case CM_OP_FPTOUI:         return "fptoui";
        case CM_OP_FPTOSI:         return "fptosi";
        case CM_OP_UITOFP:         return "uitofp";
        case CM_OP_SITOFP:         return "sitofp";
        case CM_OP_PTRTOINT:       return "ptrtoint";
        case CM_OP_INTTOPTR:       return "inttoptr";
        case CM_OP_BITCAST:        return "bitcast";
        case CM_OP_ADDRSPACECAST:  return "addrspacecast";
        case CM_OP_EXTRACTVALUE:   return "extractvalue";
        case CM_OP_INSERTVALUE:    return "insertvalue";
        case CM_OP_EXTRACTELEMENT: return "extractelement";
        case CM_OP_INSERTELEMENT:  return "insertelement";
        case CM_OP_SHUFFLEVECTOR:  return "shufflevector";
        case CM_OP_GEP:            return "getelementptr";
        case CM_OP_ALLOCA:         return "alloca";
        case CM_OP_LOAD:           return "load";
        case CM_OP_STORE:          return "store";
        case CM_OP_SELECT:         return "select";
        case CM_OP_CALL:           return "call";
        case CM_OP_PHI:            return "phi";
        case CM_OP_RET:            return "ret";
        case CM_OP_BR:             return "br";
        case CM_OP_CONDBR:         return "condbr";
        case CM_OP_SWITCH:         return "switch";
        case CM_OP_UNREACHABLE:    return "unreachable";
        case CM_OP_INLINE_ASM:     return "inlineasm";
        case CM_OP__COUNT:         break;
    }
    return "<?>";
}

bool cm_opcode_is_terminator(cm_opcode op) {
    switch (op) {
        case CM_OP_RET: case CM_OP_BR: case CM_OP_CONDBR:
        case CM_OP_SWITCH: case CM_OP_UNREACHABLE:
            return true;
        default:
            return false;
    }
}

const char *cm_icmp_pred_name(cm_icmp_pred p) {
    switch (p) {
        case CM_ICMP_EQ:  return "eq";  case CM_ICMP_NE:  return "ne";
        case CM_ICMP_UGT: return "ugt"; case CM_ICMP_UGE: return "uge";
        case CM_ICMP_ULT: return "ult"; case CM_ICMP_ULE: return "ule";
        case CM_ICMP_SGT: return "sgt"; case CM_ICMP_SGE: return "sge";
        case CM_ICMP_SLT: return "slt"; case CM_ICMP_SLE: return "sle";
    }
    return "?";
}

const char *cm_fcmp_pred_name(cm_fcmp_pred p) {
    switch (p) {
        case CM_FCMP_FALSE: return "false"; case CM_FCMP_OEQ: return "oeq";
        case CM_FCMP_OGT:   return "ogt";   case CM_FCMP_OGE: return "oge";
        case CM_FCMP_OLT:   return "olt";   case CM_FCMP_OLE: return "ole";
        case CM_FCMP_ONE:   return "one";   case CM_FCMP_ORD: return "ord";
        case CM_FCMP_UEQ:   return "ueq";   case CM_FCMP_UGT: return "ugt";
        case CM_FCMP_UGE:   return "uge";   case CM_FCMP_ULT: return "ult";
        case CM_FCMP_ULE:   return "ule";   case CM_FCMP_UNE: return "une";
        case CM_FCMP_UNO:   return "uno";   case CM_FCMP_TRUE:return "true";
    }
    return "?";
}

// --------------------------------------------------------------------------
// values / constants
// --------------------------------------------------------------------------
bool cm_value_is_constant(const cm_value *v) {
    switch (v->kind) {
        case CM_VAL_CONST_INT: case CM_VAL_CONST_FP: case CM_VAL_CONST_NULL:
        case CM_VAL_CONST_UNDEF: case CM_VAL_CONST_POISON: case CM_VAL_CONST_AGG:
        case CM_VAL_GLOBAL: case CM_VAL_BLOCKADDR:
            return true;
        default:
            return false;
    }
}

static cm_value *cm__val_new(cm_module *m, cm_valkind k, const cm_type *t) {
    cm_value *v = CM_ARENA_NEW(m->arena, cm_value);
    *v = (cm_value){ .kind = k, .type = t, .id = 0, .name = nullptr, .loc = CM_LOC_NONE };
    return v;
}

const cm_value *cm_const_int(cm_module *m, const cm_type *iN, cm_apint v) {
    cm_value *r = cm__val_new(m, CM_VAL_CONST_INT, iN);
    r->u.cint = v;
    return r;
}
const cm_value *cm_const_int_u64(cm_module *m, const cm_type *iN, uint64_t v) {
    uint16_t w = (iN->kind == CM_TY_INT && iN->u.i.bits <= CM_APINT_MAX_BITS)
                 ? (uint16_t)iN->u.i.bits : 64u;
    return cm_const_int(m, iN, cm_apint_from_u64(v, w, false));
}
const cm_value *cm_const_fp(cm_module *m, const cm_type *fT, cm_apfloat v) {
    cm_value *r = cm__val_new(m, CM_VAL_CONST_FP, fT);
    r->u.cfp = v;
    return r;
}
const cm_value *cm_const_null(cm_module *m, const cm_type *ptr) {
    return cm__val_new(m, CM_VAL_CONST_NULL, ptr);
}
const cm_value *cm_undef(cm_module *m, const cm_type *t) {
    return cm__val_new(m, CM_VAL_CONST_UNDEF, t);
}
const cm_value *cm_poison(cm_module *m, const cm_type *t) {
    return cm__val_new(m, CM_VAL_CONST_POISON, t);
}
const cm_value *cm_global_ref(cm_module *m, cm_global *g) {
    cm_value *r = cm__val_new(m, CM_VAL_GLOBAL, cm_ty_ptr(m, 0));
    r->u.global = g;
    r->name = g->name;
    return r;
}

// --------------------------------------------------------------------------
// module / func / block / global
// --------------------------------------------------------------------------
cm_module *cm_module_new(cm_arena *a, const char *triple, const char *datalayout,
                         cm_ub_set assumptions) {
    cm_module *m = CM_ARENA_NEW(a, cm_module);
    *m = (cm_module){ .arena = a };
    m->triple     = cm__strdup(a, triple);
    m->datalayout = cm__strdup(a, datalayout);
    m->assumptions = assumptions;
    m->type_nbuckets = 256u;  // power of two
    m->type_buckets = CM_ARENA_NEW_N(a, const cm_type *, m->type_nbuckets);
    memset(m->type_buckets, 0, m->type_nbuckets * sizeof *m->type_buckets);
    return m;
}

cm_ub_set cm_func_assumptions(const cm_func *f) {
    return f->has_assumptions ? f->assumptions : f->module->assumptions;
}

cm_func *cm_func_create(cm_module *m, const char *name, const cm_type *fnty,
                        cm_linkage link, bool is_definition) {
    cm_func *f = CM_ARENA_NEW(m->arena, cm_func);
    *f = (cm_func){ .module = m, .name = cm__strdup(m->arena, name), .type = fnty,
                    .linkage = link, .visibility = CM_VIS_DEFAULT,
                    .is_definition = is_definition };
    // Materialize parameter SSA values from the signature.
    uint32_t np = (fnty->kind == CM_TY_FUNC) ? fnty->u.fn.nparams : 0u;
    f->nparams = np;
    if (np) {
        f->params = CM_ARENA_NEW_N(m->arena, cm_value *, np);
        for (uint32_t i = 0; i < np; i++) {
            cm_value *p = cm__val_new(m, CM_VAL_ARG, fnty->u.fn.params[i]);
            p->u.arg.func = f;
            p->u.arg.index = i;
            p->id = f->next_value_id++;
            f->params[i] = p;
        }
    }
    if (m->funcs_last) m->funcs_last->next = f; else m->funcs = f;
    m->funcs_last = f;
    return f;
}

cm_global *cm_global_create(cm_module *m, const char *name, const cm_type *ty,
                            cm_linkage link, bool is_constant) {
    cm_global *g = CM_ARENA_NEW(m->arena, cm_global);
    *g = (cm_global){ .module = m, .name = cm__strdup(m->arena, name), .type = ty,
                      .linkage = link, .visibility = CM_VIS_DEFAULT,
                      .is_constant = is_constant, .align = 0, .init = nullptr };
    if (m->globals_last) m->globals_last->next = g; else m->globals = g;
    m->globals_last = g;
    return g;
}

cm_block *cm_block_create(cm_func *f, const char *name) {
    cm_block *b = CM_ARENA_NEW(f->module->arena, cm_block);
    *b = (cm_block){ .parent = f, .id = f->next_block_id++,
                     .name = cm__strdup(f->module->arena, name) };
    if (f->nblocks == f->cap_blocks) {
        uint32_t nc = f->cap_blocks ? f->cap_blocks * 2u : 8u;
        cm_block **nb = CM_ARENA_NEW_N(f->module->arena, cm_block *, nc);
        if (f->nblocks) memcpy(nb, f->blocks, f->nblocks * sizeof *nb);
        f->blocks = nb;
        f->cap_blocks = nc;
    }
    f->blocks[f->nblocks++] = b;
    return b;
}

cm_inst *cm_block_terminator(const cm_block *b) {
    if (b->last && cm_opcode_is_terminator(b->last->op)) return b->last;
    return nullptr;
}

// --------------------------------------------------------------------------
// triple classification
// --------------------------------------------------------------------------
bool cm_module_triple_is_x86(const cm_module *m) {
    const char *t = m->triple;
    if (!t) return false;
    return strncmp(t, "x86_64", 6) == 0 || strncmp(t, "i386", 4) == 0 ||
           strncmp(t, "i486", 4) == 0 || strncmp(t, "i586", 4) == 0 ||
           strncmp(t, "i686", 4) == 0;
}
