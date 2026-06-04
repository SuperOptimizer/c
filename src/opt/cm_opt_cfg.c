// cm_opt_cfg.c — CFG/IR-edit helpers for the Set-C transforms. See cm_opt_cfg.h.
// Deterministic; no UB exploitation; no hash/pointer-order iteration.
#include "cm_opt_cfg.h"

#include <string.h>

#include "cm_arena.h"

uint32_t cm_optcfg_succs(const cm_block *b, cm_block **out, uint32_t cap) {
    const cm_inst *t = cm_block_terminator(b);
    if (!t) return 0;
    uint32_t n = 0;
    switch (cm_inst_op(t)) {
        case CM_OP_BR:
            if (n < cap) out[n++] = t->x.br.dest;
            break;
        case CM_OP_CONDBR:
            if (n < cap) out[n++] = t->x.condbr.t;
            if (n < cap) out[n++] = t->x.condbr.f;
            break;
        case CM_OP_SWITCH:
            if (n < cap) out[n++] = t->x.sw.default_dest;
            for (uint32_t c = 0; c < t->x.sw.ncases; c++)
                if (n < cap) out[n++] = t->x.sw.cases[c].dest;
            break;
        default:   // ret / unreachable / non-terminator (defensive)
            break;
    }
    // GNU `asm goto`: label targets are extra successors not on the terminator
    // (the asm sits mid-block). Include them so CFG transforms keep those edges
    // and never prune a label-only-reachable block out from under the asm.
    for (const cm_inst *in = b->first; in; in = in->next) {
        if (cm_inst_op(in) != CM_OP_INLINE_ASM || !in->x.asm_) continue;
        const cm_ir_asm *a = in->x.asm_;
        for (uint32_t li = 0; li < a->nlabels; li++)
            if (a->labels[li] && n < cap) out[n++] = a->labels[li];
    }
    return n;
}

uint32_t cm_optcfg_max_succs(const cm_func *f) {
    uint32_t m = 2;   // br/condbr upper bound
    for (uint32_t i = 0; i < f->nblocks; i++) {
        const cm_block *b = f->blocks[i];
        const cm_inst *t = cm_block_terminator(b);
        if (t && cm_inst_op(t) == CM_OP_SWITCH && t->x.sw.ncases + 1u > m)
            m = t->x.sw.ncases + 1u;
        // asm-goto label edges add to a block's successor count.
        uint32_t extra = 0;
        for (const cm_inst *in = b->first; in; in = in->next)
            if (cm_inst_op(in) == CM_OP_INLINE_ASM && in->x.asm_)
                extra += in->x.asm_->nlabels;
        if (extra + 2u > m) m = extra + 2u;
    }
    return m;
}

// --------------------------------------------------------------------------
// RPO reordering. Iterative postorder DFS from entry; reverse postorder = RPO.
// Unreachable blocks are appended after, preserving prior relative order.
// --------------------------------------------------------------------------
void cm_optcfg_reorder_rpo(cm_func *f) {
    uint32_t n = f->nblocks;
    if (n <= 1) return;
    cm_arena *a = f->module->arena;

    uint32_t maxid = 0;
    for (uint32_t i = 0; i < n; i++)
        if (f->blocks[i]->id > maxid) maxid = f->blocks[i]->id;
    uint32_t dim = maxid + 1u;

    cm_block **by_id = CM_ARENA_NEW_N(a, cm_block *, dim);
    memset(by_id, 0, (size_t)dim * sizeof *by_id);
    for (uint32_t i = 0; i < n; i++) by_id[f->blocks[i]->id] = f->blocks[i];

    uint8_t  *state = CM_ARENA_NEW_N(a, uint8_t, dim);   // 0 unseen,1 onstack,2 done
    memset(state, 0, (size_t)dim);
    uint32_t *post  = CM_ARENA_NEW_N(a, uint32_t, n);
    uint32_t  npost = 0;

    uint32_t smax = cm_optcfg_max_succs(f);
    if (smax == 0) smax = 1;
    cm_block **sbuf = CM_ARENA_NEW_N(a, cm_block *, smax);

    typedef struct { uint32_t bid; uint32_t si; } frame;
    frame *st = CM_ARENA_NEW_N(a, frame, n);
    uint32_t sp = 0;

    uint32_t entry = f->blocks[0]->id;
    st[sp++] = (frame){ .bid = entry, .si = 0 };
    state[entry] = 1;
    while (sp > 0) {
        frame *fr = &st[sp - 1];
        cm_block *b = by_id[fr->bid];
        uint32_t ns = cm_optcfg_succs(b, sbuf, smax);
        if (fr->si < ns) {
            cm_block *succ = sbuf[fr->si++];
            if (succ && state[succ->id] == 0) {
                state[succ->id] = 1;
                st[sp++] = (frame){ .bid = succ->id, .si = 0 };
            }
        } else {
            state[fr->bid] = 2;
            post[npost++] = fr->bid;
            sp--;
        }
    }

    cm_block **neworder = CM_ARENA_NEW_N(a, cm_block *, n);
    uint32_t fill = 0;
    for (uint32_t k = 0; k < npost; k++)
        neworder[fill++] = by_id[post[npost - 1 - k]];
    for (uint32_t i = 0; i < n; i++) {
        cm_block *b = f->blocks[i];
        if (state[b->id] != 2) neworder[fill++] = b;
    }
    memcpy(f->blocks, neworder, (size_t)n * sizeof *neworder);
}

