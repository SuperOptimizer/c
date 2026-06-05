// cm_egraph.c — PROTOTYPE -Omax X3 e-graph / equality-saturation optimizer
// (docs/PLAN-optimization-dominance.md §X3).
//
// This is a derisking PROTOTYPE of the X3 design: an egg-style e-graph
// (Willsey et al., POPL'21) over a basic block's SIDE-EFFECT-FREE INTEGER
// expression DAG only — the safe, tractable subset (NOT full cyclic saturation,
// NOT memory/control). It subsumes constant-folding + reassociation +
// GVN-of-pure-expressions in one order-independent pass, then extracts the
// lowest-cost form and rewrites the block.
//
// ENGINE (egg-style with DEFERRED REBUILDING)
// -------------------------------------------
//   * e-node  = (opcode, predicate/aux, child e-class ids[]). A constant or an
//               opaque IR leaf (function arg, load result, etc.) is a nullary
//               e-node carrying the leaf cm_value*.
//   * e-class = a set of equivalent e-nodes, named by a union-find id. Each
//               e-class carries an analysis lattice value: "is this class a known
//               constant?" (const-folding e-class analysis).
//   * union-find merges e-classes; a hashcons (e-node -> e-class) dedups
//               structurally identical e-nodes (this is congruence/GVN for free).
//   * DEFERRED REBUILDING: merges enqueue dirty e-classes on a worklist; one
//     batch rebuild() repairs the hashcons + re-applies congruence to a fixpoint
//     instead of rebuilding on every merge (the POPL'21 algorithm — 88x faster
//     congruence — that made eqsat practical). We run it as the canonical step
//     after each saturation round.
//
// SOUNDNESS (the central requirement — a wrong rule miscompiles everything)
// -------------------------------------------------------------------------
// Every rewrite rule is a TRUE semantic equivalence at CMIR's defined
// two's-complement WRAPPING integer semantics. Only these are admitted:
//   x+0=x, x-0=x, x*1=x, x*0=0, x&x=x, x|x=x, x^x=0, x&0=0, x|0=x, x^0=x,
//   x-x=0, x&~0=x (all-ones), x|~0=~0, commutativity of +,*,&,|,^,
//   associativity of +,*,&,|,^ (canonicalized via reassociation in the
//   extractor's cost, but here applied as local commute/assoc merges),
//   strength reduction x*2^k <-> x<<k (k < width), x+x = x<<1, and full
//   constant folding of all the above. add/sub/mul/and/or/xor are assoc+comm
//   at wrapping semantics regardless of signedness; we DROP nsw/nuw on any
//   materialized node (dropping a poison flag only ever admits MORE defined
//   behavior — always sound, same policy as cm_reassociate.c).
// DELIBERATELY EXCLUDED (unsound / guarded out): div/rem (not associative,
// trap/UB at 0 and INT_MIN/-1), shifts by >= width (UB), any FP, any cast/icmp
// rewrite that changes width semantics. Shift strength-reduction is admitted
// ONLY when the shift amount k satisfies 0 < k < width (so it is in-range and
// the equivalence x*2^k == x<<k holds exactly under wrapping).
//
// EXTRACTION: greedy bottom-up minimum-cost: cost(leaf)=0, cost(const)=0,
// cost(node)=1+sum(child costs); pick the cheapest e-node per e-class, breaking
// ties deterministically (lowest opcode, then operand order). The extracted DAG
// is materialized as fresh instructions inserted before the root and the root's
// uses are redirected; leftover dead instructions are unlinked.
//
// This file is a SELF-CONTAINED module: it builds an e-graph from one block,
// saturates, extracts, and rewrites. It is registered as the "egraph" pass but
// (prototype) left OUT of the default pipeline unless explicitly enabled.
#include <string.h>

#include "cm_apint.h"
#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_opt_internal.h"
#include "cm_pass.h"
#include "cm_passes.h"

// ===========================================================================
// Bounds (deterministic bail on pathological inputs).
// ===========================================================================
#define EG_MAX_ENODES      4096u   // hard cap on e-nodes created per block
#define EG_MAX_CHILDREN     2u      // we only model unary/binary int e-nodes
#define EG_SAT_ROUNDS       12u     // saturation rounds before forced stop

// An e-node kind tag. We do not model all CMIR ops — only the pure-int subset.
typedef enum eg_kind : uint8_t {
    EG_LEAF,        // opaque IR value (arg / load / unmodelled inst): aux=value
    EG_CONST,       // integer constant: aux holds the apint (via value)
    EG_ADD, EG_SUB, EG_MUL,
    EG_AND, EG_OR,  EG_XOR,
    EG_SHL, EG_LSHR, EG_ASHR,
} eg_kind;

// An e-node: kind + up to 2 child e-class ids (canonicalized) + leaf payload.
typedef struct {
    eg_kind        kind;
    uint8_t        nchild;
    uint32_t       child[EG_MAX_CHILDREN];   // canonical e-class ids
    const cm_value *leaf;                     // EG_LEAF / EG_CONST payload
    const cm_value *orig;                     // op nodes: the original in-block
                                              // instruction result this node was
                                              // interned from (for emit reuse);
                                              // null for synthesized rewrite nodes
    uint32_t       eclass;                    // owning e-class id (post-find)
} eg_node;

// An e-class: its e-node members + analysis (constant) value.
typedef struct {
    uint32_t  parent;        // union-find parent (self == root)
    // members: indices into g->nodes
    uint32_t *members;
    uint32_t  nmembers, cap_members;
    // const e-class analysis: if is_const, the class is provably this constant.
    bool      is_const;
    cm_apint  cval;
} eg_class;

typedef struct {
    cm_arena      *arena;
    cm_module     *m;
    const cm_type *ty;       // the single integer type of this DAG
    uint16_t       bits;

    eg_node  *nodes;  uint32_t nnodes, cap_nodes;
    eg_class *classes; uint32_t nclasses, cap_classes;

    // hashcons: canonical e-node -> e-class id. Linear-probe open addressing.
    struct { uint64_t key; uint32_t enode; uint8_t used; } *hc;
    uint32_t hc_cap, hc_count;

    // deferred-rebuild worklist of dirty e-class ids.
    uint32_t *dirty; uint32_t ndirty, cap_dirty;

    bool overflow;   // hit a bound; bail this block
} egraph;

// ---------------------------------------------------------------------------
// union-find
// ---------------------------------------------------------------------------
static uint32_t eg_find(egraph *g, uint32_t c) {
    while (g->classes[c].parent != c) {
        g->classes[c].parent = g->classes[g->classes[c].parent].parent;  // path halving
        c = g->classes[c].parent;
    }
    return c;
}

