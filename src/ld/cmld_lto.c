// cmld_lto.c — FULL (monolithic) LTO: merge CMIR blobs -> whole-program opt ->
// native object. The CMIR side of the seam (see cmld_lto.h). Includes cm_ir.h /
// the optimizer / the integrated emitter's CMIR side; NEVER cm_object.h.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cmld_lto.h"

#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_irserial.h"
#include "cm_irverify.h"
#include "cm_pipeline.h"
#include "cm_objemit.h"
#include "cm_target.h"

// From cm_opt_util.c (declared in cm_opt_internal.h, which we do NOT include
// here to avoid dragging opt-internal headers into the LTO seam TU). Rewrites
// every use of `old_v` to `new_v` across one function body. Used by the IPCP
// pass below to splice a proven constant in for a parameter SSA value.
void cm_opt_replace_all_uses(cm_func *f, const cm_value *old_v,
                             const cm_value *new_v);

// ---------------------------------------------------------------------------
// Symbol resolution on the merged module (deterministic, single pass in the
// stable merge order established by the caller).
//
// After a naive append-merge the combined module may carry, for one external
// name: several declarations and at most one (ODR) definition. We resolve in
// IR-list order (= module-merge order = caller's stable input order):
//   * EXTERNAL/WEAK funcs+globals: keep ONE record per name — the first
//     definition if any, else the first declaration — and unlink every other
//     same-name record so exactly one symbol is emitted; references resolve by
//     name to the survivor. Two strong definitions are an ODR error.
//   * INTERNAL/PRIVATE funcs+globals: their cross-TU collisions are already made
//     unique during merge by the deserializer's per-blob local renaming
//     (cm_ir_deserialize_into's local_tag), which is the only point at which a
//     reference can be attributed to its originating contribution. So this pass
//     leaves file-local symbols untouched.
// ---------------------------------------------------------------------------

static bool name_eq(const char *a, const char *b) {
    return a && b && strcmp(a, b) == 0;
}

static bool link_is_local(cm_linkage l) {
    return l == CM_LINK_INTERNAL || l == CM_LINK_PRIVATE;
}

// Unlink a redundant function/global DECLARATION record from the module list so
// it does not emit a spurious (undef) symbol. References resolve by name to the
// surviving definition, so dropping the duplicate record is safe.
static void unlink_func(cm_module *m, cm_func *prev, cm_func *f) {
    if (prev) prev->next = f->next; else m->funcs = f->next;
    if (m->funcs_last == f) m->funcs_last = prev;
}
static void unlink_global(cm_module *m, cm_global *prev, cm_global *g) {
    if (prev) prev->next = g->next; else m->globals = g->next;
    if (m->globals_last == g) m->globals_last = prev;
}

