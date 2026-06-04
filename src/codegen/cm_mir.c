// cm_mir.c — target-neutral Machine IR construction (docs/07 §3).
#include "cm_mir.h"

#include <string.h>

[[nodiscard]] cm_mir_func *cm_mir_func_new(cm_arena *a, const cm_target_desc *t,
                                           const char *name, bool is_global) {
    cm_mir_func *f = CM_ARENA_NEW(a, cm_mir_func);
    *f = (cm_mir_func){ 0 };
    f->arena = a;
    f->target = t;
    f->name = name;
    f->is_global = is_global;
    f->cap_blocks = 8;
    f->blocks = CM_ARENA_NEW_N(a, cm_mir_block *, f->cap_blocks);
    f->vreg_cap = 64;
    f->vreg_class = CM_ARENA_NEW_N(a, uint8_t, f->vreg_cap);
    f->cap_slots = 8;
    f->slots = CM_ARENA_NEW_N(a, cm_frame_slot, f->cap_slots);
    return f;
}

[[nodiscard]] cm_mir_block *cm_mir_block_new(cm_mir_func *f, const char *label) {
    if (f->nblocks == f->cap_blocks) {
        uint32_t nc = f->cap_blocks * 2;
        cm_mir_block **nb = CM_ARENA_NEW_N(f->arena, cm_mir_block *, nc);
        memcpy(nb, f->blocks, f->nblocks * sizeof *nb);
        f->blocks = nb;
        f->cap_blocks = nc;
    }
    cm_mir_block *b = CM_ARENA_NEW(f->arena, cm_mir_block);
    *b = (cm_mir_block){ 0 };
    b->index = f->nblocks;
    b->label = label;
    f->blocks[f->nblocks++] = b;
    return b;
}

[[nodiscard]] cm_vreg cm_mir_new_vreg(cm_mir_func *f, uint8_t reg_class) {
    if (f->next_vreg == f->vreg_cap) {
        uint32_t nc = f->vreg_cap * 2;
        uint8_t *nv = CM_ARENA_NEW_N(f->arena, uint8_t, nc);
        memcpy(nv, f->vreg_class, f->next_vreg);
        f->vreg_class = nv;
        f->vreg_cap = nc;
    }
    cm_vreg v = f->next_vreg++;
    f->vreg_class[v] = reg_class;
    return v;
}

[[nodiscard]] uint32_t cm_mir_new_slot(cm_mir_func *f, uint32_t size, uint32_t align) {
    if (f->nslots == f->cap_slots) {
        uint32_t nc = f->cap_slots * 2;
        cm_frame_slot *ns = CM_ARENA_NEW_N(f->arena, cm_frame_slot, nc);
        memcpy(ns, f->slots, f->nslots * sizeof *ns);
        f->slots = ns;
        f->cap_slots = nc;
    }
    uint32_t i = f->nslots++;
    f->slots[i] = (cm_frame_slot){ .size = size, .align = align ? align : 1 };
    return i;
}

[[nodiscard]] cm_mir_inst *cm_mir_inst_alloc(cm_mir_func *f, uint16_t op,
                                             uint16_t noperands) {
    cm_mir_inst *in = CM_ARENA_NEW(f->arena, cm_mir_inst);
    *in = (cm_mir_inst){ 0 };
    in->op = op;
    in->noperands = noperands;
    if (noperands) {
        in->operands = CM_ARENA_NEW_N(f->arena, cm_mop, noperands);
        memset(in->operands, 0, noperands * sizeof(cm_mop));
    }
    return in;
}

[[nodiscard]] cm_mir_inst *cm_mir_emit(cm_mir_func *f, cm_mir_block *b,
                                       uint16_t op, uint16_t noperands) {
    cm_mir_inst *in = cm_mir_inst_alloc(f, op, noperands);
    in->loc = f->cur_loc;   // stamp the isel-set source location (-g)
    in->prev = b->last;
    if (b->last) b->last->next = in; else b->first = in;
    b->last = in;
    return in;
}

void cm_mir_insert_before(cm_mir_block *b, cm_mir_inst *at, cm_mir_inst *ni) {
    ni->next = at;
    ni->prev = at->prev;
    if (at->prev) at->prev->next = ni; else b->first = ni;
    at->prev = ni;
}

void cm_mir_insert_after(cm_mir_block *b, cm_mir_inst *at, cm_mir_inst *ni) {
    ni->prev = at;
    ni->next = at->next;
    if (at->next) at->next->prev = ni; else b->last = ni;
    at->next = ni;
}

void cm_mir_add_succ(cm_mir_func *f, cm_mir_block *b, uint32_t succ_index) {
    for (uint32_t i = 0; i < b->nsuccs; i++)
        if (b->succs[i] == succ_index) return;
    // Grow the successor array GEOMETRICALLY. The old code reallocated a fresh
    // nsuccs+1 array on every append; since the arena never frees, a switch block
    // with N successors leaked O(N^2) bytes (N + (N-1) + ... ) — the dominant RAM
    // balloon for a dense switch. Doubling makes total allocation O(N).
    if (b->nsuccs == b->cap_succs) {
        uint32_t ncap = b->cap_succs ? b->cap_succs * 2u : 4u;
        uint32_t *ns = CM_ARENA_NEW_N(f->arena, uint32_t, ncap);
        if (b->nsuccs) memcpy(ns, b->succs, b->nsuccs * sizeof(uint32_t));
        b->succs = ns;
        b->cap_succs = ncap;
    }
    b->succs[b->nsuccs++] = succ_index;
}
