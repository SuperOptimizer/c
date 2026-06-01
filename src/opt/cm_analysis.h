// cm_analysis.h — the analysis framework + the v1 analyses (docs/06 §4.3,
// §4.6, §7).
//
// An *analysis* is a pure, read-only fact about a unit (function or module),
// keyed by a stable `cm_analysis_id` (one bit each, so preserve/invalidate
// sets are a uint64 bitset). Analyses are cached in the pass context and
// recomputed lazily on a miss (docs/06 §4.6). They MUST NOT mutate IR — the
// entry points take `const` pointers (docs/06 §4.3 "const-correctness is
// load-bearing").
//
// v1 analyses (docs/06 §7):
//   CM_AN_DOMTREE   — dominator tree (iterative Cooper-Harvey-Kennedy), FUNC.
//   CM_AN_LOOPINFO  — natural loops from the dom tree, outer-to-inner, FUNC.
//   CM_AN_ALIAS     — the v1 alias oracle (docs/13 §06-Q4): type-based gated
//                     by CM_UB_STRICT_ALIASING + distinct-alloca +
//                     no-capture/no-escape. Designed so a more precise impl
//                     can replace it without touching consumers.
//
// Determinism (docs/06 §4.8, §10-I4): every iteration order here is a stable
// IR order (block-id / RPO index / SSA value id), never pointer or hash order.
#ifndef CM_OPT_CM_ANALYSIS_H
#define CM_OPT_CM_ANALYSIS_H

#include <stdint.h>

#include "cm_ir.h"
#include "cm_status.h"

// Forward decls to break the cm_pass.h <-> cm_analysis.h cycle. The full
// definitions live in cm_pass.h (the analysis framework is layered on the PM).
typedef struct cm_pass_ctx cm_pass_ctx;

// ===========================================================================
// §4.4 — stable analysis identifiers. One bit each => preserve/invalidate
// sets are a uint64 bitset. Stable numbering: append only.
// ===========================================================================
typedef enum cm_analysis_id : uint8_t {
    CM_AN_DOMTREE = 0,    // dominator tree
    CM_AN_POSTDOM,        // post-dominator tree            [reserved, v1 stub]
    CM_AN_LOOPINFO,       // natural loops, nesting, preheaders
    CM_AN_CFG,            // CFG shape / RPO numbering / reachability
    CM_AN_ALIAS,          // alias / memory-disjointness facts
    CM_AN_SCEV,           // scalar evolution               [later]
    CM_AN_CALLGRAPH,      // module-level call graph         [later]
    CM_AN__COUNT,
} cm_analysis_id;

static_assert(CM_AN__COUNT <= 64, "analysis preserve-set is a uint64 bitset");

typedef uint64_t cm_analysis_set;   // bit i == (1u << CM_AN_<i>)

#define CM_AN_BIT(id) ((cm_analysis_set)1u << (unsigned)(id))
#define CM_AN_ALL     (~(cm_analysis_set)0)
#define CM_AN_NONE    ((cm_analysis_set)0)

[[nodiscard]] static inline bool cm_an_set_has(cm_analysis_set s,
                                               cm_analysis_id id) {
    return (s & CM_AN_BIT(id)) != 0;
}

// ===========================================================================
// §4.3 — the analysis-result envelope.
//
// Every concrete analysis embeds this as its first member so the PM can cache
// a single `cm_analysis_result *` per (unit, id) without knowing the concrete
// type. `kind` identifies the concrete payload; `for_func`/`for_module` is the
// unit identity the result was computed for (cache key + sanity check).
// ===========================================================================
typedef struct cm_analysis_result {
    cm_analysis_id   kind;
    const cm_func   *for_func;     // FUNC analyses; null for module analyses
    const cm_module *for_module;   // module analyses; null for func analyses
} cm_analysis_result;

// ===========================================================================
// CM_AN_DOMTREE — dominator tree (docs/06 §7).
//
// Indexed by block id (dense, 0..nblocks-1). The entry block is its own idom.
// Unreachable blocks have idom == CM_DOM_NONE and are not dominated by anyone.
// `rpo` is the reverse-postorder numbering used as the deterministic worklist
// seed order across the optimizer (docs/06 §4.8).
// ===========================================================================
#define CM_DOM_NONE UINT32_MAX

