// cm_opt_util.c — shared transform helpers (docs/06 §4.8, §10-I4).
//
// Side-effect predicates + use-list-free value replacement. All iteration is in
// stable IR order (block layout, then instruction list order); no hashing, no
// pointer-order iteration.
#include "cm_opt_internal.h"

#include <string.h>

#include "cm_arena.h"

bool cm_opt_inst_has_side_effects(const cm_inst *i) {
    switch (i->op) {
        case CM_OP_STORE:
        case CM_OP_CALL:           // conservative: any call may have effects
        case CM_OP_ALLOCA:         // distinct identity each execution
        case CM_OP_RET:
        case CM_OP_BR:
        case CM_OP_CONDBR:
        case CM_OP_SWITCH:
        case CM_OP_UNREACHABLE:
        case CM_OP_INLINE_ASM:     // opaque target effects (incl. atomic RMW)
            return true;
        case CM_OP_LOAD:
            // A load reads memory; it has no *write* effect but is not a pure
            // function of its SSA operands (depends on memory state). It is not
            // a side effect for liveness but is excluded from pure VN.
            return (i->flags & CM_FLAG_VOLATILE) != 0;
        // Integer division/remainder may trap (div-by-zero, INT_MIN/-1); they
        // are deterministic functions of operands when they do NOT trap, so we
        // do not treat them as side-effecting, but pure-VN excludes them below.
        default:
            return false;
    }
}

bool cm_opt_inst_is_pure_vn_candidate(const cm_inst *i) {
    if (!i->result) return false;                 // must produce a value
    if (i->flags & CM_FLAG_VOLATILE) return false;
    switch (i->op) {
        // Pure, total, deterministic functions of their SSA operands.
        case CM_OP_ADD: case CM_OP_SUB: case CM_OP_MUL:
        case CM_OP_AND: case CM_OP_OR: case CM_OP_XOR:
        case CM_OP_SHL: case CM_OP_LSHR: case CM_OP_ASHR:
        case CM_OP_ICMP: case CM_OP_FCMP:
        case CM_OP_FADD: case CM_OP_FSUB: case CM_OP_FMUL:
        case CM_OP_FNEG:
        case CM_OP_TRUNC: case CM_OP_ZEXT: case CM_OP_SEXT:
        case CM_OP_FPTRUNC: case CM_OP_FPEXT:
        case CM_OP_FPTOUI: case CM_OP_FPTOSI:
        case CM_OP_UITOFP: case CM_OP_SITOFP:
        case CM_OP_PTRTOINT: case CM_OP_INTTOPTR:
        case CM_OP_BITCAST: case CM_OP_ADDRSPACECAST:
        case CM_OP_EXTRACTVALUE: case CM_OP_INSERTVALUE:
        case CM_OP_EXTRACTELEMENT: case CM_OP_INSERTELEMENT:
        case CM_OP_SHUFFLEVECTOR:
        case CM_OP_SELECT:
        case CM_OP_GEP:
            return true;
        // Excluded (may trap / float-div-by-zero semantics / memory / control):
        //   UDIV,SDIV,UREM,SREM (trap), FDIV,FREM (rounding/inexact env),
        //   LOAD/STORE/CALL/ALLOCA, PHI, terminators.
        default:
            return false;
    }
}

// ---------------------------------------------------------------------------
// Redirect table: parallel arrays keyed by stable insertion order. Lookup is a
// linear scan (the table is small per pass: one entry per eliminated value) —
// deterministic and never hash-ordered.
// ---------------------------------------------------------------------------
struct cm_opt_redirect {
    const cm_value **from;
    const cm_value **to;
    uint32_t         n;
    uint32_t         cap;
};

cm_opt_redirect *cm_opt_redirect_new(cm_arena *arena, uint32_t nslots) {
    cm_opt_redirect *r = CM_ARENA_NEW(arena, cm_opt_redirect);
    uint32_t cap = nslots ? nslots : 1;
    *r = (cm_opt_redirect){
        .from = CM_ARENA_NEW_N(arena, const cm_value *, cap),
        .to   = CM_ARENA_NEW_N(arena, const cm_value *, cap),
        .n = 0, .cap = cap,
    };
    return r;
}

void cm_opt_redirect_add(cm_opt_redirect *r, const cm_value *from,
                         const cm_value *to) {
    if (!from || !to || from == to) return;
    if (r->n == r->cap) return;   // sized for the upper bound by caller; never overflow
    r->from[r->n] = from;
    r->to[r->n]   = to;
    r->n++;
}

