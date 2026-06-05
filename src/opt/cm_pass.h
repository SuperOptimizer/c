// cm_pass.h — the pass + pass-manager core (docs/06 §4, §5, §8).
//
// The pass manager is EXPLICIT and STATIC (docs/06 §4.1): a pipeline is a flat
// ordered list of passes chosen by the -O mapping (§9) plus -f overrides;
// there is no implicit reordering (§10-I9). This header defines:
//   - cm_pass            : a pass descriptor (analysis or transform; func/module)
//   - cm_pass_ctx        : per-run context — gives cm_assume_active, the
//                          analysis cache, the diag engine, and an arena.
//   - cm_pass_manager    : registry + ordered pipeline + analysis cache +
//                          invalidation + run-with-verify-between-passes driver.
//
// The assumption-flag predicate (docs/06 §5): a transform may apply a rewrite
// sound only under assumption `a` IFF cm_assume_active(ctx, a). The gate is the
// per-site call; cm_pass.requires_fl is a coarse scheduling hint (§5.2).
#ifndef CM_OPT_CM_PASS_H
#define CM_OPT_CM_PASS_H

#include <stdint.h>

#include "cm_analysis.h"
#include "cm_diag_engine.h"
#include "cm_ir.h"
#include "cm_irverify.h"
#include "cm_status.h"

// ===========================================================================
// §4.4 — pass kinds & units.
// ===========================================================================
typedef enum cm_pass_kind : uint8_t {
    CM_PASS_ANALYSIS,    // pure, read-only, cached (const entry point)
    CM_PASS_TRANSFORM,   // mutates IR (mutable entry point)
} cm_pass_kind;

typedef enum cm_pass_unit : uint8_t {
    CM_PASS_MODULE,      // operates over a whole cm_module
    CM_PASS_FUNC,        // operates over one cm_func
} cm_pass_unit;

// ===========================================================================
// §4.4 — transform result. `changed` drives invalidation (§4.6); `preserved`
// is the RUNTIME-effective preserve set (may be narrower than the static
// cm_pass.preserves — e.g. "I preserved the CFG only because I happened not to
// delete a block this run"). The PM uses this when present.
// ===========================================================================
typedef struct cm_pass_result {
    bool            changed;
    cm_analysis_set preserved;
} cm_pass_result;

[[nodiscard]] static inline cm_pass_result cm_unchanged(void) {
    return (cm_pass_result){ .changed = false, .preserved = CM_AN_ALL };
}

// ===========================================================================
// §4.4 — the pass descriptor.
//
// Exactly one entry-point field is non-null, selected by (kind, unit):
//   TRANSFORM+FUNC   -> run_func        ANALYSIS+FUNC   -> compute_func
//   TRANSFORM+MODULE -> run_module      ANALYSIS+MODULE -> compute_module
// ===========================================================================
typedef struct cm_pass cm_pass;
struct cm_pass {
    const char    *name;          // stable, kebab-case key ("mem2reg"); sorted
    cm_pass_kind   kind;
    cm_pass_unit   unit;

    cm_analysis_id provides;      // ANALYSIS passes: the id they compute
                                  // (ignored for transforms)

    // Static dependency declarations (docs/06 §4.4, §7):
    cm_analysis_set requires_an;  // analyses this pass reads
    cm_analysis_set preserves;    // analyses still valid afterwards (upper bound)
    cm_ub_set       requires_fl;  // §5 coarse UB-assumption hint (NOT the gate)

    union {
        cm_pass_result      (*run_func)      (cm_pass_ctx *, cm_func *);
        cm_pass_result      (*run_module)    (cm_pass_ctx *, cm_module *);
        cm_analysis_result *(*compute_func)  (cm_pass_ctx *, const cm_func *);
        cm_analysis_result *(*compute_module)(cm_pass_ctx *, const cm_module *);
    } fn;
};

