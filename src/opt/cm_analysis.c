// cm_analysis.c — v1 analyses (docs/06 §4.6, §7).
//
// Pure, cached, deterministic. All iteration orders are stable IR orders (block
// id / RPO index), never pointer or hash order (docs/06 §4.8, §10-I4).
#include "cm_analysis.h"

#include <string.h>

#include "cm_arena.h"
#include "cm_pass.h"   // cm_pass_ctx (arena)

// ===========================================================================
// CFG successor enumeration. CMIR keeps no successor cache on blocks, so we
// derive successors from the terminator opcode. Successors are reported as
// block ids; a fixed-size buffer bounds non-switch terminators, switch is
// handled via the case list.
// ===========================================================================

// Maximum successors written into the small buffer for non-switch terminators.
#define CM_SUCC_SMALL 2

// Returns the number of successors and fills `out` (block ids). For SWITCH the
// caller must additionally walk the case list (see succ_for_switch); this fast
// path returns only the default for switch and signals via *is_switch.
static uint32_t succ_ids(const cm_block *b, uint32_t out[CM_SUCC_SMALL],
                         bool *is_switch) {
    *is_switch = false;
    const cm_inst *t = cm_block_terminator(b);
    if (!t) return 0;
    switch (cm_inst_op(t)) {
        case CM_OP_BR:
            out[0] = t->x.br.dest->id;
            return 1;
        case CM_OP_CONDBR:
            out[0] = t->x.condbr.t->id;
            out[1] = t->x.condbr.f->id;
            return 2;
        case CM_OP_SWITCH:
            *is_switch = true;
            out[0] = t->x.sw.default_dest->id;
            return 1;
        default:   // RET, UNREACHABLE: no successors
            return 0;
    }
}

// Invoke `visit(succ_id, ctx)` for every successor of block `b`, in a
// deterministic order (terminator operand order; switch: default then cases in
// case-list order). Duplicate edges are passed through (callers dedup as needed).
typedef void (*succ_visitor)(uint32_t succ_id, void *ctx);
static void for_each_succ(const cm_block *b, succ_visitor visit, void *ctx) {
    uint32_t small[CM_SUCC_SMALL];
    bool is_switch = false;
    uint32_t n = succ_ids(b, small, &is_switch);
    for (uint32_t i = 0; i < n; i++) visit(small[i], ctx);
    if (is_switch) {
        const cm_inst *t = cm_block_terminator(b);
        for (uint32_t c = 0; c < t->x.sw.ncases; c++)
            visit(t->x.sw.cases[c].dest->id, ctx);
    }
    // GNU `asm goto`: an INLINE_ASM with label operands branches to each label
    // block. These edges are NOT on the block terminator (the asm sits mid-block
    // ahead of the fall-through br), so without this the label-only-reachable
    // blocks look unreachable and a CFG-simplifying pass would prune them — later
    // leaving the asm's label list dangling (a backend crash). Mirror the codegen
    // CFG (cm_lower.c): treat every asm-goto label target as a successor.
    for (const cm_inst *in = b->first; in; in = in->next) {
        if (cm_inst_op(in) != CM_OP_INLINE_ASM || !in->x.asm_) continue;
        const cm_ir_asm *a = in->x.asm_;
        for (uint32_t li = 0; li < a->nlabels; li++)
            if (a->labels[li]) visit(a->labels[li]->id, ctx);
    }
}

// ===========================================================================
// Reverse-postorder numbering (deterministic DFS; successors visited in IR
// order). RPO is the canonical worklist seed order across the optimizer.
// ===========================================================================
typedef struct {
    const cm_func *f;
    cm_block     **by_id;     // by_id[bid] -> block (indexed by id, size `dim`)
    uint8_t       *state;     // 0 = unvisited, 1 = on-stack, 2 = done (size `dim`)
    uint32_t      *post;      // postorder list (block ids), length *npost
    uint32_t       npost;
    uint32_t       dim;       // id-space size (maxid+1); block ids may be SPARSE
                              // after a transform removes blocks, so all per-id
                              // arrays MUST be sized by `dim`, never by nblocks.
} rpo_ctx;

// Iterative postorder DFS from entry. We use an explicit stack of (block id,
// next-successor-index) to avoid recursion depth limits and keep it
// deterministic.
typedef struct { uint32_t bid; uint32_t succ_i; } dfs_frame;