// Resolve cross-module symbols on the merged module. Returns CM_OK or
// CM_ERR_VERIFY on an ODR clash (two strong defs of one external name).
static cm_status resolve_symbols(cm_module *m) {
    // --- external functions: ODR + drop redundant declarations ------------
    // Keep at most ONE record per external name: the (first) definition if any,
    // else the first declaration. Unlink every other same-name record so exactly
    // one symbol is emitted; references resolve by name to the survivor. Two
    // strong definitions are an ODR error. Two passes: (1) per record, choose to
    // unlink it if an earlier kept record carries the same name; the chosen
    // "keeper" for a name is the earliest definition, or the earliest record.
    for (cm_func *f = m->funcs; f; f = f->next) {
        if (link_is_local(f->linkage) || !f->name || !f->name[0]) continue;
        // Find the keeper for f->name among all external records: prefer the
        // first definition; else the first record. (Deterministic: list order.)
        cm_func *keeper = nullptr;
        for (cm_func *g = m->funcs; g; g = g->next) {
            if (link_is_local(g->linkage) || !name_eq(f->name, g->name)) continue;
            if (!keeper) keeper = g;
            else if (!keeper->is_definition && g->is_definition) keeper = g;
            else if (keeper->is_definition && g->is_definition &&
                     keeper->linkage != CM_LINK_WEAK && g->linkage != CM_LINK_WEAK) {
                fprintf(stderr, "cmld: LTO: multiple definition of '%s'\n",
                        f->name ? f->name : "?");
                return CM_ERR_VERIFY;
            }
        }
        (void)keeper;
    }
    // Unlink all non-keeper external records (one walk with a prev cursor).
    {
        cm_func *prev = nullptr;
        for (cm_func *f = m->funcs; f; ) {
            cm_func *fn = f->next;
            if (link_is_local(f->linkage) || !f->name || !f->name[0]) { prev = f; f = fn; continue; }
            cm_func *keeper = nullptr;
            for (cm_func *g = m->funcs; g; g = g->next) {
                if (link_is_local(g->linkage) || !name_eq(f->name, g->name)) continue;
                if (!keeper) keeper = g;
                else if (!keeper->is_definition && g->is_definition) keeper = g;
            }
            if (keeper && keeper != f) { unlink_func(m, prev, f); f = fn; continue; }
            prev = f; f = fn;
        }
    }

    // --- external globals: ODR + drop redundant declarations ---------------
    {
        // ODR check first.
        for (cm_global *gl = m->globals; gl; gl = gl->next) {
            if (link_is_local(gl->linkage) || gl->is_declaration) continue;
            if (gl->linkage == CM_LINK_WEAK || gl->linkage == CM_LINK_COMMON) continue;
            for (cm_global *h = gl->next; h; h = h->next) {
                if (link_is_local(h->linkage) || h->is_declaration) continue;
                if (!name_eq(gl->name, h->name)) continue;
                if (h->linkage == CM_LINK_WEAK || h->linkage == CM_LINK_COMMON) continue;
                fprintf(stderr, "cmld: LTO: multiple definition of '%s'\n",
                        gl->name ? gl->name : "?");
                return CM_ERR_VERIFY;
            }
        }
        cm_global *prev = nullptr;
        for (cm_global *gl = m->globals; gl; ) {
            cm_global *gn = gl->next;
            if (link_is_local(gl->linkage) || !gl->name || !gl->name[0]) { prev = gl; gl = gn; continue; }
            cm_global *keeper = nullptr;
            for (cm_global *h = m->globals; h; h = h->next) {
                if (link_is_local(h->linkage) || !name_eq(gl->name, h->name)) continue;
                if (!keeper) keeper = h;
                else if (keeper->is_declaration && !h->is_declaration) keeper = h;
            }
            if (keeper && keeper != gl) { unlink_global(m, prev, gl); gl = gn; continue; }
            prev = gl; gl = gn;
        }
    }

    // Internal-symbol (file-static) collision avoidance is handled DURING merge
    // by the deserializer's per-blob local renaming (cm_ir_deserialize_into's
    // local_tag), which renames both the records AND the references self-
    // consistently within each blob — the only place the two can be attributed
    // to the same contribution. So nothing further is needed here.
    return CM_OK;
}

// Whole-program internalization: a defined external symbol that NO native
// (non-LTO) input references, is not the link entry, and is not an explicit
// export can be made internal. That unlocks the inliner (which only inlines
// CM_LINK_INTERNAL callees, since an interposable external could be replaced at
// link time) and lets globaldce reclaim it once it has no remaining uses. This
// is the standard LTO internalization step and is what makes cross-module
// inlining "fall out naturally" of the existing pipeline.
static bool name_in(const char *const *keep, size_t n, const char *name) {
    if (!name) return false;
    for (size_t i = 0; i < n; i++)
        if (keep[i] && strcmp(keep[i], name) == 0) return true;
    return false;
}

static void internalize(cm_module *m, const char *const *keep, size_t n_keep) {
    // n_keep == SIZE_MAX is the "keep everything externally visible" sentinel
    // (shared/PIE output: every defined symbol is part of the ABI). Skip.
    if (n_keep == (size_t)-1) return;
    for (cm_func *f = m->funcs; f; f = f->next) {
        if (!f->is_definition) continue;
        if (f->linkage != CM_LINK_EXTERNAL && f->linkage != CM_LINK_WEAK) continue;
        if (name_in(keep, n_keep, f->name)) continue;
        f->linkage = CM_LINK_INTERNAL;
        f->visibility = CM_VIS_DEFAULT;
    }
    for (cm_global *g = m->globals; g; g = g->next) {
        if (g->is_declaration) continue;
        if (g->linkage != CM_LINK_EXTERNAL && g->linkage != CM_LINK_WEAK &&
            g->linkage != CM_LINK_COMMON) continue;
        if (name_in(keep, n_keep, g->name)) continue;
        g->linkage = CM_LINK_INTERNAL;
        g->visibility = CM_VIS_DEFAULT;
    }
}

