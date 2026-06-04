// cm_globaldce.c — global dead-code elimination / internalize (docs/06 §6.10,
// MODULE pass). Removes unreferenced INTERNAL/PRIVATE functions (post-inline
// cleanup; LTO-critical, §12). CORRECTNESS-FIRST + deterministic:
//
//   * Roots are every function with externally-visible linkage (external, weak,
//     common, linkonce, appending) — they may be called from outside the module
//     and must never be removed.
//   * A function is "referenced" if any instruction operand anywhere in the
//     module, or any global initializer, is a GLOBAL value naming it (covers
//     direct calls and address-taken uses).
//   * Reachability is closed to a fixpoint over the (operand-derived) call/use
//     graph; any INTERNAL/PRIVATE function never reached is dead and unlinked
//     from the module function list. External *declarations* (no body) are left
//     alone (the linker resolves them).
//
// We never remove a definition that is still referenced, so this cannot change
// observable behavior. Deterministic: functions visited in module order, blocks/
// insts in IR order, no hash iteration.
#include <string.h>

#include "cm_analysis.h"
#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_pass.h"
#include "cm_passes.h"

static bool linkage_is_external(cm_linkage l) {
    switch (l) {
        case CM_LINK_EXTERNAL: case CM_LINK_WEAK: case CM_LINK_COMMON:
        case CM_LINK_LINKONCE: case CM_LINK_APPENDING:
            return true;          // visible / preemptible outside this module
        case CM_LINK_INTERNAL: case CM_LINK_PRIVATE:
            return false;         // module-local: removable if unreferenced
    }
    return true;                  // unknown => conservative (keep)
}

// Find the function a GLOBAL value names (by symbol), or null.
static cm_func *func_for_global(cm_module *m, const cm_value *v) {
    if (!v || cm_value_kind(v) != CM_VAL_GLOBAL || !v->name) return nullptr;
    for (cm_func *f = m->funcs; f; f = f->next)
        if (f->name && strcmp(f->name, v->name) == 0) return f;
    return nullptr;
}

cm_pass_result cm_pass_globaldce_run(cm_pass_ctx *ctx, cm_module *m) {
    (void)cm_pm_get_module_analysis(ctx, CM_AN_CALLGRAPH, m);  // declared dep (§7)

    // Enumerate functions into a dense array with a stable index for marking.
    uint32_t nf = 0;
    for (cm_func *f = m->funcs; f; f = f->next) nf++;
    if (nf == 0) return cm_unchanged();

    cm_func **fs = CM_ARENA_NEW_N(ctx->arena, cm_func *, nf);
    bool     *live = CM_ARENA_NEW_N(ctx->arena, bool, nf);
    uint32_t  idx = 0;
    for (cm_func *f = m->funcs; f; f = f->next) { fs[idx] = f; live[idx] = false; idx++; }

    // index lookup helper (linear; nf is small, deterministic).
    // Seed roots: external-visible functions, all declarations, and any function
    // forced live by __attribute__((used)) or placed into a custom section
    // (slice 3b — the kernel relies on __init/__exit etc. surviving even when
    // unreferenced; the linker gathers them by section).
    for (uint32_t i = 0; i < nf; i++)
        if (!fs[i]->is_definition || linkage_is_external(fs[i]->linkage) ||
            fs[i]->used || fs[i]->section != nullptr)
            live[i] = true;

    // Global initializers may reference functions (address-taken in data).
    for (cm_global *g = m->globals; g; g = g->next) {
        cm_func *r = func_for_global(m, g->init);
        if (r) for (uint32_t i = 0; i < nf; i++) if (fs[i] == r) { live[i] = true; break; }
    }

    // Fixpoint: a live function's body references mark their targets live.
    bool changed_mark = true;
    while (changed_mark) {
        changed_mark = false;
        for (uint32_t i = 0; i < nf; i++) {
            if (!live[i] || !fs[i]->is_definition) continue;
            cm_func *f = fs[i];
            for (uint32_t bi = 0; bi < f->nblocks; bi++)
                for (cm_inst *in = f->blocks[bi]->first; in; in = in->next)
                    for (uint32_t o = 0; o < in->num_operands; o++) {
                        cm_func *r = func_for_global(m, in->operands[o]);
                        if (!r) continue;
                        for (uint32_t k = 0; k < nf; k++)
                            if (fs[k] == r && !live[k]) {
                                live[k] = true; changed_mark = true; break;
                            }
                    }
        }
    }

    // Remove dead internal definitions: rebuild the module function list keeping
    // only live entries (preserves original module order among survivors).
    cm_func *new_head = nullptr, *new_tail = nullptr;
    bool removed = false;
    for (uint32_t i = 0; i < nf; i++) {
        cm_func *f = fs[i];
        if (!live[i]) { removed = true; continue; }   // drop dead internal def
        f->next = nullptr;
        if (new_tail) new_tail->next = f; else new_head = f;
        new_tail = f;
    }
    if (!removed) return cm_unchanged();
    m->funcs = new_head;
    m->funcs_last = new_tail;

    return (cm_pass_result){ .changed = true, .preserved = CM_AN_NONE };
}
