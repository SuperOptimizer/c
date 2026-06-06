// cm_pipeline.c — the -O level -> (pipeline + default assumptions) mapping
// (docs/06 §9.1, §9.2) and the cm_opt_run driver entry point.
//
// The §9.1 table and §9.2 pipelines are transcribed here VERBATIM; this file is
// the single authoritative encoding of the -O->assumption defaults and the
// per-level pass order. Passes the integrator has not yet implemented are
// registered as no-op stubs so the seam links (the M5-gate next phase swaps in
// the real bodies under the same stable names).
#include "cm_pipeline.h"

#include <string.h>

#include "cm_arena.h"
#include "cm_pgo.h"

// ===========================================================================
// §9.1 — default assumption set per level (the table, verbatim).
//   STRICT_OVERFLOW / STRICT_ALIASING / DELETE_NULL_DEREF / INT_DIV_NONNEG_OK
//     : ON at O2,O3,Os,Oz,Ofast.
//   DEFINED_OOB_NONE / NO_OBJECT_LIFETIME_UB : ON at O3,Ofast.
//   INFINITE_LOOPS_UB / FINITE_MATH / ASSOC_MATH / NO_TRAPPING_MATH /
//     NO_SIGNALING_NAN : ON at Ofast only.
// ===========================================================================
cm_ub_set cm_opt_default_assumptions(cm_opt_level lvl) {
    cm_ub_set s = cm_ub_set_empty();

    // The "cheap, low-surprise" group (O2 and up, incl. size levels).
    bool cheap = (lvl == CM_OPT_O2 || lvl == CM_OPT_O3 ||
                  lvl == CM_OPT_OS || lvl == CM_OPT_OZ ||
                  lvl == CM_OPT_OFAST);
    if (cheap) {
        s = cm_ub_add(s, CM_UB_STRICT_OVERFLOW);
        s = cm_ub_add(s, CM_UB_STRICT_ALIASING);
        s = cm_ub_add(s, CM_UB_DELETE_NULL_DEREF);
        s = cm_ub_add(s, CM_UB_INT_DIV_NONNEG_OK);
    }

    // The "aggressive, still-correct" group (O3 + Ofast).
    bool aggressive = (lvl == CM_OPT_O3 || lvl == CM_OPT_OFAST);
    if (aggressive) {
        s = cm_ub_add(s, CM_UB_DEFINED_OOB_NONE);
        s = cm_ub_add(s, CM_UB_NO_OBJECT_LIFETIME_UB);
    }

    // -Ofast: ALL §9.1 flags ON ("UB to the hilt").
    if (lvl == CM_OPT_OFAST) {
        s = cm_ub_add(s, CM_UB_INFINITE_LOOPS_UB);
        s = cm_ub_add(s, CM_UB_FINITE_MATH);
        s = cm_ub_add(s, CM_UB_ASSOC_MATH);
        s = cm_ub_add(s, CM_UB_NO_TRAPPING_MATH);
        s = cm_ub_add(s, CM_UB_NO_SIGNALING_NAN);
    }
    // O0, O1: all OFF (DECISIONS.md §UB policy).
    return s;
}

cm_ub_set cm_opt_resolve_assumptions(cm_opt_level lvl,
                                     const cm_opt_override *overrides,
                                     uint32_t noverrides) {
    cm_ub_set s = cm_opt_default_assumptions(lvl);
    for (uint32_t i = 0; i < noverrides; i++) {
        s = overrides[i].on ? cm_ub_add(s, overrides[i].flag)
                            : cm_ub_remove(s, overrides[i].flag);
    }
    return s;
}

// ===========================================================================
// v1 transform pass stubs. Each is a no-op that preserves everything; the next
// phase replaces the body under the SAME stable name and tightens preserves/
// requires per the §7 matrix. (Analysis passes are not stubbed — they are real,
// in cm_analysis.c, and pulled on demand.)
//
// The static requires_an / preserves / requires_fl declarations below follow
// docs/06 §7 so the integrator inherits the right contract.
// ===========================================================================
#define STUB(fn_name)                                                          \
    static cm_pass_result fn_name(cm_pass_ctx *ctx, cm_func *f) {               \
        (void)ctx; (void)f;                                                     \
        return cm_unchanged();                                                  \
    }