// ---------------------------------------------------------------------------
// Interprocedural constant propagation (IPCP / IPSCCP-lite), run ONLY on the
// LTO-merged whole-program module — where, and only where, the call graph is
// complete enough for the soundness condition below to be checkable.
//
// IDEA: if a function parameter receives the SAME integer constant at EVERY
// call site in the whole program, that parameter is that constant inside the
// body. We replace every use of the parameter SSA value (CM_VAL_ARG) with the
// IR constant; the merged-module opt pipeline (sccp/instcombine/...) that runs
// right after then folds on it across the whole program. Call sites are left
// untouched (the now-redundant argument is harmless; cheap and avoids any
// signature/ABI rewrite — soundness over capability).
//
// SOUNDNESS — the call graph must be COMPLETE for the specialized function:
//   (1) ALL CALLERS KNOWN. We only specialize a function whose every caller is
//       a direct call we can see in the merged module. That requires:
//         * linkage CM_LINK_INTERNAL  — after internalize() an internal def has
//           no callers outside this module (an external/weak def could be called
//           by a native non-LTO input or another TU we did not merge), and
//         * NOT address-taken anywhere — if a GLOBAL ref to the function appears
//           as anything OTHER than operand[0] of a CALL (an indirect-call cell,
//           a stored function pointer, a global initializer entry), an unknown
//           indirect caller may pass arbitrary arguments, so we must not assume
//           the visible direct calls are all of them, and
//         * NOT __attribute__((used)) and is a definition with a body.
//   (2) EVERY visible call passes the SAME integer constant for the parameter.
//       The per-parameter lattice is meet over all call sites: a non-constant
//       arg, a differing constant, a type mismatch, or a missing arg (variadic /
//       arity skew) forces BOTTOM (don't specialize). Only a parameter that is
//       CONST after meeting EVERY call site is propagated.
// If either condition is in doubt for a function/parameter, we leave it alone —
// declining never miscompiles. The merged module is re-verified after this pass
// by the existing cm_ir_verify call below.
// ---------------------------------------------------------------------------

// Does CALL operand[0] name `f` (a direct call to f)? (mirrors the inliner.)
static bool call_targets(const cm_inst *call, const cm_func *f) {
    if (call->op != CM_OP_CALL || call->num_operands == 0) return false;
    const cm_value *callee = call->operands[0];
    return callee && callee->kind == CM_VAL_GLOBAL && callee->name &&
           f->name && strcmp(callee->name, f->name) == 0;
}

// Is `f`'s address taken anywhere in the module (any GLOBAL ref to f that is NOT
// the callee slot of a direct CALL, or any reference from a global initializer)?
// If so, an unknown indirect caller may exist => callers are NOT all known.
static bool func_address_taken(const cm_module *m, const cm_func *f) {
    if (!f->name) return true;     // unnamed: cannot reason; treat as escaped
    for (cm_global *g = m->globals; g; g = g->next) {
        const cm_value *iv = g->init;
        if (iv && iv->kind == CM_VAL_GLOBAL && iv->name &&
            strcmp(iv->name, f->name) == 0) return true;
        // aggregate initializers naming the function as a pointer member
        for (uint32_t k = 0; k < g->n_init_relocs; k++)
            if (g->init_relocs[k].target_name &&
                strcmp(g->init_relocs[k].target_name, f->name) == 0) return true;
    }
    for (cm_func *cf = m->funcs; cf; cf = cf->next) {
        if (!cf->is_definition) continue;
        for (uint32_t bi = 0; bi < cf->nblocks; bi++)
            for (cm_inst *in = cf->blocks[bi]->first; in; in = in->next)
                for (uint32_t o = 0; o < in->num_operands; o++) {
                    const cm_value *v = in->operands[o];
                    if (!v || v->kind != CM_VAL_GLOBAL || !v->name) continue;
                    if (strcmp(v->name, f->name) != 0) continue;
                    // A GLOBAL ref to f is fine ONLY as the callee slot of a CALL.
                    if (in->op == CM_OP_CALL && o == 0) continue;
                    return true;    // address escaped
                }
    }
    return false;
}