static uint32_t eg_new_class(egraph *g) {
    if (g->nclasses == g->cap_classes) {
        uint32_t nc = g->cap_classes ? g->cap_classes * 2 : 64;
        eg_class *n = CM_ARENA_NEW_N(g->arena, eg_class, nc);
        if (g->nclasses) memcpy(n, g->classes, g->nclasses * sizeof(eg_class));
        g->classes = n; g->cap_classes = nc;
    }
    uint32_t id = g->nclasses++;
    g->classes[id] = (eg_class){ .parent = id };
    return id;
}

static void eg_class_add_member(egraph *g, uint32_t cls, uint32_t node) {
    eg_class *c = &g->classes[cls];
    if (c->nmembers == c->cap_members) {
        uint32_t nc = c->cap_members ? c->cap_members * 2 : 4;
        uint32_t *n = CM_ARENA_NEW_N(g->arena, uint32_t, nc);
        if (c->nmembers) memcpy(n, c->members, c->nmembers * sizeof(uint32_t));
        c->members = n; c->cap_members = nc;
    }
    c->members[c->nmembers++] = node;
}

static void eg_mark_dirty(egraph *g, uint32_t cls) {
    if (g->ndirty == g->cap_dirty) {
        uint32_t nc = g->cap_dirty ? g->cap_dirty * 2 : 64;
        uint32_t *n = CM_ARENA_NEW_N(g->arena, uint32_t, nc);
        if (g->ndirty) memcpy(n, g->dirty, g->ndirty * sizeof(uint32_t));
        g->dirty = n; g->cap_dirty = nc;
    }
    g->dirty[g->ndirty++] = cls;
}

// ---------------------------------------------------------------------------
// e-node canonicalization + hashing
// ---------------------------------------------------------------------------
static bool eg_op_is_commutative(eg_kind k) {
    return k == EG_ADD || k == EG_MUL || k == EG_AND || k == EG_OR || k == EG_XOR;
}

// Canonicalize a node's children through find(); sort commutative operands by
// canonical class id so a+b and b+a hashcons identically.
static void eg_canon_children(egraph *g, eg_node *n) {
    for (uint8_t i = 0; i < n->nchild; i++) n->child[i] = eg_find(g, n->child[i]);
    if (n->nchild == 2 && eg_op_is_commutative(n->kind) &&
        n->child[0] > n->child[1]) {
        uint32_t t = n->child[0]; n->child[0] = n->child[1]; n->child[1] = t;
    }
}

static uint64_t eg_hash_node(const eg_node *n) {
    uint64_t h = 1469598103934665603ull;
    #define MIX(x) do { h ^= (uint64_t)(x); h *= 1099511628211ull; } while (0)
    MIX(n->kind);
    MIX(n->nchild);
    for (uint8_t i = 0; i < n->nchild; i++) MIX(n->child[i] + 1u);
    if (n->kind == EG_LEAF) MIX((uintptr_t)n->leaf);
    if (n->kind == EG_CONST) MIX(cm_apint_to_u64(n->leaf->u.cint) ^ 0x9e3779b97f4a7c15ull);
    #undef MIX
    return h ? h : 1;
}

static bool eg_node_eq(const eg_node *a, const eg_node *b) {
    if (a->kind != b->kind || a->nchild != b->nchild) return false;
    for (uint8_t i = 0; i < a->nchild; i++)
        if (a->child[i] != b->child[i]) return false;
    if (a->kind == EG_LEAF) return a->leaf == b->leaf;
    if (a->kind == EG_CONST)
        return a->leaf->u.cint.width == b->leaf->u.cint.width &&
               cm_apint_eq(a->leaf->u.cint, b->leaf->u.cint);
    return true;
}

static void eg_hc_grow(egraph *g) {
    uint32_t nc = g->hc_cap ? g->hc_cap * 2 : 256;
    typeof(g->hc) nt = CM_ARENA_NEW_N(g->arena, typeof(*g->hc), nc);
    memset(nt, 0, nc * sizeof(*nt));
    for (uint32_t i = 0; i < g->hc_cap; i++) {
        if (!g->hc[i].used) continue;
        uint64_t k = g->hc[i].key; uint32_t slot = (uint32_t)(k & (nc - 1));
        while (nt[slot].used) slot = (slot + 1) & (nc - 1);
        nt[slot] = g->hc[i];
    }
    g->hc = nt; g->hc_cap = nc;
}

// Look up a canonical e-node in the hashcons. Returns true + *enode_out if found.
static bool eg_hc_lookup(egraph *g, const eg_node *n, uint64_t h, uint32_t *enode_out) {
    if (!g->hc_cap) return false;
    uint32_t slot = (uint32_t)(h & (g->hc_cap - 1));
    while (g->hc[slot].used) {
        if (g->hc[slot].key == h && eg_node_eq(&g->nodes[g->hc[slot].enode], n)) {
            *enode_out = g->hc[slot].enode; return true;
        }
        slot = (slot + 1) & (g->hc_cap - 1);
    }
    return false;
}

static void eg_hc_insert(egraph *g, uint32_t enode, uint64_t h) {
    if ((g->hc_count + 1) * 4 >= g->hc_cap * 3) eg_hc_grow(g);
    uint32_t slot = (uint32_t)(h & (g->hc_cap - 1));
    while (g->hc[slot].used) slot = (slot + 1) & (g->hc_cap - 1);
    g->hc[slot] = (typeof(*g->hc)){ .key = h, .enode = enode, .used = 1 };
    g->hc_count++;
}

// ---------------------------------------------------------------------------
// const e-class analysis: compute the constant a node folds to, if any.
// Returns true + *out if `n` (children already canonicalized) is constant.
// ---------------------------------------------------------------------------
static bool eg_node_const(egraph *g, const eg_node *n, cm_apint *out) {
    if (n->kind == EG_CONST) { *out = n->leaf->u.cint; return true; }
    if (n->kind == EG_LEAF)  return false;
    if (n->nchild != 2) return false;
    eg_class *a = &g->classes[n->child[0]], *b = &g->classes[n->child[1]];
    if (!a->is_const || !b->is_const) return false;
    cm_apint x = a->cval, y = b->cval; bool ovf = false;
    switch (n->kind) {
        case EG_ADD: *out = cm_apint_add(x, y, &ovf); return true;
        case EG_SUB: *out = cm_apint_sub(x, y, &ovf); return true;
        case EG_MUL: *out = cm_apint_mul(x, y, &ovf); return true;
        case EG_AND: *out = cm_apint_and(x, y);       return true;
        case EG_OR:  *out = cm_apint_or(x, y);        return true;
        case EG_XOR: *out = cm_apint_xor(x, y);       return true;
        case EG_SHL: {
            uint64_t k = cm_apint_to_u64(y);
            if (k >= g->bits) return false;            // UB / out of range: don't fold
            *out = cm_apint_shl(x, k, &ovf); return true;
        }
        case EG_LSHR: {
            uint64_t k = cm_apint_to_u64(y);
            if (k >= g->bits) return false;
            cm_apint xu = x; xu.is_signed = false;
            *out = cm_apint_shr(xu, k); return true;
        }
        case EG_ASHR: {
            uint64_t k = cm_apint_to_u64(y);
            if (k >= g->bits) return false;
            cm_apint xs = x; xs.is_signed = true;
            *out = cm_apint_shr(xs, k); return true;
        }
        default: return false;
    }
}

