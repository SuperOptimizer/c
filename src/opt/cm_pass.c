// cm_pass.c — the pass-manager core (docs/06 §4, §5, §8).
#include "cm_pass.h"

#include <string.h>

#include "cm_arena.h"

// ===========================================================================
// §4.6 — the analysis cache. Keyed by (unit pointer identity, analysis id). A
// flat append array of slots; lookup is linear over (small) live-analysis
// counts. Iteration is never exposed to passes, so there is no determinism
// hazard (docs/06 §4.8 governs IR iteration, not internal cache probes).
// ===========================================================================
typedef struct {
    const void        *unit;     // cm_func* or cm_module* identity
    cm_analysis_id     id;
    bool               live;
    cm_analysis_result *result;
} cm_cache_slot;

struct cm_analysis_cache {
    cm_arena      *arena;
    cm_cache_slot *slots;
    uint32_t       n;
    uint32_t       cap;
};

static cm_analysis_cache *cache_new(cm_arena *a) {
    cm_analysis_cache *c = CM_ARENA_NEW(a, cm_analysis_cache);
    *c = (cm_analysis_cache){ .arena = a };
    return c;
}

static cm_analysis_result *cache_get(cm_analysis_cache *c, const void *unit,
                                     cm_analysis_id id) {
    for (uint32_t i = 0; i < c->n; i++)
        if (c->slots[i].live && c->slots[i].unit == unit && c->slots[i].id == id)
            return c->slots[i].result;
    return nullptr;
}

static void cache_put(cm_analysis_cache *c, const void *unit, cm_analysis_id id,
                      cm_analysis_result *r) {
    for (uint32_t i = 0; i < c->n; i++) {
        if (c->slots[i].unit == unit && c->slots[i].id == id) {
            c->slots[i].live = true;
            c->slots[i].result = r;
            return;
        }
    }
    if (c->n == c->cap) {
        uint32_t ncap = c->cap ? c->cap * 2 : 16;
        cm_cache_slot *ns = CM_ARENA_NEW_N(c->arena, cm_cache_slot, ncap);
        if (c->n) memcpy(ns, c->slots, c->n * sizeof(cm_cache_slot));
        c->slots = ns;
        c->cap = ncap;
    }
    c->slots[c->n++] = (cm_cache_slot){
        .unit = unit, .id = id, .live = true, .result = r };
}

// Invalidate every cached analysis for `unit` whose bit is NOT in `keep`.
static void cache_invalidate(cm_analysis_cache *c, const void *unit,
                             cm_analysis_set keep) {
    for (uint32_t i = 0; i < c->n; i++) {
        if (!c->slots[i].live || c->slots[i].unit != unit) continue;
        if (!cm_an_set_has(keep, c->slots[i].id)) c->slots[i].live = false;
    }
}

// ===========================================================================
// §5.2 — the assumption predicate.
// ===========================================================================
bool cm_assume_active(const cm_pass_ctx *ctx, cm_ub_assumption a) {
    return cm_ub_has(ctx->active, a);
}

cm_ub_set cm_ub_set_of(const cm_pass_ctx *ctx) { return ctx->active; }

bool cm_opt_remark(cm_pass_ctx *ctx, cm_ub_assumption a, const char *remark) {
    (void)ctx; (void)a; (void)remark;   // debug-only --explain-opt hook (v1 no-op)
    return true;
}

// ===========================================================================
// §4.5 / §4.6 — analysis access (pulled, lazily computed, cached).
// ===========================================================================
static cm_analysis_result *run_analysis(cm_pass_ctx *ctx, cm_analysis_id id,
                                        const cm_func *f, const cm_module *m);

cm_analysis_result *cm_pm_get_analysis(cm_pass_ctx *ctx, cm_analysis_id id,
                                       const cm_func *f) {
    cm_analysis_result *r = cache_get(ctx->cache, f, id);
    if (r) return r;
    r = run_analysis(ctx, id, f, nullptr);
    cache_put(ctx->cache, f, id, r);
    return r;
}

