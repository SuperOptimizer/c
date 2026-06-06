// cm_pgo.c — instrumentation-based PGO (O7 / -Omax X7). See cm_pgo.h.
//
// DESIGN
// ------
// GENERATE: after lowering+verify, we walk every defined function and assign each
// basic block a GLOBAL counter index (dense, in module function order then block
// order — deterministic). One module-global i64 array holds all counters and is
// zero-initialized (lands in .bss). At each block's HEAD we splice
//     g  = gep i64, &counters[idx]
//     t  = load i64, g
//     t2 = add i64 t, 1
//     store i64 t2, g
// which is side-effect-only: it never changes any program value, so the
// instrumented program computes identical results (just slower) — the milestone's
// correctness mandate. A call to the cmlibc runtime `__cm_pgo_register(modname,
// counters, nslots, names_blob)` is spliced at the top of `main`; the runtime
// records the table and an atexit hook dumps it.
//
// PROFILE FORMAT (deterministic text, line-oriented):
//     cmpgo 1
//     M <module-name>
//     F <function-name> <entry-count> <nblocks>
//     B <block-id> <count>
//     ...
// One M per module, each followed by its F/B records. Keyed by module+function+
// block-id so a recompile of the same source maps counts back 1:1.
//
// USE: cm_pgo_func_weights() parses that file (once, cached) and returns the
// per-block counts for a function, indexed by block->id. Consumers (block layout,
// inline bias) read it. Block ids are stable across the generate/use compiles
// because both lower the SAME source at the SAME -O level and we key on the
// post-lowering ids (instrumentation/weighting both happen right after lowering,
// before any id-perturbing pass).
//
// All of this is INERT unless CM_PGO_GEN / CM_PGO_USE is set: cm_pgo_instrument()
// and the weight reader early-return, so default codegen is byte-identical.
#include "cm_pgo.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cm_arena.h"
#include "cm_bytesink.h"
#include "cm_irbuilder.h"
#include "cm_opt_cfg.h"