STUB(pass_constfold)
STUB(pass_adce)
// mem2reg / sccp / instcombine / simplifycfg / dce are the M5 Set-A scalar
// passes, implemented in their own TUs (cm_mem2reg.c, ...). Their real entry
// points (cm_pass_*_run) are declared in cm_passes.h and referenced directly by
// the descriptors below under their stable §9.2 names.

// Real transform entry points implemented in their own TUs (M5 Set B). The PM
// invokes these through the descriptors below under the same stable names.
cm_pass_result cm_cse_run(cm_pass_ctx *ctx, cm_func *f);
cm_pass_result cm_gvn_run(cm_pass_ctx *ctx, cm_func *f);

// Real Set-C loop + module transforms (cm_licm.c / cm_unroll.c / cm_inline.c /
// cm_globaldce.c). Declared in cm_passes.h; referenced by the descriptors below
// under their stable §9.2 names.
#include "cm_passes.h"

// Static descriptors. requires_fl is the COARSE scheduling hint (§5.2); the
// real gate is per-site cm_assume_active. We leave requires_fl empty here (the
// stubs exploit no UB); the real passes set it when they grow gated rewrites.
#define FUNC_PASS(var, nm, req, pres, entry)                                    \
    static const cm_pass var = {                                               \
        .name = (nm), .kind = CM_PASS_TRANSFORM, .unit = CM_PASS_FUNC,          \
        .requires_an = (req), .preserves = (pres),                             \
        .requires_fl = { .bits = 0 }, .fn = { .run_func = (entry) } }

#define MOD_PASS(var, nm, req, pres, entry)                                     \
    static const cm_pass var = {                                               \
        .name = (nm), .kind = CM_PASS_TRANSFORM, .unit = CM_PASS_MODULE,        \
        .requires_an = (req), .preserves = (pres),                             \
        .requires_fl = { .bits = 0 }, .fn = { .run_module = (entry) } }

// docs/06 §7 analysis/preserve matrix.
FUNC_PASS(P_mem2reg, "mem2reg",
          CM_AN_BIT(CM_AN_CFG) | CM_AN_BIT(CM_AN_DOMTREE),
          CM_AN_BIT(CM_AN_CFG) | CM_AN_BIT(CM_AN_DOMTREE) | CM_AN_BIT(CM_AN_POSTDOM),
          cm_pass_mem2reg_run);
FUNC_PASS(P_constfold, "constfold", CM_AN_NONE, CM_AN_BIT(CM_AN_CFG), pass_constfold);
FUNC_PASS(P_sccp, "sccp", CM_AN_BIT(CM_AN_CFG), CM_AN_NONE, cm_pass_sccp_run);
FUNC_PASS(P_instcombine, "instcombine", CM_AN_NONE,
          CM_AN_BIT(CM_AN_CFG) | CM_AN_BIT(CM_AN_DOMTREE), cm_pass_instcombine_run);
FUNC_PASS(P_simplifycfg, "simplifycfg", CM_AN_BIT(CM_AN_CFG), CM_AN_NONE, cm_pass_simplifycfg_run);
FUNC_PASS(P_jumpthread, "jumpthread", CM_AN_BIT(CM_AN_CFG), CM_AN_NONE, cm_pass_jumpthread_run);
FUNC_PASS(P_dce, "dce", CM_AN_NONE, CM_AN_NONE, cm_pass_dce_run);
FUNC_PASS(P_dse, "dse", CM_AN_BIT(CM_AN_ALIAS), CM_AN_ALL, cm_pass_dse_run);
FUNC_PASS(P_reassociate, "reassociate", CM_AN_NONE,
          CM_AN_BIT(CM_AN_CFG) | CM_AN_BIT(CM_AN_DOMTREE), cm_pass_reassociate_run);
FUNC_PASS(P_cse, "cse", CM_AN_BIT(CM_AN_DOMTREE),
          CM_AN_BIT(CM_AN_CFG) | CM_AN_BIT(CM_AN_DOMTREE), cm_cse_run);