// Forward declaration: add a constant value as an e-class (used by analysis).
static uint32_t eg_add_const(egraph *g, cm_apint v);

// Update an e-class's const analysis from a member node. If newly constant,
// merge the class with the constant's class so extraction picks the constant.
static void eg_class_update_const(egraph *g, uint32_t cls, const eg_node *n);

// ---------------------------------------------------------------------------
// add an e-node (canonicalize + hashcons). Returns its e-class id.
// ---------------------------------------------------------------------------
static uint32_t eg_add_node(egraph *g, eg_node proto) {
    if (g->nnodes >= EG_MAX_ENODES) { g->overflow = true; return 0; }
    eg_canon_children(g, &proto);
    uint64_t h = eg_hash_node(&proto);
    uint32_t existing;
    if (eg_hc_lookup(g, &proto, h, &existing))
        return eg_find(g, g->nodes[existing].eclass);

    // Materialize a new e-node + a fresh e-class.
    if (g->nnodes == g->cap_nodes) {
        uint32_t nc = g->cap_nodes ? g->cap_nodes * 2 : 256;
        eg_node *nn = CM_ARENA_NEW_N(g->arena, eg_node, nc);
        if (g->nnodes) memcpy(nn, g->nodes, g->nnodes * sizeof(eg_node));
        g->nodes = nn; g->cap_nodes = nc;
    }
    uint32_t nid = g->nnodes++;
    uint32_t cls = eg_new_class(g);
    proto.eclass = cls;
    g->nodes[nid] = proto;
    eg_class_add_member(g, cls, nid);
    eg_hc_insert(g, nid, h);

    eg_class_update_const(g, cls, &g->nodes[nid]);
    return eg_find(g, cls);
}

static uint32_t eg_add_const(egraph *g, cm_apint v) {
    // Normalize to canonical (bits, unsigned) representation.
    bool ovf = false;
    cm_apint cv = cm_apint_cast(v, g->bits, false, &ovf);
    const cm_value *cval = cm_const_int(g->m, g->ty, cv);
    eg_node n = { .kind = EG_CONST, .nchild = 0, .leaf = cval };
    return eg_add_node(g, n);
}

static void eg_class_update_const(egraph *g, uint32_t cls, const eg_node *n) {
    cls = eg_find(g, cls);
    if (g->classes[cls].is_const) return;   // already known
    cm_apint cv;
    if (eg_node_const(g, n, &cv)) {
        bool ovf = false;
        cv = cm_apint_cast(cv, g->bits, false, &ovf);
        g->classes[cls].is_const = true;
        g->classes[cls].cval = cv;
    }
}

// ---------------------------------------------------------------------------
// merge two e-classes (records a dirty class for deferred rebuild).
// ---------------------------------------------------------------------------
static bool eg_merge(egraph *g, uint32_t a, uint32_t b) {
    a = eg_find(g, a); b = eg_find(g, b);
    if (a == b) return false;
    // Keep the lower id as the canonical root (determinism).
    if (a > b) { uint32_t t = a; a = b; b = t; }
    g->classes[b].parent = a;
    // absorb members
    for (uint32_t i = 0; i < g->classes[b].nmembers; i++)
        eg_class_add_member(g, a, g->classes[b].members[i]);
    g->classes[b].nmembers = 0;
    // merge const analysis (if either is const, both are now — and they must
    // agree; a disagreement would mean an unsound rule, which we don't have).
    if (g->classes[b].is_const && !g->classes[a].is_const) {
        g->classes[a].is_const = true;
        g->classes[a].cval = g->classes[b].cval;
    }
    eg_mark_dirty(g, a);
    return true;
}

// ---------------------------------------------------------------------------
// DEFERRED REBUILD: re-canonicalize members of dirty classes, repair the
// hashcons, and re-apply congruence (structurally equal nodes => merge their
// classes) to a fixpoint. This is the POPL'21 batch-congruence step.
// ---------------------------------------------------------------------------
static void eg_rebuild(egraph *g) {
    while (g->ndirty) {
        uint32_t todo = g->ndirty; g->ndirty = 0;
        // Snapshot the dirty list; process each.
        uint32_t *dirty = CM_ARENA_NEW_N(g->arena, uint32_t, todo);
        memcpy(dirty, g->dirty, todo * sizeof(uint32_t));
        for (uint32_t di = 0; di < todo; di++) {
            uint32_t cls = eg_find(g, dirty[di]);
            // Re-canonicalize every member; congruence-merge by hashcons.
            for (uint32_t mi = 0; mi < g->classes[cls].nmembers; mi++) {
                uint32_t nid = g->classes[cls].members[mi];
                eg_node *n = &g->nodes[nid];
                eg_canon_children(g, n);
                uint64_t h = eg_hash_node(n);
                uint32_t other;
                if (eg_hc_lookup(g, n, h, &other) && other != nid) {
                    // congruent to an existing node: merge their classes.
                    eg_merge(g, n->eclass, g->nodes[other].eclass);
                } else {
                    eg_hc_insert(g, nid, h);
                }
                n->eclass = eg_find(g, n->eclass);
                eg_class_update_const(g, n->eclass, n);
            }
        }
    }
}

// ===========================================================================
// SOUND REWRITE RULES. Each adds an equivalent e-node and merges it into the
// matched class. All are true equivalences at two's-complement WRAPPING ints.
// ===========================================================================

// Is e-class `c` the constant `k`?
static bool eg_class_is_const_u64(egraph *g, uint32_t c, uint64_t k) {
    c = eg_find(g, c);
    if (!g->classes[c].is_const) return false;
    cm_apint kk = cm_apint_from_u64(k, g->bits, false);
    return cm_apint_eq(g->classes[c].cval, kk);
}
static bool eg_class_all_ones(egraph *g, uint32_t c) {
    c = eg_find(g, c);
    if (!g->classes[c].is_const) return false;
    cm_apint ones = cm_apint_not(cm_apint_zero(g->bits, false));
    return cm_apint_eq(g->classes[c].cval, ones);
}

// log2 of a constant class if it is a power of two with exponent in (0,bits).
static bool eg_class_pow2_log(egraph *g, uint32_t c, uint64_t *log_out) {
    c = eg_find(g, c);
    if (!g->classes[c].is_const) return false;
    if (!cm_apint_fits_u64(g->classes[c].cval)) return false;
    uint64_t v = cm_apint_to_u64(g->classes[c].cval);
    if (v == 0 || (v & (v - 1)) != 0) return false;
    uint64_t l = 0; while ((v >> l) != 1) l++;
    if (l == 0 || l >= g->bits) return false;   // x*1 handled elsewhere; in-range
    *log_out = l;
    return true;
}