// Collect successors of a block into a freshly-allocated dense array (ids).
typedef struct { uint32_t *ids; uint32_t n; uint32_t cap; cm_arena *a; } succ_buf;
static void succ_collect(uint32_t succ_id, void *vctx) {
    succ_buf *sb = vctx;
    if (sb->n == sb->cap) {
        uint32_t ncap = sb->cap ? sb->cap * 2 : 4;
        uint32_t *ni = CM_ARENA_NEW_N(sb->a, uint32_t, ncap);
        if (sb->n) memcpy(ni, sb->ids, sb->n * sizeof(uint32_t));
        sb->ids = ni;
        sb->cap = ncap;
    }
    sb->ids[sb->n++] = succ_id;
}

static void compute_rpo(rpo_ctx *r, cm_arena *a) {
    const cm_func *f = r->f;
    uint32_t n = f->nblocks;
    if (n == 0) return;
    uint32_t entry = f->blocks[0]->id;

    // Block ids may be sparse (a prior transform can remove blocks while ids
    // stay assigned), so per-id arrays are sized by the id-space `dim`, NOT by
    // nblocks. The DFS stack depth is still bounded by the live block count.
    uint32_t dim = r->dim ? r->dim : n;
    dfs_frame *stack = CM_ARENA_NEW_N(a, dfs_frame, n + 1);
    succ_buf *succ = CM_ARENA_NEW_N(a, succ_buf, dim);
    for (uint32_t i = 0; i < dim; i++) succ[i] = (succ_buf){ .a = a };
    bool *succ_done = CM_ARENA_NEW_N(a, bool, dim);
    for (uint32_t i = 0; i < dim; i++) succ_done[i] = false;

    uint32_t sp = 0;
    stack[sp++] = (dfs_frame){ .bid = entry, .succ_i = 0 };
    r->state[entry] = 1;

    while (sp > 0) {
        dfs_frame *fr = &stack[sp - 1];
        uint32_t bid = fr->bid;
        if (!succ_done[bid]) {
            if (r->by_id[bid]) for_each_succ(r->by_id[bid], succ_collect, &succ[bid]);
            succ_done[bid] = true;
        }
        if (fr->succ_i < succ[bid].n) {
            uint32_t s = succ[bid].ids[fr->succ_i++];
            // A successor id must be a live block (in-range and mapped). An
            // asm-goto label edge can name a block id outside the current
            // id-space or one already removed; skip such stale edges rather than
            // index out of bounds.
            if (s < dim && r->by_id[s] && r->state[s] == 0) {
                r->state[s] = 1;
                stack[sp++] = (dfs_frame){ .bid = s, .succ_i = 0 };
            }
        } else {
            r->state[bid] = 2;
            r->post[r->npost++] = bid;
            sp--;
        }
    }
}

// ===========================================================================
// CM_AN_DOMTREE — iterative dominators (Cooper/Harvey/Kennedy).
// ===========================================================================

bool cm_dom_dominates(const cm_domtree *dt, uint32_t a, uint32_t b) {
    if (a >= dt->nblocks || b >= dt->nblocks) return false;
    if (dt->rpo[b] == CM_DOM_NONE) return false;   // b unreachable
    for (uint32_t x = b; ; ) {
        if (x == a) return true;
        uint32_t id = dt->idom[x];
        if (id == x || id == CM_DOM_NONE) return false;   // reached root
        x = id;
    }
}

// "intersect" from CHK, walking up idom by RPO number until equal.
static uint32_t dom_intersect(const uint32_t *idom, const uint32_t *rpo,
                              uint32_t a, uint32_t b) {
    while (a != b) {
        while (rpo[a] > rpo[b]) a = idom[a];
        while (rpo[b] > rpo[a]) b = idom[b];
    }
    return a;
}