uint32_t cm_opt_redirect_count(const cm_opt_redirect *r) { return r->n; }

const cm_value *cm_opt_redirect_resolve(const cm_opt_redirect *r,
                                        const cm_value *v) {
    // Follow the chain to a fixpoint. Chains are acyclic (each redirect points
    // at a strictly-earlier value), so the loop is bounded by r->n.
    for (uint32_t guard = 0; guard <= r->n; guard++) {
        const cm_value *next = nullptr;
        for (uint32_t i = 0; i < r->n; i++) {
            if (r->from[i] == v) { next = r->to[i]; break; }
        }
        if (!next) return v;
        v = next;
    }
    return v;   // unreachable for acyclic input
}

void cm_opt_inst_unlink(cm_inst *i) {
    cm_block *b = i->parent;
    if (!b) return;
    if (i->prev) i->prev->next = i->next; else b->first = i->next;
    if (i->next) i->next->prev = i->prev; else b->last = i->prev;
    i->prev = i->next = nullptr;
    i->parent = nullptr;
}

void cm_opt_insert_before(cm_inst *n, cm_inst *before) {
    cm_block *b = before->parent;
    n->parent = b;
    n->prev = before->prev;
    n->next = before;
    if (before->prev) before->prev->next = n; else b->first = n;
    before->prev = n;
}

void cm_opt_insert_after_phis(cm_block *b, cm_inst *n) {
    cm_inst *last_phi = nullptr;
    for (cm_inst *it = b->first; it && it->op == CM_OP_PHI; it = it->next)
        last_phi = it;
    if (last_phi) {
        n->parent = b;
        n->prev = last_phi;
        n->next = last_phi->next;
        if (last_phi->next) last_phi->next->prev = n; else b->last = n;
        last_phi->next = n;
    } else {
        // No phis: prepend at the block front.
        n->parent = b;
        n->prev = nullptr;
        n->next = b->first;
        if (b->first) b->first->prev = n; else b->last = n;
        b->first = n;
    }
}

void cm_opt_replace_all_uses(cm_func *f, const cm_value *old_v,
                             const cm_value *new_v) {
    if (old_v == new_v) return;
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_block *b = f->blocks[bi];
        for (cm_inst *i = b->first; i; i = i->next) {
            for (uint32_t o = 0; o < i->num_operands; o++)
                if (i->operands[o] == old_v) i->operands[o] = new_v;
            if (i->op == CM_OP_PHI) {
                cm_phi_edge *edges = (cm_phi_edge *)i->x.phi.edges;
                for (uint32_t e = 0; e < i->x.phi.nedges; e++)
                    if (edges[e].value == old_v) edges[e].value = new_v;
            } else if (i->op == CM_OP_SWITCH) {
                cm_switch_case *cs = (cm_switch_case *)i->x.sw.cases;
                for (uint32_t c = 0; c < i->x.sw.ncases; c++)
                    if (cs[c].cval == old_v) cs[c].cval = new_v;
            }
        }
    }
}

bool cm_opt_redirect_apply(cm_opt_redirect *r, cm_func *f) {
    if (r->n == 0) return false;
    bool any = false;

    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_block *b = f->blocks[bi];

        // Block parameters carry no operand uses themselves; phi edges (modeled
        // as PHI instructions) and instruction operands are the use sites.
        for (cm_inst *in = b->first; in; in = in->next) {
            // Ordinary operand slots.
            for (uint32_t o = 0; o < in->num_operands; o++) {
                const cm_value *nv = cm_opt_redirect_resolve(r, in->operands[o]);
                if (nv != in->operands[o]) { in->operands[o] = nv; any = true; }
            }
            // PHI incoming values live in x.phi.edges (separate from operands).
            if (in->op == CM_OP_PHI) {
                cm_phi_edge *edges = (cm_phi_edge *)in->x.phi.edges;
                for (uint32_t e = 0; e < in->x.phi.nedges; e++) {
                    const cm_value *nv = cm_opt_redirect_resolve(r, edges[e].value);
                    if (nv != edges[e].value) { edges[e].value = nv; any = true; }
                }
            }
            // SWITCH case constants are constants, never redirected (results are
            // instruction results only); nothing to rewrite there.
        }
    }

    // Unlink the now-dead defining instructions (their results have no uses).
    for (uint32_t i = 0; i < r->n; i++) {
        const cm_value *from = r->from[i];
        if (from->kind == CM_VAL_INST && from->u.inst)
            cm_opt_inst_unlink(from->u.inst);
    }
    return any;
}