// Whole-program IPCP on the merged module. Returns true if it changed any body.
static bool run_ipcp(cm_module *m) {
    bool changed = false;
    for (cm_func *f = m->funcs; f; f = f->next) {
        // (1) all-callers-known gate.
        if (!f->is_definition || f->nparams == 0) continue;
        if (f->linkage != CM_LINK_INTERNAL) continue;   // post-internalize only
        if (f->used) continue;
        if (f->type && f->type->kind == CM_TY_FUNC && f->type->u.fn.variadic) continue;
        if (func_address_taken(m, f)) continue;

        // (2) per-parameter constant-meet over EVERY visible call site.
        // state[p]: 0=TOP(unseen) 1=CONST(cst[p]) 2=BOTTOM. Start TOP.
        uint32_t np = f->nparams;
        const cm_value **cst = CM_ARENA_NEW_N(m->arena, const cm_value *, np);
        uint8_t *state = CM_ARENA_NEW_N(m->arena, uint8_t, np);
        for (uint32_t p = 0; p < np; p++) { cst[p] = nullptr; state[p] = 0; }
        bool any_call = false;

        for (cm_func *cf = m->funcs; cf; cf = cf->next) {
            if (!cf->is_definition) continue;
            for (uint32_t bi = 0; bi < cf->nblocks; bi++)
                for (cm_inst *in = cf->blocks[bi]->first; in; in = in->next) {
                    if (!call_targets(in, f)) continue;
                    any_call = true;
                    for (uint32_t p = 0; p < np; p++) {
                        if (state[p] == 2) continue;   // already bottom
                        // operand[1+p] is the p-th actual argument.
                        const cm_value *a = (1u + p < in->num_operands)
                                                ? in->operands[1u + p] : nullptr;
                        bool isc = a && a->kind == CM_VAL_CONST_INT &&
                                   a->type == f->params[p]->type;
                        if (!isc) { state[p] = 2; continue; }
                        if (state[p] == 0) { state[p] = 1; cst[p] = a; }
                        else if (!(cst[p]->type == a->type &&
                                   cm_apint_eq(cst[p]->u.cint, a->u.cint)))
                            state[p] = 2;
                    }
                }
        }
        if (!any_call) continue;   // no visible call: nothing to learn (leave it)

        // Propagate every CONST parameter into the body.
        for (uint32_t p = 0; p < np; p++) {
            if (state[p] != 1 || !cst[p]) continue;
            cm_opt_replace_all_uses(f, f->params[p], cst[p]);
            changed = true;
        }
    }
    return changed;
}