typedef struct cm_domtree {
    cm_analysis_result base;
    uint32_t  nblocks;        // == func->nblocks; arrays indexed by block id
    uint32_t *idom;           // idom[bid] = block id of immediate dominator
    uint32_t *rpo;            // rpo[bid]  = reverse-postorder index (or NONE)
    uint32_t *rpo_order;      // rpo_order[k] = block id at RPO position k
    uint32_t  nreachable;     // count of reachable blocks (length of rpo_order)
} cm_domtree;

// True iff block `a` dominates block `b` (reflexive). O(tree height).
[[nodiscard]] bool cm_dom_dominates(const cm_domtree *dt, uint32_t a,
                                    uint32_t b);

// ===========================================================================
// CM_AN_LOOPINFO — natural loops (docs/06 §7, §4.2).
//
// A natural loop is the set of blocks reachable backward from a back-edge
// tail to its header, plus the header. Loops are reported outer-to-inner in a
// deterministic (header-block-id) order; `parent` gives the nesting tree.
// ===========================================================================
typedef struct cm_loop {
    uint32_t  header;         // block id of the loop header
    uint32_t  parent;         // index into cm_loopinfo.loops, or CM_LOOP_NONE
    uint32_t  depth;          // 1 for outermost
    uint32_t *blocks;         // block ids in this loop, ascending
    uint32_t  nblocks;
    uint32_t  preheader;      // single dedicated preheader block id, or NONE
                              // (NONE in v1: preheader insertion is LICM's job)
} cm_loop;

#define CM_LOOP_NONE UINT32_MAX

typedef struct cm_loopinfo {
    cm_analysis_result base;
    cm_loop  *loops;          // outer-to-inner, header-id-sorted within a level
    uint32_t  nloops;
    uint32_t *loop_of;        // loop_of[bid] = innermost loop index, or NONE
    uint32_t  nblocks;
} cm_loopinfo;

// ===========================================================================
// CM_AN_ALIAS — the v1 alias oracle (docs/13 §06-Q4).
//
// Query interface only — opaque payload. Consumers ask "may these two memory
// accesses alias?"; the v1 oracle answers with: TBAA (gated on
// CM_UB_STRICT_ALIASING), distinct-alloca disjointness, and no-capture /
// no-escape reasoning. A more precise oracle can replace the implementation
// without changing this query surface (the design intent of §06-Q4).
// ===========================================================================
typedef enum cm_alias_kind : uint8_t {
    CM_ALIAS_NO = 0,     // provably disjoint — never alias
    CM_ALIAS_MUST,       // provably the same location
    CM_ALIAS_MAY,        // unknown / conservative
} cm_alias_kind;

typedef struct cm_aliasinfo {
    cm_analysis_result base;
    const cm_func *func;
    cm_ub_set      assume;   // effective assumption set captured at compute time
} cm_aliasinfo;

// May the memory touched by load/store/call `a` alias that of `b`?
// `a` and `b` are the pointer SSA values (operand[ptr] of a LOAD/STORE) or an
// alloca result. `ty_a`/`ty_b` are the *access* types for TBAA (nullable =>
// unknown type => no TBAA disambiguation for that side).
[[nodiscard]] cm_alias_kind cm_alias_query(const cm_aliasinfo *ai,
                                           const cm_value *a, const cm_type *ty_a,
                                           const cm_value *b, const cm_type *ty_b);

// ===========================================================================
// Compute entry points. The PM calls these on a cache miss; consumers should
// go through cm_pm_get_* (cm_pass.h) instead of calling these directly so the
// result is cached. Each allocates into the pass-context arena.
// ===========================================================================
[[nodiscard]] cm_analysis_result *cm_compute_domtree(cm_pass_ctx *ctx,
                                                     const cm_func *f);
[[nodiscard]] cm_analysis_result *cm_compute_loopinfo(cm_pass_ctx *ctx,
                                                      const cm_func *f);
[[nodiscard]] cm_analysis_result *cm_compute_alias(cm_pass_ctx *ctx,
                                                   const cm_func *f);

// Stable, ASCII name for an analysis id (for traces / --list-passes).
[[nodiscard]] const char *cm_analysis_name(cm_analysis_id id);

#endif // CM_OPT_CM_ANALYSIS_H