// ---------------------------------------------------------------------------
// BOUNDED CANONICAL AC-NORMALIZATION.
//
// For an associative+commutative op k (+,*,&,|,^ — all assoc+comm at wrapping
// two's-complement integer semantics, regardless of signedness, SOUND), take a
// node of kind k, FLATTEN the maximal same-op chain reachable through its
// operand classes into a multiset of operand classes, FOLD all constant
// operands into ONE constant (via k's combiner), DROP that constant if it is
// k's identity element, SORT the non-const operands by canonical class id, and
// build ONE canonical LEFT-LEANING spine. That canonical node is merged into
// the source class. Because any two parenthesizations of the same chain flatten
// to the same multiset -> same sorted spine -> the same e-node, (a+b)+c and
// a+(b+c) become congruent in the e-graph WITHOUT enumerating parenthesizations.
//
// Growth is bounded: a chain of m operands yields one spine of (m-1) op nodes;
// EG_MAX_ENODES / EG_SAT_ROUNDS are the safety valve. No 2^n blowup.
//
// Per-op identity element: +,|,^ -> 0 ; * -> 1 ; & -> all-ones (width mask).
// We DROP nsw/nuw on any materialized spine node (fresh insts carry flags=0 at
// emit) — dropping a poison flag only admits MORE defined behavior, sound.
// ---------------------------------------------------------------------------
static bool eg_op_is_ac(eg_kind k) {
    // associativity holds (in addition to commutativity) for these, at wrapping.
    return k == EG_ADD || k == EG_MUL || k == EG_AND || k == EG_OR || k == EG_XOR;
}

// k's identity element as an apint at the graph width.
static cm_apint eg_ac_identity(egraph *g, eg_kind k) {
    switch (k) {
        case EG_MUL: return cm_apint_from_u64(1, g->bits, false);
        case EG_AND: return cm_apint_not(cm_apint_zero(g->bits, false));  // all-ones
        default:     return cm_apint_zero(g->bits, false);                // +,|,^
    }
}

// Combine two constants under k (fold all constant operands into one).
static cm_apint eg_ac_combine(eg_kind k, cm_apint x, cm_apint y) {
    bool ovf = false;
    switch (k) {
        case EG_ADD: return cm_apint_add(x, y, &ovf);
        case EG_MUL: return cm_apint_mul(x, y, &ovf);
        case EG_AND: return cm_apint_and(x, y);
        case EG_OR:  return cm_apint_or(x, y);
        case EG_XOR: return cm_apint_xor(x, y);
        default:     return x;   // unreachable
    }
}

// Does e-class `c` contain an e-node of kind `k`? If so return its (lowest) node
// id in *nid_out, for deterministic flattening descent. We descend a class into
// a same-op node only if one exists; this is a structural canonicalization (it
// picks one same-op representative per class — sound because every member of a
// class is, by construction, equal under k).
static bool eg_class_has_kind(egraph *g, uint32_t c, eg_kind k, uint32_t *nid_out) {
    c = eg_find(g, c);
    uint32_t best = UINT32_MAX;
    for (uint32_t mi = 0; mi < g->classes[c].nmembers; mi++) {
        uint32_t nid = g->classes[c].members[mi];
        if (g->nodes[nid].kind == k && g->nodes[nid].nchild == 2 && nid < best)
            best = nid;
    }
    if (best == UINT32_MAX) return false;
    *nid_out = best; return true;
}

// Sorted-insert of a class id into a growable multiset (ascending by class id;
// duplicates kept so a+a flattens to {a,a}).
static void eg_ms_insert(egraph *g, uint32_t **arr, uint32_t *n, uint32_t *cap,
                         uint32_t cls) {
    if (*n == *cap) {
        uint32_t nc = *cap ? *cap * 2 : 8;
        uint32_t *na = CM_ARENA_NEW_N(g->arena, uint32_t, nc);
        if (*n) memcpy(na, *arr, *n * sizeof(uint32_t));
        *arr = na; *cap = nc;
    }
    uint32_t i = *n;                                  // insertion sort, ascending
    while (i > 0 && (*arr)[i - 1] > cls) { (*arr)[i] = (*arr)[i - 1]; i--; }
    (*arr)[i] = cls;
    (*n)++;
}

// A path-set of e-class ids currently on the flatten descent stack, used to
// break cycles (an e-graph CAN be cyclic after merges; flattening through a
// same-op class that is already an ancestor on the path would loop forever).
typedef struct { uint32_t *ids; uint32_t n, cap; } eg_path;
static bool eg_path_has(const eg_path *p, uint32_t c) {
    for (uint32_t i = 0; i < p->n; i++) if (p->ids[i] == c) return true;
    return false;
}
static void eg_path_push(egraph *g, eg_path *p, uint32_t c) {
    if (p->n == p->cap) {
        uint32_t nc = p->cap ? p->cap * 2 : 16;
        uint32_t *na = CM_ARENA_NEW_N(g->arena, uint32_t, nc);
        if (p->n) memcpy(na, p->ids, p->n * sizeof(uint32_t));
        p->ids = na; p->cap = nc;
    }
    p->ids[p->n++] = c;
}

// Flatten the maximal kind-k chain starting at operand class `c` into multiset
// `ms`, folding constant operands into `*acc` (under k). `path` holds the
// classes on the current descent stack so a CYCLE in the e-graph terminates
// (the cyclic class is treated as a multiset leaf rather than re-descended).
// This makes flatten strictly bounded by the number of distinct classes — no
// unbounded recursion, no node-cap blowup.
static void eg_ac_flatten(egraph *g, eg_kind k, uint32_t c,
                          uint32_t **ms, uint32_t *nms, uint32_t *cap_ms,
                          cm_apint *acc, bool *have_const, eg_path *path) {
    c = eg_find(g, c);
    if (g->classes[c].is_const) {                     // const operand: fold
        if (!*have_const) { *acc = g->classes[c].cval; *have_const = true; }
        else              { *acc = eg_ac_combine(k, *acc, g->classes[c].cval); }
        return;
    }
    uint32_t sub;                                     // same-op operand: descend
    if (!eg_path_has(path, c) && eg_class_has_kind(g, c, k, &sub)) {
        eg_path_push(g, path, c);
        eg_ac_flatten(g, k, g->nodes[sub].child[0], ms, nms, cap_ms, acc, have_const, path);
        eg_ac_flatten(g, k, g->nodes[sub].child[1], ms, nms, cap_ms, acc, have_const, path);
        path->n--;                                    // pop (stack discipline)
        return;
    }
    eg_ms_insert(g, ms, nms, cap_ms, c);              // multiset leaf
}

