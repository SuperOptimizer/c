// cm_diag_engine.c — engine, policy, collect sink (docs/03 §5).
#include "cm_diag_engine.h"

#include "cm_arena.h"    // Pillar A: cm_arena_alloc
#include "cm_vector.h"   // Pillar A: cm_vec + cm_vec_sort (stable)
#include "cm_source.h"   // cm_srcmgr_presumed for the ordering key

// --- Policy -----------------------------------------------------------------

void cm_diag_policy_init(cm_diag_policy *p) {
    *p = (cm_diag_policy){0};
    // Warnings default to "on"; the catalog default severity then decides.
    for (size_t i = 0; i < CM_DIAG_POLICY_MAX_GROUPS; ++i) {
        p->groups[i].enabled = true;
    }
}

static cm_diag_group_state *cm_group(cm_diag_policy *p, uint32_t g) {
    if (g >= CM_DIAG_POLICY_MAX_GROUPS) return &p->groups[0];
    return &p->groups[g];
}

void cm_diag_policy_enable(cm_diag_policy *p, uint32_t group_id) {
    cm_diag_group_state *g = cm_group(p, group_id);
    g->enabled = true;
    g->enabled_set = true;
}

void cm_diag_policy_disable(cm_diag_policy *p, uint32_t group_id) {
    if (group_id == 0) return;   // ungrouped/always-on cannot be disabled
    cm_diag_group_state *g = cm_group(p, group_id);
    g->enabled = false;
    g->enabled_set = true;
}

void cm_diag_policy_werror(cm_diag_policy *p, uint32_t group_id) {
    cm_group(p, group_id)->werror = true;
}

void cm_diag_policy_wno_error(cm_diag_policy *p, uint32_t group_id) {
    cm_group(p, group_id)->wno_error = true;
}

void cm_diag_policy_w_off(cm_diag_policy *p) { p->w_off = true; }

void cm_diag_policy_pedantic(cm_diag_policy *p, bool errors) {
    p->pedantic = true;
    p->pedantic_errors = errors;
}

void cm_diag_policy_werror_all(cm_diag_policy *p) { p->werror_all = true; }

[[nodiscard]] cm_severity cm_diag_policy_resolve(const cm_diag_policy *p,
                                                 cm_severity default_sev,
                                                 uint32_t group_id,
                                                 bool is_extension) {
    // Rule 5: NOTE/REMARK/FATAL/ICE are never re-graded by -W*.
    if (default_sev == CM_SEV_NOTE || default_sev == CM_SEV_REMARK ||
        default_sev == CM_SEV_FATAL || default_sev == CM_SEV_ICE) {
        return default_sev;
    }

    cm_severity sev = default_sev;
    const cm_diag_group_state *g =
        &p->groups[group_id < CM_DIAG_POLICY_MAX_GROUPS ? group_id : 0];

    // Rule 4: extension diagnostics escalate under -pedantic[-errors].
    if (is_extension) {
        if (p->pedantic_errors) sev = CM_SEV_ERROR;
        else if (p->pedantic && sev < CM_SEV_WARNING) sev = CM_SEV_WARNING;
    }

    // Below applies to warnings only; errors/ignored pass through (except the
    // extension escalation above may have produced an error already).
    if (sev == CM_SEV_WARNING) {
        // Rule 2: a disabled group -> IGNORED.
        if (group_id != 0 && g->enabled_set && !g->enabled) {
            return CM_SEV_IGNORED;
        }
        // Rule 1: -w forces every warning to IGNORED.
        if (p->w_off) return CM_SEV_IGNORED;

        // Rule 3: -Werror / -Werror=group promote active warnings to errors,
        // unless -Wno-error=group exempts this group.
        bool promote = p->werror_all || g->werror;
        if (promote && !g->wno_error) return CM_SEV_ERROR;
    }
    return sev;
}

// --- Engine -----------------------------------------------------------------

[[nodiscard]] cm_status cm_diag_engine_init(cm_diag_engine *e,
                                            const cm_diag_engine_cfg *cfg) {
#ifdef CM_DBG_DIAG
    if (e == nullptr) return (cm_status)101;
    if (cfg == nullptr) return (cm_status)102;
    if (cfg->arena == nullptr) return (cm_status)103;
#endif
    if (e == nullptr || cfg == nullptr) return CM_ERR_INVALID_ARG;
    if (cfg->arena == nullptr) return CM_ERR_INVALID_ARG;
    *e = (cm_diag_engine){0};
    e->arena       = cfg->arena;
    e->srcmgr      = cfg->srcmgr;
    e->sink        = cfg->sink;
    e->policy      = cfg->policy;
    e->error_limit = cfg->error_limit;
    return CM_OK;
}

