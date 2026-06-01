// cm_valuenum.c — deterministic structural value numbering (docs/06 §6.4).
//
// The structural hash buckets congruent expressions; the assigned value numbers
// are dense in first-seen (stable IR walk) order. Within a bucket, candidates
// are compared structurally (no pointer/hash ordering leaks out). Flags that do
// not change the computed value for DEFINED executions (nsw/nuw/exact/inbounds)
// are intentionally excluded from the key: merging `add nsw` with `add` keeps a
// single value that is identical whenever defined (sound; only narrows poison).
#include "cm_valuenum.h"

#include <string.h>

#include "cm_arena.h"

// Maximum operand VNs we fold into an expression signature. CMIR pure ops are
// unary/binary/ternary except GEP (base + indices) and shuffle; we cap at a
// small fixed arity and treat anything larger as opaque (conservative).
#define CM_VN_MAX_OPS 4

typedef struct vn_entry {
    cm_opcode      op;
    const cm_type *type;         // result type (interned: pointer identity)
    uint32_t       payload;      // predicate / cast-type-as-id / index packing
    const cm_type *payload_ty;   // cast dest / gep elt type (interned)
    uint32_t       nops;
    uint32_t       ops[CM_VN_MAX_OPS];
    uint32_t       vn;           // assigned value number
} vn_entry;

struct cm_vn_table {
    cm_arena       *arena;

    // Expression intern table (linear, deterministic; small per function).
    vn_entry       *exprs;
    uint32_t        nexprs;
    uint32_t        cap_exprs;

    // Leaf interning: map a cm_value* (by identity) to a VN. Linear table.
    const cm_value **leaf_val;
    uint32_t        *leaf_vn;
    uint32_t         nleaves;
    uint32_t         cap_leaves;

    // Constant interning by (kind,type,bits) so structurally-equal constants
    // collapse to one VN even when they are distinct cm_value* objects.
    const cm_value **const_val;     // representative
    uint32_t        *const_vn;
    uint32_t         nconsts;
    uint32_t         cap_consts;

    // VN -> leader value (representative). Indexed by VN.
    const cm_value **leader;
    uint32_t         next_vn;
    uint32_t         cap_vn;
};

static uint32_t vn_fresh(cm_vn_table *t, const cm_value *leader_v) {
    if (t->next_vn == t->cap_vn) {
        uint32_t nc = t->cap_vn ? t->cap_vn * 2 : 16;
        const cm_value **nl = CM_ARENA_NEW_N(t->arena, const cm_value *, nc);
        memset(nl, 0, (size_t)nc * sizeof(*nl));
        if (t->next_vn) memcpy(nl, t->leader, t->next_vn * sizeof(*nl));
        t->leader = nl;
        t->cap_vn = nc;
    }
    uint32_t vn = t->next_vn++;
    t->leader[vn] = leader_v;
    return vn;
}

cm_vn_table *cm_vn_new(cm_arena *arena, uint32_t nvalues) {
    cm_vn_table *t = CM_ARENA_NEW(arena, cm_vn_table);
    uint32_t cap = nvalues ? nvalues : 8;
    *t = (cm_vn_table){
        .arena = arena,
        .exprs = CM_ARENA_NEW_N(arena, vn_entry, cap),
        .cap_exprs = cap,
        .leaf_val = CM_ARENA_NEW_N(arena, const cm_value *, cap),
        .leaf_vn  = CM_ARENA_NEW_N(arena, uint32_t, cap),
        .cap_leaves = cap,
        .const_val = CM_ARENA_NEW_N(arena, const cm_value *, cap),
        .const_vn  = CM_ARENA_NEW_N(arena, uint32_t, cap),
        .cap_consts = cap,
    };
    return t;
}