cm_analysis_result *cm_compute_domtree(cm_pass_ctx *ctx, const cm_func *f) {
    cm_arena *a = ctx->arena;
    cm_domtree *dt = CM_ARENA_NEW(a, cm_domtree);
    *dt = (cm_domtree){ .base = { .kind = CM_AN_DOMTREE, .for_func = f },
                        .nblocks = f->nblocks };

    uint32_t n = f->nblocks;
    dt->idom = CM_ARENA_NEW_N(a, uint32_t, n ? n : 1);
    dt->rpo  = CM_ARENA_NEW_N(a, uint32_t, n ? n : 1);
    dt->rpo_order = CM_ARENA_NEW_N(a, uint32_t, n ? n : 1);
    for (uint32_t i = 0; i < n; i++) {
        dt->idom[i] = CM_DOM_NONE;
        dt->rpo[i]  = CM_DOM_NONE;
    }
    if (n == 0) return &dt->base;

    // Dense block-id -> block map (ids are dense 0..n-1 in canonical layout, but
    // be defensive: index by id).
    uint32_t maxid = 0;
    for (uint32_t i = 0; i < n; i++)
        if (f->blocks[i]->id > maxid) maxid = f->blocks[i]->id;
    cm_block **by_id = CM_ARENA_NEW_N(a, cm_block *, maxid + 1);
    memset(by_id, 0, (size_t)(maxid + 1) * sizeof(cm_block *));
    for (uint32_t i = 0; i < n; i++) by_id[f->blocks[i]->id] = f->blocks[i];

    // RPO over block ids. Arrays are sized to (maxid+1) for id indexing.
    rpo_ctx r = {
        .f = f,
        .by_id = by_id,
        .state = CM_ARENA_NEW_N(a, uint8_t, maxid + 1),
        .post  = CM_ARENA_NEW_N(a, uint32_t, maxid + 1),
        .npost = 0,
        .dim   = maxid + 1,
    };
    memset(r.state, 0, (size_t)(maxid + 1));

    // Re-key idom/rpo by id space (resize to maxid+1).
    uint32_t *idom = CM_ARENA_NEW_N(a, uint32_t, maxid + 1);
    uint32_t *rpo  = CM_ARENA_NEW_N(a, uint32_t, maxid + 1);
    for (uint32_t i = 0; i <= maxid; i++) { idom[i] = CM_DOM_NONE; rpo[i] = CM_DOM_NONE; }

    compute_rpo(&r, a);
    uint32_t np = r.npost;
    dt->nreachable = np;
    // RPO index = reverse of postorder index.
    uint32_t *rpo_order = CM_ARENA_NEW_N(a, uint32_t, np ? np : 1);
    for (uint32_t k = 0; k < np; k++) {
        uint32_t bid = r.post[np - 1 - k];
        rpo[bid] = k;
        rpo_order[k] = bid;
    }

    uint32_t entry = f->blocks[0]->id;
    idom[entry] = entry;   // entry dominates itself; root

    // Predecessors: derived by scanning every block's successors once.
    // pred lists are small; build dense arrays keyed by id.
    uint32_t *npred = CM_ARENA_NEW_N(a, uint32_t, maxid + 1);
    memset(npred, 0, (size_t)(maxid + 1) * sizeof(uint32_t));
    // First pass: count.
    for (uint32_t i = 0; i < n; i++) {
        cm_block *b = f->blocks[i];
        succ_buf sb = { .a = a };
        for_each_succ(b, succ_collect, &sb);
        for (uint32_t s = 0; s < sb.n; s++) {
            uint32_t t = sb.ids[s];
            if (t <= maxid && by_id[t]) npred[t]++;   // skip stale asm-goto edges
        }
    }
    uint32_t **preds = CM_ARENA_NEW_N(a, uint32_t *, maxid + 1);
    uint32_t *pfill = CM_ARENA_NEW_N(a, uint32_t, maxid + 1);
    memset(pfill, 0, (size_t)(maxid + 1) * sizeof(uint32_t));
    for (uint32_t i = 0; i <= maxid; i++)
        preds[i] = npred[i] ? CM_ARENA_NEW_N(a, uint32_t, npred[i]) : nullptr;
    for (uint32_t i = 0; i < n; i++) {
        cm_block *b = f->blocks[i];
        succ_buf sb = { .a = a };
        for_each_succ(b, succ_collect, &sb);
        for (uint32_t s = 0; s < sb.n; s++) {
            uint32_t t = sb.ids[s];
            if (t <= maxid && by_id[t]) preds[t][pfill[t]++] = b->id;
        }
    }

    // CHK fixpoint over RPO order (skip entry).
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t k = 0; k < np; k++) {
            uint32_t bid = rpo_order[k];
            if (bid == entry) continue;
            uint32_t new_idom = CM_DOM_NONE;
            for (uint32_t pi = 0; pi < npred[bid]; pi++) {
                uint32_t p = preds[bid][pi];
                if (rpo[p] == CM_DOM_NONE) continue;       // pred unreachable
                if (idom[p] == CM_DOM_NONE) continue;      // not processed yet
                new_idom = (new_idom == CM_DOM_NONE)
                               ? p
                               : dom_intersect(idom, rpo, new_idom, p);
            }
            if (new_idom != CM_DOM_NONE && idom[bid] != new_idom) {
                idom[bid] = new_idom;
                changed = true;
            }
        }
    }

    dt->idom = idom;
    dt->rpo = rpo;
    dt->rpo_order = rpo_order;
    dt->nblocks = maxid + 1;
    return &dt->base;
}