// ===========================================================================
// Verification mode (docs/06 §8). FINAL = verify only at pipeline boundaries;
// EACH = verify after every changed transform (CI / debug); the M5 gate runs
// EACH (the verifier runs BETWEEN EVERY PASS).
// ===========================================================================
typedef enum cm_verify_mode : uint8_t {
    CM_VERIFY_BOUNDARY = 0,   // start + end of pipeline only
    CM_VERIFY_EACH,           // + after every changed transform (CI mode)
} cm_verify_mode;

// ===========================================================================
// §4.6 — the analysis cache. Keyed by (unit identity, analysis id). FUNC keys
// use the cm_func* identity (stable for the function's lifetime); module keys
// use cm_module*. Stored as a small open-addressed-by-identity table; iteration
// is never exposed, so no determinism hazard.
// ===========================================================================
typedef struct cm_analysis_cache cm_analysis_cache;   // opaque (cm_pass.c)
typedef struct cm_pass_manager   cm_pass_manager;

// ===========================================================================
// §4.6 / §5.2 — the pass context. Threaded into every pass entry point. Carries
// the assumption predicate, the analysis cache, the diag engine, and an arena
// for analysis/transform scratch + result allocation.
//
// `cur_func` / `cur_module` track the unit currently being optimized so that
// cm_assume_active can evaluate the EFFECTIVE (per-function refined) set
// (docs/06 §5.4). A pass should not poke these directly.
// ===========================================================================
struct cm_pass_ctx {
    cm_arena          *arena;        // result + scratch allocation
    cm_diag_engine    *diag;         // may be null
    cm_analysis_cache *cache;        // (unit, id) -> cm_analysis_result*
    cm_pass_manager   *pm;           // owning manager (analysis lookup by id)

    cm_module         *module;       // module under optimization
    const cm_func     *cur_func;     // current FUNC unit (null in module passes)
    cm_ub_set          active;       // effective assumption set for cur unit
    cm_verify_mode     verify;
};

// ---------------------------------------------------------------------------
// §5.2 — THE ASSUMPTION-FLAG PREDICATE.
//
//   bool cm_assume_active(const cm_pass_ctx *ctx, cm_ub_assumption a);
//
// Returns true iff assumption `a` is permitted for the unit currently being
// optimized (the effective module/function set, docs/06 §5.4). This is the
// per-site GATE (invariant §10-I1): a transform applies an `a`-dependent
// rewrite IFF this returns true.
// ---------------------------------------------------------------------------
[[nodiscard]] bool cm_assume_active(const cm_pass_ctx *ctx, cm_ub_assumption a);

// All currently-active assumptions for the current unit (docs/06 §5.2).
[[nodiscard]] cm_ub_set cm_ub_set_of(const cm_pass_ctx *ctx);

// §5.3 opt-remark hook for CM_IF_ASSUME. Always returns true so the macro reads
// naturally; in debug builds it records (assumption, remark) for --explain-opt.
bool cm_opt_remark(cm_pass_ctx *ctx, cm_ub_assumption a, const char *remark);

// §5.3 — apply a gated rewrite only if its assumption is active, and log it.
//   CM_IF_ASSUME(ctx, CM_UB_STRICT_OVERFLOW, "reassoc-add") { ... rewrite ... }
#define CM_IF_ASSUME(ctx, a, remark) \
    if (cm_assume_active((ctx), (a)) && cm_opt_remark((ctx), (a), (remark)))

// ---------------------------------------------------------------------------
// §4.6 — analysis access (PULLED, not pushed: docs/06 §4.5). A transform that
// declares `requires_an` containing CM_AN_X calls the matching getter; the PM
// returns the cached result or computes it lazily by running the registered
// analysis. Typed wrappers give a checked downcast.
// ---------------------------------------------------------------------------
[[nodiscard]] cm_analysis_result *cm_pm_get_analysis(cm_pass_ctx *ctx,
                                                     cm_analysis_id id,
                                                     const cm_func *f);