// Two constants are structurally equal iff same kind, same (interned) type, and
// (for ints) same apint bits, (for fp) same apfloat bits, (null/undef/poison)
// just same kind+type.
static bool const_equal(const cm_value *a, const cm_value *b) {
    if (a->kind != b->kind || a->type != b->type) return false;
    switch (a->kind) {
        case CM_VAL_CONST_INT:
            return cm_apint_eq(a->u.cint, b->u.cint);
        case CM_VAL_CONST_FP: {
            // Bit-identical FP constants are the same datum (merging is sound
            // even for NaN / signed zero: identical bits => identical value).
            const cm_apfloat *x = &a->u.cfp, *y = &b->u.cfp;
            return x->format == y->format && x->is_neg == y->is_neg &&
                   x->cls == y->cls && x->bits64 == y->bits64;
        }
        case CM_VAL_CONST_NULL:
        case CM_VAL_CONST_UNDEF:
        case CM_VAL_CONST_POISON:
            return true;
        case CM_VAL_GLOBAL:
            return a->u.global == b->u.global;
        default:
            return false;
    }
}

static bool is_const_like(const cm_value *v) {
    switch (v->kind) {
        case CM_VAL_CONST_INT: case CM_VAL_CONST_FP: case CM_VAL_CONST_NULL:
        case CM_VAL_CONST_UNDEF: case CM_VAL_CONST_POISON: case CM_VAL_GLOBAL:
            return true;
        default:
            return false;
    }
}

uint32_t cm_vn_leaf(cm_vn_table *t, const cm_value *v) {
    // Constants collapse by structure.
    if (is_const_like(v)) {
        for (uint32_t i = 0; i < t->nconsts; i++) {
            if (const_equal(t->const_val[i], v)) return t->const_vn[i];
        }
        uint32_t vn = vn_fresh(t, v);
        if (t->nconsts == t->cap_consts) {
            uint32_t nc = t->cap_consts * 2;
            const cm_value **cv = CM_ARENA_NEW_N(t->arena, const cm_value *, nc);
            uint32_t *cn = CM_ARENA_NEW_N(t->arena, uint32_t, nc);
            memcpy(cv, t->const_val, t->nconsts * sizeof(*cv));
            memcpy(cn, t->const_vn, t->nconsts * sizeof(*cn));
            t->const_val = cv; t->const_vn = cn; t->cap_consts = nc;
        }
        t->const_val[t->nconsts] = v;
        t->const_vn[t->nconsts] = vn;
        t->nconsts++;
        return vn;
    }
    // Non-constant leaf: identity-keyed.
    for (uint32_t i = 0; i < t->nleaves; i++) {
        if (t->leaf_val[i] == v) return t->leaf_vn[i];
    }
    uint32_t vn = vn_fresh(t, v);
    if (t->nleaves == t->cap_leaves) {
        uint32_t nc = t->cap_leaves * 2;
        const cm_value **lv = CM_ARENA_NEW_N(t->arena, const cm_value *, nc);
        uint32_t *ln = CM_ARENA_NEW_N(t->arena, uint32_t, nc);
        memcpy(lv, t->leaf_val, t->nleaves * sizeof(*lv));
        memcpy(ln, t->leaf_vn, t->nleaves * sizeof(*ln));
        t->leaf_val = lv; t->leaf_vn = ln; t->cap_leaves = nc;
    }
    t->leaf_val[t->nleaves] = v;
    t->leaf_vn[t->nleaves] = vn;
    t->nleaves++;
    return vn;
}

// Is this opcode commutative in its two operands (so operand order is irrelevant
// to the computed value)?
static bool op_is_commutative(cm_opcode op, uint32_t payload) {
    switch (op) {
        case CM_OP_ADD: case CM_OP_MUL:
        case CM_OP_AND: case CM_OP_OR: case CM_OP_XOR:
        case CM_OP_FADD: case CM_OP_FMUL:
            return true;
        case CM_OP_ICMP:
            return payload == CM_ICMP_EQ || payload == CM_ICMP_NE;
        case CM_OP_FCMP:
            return payload == CM_FCMP_OEQ || payload == CM_FCMP_ONE ||
                   payload == CM_FCMP_UEQ || payload == CM_FCMP_UNE ||
                   payload == CM_FCMP_ORD || payload == CM_FCMP_UNO;
        default:
            return false;
    }
}