// AC-normalize one node of kind k: flatten -> fold consts -> drop identity ->
// build canonical left-leaning spine -> merge into the node's class. Returns
// true if it merged something new.
static bool eg_ac_normalize(egraph *g, uint32_t nid) {
    eg_node *n = &g->nodes[nid];
    eg_kind k = n->kind;
    if (!eg_op_is_ac(k) || n->nchild != 2) return false;
    uint32_t self = eg_find(g, n->eclass);

    uint32_t *ms = nullptr, nms = 0, cap_ms = 0;
    cm_apint acc; bool have_const = false;
    // Seed the path with `self` so the chain cannot fold back into the very
    // class we are normalizing (the immediate self-cycle), and share one path
    // across both top-level operands (they are the two children of `self`).
    eg_path path = {0};
    eg_path_push(g, &path, self);
    eg_ac_flatten(g, k, n->child[0], &ms, &nms, &cap_ms, &acc, &have_const, &path);
    eg_ac_flatten(g, k, n->child[1], &ms, &nms, &cap_ms, &acc, &have_const, &path);
    if (g->overflow) return false;

    // Fold the constant; drop it when it equals k's identity element.
    bool keep_const = false;
    cm_apint identity = eg_ac_identity(g, k);
    if (have_const) {
        bool ovf = false;
        acc = cm_apint_cast(acc, g->bits, false, &ovf);
        keep_const = !cm_apint_eq(acc, identity);
    }

    uint32_t nops = nms + (keep_const ? 1u : 0u);
    if (nops == 0) {                                  // whole chain == identity
        uint32_t z = eg_add_const(g, identity);
        return eg_merge(g, self, z);
    }
    if (nops == 1) {                                  // chain == one operand
        uint32_t only = (nms == 1) ? ms[0] : eg_add_const(g, acc);
        return eg_merge(g, self, eg_find(g, only));
    }

    // Build the canonical LEFT-LEANING spine over sorted operands (non-const
    // ascending, folded constant LAST). eg_canon_children re-sorts each binary
    // node's operands anyway, so placement doesn't affect congruence; fixing it
    // keeps extraction deterministic.
    uint32_t cur; uint32_t start;
    if (nms >= 1) { cur = ms[0]; start = 1; }
    else          { cur = eg_add_const(g, acc); start = 0; }   // nops>=2 guards
    for (uint32_t i = start; i < nms; i++) {
        eg_node sp = { .kind = k, .nchild = 2, .child = { eg_find(g, cur), eg_find(g, ms[i]) } };
        cur = eg_add_node(g, sp);
        if (g->overflow) return false;
    }
    if (keep_const) {
        uint32_t cc = eg_add_const(g, acc);
        eg_node sp = { .kind = k, .nchild = 2, .child = { eg_find(g, cur), eg_find(g, cc) } };
        cur = eg_add_node(g, sp);
        if (g->overflow) return false;
    }
    return eg_merge(g, self, eg_find(g, cur));
}

// Apply all rules to one node `nid`. Returns true if anything merged.
static bool eg_apply_rules_node(egraph *g, uint32_t nid) {
    eg_node *n = &g->nodes[nid];
    uint32_t self = eg_find(g, n->eclass);
    bool changed = false;
    if (n->nchild != 2) {
        // constant folding for nullary handled at add-time; nothing here.
        return false;
    }
    uint32_t a = n->child[0], b = n->child[1];

    // Constant folding: if both children const, merge with the folded constant.
    cm_apint cv;
    if (eg_node_const(g, n, &cv)) {
        uint32_t cc = eg_add_const(g, cv);
        if (eg_merge(g, self, cc)) changed = true;
        self = eg_find(g, n->eclass);
    }

    // Bounded AC-normalization (associativity + constant grouping) for the
    // assoc+comm ops. This is the win over the linear reassociate pass: it
    // flattens the WHOLE same-op chain, folds ALL constants together, and emits
    // one canonical spine — so cross-term constants regroup and duplicate terms
    // line up regardless of the source parenthesization.
    if (eg_op_is_ac(n->kind)) {
        if (eg_ac_normalize(g, nid)) changed = true;
        n = &g->nodes[nid];               // (array may have grown)
        self = eg_find(g, n->eclass);
    }

    switch (n->kind) {
        case EG_ADD:
            // x+0 = x ; 0+x = x
            if (eg_class_is_const_u64(g, b, 0) && eg_merge(g, self, a)) changed = true;
            if (eg_class_is_const_u64(g, a, 0) && eg_merge(g, self, b)) changed = true;
            // x+x = x<<1  (1 < bits required; bits>=1, and shl by 1 in range iff bits>1)
            if (a == b && g->bits > 1) {
                uint32_t one = eg_add_const(g, cm_apint_from_u64(1, g->bits, false));
                eg_node sh = { .kind = EG_SHL, .nchild = 2, .child = { a, one } };
                uint32_t shc = eg_add_node(g, sh);
                if (eg_merge(g, self, shc)) changed = true;
            }
            break;
        case EG_SUB:
            // x-0 = x
            if (eg_class_is_const_u64(g, b, 0) && eg_merge(g, self, a)) changed = true;
            // x-x = 0
            if (a == b) {
                uint32_t z = eg_add_const(g, cm_apint_zero(g->bits, false));
                if (eg_merge(g, self, z)) changed = true;
            }
            break;
        case EG_MUL:
            // x*1 = x ; 1*x = x
            if (eg_class_is_const_u64(g, b, 1) && eg_merge(g, self, a)) changed = true;
            if (eg_class_is_const_u64(g, a, 1) && eg_merge(g, self, b)) changed = true;
            // x*0 = 0 ; 0*x = 0
            if (eg_class_is_const_u64(g, b, 0) || eg_class_is_const_u64(g, a, 0)) {
                uint32_t z = eg_add_const(g, cm_apint_zero(g->bits, false));
                if (eg_merge(g, self, z)) changed = true;
            }
            // x * 2^k = x << k  (0 < k < bits)
            {
                uint64_t l;
                if (eg_class_pow2_log(g, b, &l)) {
                    uint32_t kk = eg_add_const(g, cm_apint_from_u64(l, g->bits, false));
                    eg_node sh = { .kind = EG_SHL, .nchild = 2, .child = { a, kk } };
                    uint32_t shc = eg_add_node(g, sh);
                    if (eg_merge(g, self, shc)) changed = true;
                }
                if (eg_class_pow2_log(g, a, &l)) {
                    uint32_t kk = eg_add_const(g, cm_apint_from_u64(l, g->bits, false));
                    eg_node sh = { .kind = EG_SHL, .nchild = 2, .child = { b, kk } };
                    uint32_t shc = eg_add_node(g, sh);
                    if (eg_merge(g, self, shc)) changed = true;
                }
            }
            break;
        case EG_AND:
            // x&x = x
            if (a == b && eg_merge(g, self, a)) changed = true;
            // x&0 = 0
            if (eg_class_is_const_u64(g, b, 0) || eg_class_is_const_u64(g, a, 0)) {
                uint32_t z = eg_add_const(g, cm_apint_zero(g->bits, false));
                if (eg_merge(g, self, z)) changed = true;
            }
            // x & ~0 = x  (all-ones)
            if (eg_class_all_ones(g, b) && eg_merge(g, self, a)) changed = true;
            if (eg_class_all_ones(g, a) && eg_merge(g, self, b)) changed = true;
            break;
        case EG_OR:
            // x|x = x
            if (a == b && eg_merge(g, self, a)) changed = true;
            // x|0 = x
            if (eg_class_is_const_u64(g, b, 0) && eg_merge(g, self, a)) changed = true;
            if (eg_class_is_const_u64(g, a, 0) && eg_merge(g, self, b)) changed = true;
            // x | ~0 = ~0  (all-ones)
            if (eg_class_all_ones(g, b) && eg_merge(g, self, b)) changed = true;
            if (eg_class_all_ones(g, a) && eg_merge(g, self, a)) changed = true;
            break;
        case EG_XOR:
            // x^x = 0
            if (a == b) {
                uint32_t z = eg_add_const(g, cm_apint_zero(g->bits, false));
                if (eg_merge(g, self, z)) changed = true;
            }
            // x^0 = x
            if (eg_class_is_const_u64(g, b, 0) && eg_merge(g, self, a)) changed = true;
            if (eg_class_is_const_u64(g, a, 0) && eg_merge(g, self, b)) changed = true;
            break;
        default:
            break;   // shifts: only constant folding (done above); no algebra
    }
    return changed;
}