FUNC_PASS(P_gvn, "gvn", CM_AN_BIT(CM_AN_DOMTREE) | CM_AN_BIT(CM_AN_ALIAS),
          CM_AN_BIT(CM_AN_CFG) | CM_AN_BIT(CM_AN_DOMTREE), cm_gvn_run);
FUNC_PASS(P_licm, "licm",
          CM_AN_BIT(CM_AN_LOOPINFO) | CM_AN_BIT(CM_AN_DOMTREE) | CM_AN_BIT(CM_AN_ALIAS),
          CM_AN_BIT(CM_AN_LOOPINFO) | CM_AN_BIT(CM_AN_DOMTREE), cm_pass_licm_run);
FUNC_PASS(P_memidiom, "memidiom",
          CM_AN_BIT(CM_AN_LOOPINFO) | CM_AN_BIT(CM_AN_DOMTREE) | CM_AN_BIT(CM_AN_ALIAS),
          CM_AN_ALL, cm_pass_memidiom_run);
FUNC_PASS(P_unroll, "unroll",
          CM_AN_BIT(CM_AN_LOOPINFO) | CM_AN_BIT(CM_AN_DOMTREE) | CM_AN_BIT(CM_AN_SCEV),
          CM_AN_NONE, cm_pass_unroll_run);
FUNC_PASS(P_lsr, "lsr",
          CM_AN_BIT(CM_AN_LOOPINFO) | CM_AN_BIT(CM_AN_DOMTREE) | CM_AN_BIT(CM_AN_SCEV),
          CM_AN_BIT(CM_AN_LOOPINFO) | CM_AN_BIT(CM_AN_DOMTREE) | CM_AN_BIT(CM_AN_CFG),
          cm_pass_lsr_run);
FUNC_PASS(P_adce, "adce", CM_AN_NONE, CM_AN_NONE, pass_adce);
FUNC_PASS(P_ifconvert, "ifconvert", CM_AN_NONE, CM_AN_NONE, cm_pass_ifconvert_run);
MOD_PASS(P_inline, "inline", CM_AN_BIT(CM_AN_CALLGRAPH), CM_AN_NONE, cm_pass_inline_run);
MOD_PASS(P_globaldce, "globaldce", CM_AN_BIT(CM_AN_CALLGRAPH), CM_AN_NONE, cm_pass_globaldce_run);
// Tail-call optimization: self-recursive tail call -> loop. No analysis input;
// rewrites the CFG so it preserves nothing.
FUNC_PASS(P_tailcall, "tailcall", CM_AN_NONE, CM_AN_NONE, cm_pass_tailcall_run);
// X3 PROTOTYPE e-graph pass. Registered so it can be appended to a pipeline
// (or driven on a targeted input), but deliberately NOT sequenced into any -O
// level: it is a derisking prototype. Pure value rewrite; preserves CFG/DOMTREE.
FUNC_PASS(P_egraph, "egraph", CM_AN_NONE,
          CM_AN_BIT(CM_AN_CFG) | CM_AN_BIT(CM_AN_DOMTREE), cm_pass_egraph_run);
// X2 PROTOTYPE peephole superoptimizer. Registered so it can be appended to a
// pipeline (or driven on a targeted input). NOT sequenced into any -O level, and
// additionally inert unless env CM_SUPEROPT=1 is set (double default-off). Pure
// value rewrite; preserves CFG/DOMTREE.
FUNC_PASS(P_superopt, "superopt", CM_AN_NONE,
          CM_AN_BIT(CM_AN_CFG) | CM_AN_BIT(CM_AN_DOMTREE), cm_pass_superopt_run);

static const cm_pass *const k_all_passes[] = {
    &P_mem2reg, &P_constfold, &P_sccp, &P_instcombine, &P_simplifycfg,
    &P_jumpthread,
    &P_dce, &P_dse, &P_reassociate, &P_cse, &P_gvn, &P_licm, &P_memidiom, &P_unroll, &P_lsr,
    &P_adce, &P_ifconvert, &P_inline, &P_globaldce,
    &P_tailcall,
    &P_egraph,   // X3 prototype: registered, NOT sequenced into any -O level.
    &P_superopt, // X2 prototype: registered, NOT sequenced; inert unless CM_SUPEROPT=1.
};