[[nodiscard]] cm_diag_builder cm_diag_engine_begin(cm_diag_engine *e,
                                                   cm_severity default_sev,
                                                   uint32_t diag_id,
                                                   uint32_t group_id,
                                                   bool is_extension,
                                                   cm_loc primary,
                                                   cm_strview message) {
    cm_severity sev = cm_diag_policy_resolve(&e->policy, default_sev,
                                             group_id, is_extension);
    cm_diag_builder b = cm_diag_builder_init(e->arena, sev, diag_id, group_id,
                                             primary, message);
    b.diag.is_extension = is_extension;
    return b;
}

// Reached-the-limit summary note (docs/03 §5.5).
static void cm_announce_limit(cm_diag_engine *e) {
    if (e->limit_announced) return;
    e->limit_announced = true;
    cm_diag note = {0};
    note.severity = CM_SEV_NOTE;
    note.primary  = CM_LOC_NONE;
    note.message  = CM_SV("further errors suppressed (error limit reached)");
    if (e->sink.emit) e->sink.emit(e->sink.ctx, &note);
}

[[nodiscard]] cm_status cm_diag_engine_emit_record(cm_diag_engine *e,
                                                   const cm_diag *d) {
    if (e == nullptr || d == nullptr) return CM_ERR_INVALID_ARG;
    if (d->severity == CM_SEV_IGNORED) return CM_OK;   // dropped pre-format

    if (d->severity == CM_SEV_ERROR || d->severity == CM_SEV_ICE) {
        if (e->error_limit != 0 && e->error_count >= e->error_limit) {
            cm_announce_limit(e);
            return CM_OK;   // over limit: drop silently after the summary
        }
        e->error_count += 1;
    } else if (d->severity == CM_SEV_WARNING) {
        e->warning_count += 1;
    } else if (d->severity == CM_SEV_FATAL) {
        e->has_fatal = true;
    }

    if (e->sink.emit) e->sink.emit(e->sink.ctx, d);
    return CM_OK;
}

[[nodiscard]] cm_status cm_diag_engine_emit(cm_diag_engine *e,
                                            cm_diag_builder *b) {
    if (e == nullptr || b == nullptr) return CM_ERR_INVALID_ARG;
    cm_diag rec;
    CM_TRY(cm_diag_builder_finish(b, &rec));
    if (rec.severity == CM_SEV_IGNORED) return CM_OK;
    return cm_diag_engine_emit_record(e, &rec);
}

void cm_diag_engine_flush(cm_diag_engine *e) {
    if (e->sink.flush) e->sink.flush(e->sink.ctx);
}

[[nodiscard]] unsigned cm_diag_error_count(const cm_diag_engine *e) {
    return e->error_count;
}
[[nodiscard]] unsigned cm_diag_warning_count(const cm_diag_engine *e) {
    return e->warning_count;
}
[[nodiscard]] bool cm_diag_has_fatal(const cm_diag_engine *e) {
    return e->has_fatal;
}

// --- Deterministic ordering (docs/03 §5.4) ----------------------------------

[[nodiscard]] int cm_diag_order_cmp(const cm_srcmgr *sm,
                                    const cm_diag *a, const cm_diag *b) {
    // Without a srcmgr we cannot resolve file/line/col; fall back to loc.raw
    // (dense lex order, §3.1) then diag_id. This is still a total stable order.
    if (sm != nullptr) {
        cm_pos pa = cm_srcmgr_presumed(sm, a->primary);
        cm_pos pb = cm_srcmgr_presumed(sm, b->primary);
        // Spec key (docs/03 §5.4): (presumed file, line, col, loc.raw, diag_id).
        // The srcmgr exposes the presumed *name* rather than a numeric file index,
        // so we order files by a deterministic, locale-free byte compare of the
        // presumed filename (never strcoll). This makes multi-file output group
        // by file as the spec requires; line/col then break within a file.
        const char *fa = pa.filename ? pa.filename : "";
        const char *fb = pb.filename ? pb.filename : "";
        for (size_t i = 0;; ++i) {
            unsigned char ca = (unsigned char)fa[i];
            unsigned char cb = (unsigned char)fb[i];
            if (ca != cb) return ca < cb ? -1 : 1;
            if (ca == '\0') break;
        }
        if (pa.line != pb.line) return pa.line < pb.line ? -1 : 1;
        if (pa.col  != pb.col)  return pa.col  < pb.col  ? -1 : 1;
    }
    if (a->primary.raw != b->primary.raw) {
        return a->primary.raw < b->primary.raw ? -1 : 1;
    }
    if (a->diag_id != b->diag_id) {
        return a->diag_id < b->diag_id ? -1 : 1;
    }
    return 0;
}