// ===========================================================================
// CM_AN_LOOPINFO — natural loops from the dom tree (docs/06 §7, §4.2).
//
// A back edge (t -> h) is an edge whose head h dominates its tail t. The
// natural loop of that back edge is {h} plus all blocks that can reach t
// without going through h. Loops are reported outer-to-inner; nesting is the
// header-containment tree.
// ===========================================================================

cm_analysis_result *cm_compute_loopinfo(cm_pass_ctx *ctx, const cm_func *f) {
    cm_arena *a = ctx->arena;
    const cm_domtree *dt =
        (const cm_domtree *)cm_pm_domtree(ctx, f);
    cm_loopinfo *li = CM_ARENA_NEW(a, cm_loopinfo);
    *li = (cm_loopinfo){ .base = { .kind = CM_AN_LOOPINFO, .for_func = f },
                         .nblocks = dt->nblocks };
    uint32_t dim = dt->nblocks ? dt->nblocks : 1;
    li->loop_of = CM_ARENA_NEW_N(a, uint32_t, dim);
    for (uint32_t i = 0; i < dim; i++) li->loop_of[i] = CM_LOOP_NONE;

    if (f->nblocks == 0) return &li->base;

    uint32_t maxid = dt->nblocks;   // arrays are id-indexed up to nblocks
    cm_block **by_id = CM_ARENA_NEW_N(a, cm_block *, maxid);
    memset(by_id, 0, (size_t)maxid * sizeof(cm_block *));
    for (uint32_t i = 0; i < f->nblocks; i++)
        by_id[f->blocks[i]->id] = f->blocks[i];

    // Build pred lists once (id space).
    uint32_t *npred = CM_ARENA_NEW_N(a, uint32_t, maxid);
    memset(npred, 0, (size_t)maxid * sizeof(uint32_t));
    for (uint32_t i = 0; i < f->nblocks; i++) {
        succ_buf sb = { .a = a };
        for_each_succ(f->blocks[i], succ_collect, &sb);
        for (uint32_t s = 0; s < sb.n; s++) {
            uint32_t t = sb.ids[s];
            if (t < maxid && by_id[t]) npred[t]++;   // skip stale asm-goto edges
        }
    }
    uint32_t **preds = CM_ARENA_NEW_N(a, uint32_t *, maxid);
    uint32_t *pfill = CM_ARENA_NEW_N(a, uint32_t, maxid);
    memset(pfill, 0, (size_t)maxid * sizeof(uint32_t));
    for (uint32_t i = 0; i < maxid; i++)
        preds[i] = npred[i] ? CM_ARENA_NEW_N(a, uint32_t, npred[i]) : nullptr;
    for (uint32_t i = 0; i < f->nblocks; i++) {
        cm_block *b = f->blocks[i];
        succ_buf sb = { .a = a };
        for_each_succ(b, succ_collect, &sb);
        for (uint32_t s = 0; s < sb.n; s++) {
            uint32_t t = sb.ids[s];
            if (t < maxid && by_id[t]) preds[t][pfill[t]++] = b->id;
        }
    }

    // Find back edges: (t -> h) with h dom t. Header set, deterministic by
    // header id ascending. One loop per distinct header (merge multiple
    // back-edges to the same header).
    bool *is_header = CM_ARENA_NEW_N(a, bool, maxid);
    memset(is_header, 0, (size_t)maxid);
    for (uint32_t i = 0; i < f->nblocks; i++) {
        cm_block *b = f->blocks[i];
        succ_buf sb = { .a = a };
        for_each_succ(b, succ_collect, &sb);
        for (uint32_t s = 0; s < sb.n; s++) {
            uint32_t h = sb.ids[s];
            if (h < maxid && by_id[h] && cm_dom_dominates(dt, h, b->id))
                is_header[h] = true;
        }
    }

    // Count headers; allocate loops in ascending header-id order (deterministic).
    uint32_t nloops = 0;
    for (uint32_t h = 0; h < maxid; h++) if (is_header[h]) nloops++;
    li->loops = nloops ? CM_ARENA_NEW_N(a, cm_loop, nloops) : nullptr;
    li->nloops = nloops;

    // membership bitset per loop, computed by backward reachability from each
    // back-edge tail, stopping at the header.
    bool *inloop = CM_ARENA_NEW_N(a, bool, maxid);
    uint32_t *work = CM_ARENA_NEW_N(a, uint32_t, maxid);

    uint32_t loop_i = 0;
    for (uint32_t h = 0; h < maxid; h++) {
        if (!is_header[h]) continue;
        memset(inloop, 0, (size_t)maxid);
        inloop[h] = true;
        uint32_t wp = 0;
        // seed with all tails t s.t. (t->h) is a back edge
        for (uint32_t i = 0; i < f->nblocks; i++) {
            cm_block *b = f->blocks[i];
            succ_buf sb = { .a = a };
            for_each_succ(b, succ_collect, &sb);
            for (uint32_t s = 0; s < sb.n; s++) {
                if (sb.ids[s] == h && cm_dom_dominates(dt, h, b->id)) {
                    if (!inloop[b->id]) { inloop[b->id] = true; work[wp++] = b->id; }
                }
            }
        }
        while (wp > 0) {
            uint32_t t = work[--wp];
            for (uint32_t pi = 0; pi < npred[t]; pi++) {
                uint32_t p = preds[t][pi];
                if (!inloop[p]) { inloop[p] = true; work[wp++] = p; }
            }
        }
        // materialize block list ascending
        uint32_t cnt = 0;
        for (uint32_t bid = 0; bid < maxid; bid++) if (inloop[bid]) cnt++;
        cm_loop *lp = &li->loops[loop_i];
        *lp = (cm_loop){ .header = h, .parent = CM_LOOP_NONE, .depth = 1,
                         .blocks = CM_ARENA_NEW_N(a, uint32_t, cnt ? cnt : 1),
                         .nblocks = cnt, .preheader = CM_LOOP_NONE };
        uint32_t fill = 0;
        for (uint32_t bid = 0; bid < maxid; bid++)
            if (inloop[bid]) lp->blocks[fill++] = bid;
        loop_i++;
    }

    // Nesting: loop A is nested in loop B iff A's header is in B and A != B and
    // B is the smallest such enclosing loop. Compute parent + depth, and the
    // innermost loop_of[] map (smallest loop containing each block).
    for (uint32_t i = 0; i < nloops; i++) {
        cm_loop *li_ = &li->loops[i];
        uint32_t best = CM_LOOP_NONE, best_sz = UINT32_MAX;
        for (uint32_t j = 0; j < nloops; j++) {
            if (j == i) continue;
            // is li_->header inside loop j?
            bool inside = false;
            for (uint32_t k = 0; k < li->loops[j].nblocks; k++)
                if (li->loops[j].blocks[k] == li_->header) { inside = true; break; }
            if (inside && li->loops[j].nblocks < best_sz) {
                best = j; best_sz = li->loops[j].nblocks;
            }
        }
        li_->parent = best;
    }
    // depth from parent chain
    for (uint32_t i = 0; i < nloops; i++) {
        uint32_t d = 1;
        for (uint32_t p = li->loops[i].parent; p != CM_LOOP_NONE; p = li->loops[p].parent)
            d++;
        li->loops[i].depth = d;
    }
    // loop_of = innermost (max-depth) loop containing each block
    for (uint32_t i = 0; i < nloops; i++) {
        for (uint32_t k = 0; k < li->loops[i].nblocks; k++) {
            uint32_t bid = li->loops[i].blocks[k];
            uint32_t cur = li->loop_of[bid];
            if (cur == CM_LOOP_NONE || li->loops[i].depth > li->loops[cur].depth)
                li->loop_of[bid] = i;
        }
    }

    return &li->base;
}

