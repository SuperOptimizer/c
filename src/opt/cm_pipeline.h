// cm_pipeline.h — the -O level -> (pipeline + default assumption set) mapping
// (docs/06 §9.1, §9.2) and the driver entry point.
//
// docs/06 §9 is the SINGLE authoritative source of truth for what runs at each
// level and which assumptions default ON. This header exposes:
//   - cm_opt_level                  : the -O levels.
//   - cm_opt_default_assumptions    : the §9.1 default-set table.
//   - cm_opt_resolve_assumptions    : -O defaults + -f.../-fno-... overrides.
//   - cm_opt_build_pipeline         : register the v1 passes + build the §9.2
//                                     flat pipeline for a level.
//   - cm_opt_run                    : the entry the cmcc driver calls.
#ifndef CM_OPT_CM_PIPELINE_H
#define CM_OPT_CM_PIPELINE_H

#include <stdint.h>

#include "cm_ir.h"
#include "cm_pass.h"
#include "cm_status.h"

// ===========================================================================
// §9 — optimization levels.
// ===========================================================================
typedef enum cm_opt_level : uint8_t {
    CM_OPT_O0 = 0,
    CM_OPT_O1,
    CM_OPT_O2,
    CM_OPT_O3,
    CM_OPT_OS,    // -Os : size-first, O2 correctness assumptions
    CM_OPT_OZ,    // -Oz : aggressive size
    CM_OPT_OFAST, // -Ofast : O3 pipeline, ALL assumptions ON (§9.1)
} cm_opt_level;

// ===========================================================================
// §9.1 — the default assumption set for a level (the table, verbatim).
// ===========================================================================
[[nodiscard]] cm_ub_set cm_opt_default_assumptions(cm_opt_level lvl);

// An explicit per-flag override coming from the command line (-fX / -fno-X).
// `on == true` forces the assumption ON regardless of the -O default; `false`
// forces it OFF. Applied after the §9.1 defaults, in command-line order.
typedef struct cm_opt_override {
    cm_ub_assumption flag;
    bool             on;
} cm_opt_override;

// Resolve the EFFECTIVE assumption set: start from the §9.1 default for `lvl`,
// then apply `overrides` in order (docs/06 §5.4: "-O defaults plus explicit
// -f... overrides"). This is what the driver bakes into the cm_module.
[[nodiscard]] cm_ub_set cm_opt_resolve_assumptions(cm_opt_level lvl,
                                                   const cm_opt_override *overrides,
                                                   uint32_t noverrides);

// ===========================================================================
// §9.2 — register the v1 pass set into `pm` and build the flat pipeline for
// `lvl` (no reordering; repeat(N){} groups expanded literally, §4.7). After
// this, pm->pipeline is the ordered list cm_pm_run will execute. Idempotent
// registration: calling twice on a fresh pipeline is safe.
// ===========================================================================
// `debug` true selects a debug-friendly pipeline: at -O0 it runs no passes so
// every source variable retains its alloca (DW_OP_fbreg location) for -g.
[[nodiscard]] cm_status cm_opt_build_pipeline(cm_pass_manager *pm,
                                              cm_opt_level lvl, bool debug);

// ===========================================================================
// THE DRIVER ENTRY POINT (docs/06 §9). Optimize `module` in place at `lvl`
// using the already-resolved assumption set `ub_set`, routing diagnostics
// through `diag` and verifying per `verify`. The driver computes `ub_set` via
// cm_opt_resolve_assumptions and bakes it into module->assumptions before this
// call; passing it explicitly keeps the function honest about its inputs.
//
// Steps: init a pass manager on a scratch arena, build the §9.2 pipeline for
// `lvl`, then cm_pm_run with verify-between-passes. Returns CM_ERR_VERIFY if
// any post-pass verification fails (§8).
// ===========================================================================
[[nodiscard]] cm_status cm_opt_run(cm_module *module, cm_opt_level lvl,
                                   cm_ub_set ub_set, cm_diag_engine *diag,
                                   cm_verify_mode verify, bool debug);

// Stable ASCII name for a level (for traces / --print-pipeline).
[[nodiscard]] const char *cm_opt_level_name(cm_opt_level lvl);

#endif // CM_OPT_CM_PIPELINE_H
