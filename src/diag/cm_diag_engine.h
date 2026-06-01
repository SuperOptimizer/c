// cm_diag_engine.h — the diagnostic engine + policy + sink (docs/03 §5).
//
// Flow: builder -> emit -> policy (§5.2) -> sink (§5.3). The engine grades each
// diagnostic against the active -W.../-Werror policy, enforces the error limit
// (§5.5), maintains severity counts (§5.1), and routes finalized records to a
// sink. It is NOT thread-shared (§5.1): each worker holds its own engine and the
// driver merges sorted batches at a barrier (§5.4).
//
// Type ownership (docs/03 §4 normative): cm_diag_sink and cm_diag_engine live
// here; cm_diag (the record) lives in cm_diag.h.
#ifndef CM_DIAG_CM_DIAG_ENGINE_H
#define CM_DIAG_CM_DIAG_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#include "cm_status.h"
#include "cm_loc.h"
#include "cm_diag.h"

typedef struct cm_arena   cm_arena;
typedef struct cm_srcmgr  cm_srcmgr;

// --- Sink (docs/03 §5.3) ----------------------------------------------------
// A push interface: the engine hands it finalized, fully-graded diagnostics.
typedef struct {
    void (*emit)(void *ctx, const cm_diag *d);   // one fully-graded diagnostic
    void (*flush)(void *ctx);                    // end-of-phase flush (may be null)
    void  *ctx;
} cm_diag_sink;

// --- Policy (docs/03 §5.2) --------------------------------------------------
// Maps (default severity, group) to an effective severity under the -W flags.
// Groups are referenced by numeric group_id (the catalog assigns these). This
// M0 surface tracks the global knobs (-w, -Werror, -pedantic[-errors]) plus
// per-group enable/disable/werror state in a small fixed table.
#define CM_DIAG_POLICY_MAX_GROUPS 256

typedef struct {
    bool enabled;        // -W<group> / -Wno-<group> (default: catalog default)
    bool enabled_set;    // whether enable/disable was explicitly set
    bool werror;         // -Werror=<group>
    bool wno_error;      // -Wno-error=<group> (exempt from blanket -Werror)
} cm_diag_group_state;

typedef struct {
    bool w_off;                  // -w : all warnings -> IGNORED
    bool werror_all;             // -Werror : promote active warnings to errors
    bool pedantic;               // -pedantic : extension diags -> warning
    bool pedantic_errors;        // -pedantic-errors : extension diags -> error
    cm_diag_group_state groups[CM_DIAG_POLICY_MAX_GROUPS];
} cm_diag_policy;

void cm_diag_policy_init(cm_diag_policy *p);   // all defaults, warnings on

// Per-group knobs. group_id 0 (ungrouped/always-on) is never disabled.
void cm_diag_policy_enable   (cm_diag_policy *p, uint32_t group_id);
void cm_diag_policy_disable  (cm_diag_policy *p, uint32_t group_id);
void cm_diag_policy_werror   (cm_diag_policy *p, uint32_t group_id);
void cm_diag_policy_wno_error(cm_diag_policy *p, uint32_t group_id);
void cm_diag_policy_w_off    (cm_diag_policy *p);                 // -w
void cm_diag_policy_pedantic (cm_diag_policy *p, bool errors);    // -pedantic[-errors]
void cm_diag_policy_werror_all(cm_diag_policy *p);               // -Werror (blanket)

// Resolve effective severity for (default_sev, group_id, is_extension) under the
// current policy (docs/03 §5.2 rules 1-5).
[[nodiscard]] cm_severity cm_diag_policy_resolve(const cm_diag_policy *p,
                                                 cm_severity default_sev,
                                                 uint32_t group_id,
                                                 bool is_extension);

// --- Render config forward (defined in cm_diag_render.h) --------------------
typedef struct cm_render_cfg cm_render_cfg;

// --- Engine (docs/03 §5.1) --------------------------------------------------
typedef struct {
    cm_arena    *arena;        // all diag storage is arena-owned
    cm_srcmgr   *srcmgr;       // may be null for non-source tools
    cm_diag_sink sink;         // where finished diags go (§5.3)
    cm_diag_policy policy;     // group enable/-Werror/-w map (§5.2)
    unsigned     error_limit;  // stop after N errors (default 20; 0 = unlimited)
} cm_diag_engine_cfg;