cm_analysis_result *cm_pm_get_module_analysis(cm_pass_ctx *ctx,
                                              cm_analysis_id id,
                                              const cm_module *m) {
    cm_analysis_result *r = cache_get(ctx->cache, m, id);
    if (r) return r;
    r = run_analysis(ctx, id, nullptr, m);
    cache_put(ctx->cache, m, id, r);
    return r;
}

const cm_domtree *cm_pm_domtree(cm_pass_ctx *ctx, const cm_func *f) {
    return (const cm_domtree *)cm_pm_get_analysis(ctx, CM_AN_DOMTREE, f);
}
const cm_loopinfo *cm_pm_loopinfo(cm_pass_ctx *ctx, const cm_func *f) {
    return (const cm_loopinfo *)cm_pm_get_analysis(ctx, CM_AN_LOOPINFO, f);
}
const cm_aliasinfo *cm_pm_alias(cm_pass_ctx *ctx, const cm_func *f) {
    return (const cm_aliasinfo *)cm_pm_get_analysis(ctx, CM_AN_ALIAS, f);
}
const cm_scevinfo *cm_pm_scev(cm_pass_ctx *ctx, const cm_func *f) {
    return (const cm_scevinfo *)cm_pm_get_analysis(ctx, CM_AN_SCEV, f);
}

void cm_pm_invalidate_func(cm_pass_ctx *ctx, const cm_func *f,
                           cm_analysis_set keep) {
    cache_invalidate(ctx->cache, f, keep);
}
void cm_pm_invalidate_module(cm_pass_ctx *ctx, const cm_module *m,
                             cm_analysis_set keep) {
    cache_invalidate(ctx->cache, m, keep);
}

// Dispatch an analysis id to its compute fn. Analyses requiring other analyses
// pull them via the ctx (acyclic by construction, docs/06 §4.5).
static cm_analysis_result *run_analysis(cm_pass_ctx *ctx, cm_analysis_id id,
                                        const cm_func *f, const cm_module *m) {
    (void)m;
    switch (id) {
        case CM_AN_DOMTREE:  return cm_compute_domtree(ctx, f);
        case CM_AN_LOOPINFO: return cm_compute_loopinfo(ctx, f);
        case CM_AN_ALIAS:    return cm_compute_alias(ctx, f);
        case CM_AN_SCEV:     return cm_compute_scev(ctx, f);
        default: break;
    }
    // Unimplemented analyses (POSTDOM/CFG/CALLGRAPH) are reserved in v1;
    // returning an empty envelope keeps the seam linkable for stub consumers.
    cm_analysis_result *r = CM_ARENA_NEW(ctx->arena, cm_analysis_result);
    *r = (cm_analysis_result){ .kind = id, .for_func = f, .for_module = m };
    return r;
}

// ===========================================================================
// §4 — the pass manager.
// ===========================================================================
cm_status cm_pm_init(cm_pass_manager *pm, cm_arena *arena) {
    if (!pm || !arena) return CM_ERR_INVALID_ARG;
    *pm = (cm_pass_manager){ .arena = arena };
    return CM_OK;
}

const cm_pass *cm_pm_lookup(const cm_pass_manager *pm, const char *name) {
    for (uint32_t i = 0; i < pm->nregistry; i++)
        if (strcmp(pm->registry[i]->name, name) == 0) return pm->registry[i];
    return nullptr;
}

cm_status cm_pm_register(cm_pass_manager *pm, const cm_pass *p) {
    if (!pm || !p || !p->name) return CM_ERR_INVALID_ARG;
    if (cm_pm_lookup(pm, p->name)) return CM_ERR_INVALID_ARG;  // dup
    if (pm->nregistry == pm->cap_registry) {
        uint32_t ncap = pm->cap_registry ? pm->cap_registry * 2 : 32;
        const cm_pass **nr = CM_ARENA_NEW_N(pm->arena, const cm_pass *, ncap);
        if (pm->nregistry)
            memcpy(nr, pm->registry, pm->nregistry * sizeof(*nr));
        pm->registry = nr;
        pm->cap_registry = ncap;
    }
    pm->registry[pm->nregistry++] = p;
    return CM_OK;
}