[[nodiscard]] cm_analysis_result *cm_pm_get_module_analysis(cm_pass_ctx *ctx,
                                                            cm_analysis_id id,
                                                            const cm_module *m);

[[nodiscard]] const cm_domtree  *cm_pm_domtree (cm_pass_ctx *ctx, const cm_func *f);
[[nodiscard]] const cm_loopinfo *cm_pm_loopinfo(cm_pass_ctx *ctx, const cm_func *f);
[[nodiscard]] const cm_aliasinfo*cm_pm_alias   (cm_pass_ctx *ctx, const cm_func *f);
[[nodiscard]] const cm_scevinfo *cm_pm_scev    (cm_pass_ctx *ctx, const cm_func *f);

// Explicitly invalidate a (unit, id) cache slot (rare; the PM does this from
// the preserve set automatically after each changed transform).
void cm_pm_invalidate_func(cm_pass_ctx *ctx, const cm_func *f, cm_analysis_set keep);
void cm_pm_invalidate_module(cm_pass_ctx *ctx, const cm_module *m, cm_analysis_set keep);

// ===========================================================================
// §4 — the pass manager. Owns: a registry of passes by stable name, an ordered
// pipeline (flat list of registered pass pointers), the analysis cache, and the
// run-with-verify-between-passes driver (§8).
// ===========================================================================
typedef struct cm_pass_manager cm_pass_manager;
struct cm_pass_manager {
    cm_arena      *arena;
    const cm_pass **registry;     // by registration; lookup by name (linear/sorted)
    uint32_t       nregistry;
    uint32_t       cap_registry;

    const cm_pass **pipeline;     // ordered, flat (no reordering; §10-I9)
    uint32_t        npipeline;
    uint32_t        cap_pipeline;
};

// Construct a pass manager bound to `arena`.
[[nodiscard]] cm_status cm_pm_init(cm_pass_manager *pm, cm_arena *arena);

// Register a pass (analysis or transform) by its stable name. Duplicate names
// are a CM_ERR_INVALID_ARG. The pointer must outlive the manager (passes are
// static descriptors). Analysis passes are also indexed by `provides` id.
[[nodiscard]] cm_status cm_pm_register(cm_pass_manager *pm, const cm_pass *p);

// Look up a registered pass by stable name (null if absent).
[[nodiscard]] const cm_pass *cm_pm_lookup(const cm_pass_manager *pm,
                                          const char *name);

// Append a registered pass (by name) to the ordered pipeline. The pipeline is
// the single source of truth for run order (docs/06 §4.5). Unknown name =>
// CM_ERR_INVALID_ARG.
[[nodiscard]] cm_status cm_pm_pipeline_append(cm_pass_manager *pm,
                                              const char *name);

// Clear the pipeline (registry is kept) — used between -O level builds/tests.
void cm_pm_pipeline_clear(cm_pass_manager *pm);

// ---------------------------------------------------------------------------
// §4 / §8 — RUN the pipeline over `module` with assumption set `assume` and
// verification mode `verify`. Drives, in order:
//   1. verify(module) at pipeline start (always; §8).
//   2. for each transform pass in pipeline order: set up the per-unit context,
//      run it (FUNC passes iterate functions in module order), and on
//      changed==true: in CM_VERIFY_EACH mode run cm_ir_verify and HARD-FAIL
//      (CM_ERR_VERIFY) on malformed IR (§8); then invalidate every cached
//      analysis for the touched unit NOT in the effective preserved set (§4.6).
//   3. verify(module) at pipeline end (always; §8).
// Analysis passes are pulled on demand by transforms, never scheduled directly.
// ---------------------------------------------------------------------------
[[nodiscard]] cm_status cm_pm_run(cm_pass_manager *pm, cm_module *module,
                                  cm_ub_set assume, cm_verify_mode verify,
                                  cm_diag_engine *diag);

#endif // CM_OPT_CM_PASS_H
