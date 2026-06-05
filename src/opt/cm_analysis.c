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
// CM_AN_ALIAS — the alias oracle (docs/13 §06-Q4).
//
// Query surface is fixed (cm_alias_query); this is a real, sound oracle built
// from three independent disambiguators. SOUNDNESS IS PARAMOUNT: every NO-ALIAS
// answer is provably correct; when unsure the oracle answers MAY. A wrong
// NO-ALIAS miscompiles everything downstream, so each precision step below is
// justified to be layout-independent (we have no datalayout in the opt layer).
//
//   (1) BASE + GEP-PATH disambiguation (the "points-to" core). Every pointer
//       SSA value is resolved to an *access path*: a base object (alloca,
//       global, function argument, or "unknown") plus the chain of GEP index
//       operands that lead from the base to the pointer. Bitcasts/addrspace
//       casts and single-input phis/selects are transparent. Then:
//         - Different concrete base objects (two distinct allocas; an alloca vs
//           a global; two distinct globals) never alias — distinct C objects
//           occupy disjoint storage.
//         - Same base, but the two GEP paths agree on a common prefix and then
//           differ at one level by two DISTINCT CONSTANT indices: the accesses
//           are disjoint. This is layout-independent: element/field i and j of
//           the same aggregate occupy ranges [i*s,(i+1)*s) and [j*s,(j+1)*s)
//           (struct fields: independent slots), which never overlap for i!=j,
//           and any access derived further into element i stays inside element
//           i's range. (Field-sensitivity.)
//         - Same base, identical path: MUST.
//         - Otherwise (same base, paths differ only by non-constant indices, or
//           one path is a prefix of the other): MAY.
//   (2) ESCAPE / NO-CAPTURE. A function-local alloca whose address never
//       escapes (never stored to memory, passed to a call, or returned) cannot
//       be reached by any pointer not derived from that alloca. So a
//       non-escaping alloca base vs. a *different* base of ANY kind (including
//       unknown / argument / global) never alias.
//   (3) TBAA, gated on CM_UB_STRICT_ALIASING. A real C type hierarchy: a
//       char-like access (any 1-byte integer) aliases everything (C
//       "may access the bytes of any object via a character type"); two
//       accesses of non-char types that are not type-compatible do not alias.
// Each step only ever *refines* MAY to NO/MUST; nothing weakens a NO to MAY.
// ===========================================================================

// ---- TBAA type hierarchy ---------------------------------------------------
// char-like: a character type can alias any object (C2x 6.5p7). We treat any
// 1-byte integer (signed/unsigned char) as char-like.
static bool alias_ty_char_like(const cm_type *t) {
    return t && t->kind == CM_TY_INT && t->u.i.bits == 8;
}

// Two access types are TBAA-compatible (MAY share storage) when, ignoring the
// char-aliases-everything rule, the C effective-type rules permit one access to
// see the other. Interned types give pointer identity for "same type". Beyond
// identity we keep the only other always-sound compatibilities:
//   - integers of the same bit width alias regardless of signedness (signed/
//     unsigned variants of the same width are the corresponding types, 6.5p7);
//   - any two pointer types alias each other (all object pointers may be
//     accessed as one another under common practice / -fno-strict-aliasing is
//     the default-off case; under strict aliasing distinct pointer *pointees*
//     still share the "pointer" access class, so two pointer stores can alias).
// Everything else of distinct identity is type-incompatible.
static bool alias_ty_tbaa_compatible(const cm_type *a, const cm_type *b) {
    if (a == b) return true;                 // interned identity
    if (a->kind == CM_TY_INT && b->kind == CM_TY_INT)
        return a->u.i.bits == b->u.i.bits;   // signed/unsigned same width alias
    if (a->kind == CM_TY_PTR && b->kind == CM_TY_PTR)
        return true;                          // pointer access class
    return false;
}