// One saturation round over all current nodes. Commutativity is handled
// structurally (operand-sorting in canon, so a+b and b+a are one e-node).
// Associativity is handled by BOUNDED CANONICAL AC-NORMALIZATION
// (eg_ac_normalize): each assoc+comm-op node flattens its whole same-op chain to
// a sorted multiset + folded constant and emits ONE canonical spine, so all
// parenthesizations become congruent without the classic 2^n assoc blowup.
static bool eg_saturate_round(egraph *g) {
    bool changed = false;
    uint32_t n = g->nnodes;   // snapshot: new nodes this round get the next round
    for (uint32_t i = 0; i < n && !g->overflow; i++)
        if (eg_apply_rules_node(g, i)) changed = true;
    eg_rebuild(g);
    return changed;
}

// ===========================================================================
// IR -> e-graph bridge. Map a pure-int instruction to an e-node kind.
// ===========================================================================
static bool eg_map_op(cm_opcode op, eg_kind *out) {
    switch (op) {
        case CM_OP_ADD:  *out = EG_ADD;  return true;
        case CM_OP_SUB:  *out = EG_SUB;  return true;
        case CM_OP_MUL:  *out = EG_MUL;  return true;
        case CM_OP_AND:  *out = EG_AND;  return true;
        case CM_OP_OR:   *out = EG_OR;   return true;
        case CM_OP_XOR:  *out = EG_XOR;  return true;
        case CM_OP_SHL:  *out = EG_SHL;  return true;
        case CM_OP_LSHR: *out = EG_LSHR; return true;
        case CM_OP_ASHR: *out = EG_ASHR; return true;
        default: return false;
    }
}

// A small value->eclass memo (so a shared sub-expression maps to one class).
typedef struct { const cm_value **v; uint32_t *c; uint32_t n, cap; cm_arena *a; } eg_memo;
static bool eg_memo_get(eg_memo *m, const cm_value *v, uint32_t *out) {
    for (uint32_t i = 0; i < m->n; i++) if (m->v[i] == v) { *out = m->c[i]; return true; }
    return false;
}
static void eg_memo_put(eg_memo *m, const cm_value *v, uint32_t c) {
    if (m->n == m->cap) {
        uint32_t nc = m->cap ? m->cap * 2 : 32;
        const cm_value **nv = CM_ARENA_NEW_N(m->a, const cm_value *, nc);
        uint32_t *ncc = CM_ARENA_NEW_N(m->a, uint32_t, nc);
        if (m->n) { memcpy(nv, m->v, m->n * sizeof(*nv)); memcpy(ncc, m->c, m->n * sizeof(*ncc)); }
        m->v = nv; m->c = ncc; m->cap = nc;
    }
    m->v[m->n] = v; m->c[m->n] = c; m->n++;
}

// Intern an SSA value into the e-graph as an e-class. Only descends through
// pure-int instructions OF THE SAME TYPE that live in `blk`; everything else
// (args, loads, other-block defs, other types) becomes an opaque LEAF.
static uint32_t eg_intern_value(egraph *g, eg_memo *memo, cm_block *blk,
                                const cm_value *v) {
    uint32_t cached;
    if (eg_memo_get(memo, v, &cached)) return eg_find(g, cached);

    // constant integer of our type -> EG_CONST
    if (v->kind == CM_VAL_CONST_INT && v->type == g->ty) {
        uint32_t c = eg_add_const(g, v->u.cint);
        eg_memo_put(memo, v, c);
        return c;
    }

    // pure-int instruction in this block, our type -> structural e-node
    eg_kind k;
    if (v->kind == CM_VAL_INST && v->type == g->ty && v->u.inst->parent == blk &&
        v->u.inst->num_operands == 2 && eg_map_op(v->u.inst->op, &k)) {
        cm_inst *in = v->u.inst;
        // both operands must be our integer type for the algebra to be sound.
        if (in->operands[0]->type == g->ty && in->operands[1]->type == g->ty) {
            uint32_t a = eg_intern_value(g, memo, blk, in->operands[0]);
            uint32_t b = eg_intern_value(g, memo, blk, in->operands[1]);
            eg_node n = { .kind = k, .nchild = 2, .child = { a, b }, .orig = v };
            uint32_t c = eg_add_node(g, n);
            eg_memo_put(memo, v, c);
            return c;
        }
    }

    // opaque leaf
    eg_node n = { .kind = EG_LEAF, .nchild = 0, .leaf = v };
    uint32_t c = eg_add_node(g, n);
    eg_memo_put(memo, v, c);
    return c;
}

// ===========================================================================
// EXTRACTION: greedy bottom-up minimum cost. cost[class] = min over members.
// best[class] = chosen e-node index. Iterate to a fixpoint (acyclic so it
// converges; the bound guards against any residual cycle from a bad merge).
// ===========================================================================
static uint32_t eg_node_cost1(eg_kind k) {
    // leaves/consts are free to reference; ops cost 1 each.
    if (k == EG_LEAF || k == EG_CONST) return 0;
    return 1;
}