// Register every v1 pass once (idempotent across a fresh manager).
static cm_status register_all(cm_pass_manager *pm) {
    for (size_t i = 0; i < sizeof(k_all_passes) / sizeof(k_all_passes[0]); i++) {
        cm_status s = cm_pm_register(pm, k_all_passes[i]);
        if (s != CM_OK && s != CM_ERR_INVALID_ARG) return s;  // dup is fine
    }
    return CM_OK;
}

// Append a sequence of pass names to the pipeline.
static cm_status append_seq(cm_pass_manager *pm, const char *const *names,
                            uint32_t n) {
    for (uint32_t i = 0; i < n; i++) CM_TRY(cm_pm_pipeline_append(pm, names[i]));
    return CM_OK;
}
#define SEQ(pm, ...)                                                            \
    do {                                                                       \
        static const char *const seq__[] = { __VA_ARGS__ };                    \
        CM_TRY(append_seq((pm), seq__,                                         \
                          (uint32_t)(sizeof(seq__) / sizeof(seq__[0]))));      \
    } while (0)

// X3 e-graph in the O2/O3 reassociate slot. Default OFF (prototype). Define
// CM_ENABLE_EGRAPH at build time to evaluate it in the live pipeline.
#ifdef CM_ENABLE_EGRAPH
#  define EGRAPH_SEQ "egraph", "dce",
#else
#  define EGRAPH_SEQ
#endif

// ===========================================================================
// §9.2 — build the flat pipeline for a level. repeat(N){...} is expanded by
// literally re-appending the group (docs/06 §4.7).
// ===========================================================================
cm_status cm_opt_build_pipeline(cm_pass_manager *pm, cm_opt_level lvl, bool debug) {
    CM_TRY(register_all(pm));
    cm_pm_pipeline_clear(pm);

    // -g at -O0: run NO passes so every source variable keeps its entry-block
    // alloca (a stable frame home) and thus a DW_OP_fbreg location. mem2reg would
    // promote scalars to SSA values that have no single storage slot — they would
    // show as "optimized out". This mirrors the classic `-O0 -g` experience.
    if (debug && lvl == CM_OPT_O0) return CM_OK;

    switch (lvl) {
        case CM_OPT_O0:
            // minimal-mem2reg(debug-friendly) only. No UB weaponization.
            SEQ(pm, "mem2reg");
            break;

        case CM_OPT_O1:
            SEQ(pm, "mem2reg", "sccp", "instcombine", "simplifycfg", "dce", "cse");
            break;

        case CM_OPT_O2:
        case CM_OPT_OS:
        case CM_OPT_OZ:
            // gcc-ish moderate. Os/Oz share the O2 shape; their size-first cost
            // models live inside the passes (selected via lvl in the real impl).
            SEQ(pm, "mem2reg", "sccp", "instcombine", "simplifycfg", "inline");
            // Self-recursive tail call -> loop, after mem2reg/inline (so allocas
            // are promoted) and before the loop opts (so licm/dce act on it).
            // It is a SPEED / stack-safety optimization (deep recursion -> O(1)
            // stack), and can slightly grow .text (a pre-header + phi-lowered
            // back-edge moves vs a single call), so it runs at O2 but NOT at the
            // size-first Os/Oz levels which share this case body.
            if (lvl == CM_OPT_O2) SEQ(pm, "tailcall", "simplifycfg");
            for (int r = 0; r < 2; r++)   // repeat(2){...}
                // "dse" runs after "gvn". It was previously withheld because it
                // EXPOSED a backend dead-INTEGER-ARGUMENT lowering miscompile
                // (DSE deletes the store that was a param's only use, producing a
                // dead arg; the backend then mis-assigned the following arg
                // registers). That backend defect is now fixed in cm_x86_isel.c
                // (dead scalar param copies are elided so they cannot clobber a
                // live sibling's incoming argument register), so DSE is sound to
                // enable.
                SEQ(pm, "sccp", "instcombine", "reassociate",
                    EGRAPH_SEQ
                    "gvn", "dse", "licm",
                    "memidiom", "dce", "simplifycfg", "jumpthread");
            // Branch-to-select (cmov/csel); simplifycfg then reclaims dead arms.
            SEQ(pm, "ifconvert", "simplifycfg");
            SEQ(pm, "globaldce");
            break;

        case CM_OPT_O3:
        case CM_OPT_OFAST:
            // O3: O2 + higher inline threshold, unroll, an extra repeat round,
            // and adce. Ofast == O3 pipeline; differs only in the assumption
            // set (§9.1), never in the pass list.
            SEQ(pm, "mem2reg", "sccp", "instcombine", "simplifycfg", "inline");
            SEQ(pm, "tailcall", "simplifycfg");   // self-recursion -> loop
            // NOTE: "lsr" (loop strength reduction, cm_lsr.c) is implemented,
            // correct (dual-oracle clean at -O0/-O2/-O3/-Os) and REGISTERED, but
            // deliberately NOT sequenced here. Measurement showed it a net SIZE
            // REGRESSION at -O3: the existing reassociate+instcombine+gvn chain
            // (and the backend's scaled-addressing / LEA strength reduction)
            // already eliminate the affine index multiplies on every bench case,
            // so the additive IV (extra header phi + back-edge add) LSR inserts
            // is pure overhead the downstream cleanup does not reclaim. Re-enable
            // only behind a register-pressure-aware cost model that proves the
            // eliminated MUL is not otherwise removed. (This repeats the prior
            // fan-out LSR regression the milestone warned about — left disabled.)
            for (int r = 0; r < 3; r++)   // extra repeat round vs O2
                // "dse" runs after "gvn" (see the O2 note above): the backend
                // dead-argument lowering miscompile it used to expose is now
                // fixed in cm_x86_isel.c, so it is sound to enable.
                SEQ(pm, "sccp", "instcombine", "reassociate",
                    EGRAPH_SEQ
                    "gvn", "dse", "licm",
                    "memidiom", "unroll", "dce", "simplifycfg", "jumpthread");
            // Branch-to-select (cmov/csel); simplifycfg then reclaims dead arms.
            SEQ(pm, "ifconvert", "simplifycfg");
            SEQ(pm, "adce", "globaldce");
            break;
    }
    return CM_OK;
}