// ---- access-path resolution ------------------------------------------------
// The base object kind a pointer ultimately resolves to.
typedef enum {
    AB_UNKNOWN = 0,   // could be anything (an int->ptr, a load, a call, ...)
    AB_ALLOCA,        // a specific local alloca (val == the alloca result)
    AB_GLOBAL,        // a specific global (val == the CM_VAL_GLOBAL)
    AB_ARG,           // a specific function argument (val == the CM_VAL_ARG)
} alias_base_kind;

// A resolved access path: a base plus the ordered list of GEP-index operand
// chains walked from the pointer down to the base. We record, at each GEP
// level, the FIRST index operand only when it is a constant (used to separate
// distinct array elements / struct fields); a non-constant or absent first
// index marks the level as "opaque" so two paths that differ there stay MAY.
#define ALIAS_PATH_MAX 32
// One GEP level on an access path: source element type (stride identity) plus
// the first index when constant (`has_const`), and whether the GEP had exactly
// one index (`exact`).
typedef struct {
    const cm_type *elt; bool has_const; uint64_t cidx; bool exact;
} alias_lvl;
typedef struct {
    alias_base_kind kind;
    const cm_value *base;        // identity of the base object (or null)
    // Path is recorded base-first.
    alias_lvl lvl[ALIAS_PATH_MAX];
    uint32_t nlvl;               // number of GEP levels (0 == base directly)
    bool     overflow;           // path longer than ALIAS_PATH_MAX => give up
} alias_path;

// Resolve `p` to its access path. Transparent through bitcast/addrspacecast and
// single-edge phi/select (where every incoming edge is the same value). GEP
// levels are pushed; we record them base-last then reverse to base-first.
static void alias_resolve(const cm_value *p, alias_path *out) {
    *out = (alias_path){ .kind = AB_UNKNOWN, .base = nullptr };
    // temporary base-last list
    alias_lvl tmp[ALIAS_PATH_MAX];
    uint32_t n = 0;
    for (uint32_t guard = 0; p && guard < 256; guard++) {
        switch (cm_value_kind(p)) {
            case CM_VAL_GLOBAL:
                out->kind = AB_GLOBAL; out->base = p; goto done;
            case CM_VAL_ARG:
                out->kind = AB_ARG; out->base = p; goto done;
            case CM_VAL_INST:
                break;                          // fall through to inst handling
            default:
                out->kind = AB_UNKNOWN; out->base = nullptr; goto done;
        }
        const cm_inst *def = p->u.inst;
        if (!def) { out->kind = AB_UNKNOWN; goto done; }
        switch (cm_inst_op(def)) {
            case CM_OP_ALLOCA:
                out->kind = AB_ALLOCA; out->base = p; goto done;
            case CM_OP_BITCAST:
            case CM_OP_ADDRSPACECAST:
                p = cm_inst_operand(def, 0);
                continue;
            case CM_OP_GEP: {
                if (n >= ALIAS_PATH_MAX) { out->overflow = true; goto done; }
                // first index operand (operand[1]) decides element/field.
                bool hc = false; uint64_t ci = 0;
                if (def->num_operands >= 2) {
                    const cm_value *i0 = cm_inst_operand(def, 1);
                    if (i0 && cm_value_kind(i0) == CM_VAL_CONST_INT) {
                        hc = true; ci = cm_apint_to_u64(i0->u.cint);
                    }
                }
                // record level: a single-index GEP (i==1) onto an array/ptr is
                // an element select; a two-index GEP onto an aggregate selects
                // a field. `exact` = this GEP has exactly one index (so the
                // recorded constant fully identifies the level offset).
                tmp[n].elt = def->x.gep.elt;
                tmp[n].has_const = hc;
                tmp[n].cidx = ci;
                tmp[n].exact = (def->num_operands == 2);
                n++;
                p = cm_inst_operand(def, 0);
                continue;
            }
            default:
                out->kind = AB_UNKNOWN; out->base = nullptr; goto done;
        }
    }
done:
    // reverse tmp (base-last) into out->lvl (base-first)
    out->nlvl = n;
    for (uint32_t k = 0; k < n; k++) out->lvl[k] = tmp[n - 1 - k];
}