cm_status cm_lto_codegen(cm_arena *arena, uint8_t arch, uint8_t optlevel,
                         const cm_lto_input *inputs, size_t n,
                         const char *const *keep, size_t n_keep,
                         const uint8_t **out_obj, size_t *out_len) {
    if (!arena || !inputs || n == 0 || !out_obj || !out_len)
        return CM_ERR_INVALID_ARG;

    // --- merge: deserialize input[0] fresh (seeds triple/datalayout), then
    // append the rest into the same module. Order is the caller's stable order.
    cm_module *m = nullptr;
    cm_status st = cm_ir_deserialize(arena, inputs[0].ir, inputs[0].ir_len, &m);
    if (st != CM_OK || !m) {
        fprintf(stderr, "cmld: LTO: cannot deserialize CMIR from '%s'\n",
                inputs[0].path ? inputs[0].path : "?");
        return st == CM_OK ? CM_ERR_PARSE : st;
    }
    for (size_t i = 1; i < n; i++) {
        // Distinct per-blob tag (the 1-based input index) makes each blob's
        // file-local statics unique in the combined module.
        st = cm_ir_deserialize_into(arena, m, inputs[i].ir, inputs[i].ir_len,
                                    (uint32_t)i);
        if (st != CM_OK) {
            fprintf(stderr, "cmld: LTO: cannot merge CMIR from '%s'\n",
                    inputs[i].path ? inputs[i].path : "?");
            return st;
        }
    }

    // --- cross-module symbol resolution -----------------------------------
    st = resolve_symbols(m);
    if (st != CM_OK) return st;

    // --- whole-program internalization (unlocks cross-module inlining) -----
    internalize(m, keep, n_keep);

    // --- whole-program interprocedural constant propagation (IPCP) ---------
    // Runs on the merged module AFTER internalize (so the all-callers-known gate
    // can use CM_LINK_INTERNAL) and BEFORE the opt pipeline (so sccp/instcombine
    // fold on the propagated constants across the whole program). Gated to -O2+
    // (>=2): at -O0/-O1 there is no follow-up folding to exploit it and we keep
    // those LTO levels byte-for-byte as before. Sound regardless (it only ever
    // narrows a parameter that is provably a single constant at every caller).
    // (Diagnostic escape hatch: CM_LTO_NO_IPCP=1 disables IPCP for A/B checks;
    // absent on every normal path, so default behavior is unaffected.)
    {
        const char *no_ipcp = getenv("CM_LTO_NO_IPCP");
        if (optlevel >= 2 && !(no_ipcp && no_ipcp[0] == '1'))
            (void)run_ipcp(m);
    }

    // --- verify the merged module before optimizing ------------------------
    cm_verify_result vr = cm_ir_verify(m, CM_VERIFY_FULL, nullptr);
    if (!vr.ok) {
        fprintf(stderr, "cmld: LTO: merged CMIR failed verification\n");
        return CM_ERR_VERIFY;
    }

    // --- whole-program optimization (cross-module inlining + IPO) ----------
    cm_opt_level olvl = (optlevel >= 3) ? CM_OPT_O3
                      : (optlevel == 2) ? CM_OPT_O2
                      : (optlevel == 1) ? CM_OPT_O1 : CM_OPT_O0;
    cm_ub_set ub = cm_opt_default_assumptions(olvl);
    ub.bits |= m->assumptions.bits;
    st = cm_opt_run(m, olvl, ub, nullptr, CM_VERIFY_BOUNDARY, /*debug=*/false);
    if (st != CM_OK) {
        fprintf(stderr, "cmld: LTO: whole-program optimization failed\n");
        return st;
    }

    // --- codegen the merged module to a native relocatable ELF object ------
    const cm_target_desc *td = (arch == (uint8_t)CM_ARCH_AARCH64)
                                   ? cm_target_arm64_linux()
                                   : cm_target_x86_64_linux();
    if (!td) return CM_ERR_INTERNAL;

    cm_emit_unit unit;
    memset(&unit, 0, sizeof unit);
    cm_debug_opts dbg = { 0 };   // LTO drops -g (merged debug-info is out of scope)
    st = cm_emit_lower_module(arena, td, m, &unit, nullptr, &dbg);
    if (st != CM_OK) {
        fprintf(stderr, "cmld: LTO: codegen of merged module failed\n");
        return st;
    }
    st = cm_emit_write_object(arena, &unit, CM_EMIT_FMT_ELF, out_obj, out_len);
    if (st != CM_OK) {
        fprintf(stderr, "cmld: LTO: object emit failed\n");
        return st;
    }
    // Diagnostics hook (deterministic, opt-in): when CM_LTO_DUMP_OBJ names a
    // path, write the synthesized merged object there so it can be inspected
    // (cmnm/cmobjdump) — handy for confirming cross-module inlining. Never on
    // the default path; does not affect the returned bytes.
    {
        const char *dp = getenv("CM_LTO_DUMP_OBJ");
        if (dp && *dp) {
            FILE *fp = fopen(dp, "wb");
            if (fp) { fwrite(*out_obj, 1, *out_len, fp); fclose(fp); }
        }
    }
    return CM_OK;
}