static void eg_extract(egraph *g, uint32_t *cost, uint32_t *best) {
    for (uint32_t c = 0; c < g->nclasses; c++) { cost[c] = UINT32_MAX; best[c] = UINT32_MAX; }
    bool changed = true; uint32_t rounds = 0;
    while (changed && rounds++ < g->nnodes + 4) {
        changed = false;
        for (uint32_t nid = 0; nid < g->nnodes; nid++) {
            eg_node *n = &g->nodes[nid];
            uint32_t cls = eg_find(g, n->eclass);
            // compute this node's cost
            uint64_t c = eg_node_cost1(n->kind);
            bool ok = true;
            for (uint8_t i = 0; i < n->nchild; i++) {
                uint32_t cc = eg_find(g, n->child[i]);
                if (cost[cc] == UINT32_MAX) { ok = false; break; }
                c += cost[cc];
            }
            if (!ok) continue;
            uint32_t cu = c > UINT32_MAX ? UINT32_MAX : (uint32_t)c;
            // tie-break: lower cost, then lower kind, then lower node id (stable)
            if (cu < cost[cls] ||
                (cu == cost[cls] && best[cls] != UINT32_MAX &&
                 n->kind < g->nodes[best[cls]].kind)) {
                cost[cls] = cu; best[cls] = nid; changed = true;
            }
        }
    }
}

// ===========================================================================
// Materialize the extracted DAG for e-class `cls` as IR, inserting fresh
// instructions before `before`. Memoized per class so shared sub-DAGs are
// emitted once. Returns the cm_value* representing the class.
// ===========================================================================
typedef struct { uint32_t *cls; const cm_value **val; uint32_t n, cap; cm_arena *a; } eg_emit_memo;

static cm_inst *eg_make_inst(egraph *g, cm_func *f, cm_opcode op,
                             const cm_value *x, const cm_value *y, cm_inst *before) {
    cm_arena *a = g->arena;
    cm_inst *i = CM_ARENA_NEW(a, cm_inst);
    const cm_value **ops = CM_ARENA_NEW_N(a, const cm_value *, 2);
    ops[0] = x; ops[1] = y;
    *i = (cm_inst){ .op = op, .flags = 0, .parent = before->parent,
                    .operands = ops, .num_operands = 2, .loc = before->loc };
    cm_value *r = CM_ARENA_NEW(a, cm_value);
    *r = (cm_value){ .kind = CM_VAL_INST, .type = g->ty, .loc = before->loc };
    r->u.inst = i; r->id = f->next_value_id++;
    i->result = r;
    cm_opt_insert_before(i, before);
    return i;
}

static const cm_value *eg_emit(egraph *g, cm_func *f, eg_emit_memo *em,
                               const uint32_t *best, uint32_t cls, cm_inst *before) {
    cls = eg_find(g, cls);
    for (uint32_t i = 0; i < em->n; i++) if (em->cls[i] == cls) return em->val[i];

    uint32_t nid = best[cls];
    const cm_value *result;
    eg_node *n = &g->nodes[nid];
    if (n->kind == EG_LEAF || n->kind == EG_CONST) {
        result = n->leaf;
    } else {
        const cm_value *x = eg_emit(g, f, em, best, n->child[0], before);
        const cm_value *y = eg_emit(g, f, em, best, n->child[1], before);
        cm_opcode op;
        switch (n->kind) {
            case EG_ADD: op = CM_OP_ADD; break; case EG_SUB: op = CM_OP_SUB; break;
            case EG_MUL: op = CM_OP_MUL; break; case EG_AND: op = CM_OP_AND; break;
            case EG_OR:  op = CM_OP_OR;  break; case EG_XOR: op = CM_OP_XOR; break;
            case EG_SHL: op = CM_OP_SHL; break; case EG_LSHR: op = CM_OP_LSHR; break;
            case EG_ASHR: op = CM_OP_ASHR; break;
            default: op = CM_OP_ADD; break;   // unreachable
        }
        // REUSE the original in-block instruction this e-node came from, if it is
        // still live and its current operands already equal the extracted (x,y).
        // This avoids re-materializing an instruction the e-graph did not change
        // (so unchanged subexpressions keep their existing SSA value, and only
        // genuinely-new forms allocate fresh instructions). Sound: we reuse only
        // when op + operands match exactly (commutatively for commutative ops).
        const cm_value *reuse = nullptr;
        if (n->orig && n->orig->kind == CM_VAL_INST && n->orig->u.inst->parent &&
            n->orig->u.inst->op == op && n->orig->u.inst->num_operands == 2) {
            const cm_value *o0 = n->orig->u.inst->operands[0];
            const cm_value *o1 = n->orig->u.inst->operands[1];
            if ((o0 == x && o1 == y) ||
                (eg_op_is_commutative(n->kind) && o0 == y && o1 == x))
                reuse = n->orig;
        }
        result = reuse ? reuse : eg_make_inst(g, f, op, x, y, before)->result;
    }
    // memo
    if (em->n == em->cap) {
        uint32_t nc = em->cap ? em->cap * 2 : 32;
        uint32_t *ncls = CM_ARENA_NEW_N(em->a, uint32_t, nc);
        const cm_value **nval = CM_ARENA_NEW_N(em->a, const cm_value *, nc);
        if (em->n) { memcpy(ncls, em->cls, em->n * sizeof(uint32_t));
                     memcpy(nval, em->val, em->n * sizeof(*nval)); }
        em->cls = ncls; em->val = nval; em->cap = nc;
    }
    em->cls[em->n] = cls; em->val[em->n] = result; em->n++;
    return result;
}

// Count the DISTINCT in-block pure-int instructions reachable from `v` (the
// original op count of the sub-DAG the e-graph modelled for this root). Shared
// subexpressions are counted once (we mark visited via a small id set keyed by
// cm_value*), matching the extractor's DAG cost metric (op=1, leaf/const=0).
typedef struct { const cm_value **v; uint32_t n, cap; cm_arena *a; } eg_seen;
static bool eg_seen_add(eg_seen *s, const cm_value *v) {
    for (uint32_t i = 0; i < s->n; i++) if (s->v[i] == v) return false;
    if (s->n == s->cap) {
        uint32_t nc = s->cap ? s->cap * 2 : 32;
        const cm_value **nv = CM_ARENA_NEW_N(s->a, const cm_value *, nc);
        if (s->n) memcpy(nv, s->v, s->n * sizeof(*nv));
        s->v = nv; s->cap = nc;
    }
    s->v[s->n++] = v; return true;
}
static uint32_t eg_count_ops(egraph *g, cm_block *blk, eg_seen *seen,
                             const cm_value *v) {
    eg_kind k;
    if (v->kind != CM_VAL_INST || v->type != g->ty || v->u.inst->parent != blk ||
        v->u.inst->num_operands != 2 || !eg_map_op(v->u.inst->op, &k))
        return 0;   // leaf / const / unmodelled
    if (v->u.inst->operands[0]->type != g->ty ||
        v->u.inst->operands[1]->type != g->ty)
        return 0;
    if (!eg_seen_add(seen, v)) return 0;   // already counted (shared)
    uint32_t c = 1;
    c += eg_count_ops(g, blk, seen, v->u.inst->operands[0]);
    c += eg_count_ops(g, blk, seen, v->u.inst->operands[1]);
    return c;
}
static uint32_t eg_orig_cost(egraph *g, eg_memo *memo, cm_block *blk,
                             const cm_value *v) {
    (void)memo;
    eg_seen seen = { .a = g->arena };
    return eg_count_ops(g, blk, &seen, v);
}