// Identity of a base object for comparison. Two references to the SAME global
// are distinct cm_value*s (cm_global_ref mints a fresh value per call), so a
// global's identity is its cm_global*, not the value pointer. Allocas and args
// are unique SSA values, so value identity is correct for them.
static const void *alias_base_id(const alias_path *p) {
    if (p->kind == AB_GLOBAL && p->base) return (const void *)p->base->u.global;
    return (const void *)p->base;
}

// Same concrete base object?
static bool alias_same_base(const alias_path *x, const alias_path *y) {
    if (x->kind != y->kind || x->kind == AB_UNKNOWN) return false;
    return alias_base_id(x) == alias_base_id(y);
}

// Given two paths off the SAME base, decide NO / MUST / MAY by walking the
// common prefix. Distinct constant indices at the same level (same element
// type, both selecting an element/field) prove disjointness.
static cm_alias_kind alias_same_base_paths(const alias_path *x,
                                           const alias_path *y) {
    if (x->overflow || y->overflow) return CM_ALIAS_MAY;
    uint32_t n = x->nlvl < y->nlvl ? x->nlvl : y->nlvl;
    for (uint32_t k = 0; k < n; k++) {
        const cm_type *ex = x->lvl[k].elt, *ey = y->lvl[k].elt;
        // Levels must be over the same element type to compare indices by the
        // same stride; if the element types differ the layouts differ and we
        // cannot reason structurally -> MAY.
        if (ex != ey) return CM_ALIAS_MAY;
        if (x->lvl[k].has_const && y->lvl[k].has_const) {
            if (x->lvl[k].cidx != y->lvl[k].cidx) {
                // Distinct constant element/field index at this level: disjoint
                // ranges, layout-independent. Sound regardless of what is
                // accessed deeper inside either element.
                return CM_ALIAS_NO;
            }
            // same index here: keep walking
            continue;
        }
        // a non-constant index at this level: we cannot order the two -> MAY.
        return CM_ALIAS_MAY;
    }
    // One path is a (constant) prefix of the other, or both equal length with
    // all indices equal. If lengths and all recorded indices match exactly and
    // every level was an exact single-index GEP, the two pointers are the same
    // location.
    if (x->nlvl == y->nlvl) {
        bool all_exact = true;
        for (uint32_t k = 0; k < x->nlvl; k++)
            if (!x->lvl[k].exact || !x->lvl[k].has_const) { all_exact = false; break; }
        if (all_exact) return CM_ALIAS_MUST;
        return CM_ALIAS_MAY;
    }
    // prefix relationship (a points into the same region the other spans): MAY
    return CM_ALIAS_MAY;
}