cm_status cm_pm_pipeline_append(cm_pass_manager *pm, const char *name) {
    const cm_pass *p = cm_pm_lookup(pm, name);
    if (!p) return CM_ERR_INVALID_ARG;
    if (p->kind != CM_PASS_TRANSFORM) return CM_ERR_INVALID_ARG;  // §4.5
    if (pm->npipeline == pm->cap_pipeline) {
        uint32_t ncap = pm->cap_pipeline ? pm->cap_pipeline * 2 : 32;
        const cm_pass **np = CM_ARENA_NEW_N(pm->arena, const cm_pass *, ncap);
        if (pm->npipeline)
            memcpy(np, pm->pipeline, pm->npipeline * sizeof(*np));
        pm->pipeline = np;
        pm->cap_pipeline = ncap;
    }
    pm->pipeline[pm->npipeline++] = p;
    return CM_OK;
}

void cm_pm_pipeline_clear(cm_pass_manager *pm) { pm->npipeline = 0; }

// ===========================================================================
// §8 — the run driver (verify between passes).
// ===========================================================================
static cm_status verify_module(cm_module *m, cm_diag_engine *diag,
                               const char *after_pass, cm_verify_mode mode) {
    (void)after_pass;
    // In CI mode (-fverify-each / CM_VERIFY_EACH) we run the FULL verifier so
    // that SSA-level malformation a transform might introduce — dangling defs,
    // use-before-def, a use not dominated by its definition, broken phi arity —
    // is caught between passes. FAST is structural/type/flags only and would let
    // exactly the optimizer-class miscompiles the M5 gate targets slip through.
    cm_verify_level lvl = (mode == CM_VERIFY_EACH) ? CM_VERIFY_FULL
                                                   : CM_VERIFY_FAST;
    cm_verify_result vr = cm_ir_verify(m, lvl, diag);
    return vr.ok ? CM_OK : CM_ERR_VERIFY;   // malformed IR is a HARD failure (§8)
}

cm_status cm_pm_run(cm_pass_manager *pm, cm_module *module, cm_ub_set assume,
                    cm_verify_mode verify, cm_diag_engine *diag) {
    if (!pm || !module) return CM_ERR_INVALID_ARG;

    cm_pass_ctx ctx = {
        .arena  = pm->arena,
        .diag   = diag,
        .cache  = cache_new(pm->arena),
        .pm     = pm,
        .module = module,
        .active = assume,
        .verify = verify,
    };

    // §8: verify at pipeline start, always.
    CM_TRY(verify_module(module, diag, "<entry>", verify));

    for (uint32_t i = 0; i < pm->npipeline; i++) {
        const cm_pass *p = pm->pipeline[i];

        if (p->unit == CM_PASS_MODULE) {
            ctx.cur_func = nullptr;
            ctx.active = module->assumptions;
            cm_pass_result res = p->fn.run_module(&ctx, module);
            if (res.changed) {
                if (verify == CM_VERIFY_EACH)
                    CM_TRY(verify_module(module, diag, p->name, verify));
                // A module transform invalidates module-level caches not in its
                // preserve set; conservative for function caches it touched.
                cache_invalidate(ctx.cache, module, res.preserved);
            }
            continue;
        }

        // FUNC pass: iterate definitions in module order (deterministic).
        for (cm_func *f = module->funcs; f; f = f->next) {
            if (!f->is_definition) continue;
            ctx.cur_func = f;
            // Effective assumption set for this function (§5.4): module set,
            // overridden by any per-function set.
            ctx.active = cm_func_assumptions(f);
            cm_pass_result res = p->fn.run_func(&ctx, f);
            if (res.changed) {
                if (verify == CM_VERIFY_EACH)
                    CM_TRY(verify_module(module, diag, p->name, verify));
                cache_invalidate(ctx.cache, f, res.preserved);
            }
        }
    }

    // §8: verify at pipeline end, always.
    CM_TRY(verify_module(module, diag, "<exit>", verify));
    return CM_OK;
}