// Build the (payload, payload_ty) descriptor for an instruction's non-operand
// identity. For aggregate index ops we fold the index vector into payload via a
// small order-sensitive mix (bounded; deterministic).
static void expr_payload(const cm_inst *i, uint32_t *payload,
                         const cm_type **payload_ty) {
    *payload = 0;
    *payload_ty = nullptr;
    switch (i->op) {
        case CM_OP_ICMP: *payload = (uint32_t)i->x.icmp.pred; break;
        case CM_OP_FCMP: *payload = (uint32_t)i->x.fcmp.pred; break;
        case CM_OP_TRUNC: case CM_OP_ZEXT: case CM_OP_SEXT:
        case CM_OP_FPTRUNC: case CM_OP_FPEXT:
        case CM_OP_FPTOUI: case CM_OP_FPTOSI:
        case CM_OP_UITOFP: case CM_OP_SITOFP:
        case CM_OP_PTRTOINT: case CM_OP_INTTOPTR:
        case CM_OP_BITCAST: case CM_OP_ADDRSPACECAST:
            *payload_ty = i->x.cast.to;
            break;
        case CM_OP_GEP:
            *payload_ty = i->x.gep.elt;
            break;
        case CM_OP_EXTRACTVALUE: case CM_OP_INSERTVALUE: {
            uint32_t h = 2166136261u;
            for (uint32_t k = 0; k < i->x.agg.n; k++) {
                h = (h ^ i->x.agg.indices[k]) * 16777619u;
            }
            *payload = h;
            break;
        }
        default: break;
    }
}

static bool entry_matches(const vn_entry *e, cm_opcode op, const cm_type *type,
                          uint32_t payload, const cm_type *payload_ty,
                          const uint32_t *ops, uint32_t nops) {
    if (e->op != op || e->type != type || e->payload != payload ||
        e->payload_ty != payload_ty || e->nops != nops)
        return false;
    for (uint32_t k = 0; k < nops; k++)
        if (e->ops[k] != ops[k]) return false;
    return true;
}

uint32_t cm_vn_expr(cm_vn_table *t, const cm_inst *i,
                    const uint32_t *operand_vns, bool *is_new) {
    *is_new = false;
    if (!i->result) return CM_VN_OPAQUE;
    uint32_t nops = i->num_operands;
    if (nops > CM_VN_MAX_OPS) {
        // Too many operands to fold structurally: opaque (fresh leaf number).
        return cm_vn_leaf(t, i->result);
    }

    uint32_t payload;
    const cm_type *payload_ty;
    expr_payload(i, &payload, &payload_ty);

    uint32_t ops[CM_VN_MAX_OPS];
    for (uint32_t k = 0; k < nops; k++) ops[k] = operand_vns[k];

    // Canonicalize commutative two-operand ops by ascending operand VN.
    if (nops == 2 && op_is_commutative(i->op, payload) && ops[0] > ops[1]) {
        uint32_t tmp = ops[0]; ops[0] = ops[1]; ops[1] = tmp;
    }

    // Search the intern table (linear, deterministic).
    for (uint32_t e = 0; e < t->nexprs; e++) {
        if (entry_matches(&t->exprs[e], i->op, i->result->type, payload,
                          payload_ty, ops, nops)) {
            return t->exprs[e].vn;
        }
    }

    // Intern a new expression bound to this instruction's result as leader.
    uint32_t vn = vn_fresh(t, i->result);
    if (t->nexprs == t->cap_exprs) {
        uint32_t nc = t->cap_exprs * 2;
        vn_entry *ne = CM_ARENA_NEW_N(t->arena, vn_entry, nc);
        memcpy(ne, t->exprs, t->nexprs * sizeof(vn_entry));
        t->exprs = ne; t->cap_exprs = nc;
    }
    vn_entry *ent = &t->exprs[t->nexprs++];
    *ent = (vn_entry){ .op = i->op, .type = i->result->type, .payload = payload,
                       .payload_ty = payload_ty, .nops = nops, .vn = vn };
    for (uint32_t k = 0; k < nops; k++) ent->ops[k] = ops[k];
    *is_new = true;
    return vn;
}

const cm_value *cm_vn_leader(const cm_vn_table *t, uint32_t vn) {
    if (vn >= t->next_vn) return nullptr;
    return t->leader[vn];
}

void cm_vn_set_leader(cm_vn_table *t, uint32_t vn, const cm_value *v) {
    if (vn < t->next_vn) t->leader[vn] = v;
}