// ---- escape (no-capture) analysis for allocas ------------------------------
// An alloca "escapes" if its address is observed by anything that could create
// an aliasing pointer we can't track: stored into memory, passed as a call
// argument, returned, or used as a pointer operand of an inline-asm / fed to a
// ptrtoint. Loads/stores *through* the address (it as the pointer operand of a
// load/store), and GEP/bitcast derivations, do NOT escape it. We walk all uses
// by scanning the function once (deterministic IR order). The pointer is
// considered escaped also if a derived pointer escapes.
static bool alias_alloca_escapes(const cm_func *f, const cm_value *alloca_v) {
    // Worklist of "tracked" pointer values (the alloca + derived ptrs). Bounded
    // small set kept as a flat array (deterministic; functions are small).
    enum { CAP = 256 };
    const cm_value *track[CAP];
    uint32_t ntrack = 0;
    track[ntrack++] = alloca_v;
    bool grew = true;
    while (grew) {
        grew = false;
        for (uint32_t bi = 0; bi < f->nblocks; bi++) {
            const cm_block *b = f->blocks[bi];
            for (const cm_inst *in = b->first; in; in = in->next) {
                // does this inst use a tracked pointer?
                for (uint32_t o = 0; o < in->num_operands; o++) {
                    const cm_value *v = in->operands[o];
                    bool tracked = false;
                    for (uint32_t t = 0; t < ntrack; t++)
                        if (track[t] == v) { tracked = true; break; }
                    if (!tracked) continue;
                    switch (cm_inst_op(in)) {
                        case CM_OP_LOAD:
                            // tracked value as the load pointer (operand 0): safe
                            // (read through). If the LOADED value were the tracked
                            // one that's impossible (load result is a fresh value).
                            break;
                        case CM_OP_STORE:
                            // store v, p : operand 0 = stored value, operand 1 = ptr.
                            // Escapes iff the tracked ptr is the *stored value*
                            // (its address is written into memory). As the dest
                            // pointer (operand 1) it is just a write-through: safe.
                            if (o == 0) return true;
                            break;
                        case CM_OP_GEP:
                        case CM_OP_BITCAST:
                        case CM_OP_ADDRSPACECAST:
                            // derived pointer: track the result too.
                            if (in->result) {
                                bool have = false;
                                for (uint32_t t = 0; t < ntrack; t++)
                                    if (track[t] == in->result) { have = true; break; }
                                if (!have) {
                                    if (ntrack >= CAP) return true;  // give up: escaped
                                    track[ntrack++] = in->result; grew = true;
                                }
                            }
                            break;
                        default:
                            // call, ret, ptrtoint, phi, select, inline-asm, etc.:
                            // the address is handed to something we don't model as
                            // a tracked derivation -> conservatively escaped.
                            return true;
                    }
                }
            }
        }
    }
    return false;
}