// ===========================================================================
// A char-like type aliases everything (C "may access via char*"). v1: i8.
static bool alias_ty_char_like(const cm_type *t) {
    return t && t->kind == CM_TY_INT && t->u.i.bits == 8;
}

// CM_AN_ALIAS — the v1 alias oracle (docs/13 §06-Q4).
//
// Query surface is fixed; the implementation is the v1 oracle:
//   - distinct-alloca: two DISTINCT alloca results never alias each other, and
//     an alloca that does not escape (no-capture) never aliases a value that is
//     not derived from it.
//   - TBAA: gated on CM_UB_STRICT_ALIASING — accesses of unrelated, non-char
//     types do not alias. v1 uses pointer-identity of access types as the
//     coarsest sound TBAA (same type => MAY; different => NO under the flag).
//   - everything else: MAY (conservative).
// A precise oracle can replace cm_alias_query without touching consumers.
// ===========================================================================

// Resolve a pointer SSA value to its base alloca, walking GEP/bitcast chains.
// Returns the alloca inst's result value, or null if the base is not a local
// alloca (i.e. could be anything).
static const cm_value *alias_base_alloca(const cm_value *p) {
    for (uint32_t guard = 0; p && guard < 64; guard++) {
        if (cm_value_kind(p) != CM_VAL_INST) return nullptr; // arg/global/const
        const cm_inst *def = p->u.inst;
        if (!def) return nullptr;
        switch (cm_inst_op(def)) {
            case CM_OP_ALLOCA:
                return p;
            case CM_OP_GEP:
            case CM_OP_BITCAST:
            case CM_OP_ADDRSPACECAST:
                p = cm_inst_operand(def, 0);
                continue;
            default:
                return nullptr;
        }
    }
    return nullptr;
}