typedef struct cm_diag_engine {
    cm_arena    *arena;
    cm_srcmgr   *srcmgr;
    cm_diag_sink sink;
    cm_diag_policy policy;
    unsigned     error_limit;

    unsigned     error_count;
    unsigned     warning_count;
    bool         has_fatal;
    bool         limit_announced;   // emitted the "N errors generated" note
} cm_diag_engine;

// Default error limit (docs/03 §5.1).
#define CM_DIAG_DEFAULT_ERROR_LIMIT 20u

// Initialize an engine in caller-provided storage. The engine borrows arena,
// srcmgr, and sink for its lifetime. error_limit 0 in the cfg is taken literally
// as "unlimited"; pass CM_DIAG_DEFAULT_ERROR_LIMIT for the default.
[[nodiscard]] cm_status cm_diag_engine_init(cm_diag_engine *e,
                                            const cm_diag_engine_cfg *cfg);

// Begin a builder for a catalog entry. The engine pre-grades via policy so a
// disabled warning early-outs before any arg formatting (docs/03 §4.1). The
// returned builder is inactive (builds nothing) when the diag resolves to
// IGNORED.
[[nodiscard]] cm_diag_builder cm_diag_engine_begin(cm_diag_engine *e,
                                                   cm_severity default_sev,
                                                   uint32_t diag_id,
                                                   uint32_t group_id,
                                                   bool is_extension,
                                                   cm_loc primary,
                                                   cm_strview message);

// Finalize a builder and route it through policy -> counts -> sink. Honors the
// error limit: once exceeded, further ERRORs are dropped and a single summary
// note is emitted (docs/03 §5.5).
[[nodiscard]] cm_status cm_diag_engine_emit(cm_diag_engine *e,
                                            cm_diag_builder *b);

// Emit an already-built record directly (used by the collect sink replay path
// and by tools that construct records by hand).
[[nodiscard]] cm_status cm_diag_engine_emit_record(cm_diag_engine *e,
                                                   const cm_diag *d);

// Flush the sink (end of phase).
void cm_diag_engine_flush(cm_diag_engine *e);

// Aggregate state (docs/03 §5.1).
[[nodiscard]] unsigned cm_diag_error_count(const cm_diag_engine *e);
[[nodiscard]] unsigned cm_diag_warning_count(const cm_diag_engine *e);
[[nodiscard]] bool     cm_diag_has_fatal(const cm_diag_engine *e);

// --- Determinism: stable ordering key (docs/03 §5.4) ------------------------
// Compare two records by (presumed file index, line, col, cm_loc.raw, diag_id).
// `srcmgr` may be null (then file/line/col degrade to 0 and loc.raw orders).
// This is the key the collect/json sinks sort by. Returns <0, 0, >0.
[[nodiscard]] int cm_diag_order_cmp(const cm_srcmgr *sm,
                                    const cm_diag *a, const cm_diag *b);

// --- Collect sink (docs/03 §5.3) --------------------------------------------
// Buffers records (for golden tests / replay), dedups exact duplicates, and on
// flush sorts by cm_diag_order_cmp. Notes stay grouped with their parent because
// they live in the parent record (docs/13 §03-OQ4 / docs/03 §5.4).
typedef struct cm_diag_collector cm_diag_collector;

// Create a collector over an arena (records copied into it). `srcmgr` (may be
// null) is used by the flush-time sort key (docs/03 §5.4). Returns null on bad
// args. The collector's sink plugs into cm_diag_engine_cfg.sink.
[[nodiscard]] cm_diag_collector *cm_diag_collector_create(cm_arena *arena,
                                                          const cm_srcmgr *srcmgr);
[[nodiscard]] cm_diag_sink       cm_diag_collector_sink(cm_diag_collector *c);

// Sorted view after flush. `*out` points at an arena array of `*out_count`
// records in deterministic order. Call after the engine has flushed.
void cm_diag_collector_sorted(cm_diag_collector *c,
                              const cm_diag **out, size_t *out_count);

#endif // CM_DIAG_CM_DIAG_ENGINE_H