cm_alias_kind cm_alias_query(const cm_aliasinfo *ai,
                             const cm_value *a, const cm_type *ty_a,
                             const cm_value *b, const cm_type *ty_b) {
    if (a == b) return CM_ALIAS_MUST;

    alias_path pa, pb;
    alias_resolve(a, &pa);
    alias_resolve(b, &pb);

    // (1) BASE + GEP-PATH.
    if (alias_same_base(&pa, &pb)) {
        cm_alias_kind k = alias_same_base_paths(&pa, &pb);
        if (k != CM_ALIAS_MAY) return k;   // proven NO or MUST
        // same base, can't separate by path: fall through to TBAA (which may
        // still separate by incompatible access type), else MAY.
    } else {
        // Different (or unknown) bases.
        bool a_known = pa.kind != AB_UNKNOWN;
        bool b_known = pb.kind != AB_UNKNOWN;

        // Two *distinct, concrete* base objects never alias.
        if (a_known && b_known) return CM_ALIAS_NO;

        // (2) ESCAPE: a non-escaping local alloca cannot be reached by any
        // pointer not derived from it. If one side is such an alloca and the
        // other resolves to a DIFFERENT base (even unknown), they cannot alias.
        const cm_func *f = ai->func;
        if (f) {
            if (pa.kind == AB_ALLOCA && pb.base != pa.base &&
                !alias_alloca_escapes(f, pa.base))
                return CM_ALIAS_NO;
            if (pb.kind == AB_ALLOCA && pa.base != pb.base &&
                !alias_alloca_escapes(f, pb.base))
                return CM_ALIAS_NO;
        }
        // else: at least one unknown base, no escape proof -> fall to TBAA.
    }

    // (3) TBAA, gated on CM_UB_STRICT_ALIASING (docs/13 §06-Q4).
    if (cm_ub_has(ai->assume, CM_UB_STRICT_ALIASING) && ty_a && ty_b) {
        if (!alias_ty_char_like(ty_a) && !alias_ty_char_like(ty_b) &&
            !alias_ty_tbaa_compatible(ty_a, ty_b)) {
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
// CM_AN_SCEV — affine induction variables (see header for the contract).
// ===========================================================================

// Extract a constant i64 from an integer-constant value; false if not one.
static bool scev_const_i64(const cm_value *v, int64_t *out) {
    if (!v || cm_value_kind(v) != CM_VAL_CONST_INT) return false;
    if (v->type->kind != CM_TY_INT || v->type->u.i.bits > 64) return false;
    *out = (int64_t)cm_apint_to_u64(v->u.cint);
    return true;
}

// Is value `v` defined outside the block set `inloop` (id-indexed)? Constants/
// args/globals/block-params are outside. Used to confirm a START is invariant.
static bool scev_defined_outside(const cm_value *v, const bool *inloop,
                                 uint32_t dim) {
    if (!v) return true;
    if (cm_value_kind(v) != CM_VAL_INST) return true;
    const cm_inst *def = v->u.inst;
    if (!def || !def->parent) return true;
    uint32_t bid = def->parent->id;
    return !(bid < dim && inloop[bid]);
}

cm_analysis_result *cm_compute_scev(cm_pass_ctx *ctx, const cm_func *f) {
    cm_arena *a = ctx->arena;
    const cm_loopinfo *li = (const cm_loopinfo *)cm_pm_loopinfo(ctx, f);
    cm_scevinfo *se = CM_ARENA_NEW(a, cm_scevinfo);
    *se = (cm_scevinfo){ .base = { .kind = CM_AN_SCEV, .for_func = f } };
    if (f->nblocks == 0 || li->nloops == 0) return &se->base;

    uint32_t dim = li->nblocks ? li->nblocks : 1;
    cm_block **by_id = CM_ARENA_NEW_N(a, cm_block *, dim);
    memset(by_id, 0, (size_t)dim * sizeof(cm_block *));
    for (uint32_t i = 0; i < f->nblocks; i++)
        if (f->blocks[i]->id < dim) by_id[f->blocks[i]->id] = f->blocks[i];

    // Upper bound on IVs: at most one per header phi. Count phis in headers.
    uint32_t cap = 0;
    for (uint32_t l = 0; l < li->nloops; l++) {
        cm_block *h = by_id[li->loops[l].header];
        if (!h) continue;
        for (const cm_inst *in = h->first; in && in->op == CM_OP_PHI; in = in->next)
            cap++;
    }
    if (cap == 0) return &se->base;
    se->ivs = CM_ARENA_NEW_N(a, cm_iv, cap);

    bool *inloop = CM_ARENA_NEW_N(a, bool, dim);
    for (uint32_t l = 0; l < li->nloops; l++) {
        const cm_loop *lp = &li->loops[l];
        cm_block *h = by_id[lp->header];
        if (!h) continue;
        memset(inloop, 0, (size_t)dim * sizeof(bool));
        for (uint32_t k = 0; k < lp->nblocks; k++)
            if (lp->blocks[k] < dim) inloop[lp->blocks[k]] = true;

        for (cm_inst *phi = h->first; phi && phi->op == CM_OP_PHI;
             phi = phi->next) {
            if (phi->x.phi.nedges != 2 || !phi->result) continue;
            if (phi->result->type->kind != CM_TY_INT) continue;
            // classify the two edges: one from inside the loop (recurrence),
            // one from outside (start). Require exactly one of each.
            const cm_value *start_v = nullptr, *next_v = nullptr;
            uint32_t n_in = 0, n_out = 0;
            for (uint32_t e = 0; e < 2; e++) {
                cm_block *pred = phi->x.phi.edges[e].pred;
                bool inside = pred && pred->id < dim && inloop[pred->id];
                if (inside) { next_v = phi->x.phi.edges[e].value; n_in++; }
                else        { start_v = phi->x.phi.edges[e].value; n_out++; }
            }
            if (n_in != 1 || n_out != 1) continue;
            if (!scev_defined_outside(start_v, inloop, dim)) continue;
            if (!next_v || cm_value_kind(next_v) != CM_VAL_INST) continue;
            // next must be `add(phi, const)` or `add(const, phi)`.
            const cm_inst *add = next_v->u.inst;
            if (!add || add->op != CM_OP_ADD || add->num_operands != 2) continue;
            int64_t step = 0;
            if (add->operands[0] == phi->result &&
                scev_const_i64(add->operands[1], &step)) { /* ok */ }
            else if (add->operands[1] == phi->result &&
                     scev_const_i64(add->operands[0], &step)) { /* ok */ }
            else continue;
            if (step == 0) continue;
            // The add must itself live in the loop (a real recurrence) and the
            // phi must have NO other in-loop redefinition path: guaranteed by
            // SSA (a phi result is defined once). Record the IV.
            se->ivs[se->nivs++] = (cm_iv){
                .phi = phi->result, .next = next_v, .start = start_v,
                .step = step, .loop = l,
                .width = phi->result->type->u.i.bits };
        }
    }
    return &se->base;
}

const cm_iv *cm_scev_iv_of(const cm_scevinfo *se, const cm_value *v) {
    if (!se || !v) return nullptr;
    for (uint32_t i = 0; i < se->nivs; i++)
        if (se->ivs[i].phi == v || se->ivs[i].next == v) return &se->ivs[i];
    return nullptr;
}

// ===========================================================================
// Loop-carried dependence test (header contract). Resolves each pointer to
// base + single affine subscript (coeff*iv + offset) in *index* units off the
// innermost GEP, then applies the GCD / equal-stride disjointness tests.
// ===========================================================================

// Resolve `p` = GEP(base, idx) where idx == coeff*iv.phi + offset (affine in the
// IV). Returns true with *base/*coeff/*offset filled on success. Only a single
// one-index GEP whose index is { iv, iv+/-c, iv*c (via the next/phi directly),
// or a constant } is recognized — everything else => false (assume dependent).
//
// Supported index forms (X is iv->phi or iv->next; c integer constant):
//   X                -> coeff=1 (phi) or coeff=1,offset=step (next)
//   add(X, c)/add(c,X)-> coeff=1, offset=c (+step if X==next)
//   sub(X, c)        -> coeff=1, offset=-c (+step if X==next)
//   mul(X, c)/mul(c,X)-> coeff=c, offset=0 (+c*step if X==next)
//   c (constant)     -> coeff=0, offset=c
static bool dep_resolve_index(const cm_value *idx, const cm_iv *iv,
                              int64_t *coeff, int64_t *offset) {
    // Map a use of the IV (phi or next) to (coeff,offset) base contribution.
    // The phi value at iteration t is start+t*step; next is start+(t+1)*step.
    // For dependence we only need the per-iteration *coefficient* in iterations,
    // so phi contributes (1 iter-unit), next contributes (1 iter-unit) shifted
    // by one step in the index offset. We express index as f(t)=coeff*t+offset.
    if (idx == iv->phi)  { *coeff = 1; *offset = 0; return true; }
    if (idx == iv->next) { *coeff = 1; *offset = iv->step; return true; }
    int64_t c = 0;
    if (scev_const_i64(idx, &c)) { *coeff = 0; *offset = c; return true; }
    if (cm_value_kind(idx) != CM_VAL_INST) return false;
    const cm_inst *in = idx->u.inst;
    if (!in || in->num_operands != 2) return false;
    const cm_value *x = nullptr; int64_t k = 0; bool kc = false;
    // identify (X, const) in either operand order
    if (scev_const_i64(in->operands[1], &k)) { x = in->operands[0]; kc = true; }
    else if (scev_const_i64(in->operands[0], &k)) { x = in->operands[1]; kc = true; }
    if (!kc) return false;
    // base contribution from X must be the IV itself (phi or next).
    int64_t base_off = 0;
    if (x == iv->phi)       base_off = 0;
    else if (x == iv->next) base_off = iv->step;
    else return false;
    switch (in->op) {
        case CM_OP_ADD: *coeff = 1; *offset = base_off + k; return true;
        case CM_OP_SUB:
            // only X - c (X on the lhs); c - X would flip the sign of coeff.
            if (in->operands[0] != x) return false;
            *coeff = 1; *offset = base_off - k; return true;
        case CM_OP_MUL: *coeff = k; *offset = base_off * k; return true;
        case CM_OP_SHL:
            if (in->operands[0] != x || k < 0 || k >= 62) return false;
            *coeff = (int64_t)1 << k; *offset = base_off << k; return true;
        default: return false;
    }
}

// Resolve `p` to (base, coeff, offset): p == GEP(base, coeff*iv + offset) with a
// single index level. Transparent through one GEP only. Returns false if not in
// that shape.
static bool dep_resolve_addr(const cm_value *p, const cm_iv *iv,
                             const cm_value **base, int64_t *coeff,
                             int64_t *offset) {
    if (!p || cm_value_kind(p) != CM_VAL_INST) return false;
    const cm_inst *g = p->u.inst;
    if (!g || g->op != CM_OP_GEP || g->num_operands != 2) return false;
    *base = g->operands[0];
    return dep_resolve_index(g->operands[1], iv, coeff, offset);
}

static int64_t dep_gcd(int64_t a, int64_t b) {
    if (a < 0) a = -a;
    if (b < 0) b = -b;
    while (b) { int64_t t = a % b; a = b; b = t; }
    return a;
}

cm_dep_result cm_loop_dep_test(const cm_aliasinfo *ai, const cm_iv *iv,
                               const cm_value *pa, const cm_type *tya,
                               const cm_value *pb, const cm_type *tyb) {
    if (!iv) return CM_DEP_MAYBE;
    // First: if the alias oracle already proves disjoint bases, independent.
    if (cm_alias_query(ai, pa, tya, pb, tyb) == CM_ALIAS_NO)
        return CM_DEP_INDEPENDENT;

    const cm_value *ba = nullptr, *bb = nullptr;
    int64_t ca = 0, oa = 0, cb = 0, ob = 0;
    if (!dep_resolve_addr(pa, iv, &ba, &ca, &oa)) return CM_DEP_MAYBE;
    if (!dep_resolve_addr(pb, iv, &bb, &cb, &ob)) return CM_DEP_MAYBE;

    // Different concrete base objects (per the alias oracle on the bases): the
    // subscripts can never collide regardless of coefficients.
    if (cm_alias_query(ai, ba, tya, bb, tyb) == CM_ALIAS_NO)
        return CM_DEP_INDEPENDENT;
    // We require the SAME base object to reason about subscripts; an unknown /
    // may-alias base relationship is not affine-analyzable here.
    if (ba != bb) return CM_DEP_MAYBE;

    // Same base. A cross-iteration dependence requires distinct iterations
    // x != y with ca*x + oa == cb*y + ob, i.e. ca*x - cb*y = ob - oa.
    // GCD test: solvable in integers only if gcd(ca,cb) | (ob - oa).
    int64_t g = dep_gcd(ca, cb);
    int64_t d = ob - oa;
    if (g == 0) {
        // Both subscripts loop-invariant (coeff 0). If the offsets differ they
        // hit different fixed cells => independent. If they are the SAME fixed
        // cell and one access is a store, every iteration touches it, so the
        // iteration order is observable (last-writer wins) => a loop-carried
        // dependence. We do not know store-vs-load here, so stay conservative
        // when the cells coincide.
        return (d != 0) ? CM_DEP_INDEPENDENT : CM_DEP_MAYBE;
    }
    if (d % g != 0) return CM_DEP_INDEPENDENT;   // no integer solution at all

    // Equal stride (ca == cb): solutions are x - y == d/ca. A loop-carried
    // dependence (x != y) exists iff d/ca != 0, i.e. the two streams are the
    // same array shifted by a nonzero constant => they DO overlap across
    // iterations. Different offset with equal stride is the classic a[i] vs
    // a[i-1] recurrence: dependent. Only when d == 0 AND ca==cb is every
    // collision same-iteration (independent).
    if (ca == cb) {
        if (d == 0) return CM_DEP_INDEPENDENT;   // a[i] vs a[i]: same iter only
        return CM_DEP_MAYBE;                      // a[i] vs a[i±k]: carried dep
    }
    // Unequal nonzero strides passing the GCD test: a solution may exist within
    // range. Be conservative.
    return CM_DEP_MAYBE;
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