// ===========================================================================
// Per-block driver. For each pure-int instruction that is a "root" (its result
// is used outside the modelled sub-DAG or it terminates one), build an e-graph,
// saturate, extract, and rewrite if the extracted form is cheaper.
//
// PROTOTYPE SCOPE: we process each block independently. We pick as roots the
// pure-int 2-operand instructions in the block (each result value); build ONE
// shared e-graph for the whole block so common subexpressions share classes,
// then re-materialize every root from its extracted class and redirect uses.
// ===========================================================================
static bool eg_run_block(cm_pass_ctx *ctx, cm_func *f, cm_block *blk) {
    cm_arena *a = ctx->arena;

    // Collect candidate root instructions: pure-int 2-operand insts. Group by
    // type (the e-graph is single-type). For the prototype we handle the most
    // common case: one e-graph per integer type present, processed in order.
    bool any_changed = false;

    // Find the set of integer types used by candidate insts (small; linear).
    const cm_type *types[16]; uint32_t ntypes = 0;
    for (cm_inst *i = blk->first; i; i = i->next) {
        eg_kind k;
        if (!i->result || i->num_operands != 2) continue;
        if (i->result->type->kind != CM_TY_INT) continue;
        if (!eg_map_op(i->op, &k)) continue;
        const cm_type *t = i->result->type;
        bool seen = false;
        for (uint32_t j = 0; j < ntypes; j++) if (types[j] == t) seen = true;
        if (!seen && ntypes < 16) types[ntypes++] = t;
    }

    for (uint32_t ti = 0; ti < ntypes; ti++) {
        const cm_type *ty = types[ti];
        egraph g = { .arena = a, .m = f->module, .ty = ty, .bits = (uint16_t)ty->u.i.bits };
        eg_memo memo = { .a = a };

        // Intern every candidate root of this type (and, recursively, its
        // in-block pure-int operands). Record (root inst, its e-class).
        struct { cm_inst *inst; uint32_t cls; } *roots =
            CM_ARENA_NEW_N(a, typeof(*roots), 0 + 1);
        uint32_t nroots = 0, cap_roots = 1;
        for (cm_inst *i = blk->first; i && !g.overflow; i = i->next) {
            eg_kind k;
            if (!i->result || i->num_operands != 2) continue;
            if (i->result->type != ty) continue;
            if (!eg_map_op(i->op, &k)) continue;
            uint32_t cls = eg_intern_value(&g, &memo, blk, i->result);
            if (nroots == cap_roots) {
                uint32_t nc = cap_roots * 2;
                typeof(roots) nr = CM_ARENA_NEW_N(a, typeof(*roots), nc);
                memcpy(nr, roots, nroots * sizeof(*roots));
                roots = nr; cap_roots = nc;
            }
            roots[nroots].inst = i; roots[nroots].cls = cls; nroots++;
        }
        if (g.overflow || nroots == 0) continue;

        // Saturate.
        eg_rebuild(&g);
        for (uint32_t r = 0; r < EG_SAT_ROUNDS && !g.overflow; r++)
            if (!eg_saturate_round(&g)) break;
        if (g.overflow) continue;

        // Extract.
        uint32_t *cost = CM_ARENA_NEW_N(a, uint32_t, g.nclasses);
        uint32_t *best = CM_ARENA_NEW_N(a, uint32_t, g.nclasses);
        eg_extract(&g, cost, best);

        // For each root, compare extracted cost to the original sub-DAG cost; if
        // cheaper (or equal but simplified to a constant/leaf), materialize the
        // extracted form before the root and redirect the root's uses.
        // Process roots in BLOCK ORDER. Each rewrite emits its extracted DAG
        // IMMEDIATELY BEFORE ITS OWN ROOT instruction. The emit memo is SHARED
        // across roots: a sub-expression emitted for an earlier root is reused by
        // a later one. This is sound for def-before-use because the memo emits
        // each shared node lazily at its FIRST use — i.e. before the EARLIEST
        // root that needs it — and earlier-in-the-block strictly dominates every
        // later root, so the cached definition dominates all later references.
        // The chosen form references only leaves/constants (all defined earlier
        // in the block or function-wide) plus these earlier-emitted shared ops.
        eg_emit_memo em = { .a = a };
        for (uint32_t r = 0; r < nroots; r++) {
            cm_inst *root = roots[r].inst;
            if (!root->parent) continue;   // already removed
            uint32_t cls = eg_find(&g, roots[r].cls);
            if (best[cls] == UINT32_MAX) continue;
            // ORIGINAL op count of this root's in-block pure-int sub-DAG: the
            // count of DISTINCT modelled instructions reachable from the root
            // (shared subexpressions counted once — matching the extractor's DAG
            // cost which also shares). We rewrite only on a STRICT op-count win.
            uint32_t orig = eg_orig_cost(&g, &memo, blk, root->result);
            // The extracted form's op count is cost[cls] (op e-nodes cost 1,
            // leaves/consts 0 — same metric as `orig`).
            if (cost[cls] >= orig) continue;   // not a win; leave it
            const cm_value *nv = eg_emit(&g, f, &em, best, cls, root);
            if (nv != root->result) {
                cm_opt_replace_all_uses(f, root->result, nv);
                any_changed = true;
            }
        }
    }

    return any_changed;
}

// ===========================================================================
// Pass entry point.
// ===========================================================================
cm_pass_result cm_pass_egraph_run(cm_pass_ctx *ctx, cm_func *f) {
    if (f->nblocks == 0 || !f->is_definition) return cm_unchanged();
    bool changed = false;
    for (uint32_t bi = 0; bi < f->nblocks; bi++)
        if (eg_run_block(ctx, f, f->blocks[bi])) changed = true;
    if (!changed) return cm_unchanged();
    // Pure scalar value rewrite within blocks: CFG + dominator tree intact. The
    // now-dead original instructions are left for DCE to reap (we only RAUW).
    cm_analysis_set preserved = CM_AN_BIT(CM_AN_CFG) | CM_AN_BIT(CM_AN_DOMTREE);
    return (cm_pass_result){ .changed = true, .preserved = preserved };
}