// --- Collect sink -----------------------------------------------------------

struct cm_diag_collector {
    cm_arena        *arena;
    const cm_srcmgr *srcmgr;     // for the sort key (may be null)
    cm_vec           recs;       // of cm_diag (copied records)
    const cm_diag   *sorted;     // arena array after flush
    size_t           sorted_n;
};

// Deep-equal for exact-duplicate dedup. Compares the fields that define identity
// for a user-visible diagnostic; arena pointers themselves are not compared.
static bool cm_diag_same(const cm_diag *a, const cm_diag *b) {
    if (a->severity != b->severity) return false;
    if (a->diag_id  != b->diag_id)  return false;
    if (a->group_id != b->group_id) return false;
    if (a->primary.raw != b->primary.raw) return false;
    if (a->message.len != b->message.len) return false;
    for (size_t i = 0; i < a->message.len; ++i) {
        if (a->message.ptr[i] != b->message.ptr[i]) return false;
    }
    return true;
}

static void cm_collect_emit(void *ctx, const cm_diag *d) {
    cm_diag_collector *c = (cm_diag_collector *)ctx;
    // Dedup exact duplicates (docs/03 §5: collect sink dedups).
    for (size_t i = 0; i < c->recs.len; ++i) {
        const cm_diag *e = (const cm_diag *)cm_vec_at(&c->recs, i);
        if (cm_diag_same(e, d)) return;
    }
    cm_vec_push_value(&c->recs, d);
}

// Stable-sort comparator. ctx carries the srcmgr (may be null).
static int cm_collect_cmp(const void *pa, const void *pb, void *ctx) {
    const cm_srcmgr *sm = (const cm_srcmgr *)ctx;
    return cm_diag_order_cmp(sm, (const cm_diag *)pa, (const cm_diag *)pb);
}

static void cm_collect_flush(void *ctx) {
    cm_diag_collector *c = (cm_diag_collector *)ctx;
    // Stable sort by the deterministic order key (docs/03 §5.4). The srcmgr is
    // captured in the collector so the comparator can resolve line/col.
    (void)cm_vec_sort(&c->recs, cm_collect_cmp, (void *)c->srcmgr);
    // Publish a stable arena array view.
    size_t n = c->recs.len;
    cm_diag *arr = nullptr;
    if (n != 0) {
        arr = (cm_diag *)cm_arena_alloc(c->arena, n * sizeof(cm_diag),
                                        alignof(cm_diag));
        for (size_t i = 0; i < n; ++i) {
            arr[i] = *(const cm_diag *)cm_vec_at(&c->recs, i);
        }
    }
    c->sorted   = arr;
    c->sorted_n = n;
}

[[nodiscard]] cm_diag_collector *cm_diag_collector_create(cm_arena *arena,
                                                          const cm_srcmgr *srcmgr) {
    if (arena == nullptr) return nullptr;
    cm_diag_collector *c =
        (cm_diag_collector *)cm_arena_alloc(arena, sizeof(cm_diag_collector),
                                            alignof(cm_diag_collector));
    c->arena    = arena;
    c->srcmgr   = srcmgr;
    c->sorted   = nullptr;
    c->sorted_n = 0;
    cm_vec_init(&c->recs, sizeof(cm_diag), arena);
    return c;
}

[[nodiscard]] cm_diag_sink cm_diag_collector_sink(cm_diag_collector *c) {
    return (cm_diag_sink){
        .emit  = cm_collect_emit,
        .flush = cm_collect_flush,
        .ctx   = c,
    };
}

void cm_diag_collector_sorted(cm_diag_collector *c,
                              const cm_diag **out, size_t *out_count) {
    if (out)       *out       = c->sorted;
    if (out_count) *out_count = c->sorted_n;
}