// ---------------------------------------------------------------------------
// Mode detection (env-driven, cached — mirrors the CM_INLINE_THRESHOLD idiom so
// it is runtime-selectable without touching the compile seam or the driver).
// ---------------------------------------------------------------------------
bool cm_pgo_gen_enabled(void) {
    static int cached = -1;   // -1 = unknown, 0 = off, 1 = on
    if (cached < 0) {
        const char *e = getenv("CM_PGO_GEN");
        cached = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    return cached == 1;
}

const char *cm_pgo_use_path(void) {
    static const char *cached = nullptr;
    static bool init = false;
    if (!init) {
        init = true;
        const char *e = getenv("CM_PGO_USE");
        cached = (e && e[0]) ? e : nullptr;
    }
    return cached;
}

static const char *pgo_module_name(const cm_module *m) {
    // The driver compiles one TU per module; we key the profile on the first
    // defined function's symbol as a stable per-module anchor. Falls back to a
    // literal when a module has no defined functions (nothing to instrument).
    for (const cm_func *f = m->funcs; f; f = f->next)
        if (f->is_definition && f->name) return f->name;
    return "module";
}

// Build a callee VALUE for an existing function (a CM_VAL_GLOBAL named after the
// function, exactly like the lowerer's cm_func_ref). isel resolves the call
// target by this name back to the function symbol.
static const cm_value *pgo_func_callee(cm_module *m, cm_func *f) {
    cm_global *stub = cm_arena_alloc(m->arena, sizeof *stub, alignof(cm_global));
    *stub = (cm_global){ .module = m, .name = f->name, .type = f->type,
                         .linkage = f->linkage };
    return cm_global_ref(m, stub);
}

// ===========================================================================
// GENERATE
// ===========================================================================
static uint32_t count_blocks(const cm_module *m) {
    uint32_t n = 0;
    for (const cm_func *f = m->funcs; f; f = f->next)
        if (f->is_definition) n += f->nblocks;
    return n;
}

// Move instruction `i` to sit before `orig_first` (the block's original head),
// landing the instrumentation ahead of the block's real code. Safe: a well-formed
// block always has at least a terminator as a non-null orig_first.
static void move_to_head(cm_inst *i, cm_inst *orig_first) {
    if (i == orig_first || orig_first == nullptr) return;
    cm_optcfg_move_before(i, orig_first);
}

// Splice "counters[idx]++" at the head of block `b`. Pure side effect: it reads
// and writes only the dedicated counter slot, never a program value.
static void emit_counter_bump(cm_module *m, cm_block *b,
                              const cm_value *counters_ptr,
                              const cm_type *i64, uint32_t idx) {
    cm_inst *orig_first = b->first;   // capture BEFORE we append

    cm_builder *bld = cm_builder_new(b->parent);
    cm_builder_set_insert(bld, b);    // appends at end of block

    // VOLATILE load/store: counters run BEFORE the optimization pipeline (so the
    // use-side can key on the same pre-opt block ids), and volatile makes them
    // barriers the optimizer (mem2reg/gvn/dse/licm/dce) must never elide, reorder,
    // or coalesce — the increment survives -O3 unchanged. Counters live in a
    // dedicated global, so this barrier does not pessimize program memory.
    const cm_value *idxc = cm_const_int_u64(m, i64, idx);
    const cm_value *gep  = cm_build_gep(bld, i64, counters_ptr, &idxc, 1u, 0);
    const cm_value *cur  = cm_build_load(bld, i64, gep, 8u, CM_FLAG_VOLATILE);
    const cm_value *inc  = cm_build_add(bld, cur, cm_const_int_u64(m, i64, 1u), 0);
    cm_build_store(bld, inc, gep, 8u, CM_FLAG_VOLATILE);

    // We appended four instructions at the end (gep, load, add, store). Move them
    // to the front, preserving order, so they run before the block's real code.
    cm_inst *store = b->last;
    cm_inst *add   = store ? store->prev : nullptr;
    cm_inst *load  = add   ? add->prev   : nullptr;
    cm_inst *gepi  = load  ? load->prev  : nullptr;
    if (!gepi) return;   // defensive; should not happen
    move_to_head(gepi,  orig_first);
    move_to_head(load,  orig_first);
    move_to_head(add,   orig_first);
    move_to_head(store, orig_first);
}

bool cm_pgo_instrument(cm_module *m) {
    if (!m || !cm_pgo_gen_enabled()) return false;

    uint32_t nslots = count_blocks(m);
    if (nslots == 0) return false;

    const cm_type *i64  = cm_ty_int(m, 64);
    const cm_type *i8   = cm_ty_int(m, 8);
    const cm_type *i64p = cm_ty_ptr(m, 0);
    const cm_type *arr  = cm_ty_array(m, i64, nslots);

    // Module-global counter array (zero-init -> .bss). INTERNAL: each TU owns its
    // counters; the runtime aggregates per registration.
    cm_global *counters = cm_global_create(m, "__cm_pgo_counters", arr,
                                           CM_LINK_INTERNAL, false);
    counters->align = 8u;
    const cm_value *counters_ptr = cm_global_ref(m, counters);

    // Assign dense slots (function order, block order) and instrument.
    uint32_t slot = 0;
    cm_func *main_fn = nullptr;
    for (cm_func *f = m->funcs; f; f = f->next) {
        if (!f->is_definition) continue;
        if (f->name && strcmp(f->name, "main") == 0) main_fn = f;
        for (uint32_t bi = 0; bi < f->nblocks; bi++)
            emit_counter_bump(m, f->blocks[bi], counters_ptr, i64, slot++);
    }

    // Registration call at main's entry. Without a main in this TU we still emit
    // counters (a future link of the program's main TU will register them); but
    // the common single-file program has main here, so we register directly.
    if (main_fn && main_fn->nblocks > 0) {
        // Names blob: "<fnname> <base-slot> <nblocks>\n" per defined function.
        cm_bytes blob; cm_bytes_init(&blob, m->arena);
        char line[160];
        uint32_t base = 0;
        for (cm_func *f = m->funcs; f; f = f->next) {
            if (!f->is_definition) continue;
            int n = snprintf(line, sizeof line, "%s %u %u\n",
                             f->name ? f->name : "?", base, f->nblocks);
            cm_bytes_write(&blob, (const uint8_t *)line, (size_t)n);
            base += f->nblocks;
        }
        cm_bytes_write(&blob, (const uint8_t *)"\0", 1);  // NUL terminate

        const cm_type *barr = cm_ty_array(m, i8, (uint64_t)blob.len);
        cm_global *blobg = cm_global_create(m, "__cm_pgo_names", barr,
                                            CM_LINK_INTERNAL, true);
        blobg->align = 1u;
        blobg->init_bytes = blob.data;
        blobg->init_len = blob.len;
        const cm_value *blob_ptr = cm_global_ref(m, blobg);

        const char *mn = pgo_module_name(m);
        size_t mnlen = strlen(mn) + 1;
        const cm_type *mnarr = cm_ty_array(m, i8, (uint64_t)mnlen);
        cm_global *mng = cm_global_create(m, "__cm_pgo_modname", mnarr,
                                          CM_LINK_INTERNAL, true);
        mng->align = 1u;
        mng->init_bytes = (const uint8_t *)mn;
        mng->init_len = mnlen;
        const cm_value *mn_ptr = cm_global_ref(m, mng);

        // void __cm_pgo_register(i8* modname, i64* counters, i64 nslots, i8* blob)
        const cm_type *params[4] = { i64p, i64p, i64, i64p };
        const cm_type *regty = cm_ty_func(m, cm_ty_void(m), params, 4u, false);
        cm_func *regfn = nullptr;
        for (cm_func *f = m->funcs; f; f = f->next)
            if (f->name && strcmp(f->name, "__cm_pgo_register") == 0) { regfn = f; break; }
        if (!regfn)
            regfn = cm_func_create(m, "__cm_pgo_register", regty,
                                   CM_LINK_EXTERNAL, false);
        const cm_value *callee = pgo_func_callee(m, regfn);

        cm_block *entry = main_fn->blocks[0];
        cm_inst *orig_first = entry->first;   // BEFORE appending the call
        cm_builder *bld = cm_builder_new(main_fn);
        cm_builder_set_insert(bld, entry);
        const cm_value *args[4] = {
            mn_ptr, counters_ptr, cm_const_int_u64(m, i64, nslots), blob_ptr };
        (void)cm_build_call(bld, regty, callee, args, 4u, nullptr);
        // Move the just-appended call to the entry head (before original code,
        // and before the counter-bump we may have spliced for the entry block —
        // ordering among side-effect-free counter ops and the register call is
        // immaterial to correctness).
        move_to_head(entry->last, orig_first);
    }

    return true;
}

// ===========================================================================
// USE — profile reader + per-block weights
// ===========================================================================
// Parsed profile: a flat list of (module, function, block-id, count). Kept simple
// and linear; profiles are small (one entry per block). Parsed once, cached.
typedef struct pgo_entry {
    const char *module;
    const char *func;
    uint32_t    block_id;
    uint64_t    count;
    uint64_t    entry_count;   // the function's entry-block count (F record)
} pgo_entry;

typedef struct pgo_db {
    bool       loaded;
    bool       ok;
    pgo_entry *ents;
    uint32_t   n;
    cm_arena  *arena;
} pgo_db;

static pgo_db g_db = { 0 };

// Load + parse the profile file once. Lines: "M name" / "F name ec nb" / "B id c".
static void pgo_db_load(void) {
    if (g_db.loaded) return;
    g_db.loaded = true;
    const char *path = cm_pgo_use_path();
    if (!path) return;

    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    g_db.arena = cm_arena_create(0);
    cm_arena *a = g_db.arena;

    // Read whole file.
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    if (sz < 0) { fclose(fp); return; }
    fseek(fp, 0, SEEK_SET);
    char *buf = cm_arena_alloc(a, (size_t)sz + 1, 1);
    size_t got = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[got] = '\0';

    // Pass 1: count B records for sizing.
    uint32_t cap = 0;
    for (char *p = buf; *p; ) {
        if (*p == 'B') cap++;
        while (*p && *p != '\n') p++;
        if (*p) p++;
    }
    g_db.ents = cap ? cm_arena_alloc(a, cap * sizeof(pgo_entry), alignof(pgo_entry)) : nullptr;

    const char *cur_mod = "module";
    const char *cur_fn = "?";
    uint64_t cur_entry = 0;
    for (char *p = buf; *p; ) {
        char *line = p;
        while (*p && *p != '\n') p++;
        char saved = *p; *p = '\0';
        if (line[0] == 'M') {
            char *s = line + 1; while (*s == ' ') s++;
            cur_mod = cm_arena_strdup(a, s);
        } else if (line[0] == 'F') {
            // F <name> <entry> <nblocks>
            char *s = line + 1; while (*s == ' ') s++;
            char *name = s;
            while (*s && *s != ' ') s++;
            if (*s) { *s = '\0'; s++; }
            cur_fn = cm_arena_strdup(a, name);
            cur_entry = strtoull(s, &s, 10);
        } else if (line[0] == 'B' && g_db.ents) {
            char *s = line + 1;
            uint32_t id = (uint32_t)strtoul(s, &s, 10);
            uint64_t c  = strtoull(s, &s, 10);
            pgo_entry *e = &g_db.ents[g_db.n++];
            e->module = cur_mod; e->func = cur_fn;
            e->block_id = id; e->count = c; e->entry_count = cur_entry;
        }
        *p = saved;
        if (*p) p++;
    }
    g_db.ok = true;
}

bool cm_pgo_func_weights(cm_module *m, cm_func *f, cm_pgo_weights *w) {
    *w = (cm_pgo_weights){ 0 };
    if (!cm_pgo_use_path() || !f || !f->is_definition || !f->name) return false;
    pgo_db_load();
    if (!g_db.ok || !g_db.ents) return false;

    // Find the matching function's B entries (match by function name; module name
    // is advisory — the profile may have been produced by the same source).
    // Determine max block id present for this function to size the table.
    uint32_t maxid = 0; bool found = false; uint64_t entry_count = 0;
    for (uint32_t i = 0; i < g_db.n; i++) {
        if (strcmp(g_db.ents[i].func, f->name) != 0) continue;
        found = true;
        if (g_db.ents[i].block_id > maxid) maxid = g_db.ents[i].block_id;
        entry_count = g_db.ents[i].entry_count;
    }
    if (!found) return false;

    // Also size against the function's actual blocks (defensive).
    for (uint32_t bi = 0; bi < f->nblocks; bi++)
        if (f->blocks[bi]->id > maxid) maxid = f->blocks[bi]->id;

    uint32_t n = maxid + 1;
    uint64_t *cnt = cm_arena_alloc(m->arena, n * sizeof(uint64_t), alignof(uint64_t));
    memset(cnt, 0, n * sizeof(uint64_t));
    uint64_t maxc = 0;
    for (uint32_t i = 0; i < g_db.n; i++) {
        if (strcmp(g_db.ents[i].func, f->name) != 0) continue;
        uint32_t id = g_db.ents[i].block_id;
        if (id < n) {
            cnt[id] = g_db.ents[i].count;
            if (cnt[id] > maxc) maxc = cnt[id];
        }
    }
    w->count = cnt; w->n = n; w->func_entry = entry_count;
    w->max_count = maxc; w->valid = true;
    return true;
}

// HOT: count is >= 1/8 of the function's hottest block (and nonzero). COLD: zero.
// These thresholds are deliberately simple for v1 — enough to drive layout and
// inline bias from real counts.
bool cm_pgo_block_is_hot(const cm_pgo_weights *w, const cm_block *b) {
    if (!w || !w->valid || b->id >= w->n || w->max_count == 0) return false;
    uint64_t c = w->count[b->id];
    return c > 0 && c * 8u >= w->max_count;
}

bool cm_pgo_block_is_cold(const cm_pgo_weights *w, const cm_block *b) {
    if (!w || !w->valid || b->id >= w->n) return false;
    return w->count[b->id] == 0;
}

// ===========================================================================
// USE — module-level application (CONSUMER 1: hot/cold function classification).
// Sets cm_func.hot / cm_func.cold from MEASURED counts so downstream consumers
// (the inline-bias in cm_inline.c; future backend .text.hot/.unlikely placement)
// act on real profile data. INERT unless CM_PGO_USE is set. Returns true if it
// changed any flag. Idempotent. Runs BEFORE the opt pipeline, so f->hot/f->cold
// are stable across the block renumbering the pipeline performs (unlike raw
// block ids — which is why the inliner keys on f->hot, not per-block lookups).
//
// HOT  = the function contains a hot REGION: its hottest measured block is a
//        large fraction (>=1/16) of the module's hottest block. This captures a
//        function whose *body* runs a lot (e.g. a loop) even if it is entered
//        once — exactly the case that should bias inlining into it.
// COLD = the function was never entered in the profiled run.
// ===========================================================================
bool cm_pgo_apply(cm_module *m) {
    if (!m || !cm_pgo_use_path()) return false;
    pgo_db_load();
    if (!g_db.ok || !g_db.ents) return false;

    // Module-wide hottest single block count.
    uint64_t module_max = 0;
    for (cm_func *f = m->funcs; f; f = f->next) {
        if (!f->is_definition) continue;
        cm_pgo_weights w;
        if (cm_pgo_func_weights(m, f, &w) && w.max_count > module_max)
            module_max = w.max_count;
    }
    if (module_max == 0) return false;

    bool changed = false;
    for (cm_func *f = m->funcs; f; f = f->next) {
        if (!f->is_definition) continue;
        cm_pgo_weights w;
        if (!cm_pgo_func_weights(m, f, &w)) continue;
        bool hot  = w.max_count > 0 && w.max_count * 16u >= module_max;
        bool cold = w.func_entry == 0;
        if (hot  && !f->hot)  { f->hot  = true;  changed = true; }
        if (cold && !f->cold) { f->cold = true;  changed = true; }
    }
    return changed;
}