cm_alias_kind cm_alias_query(const cm_aliasinfo *ai,
                             const cm_value *a, const cm_type *ty_a,
                             const cm_value *b, const cm_type *ty_b) {
    if (a == b) return CM_ALIAS_MUST;

    const cm_value *ba = alias_base_alloca(a);
    const cm_value *bb = alias_base_alloca(b);

    // distinct-alloca disjointness: two different alloca bases never alias.
    if (ba && bb) {
        if (ba == bb) {
            // same allocation; without offset analysis, conservatively MAY
            // (a precise oracle would compare GEP offsets here).
            return CM_ALIAS_MAY;
        }
        return CM_ALIAS_NO;
    }
    // one is a distinct non-escaping alloca, the other has an unknown base:
    // under no-capture reasoning they cannot alias only if the alloca does not
    // escape. v1 conservatively keeps MAY unless TBAA separates them below.

    // TBAA, gated on CM_UB_STRICT_ALIASING (docs/13 §06-Q4).
    if (cm_ub_has(ai->assume, CM_UB_STRICT_ALIASING) && ty_a && ty_b) {
        if (ty_a != ty_b && !alias_ty_char_like(ty_a) &&
            !alias_ty_char_like(ty_b)) {
            return CM_ALIAS_NO;
        }
    }
    return CM_ALIAS_MAY;
}

cm_analysis_result *cm_compute_alias(cm_pass_ctx *ctx, const cm_func *f) {
    cm_arena *a = ctx->arena;
    cm_aliasinfo *ai = CM_ARENA_NEW(a, cm_aliasinfo);
    *ai = (cm_aliasinfo){ .base = { .kind = CM_AN_ALIAS, .for_func = f },
                          .func = f, .assume = cm_ub_set_of(ctx) };
    return &ai->base;
}

// ===========================================================================
const char *cm_analysis_name(cm_analysis_id id) {
    switch (id) {
        case CM_AN_DOMTREE:   return "domtree";
        case CM_AN_POSTDOM:   return "postdom";
        case CM_AN_LOOPINFO:  return "loopinfo";
        case CM_AN_CFG:       return "cfg";
        case CM_AN_ALIAS:     return "alias";
        case CM_AN_SCEV:      return "scev";
        case CM_AN_CALLGRAPH: return "callgraph";
        case CM_AN__COUNT:    break;
    }
    return "?";
}