void cm_optcfg_remove_block(cm_func *f, const cm_block *b) {
    uint32_t w = 0;
    for (uint32_t i = 0; i < f->nblocks; i++) {
        if (f->blocks[i] == b) continue;
        f->blocks[w++] = f->blocks[i];
    }
    f->nblocks = w;
}

uint32_t cm_optcfg_redirect_edge(cm_block *b, cm_block *from, cm_block *to) {
    cm_inst *t = cm_block_terminator(b);
    if (!t) return 0;
    uint32_t cnt = 0;
    switch (cm_inst_op(t)) {
        case CM_OP_BR:
            if (t->x.br.dest == from) { t->x.br.dest = to; cnt++; }
            break;
        case CM_OP_CONDBR:
            if (t->x.condbr.t == from) { t->x.condbr.t = to; cnt++; }
            if (t->x.condbr.f == from) { t->x.condbr.f = to; cnt++; }
            break;
        case CM_OP_SWITCH:
            if (t->x.sw.default_dest == from) { t->x.sw.default_dest = to; cnt++; }
            for (uint32_t c = 0; c < t->x.sw.ncases; c++)
                if (t->x.sw.cases[c].dest == from) {
                    ((cm_switch_case *)t->x.sw.cases)[c].dest = to;
                    cnt++;
                }
            break;
        default:
            break;
    }
    return cnt;
}

void cm_optcfg_phi_rename_pred(cm_block *b, cm_block *from, cm_block *to) {
    for (cm_inst *i = b->first; i; i = i->next) {
        if (i->op != CM_OP_PHI) break;   // phis lead the block
        for (uint32_t e = 0; e < i->x.phi.nedges; e++)
            if (i->x.phi.edges[e].pred == from)
                ((cm_phi_edge *)i->x.phi.edges)[e].pred = to;
    }
}

void cm_optcfg_move_before(cm_inst *i, cm_inst *before) {
    cm_block *ob = i->parent;
    if (ob) {
        if (i->prev) i->prev->next = i->next; else ob->first = i->next;
        if (i->next) i->next->prev = i->prev; else ob->last = i->prev;
    }
    cm_block *nb = before->parent;
    i->parent = nb;
    i->next = before;
    i->prev = before->prev;
    if (before->prev) before->prev->next = i; else nb->first = i;
    before->prev = i;
}

void cm_optcfg_append(cm_block *b, cm_inst *i) {
    i->parent = b;
    i->next = nullptr;
    i->prev = b->last;
    if (b->last) b->last->next = i; else b->first = i;
    b->last = i;
}

bool cm_optcfg_has_side_effects(const cm_inst *i) {
    switch (cm_inst_op(i)) {
        case CM_OP_STORE: case CM_OP_CALL:
        case CM_OP_RET: case CM_OP_BR: case CM_OP_CONDBR:
        case CM_OP_SWITCH: case CM_OP_UNREACHABLE:
            return true;
        default:
            return (i->flags & CM_FLAG_VOLATILE) != 0;
    }
}

bool cm_optcfg_may_fault(const cm_inst *i) {
    switch (cm_inst_op(i)) {
        case CM_OP_LOAD:
        case CM_OP_SDIV: case CM_OP_UDIV:
        case CM_OP_SREM: case CM_OP_UREM:
            return true;
        default:
            return false;
    }
}