// ===========================================================================
// The driver entry point (docs/06 §9).
// ===========================================================================
cm_status cm_opt_run(cm_module *module, cm_opt_level lvl, cm_ub_set ub_set,
                     cm_diag_engine *diag, cm_verify_mode verify, bool debug) {
    if (!module) return CM_ERR_INVALID_ARG;

    // Bake the resolved assumption set into the module (§5.4): cm_assume_active
    // evaluates the effective per-function set, which falls back to this.
    module->assumptions = ub_set;

    // --- PGO (O7 / X7) ---------------------------------------------------
    // Both halves are INERT unless CM_PGO_GEN / CM_PGO_USE is set (env-driven),
    // so the default path is byte-identical and self-host holds.
    //   USE  : apply measured counts BEFORE the pipeline so hot/cold + inline
    //          bias act on real data; keyed on pre-opt block ids.
    //   GEN  : instrument BEFORE the pipeline; counter accesses are VOLATILE so
    //          the optimizer never elides them and pre-opt block ids are stable.
    cm_pgo_apply(module);
    cm_pgo_instrument(module);

    cm_pass_manager pm;
    CM_TRY(cm_pm_init(&pm, module->arena));
    CM_TRY(cm_opt_build_pipeline(&pm, lvl, debug));
    return cm_pm_run(&pm, module, ub_set, verify, diag);
}

const char *cm_opt_level_name(cm_opt_level lvl) {
    switch (lvl) {
        case CM_OPT_O0:    return "O0";
        case CM_OPT_O1:    return "O1";
        case CM_OPT_O2:    return "O2";
        case CM_OPT_O3:    return "O3";
        case CM_OPT_OS:    return "Os";
        case CM_OPT_OZ:    return "Oz";
        case CM_OPT_OFAST: return "Ofast";
    }
    return "?";
}
