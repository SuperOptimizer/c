// cm_compile.c — backend half of cmcc: lower -> verify -> (-S text | dump CMIR).
//
// See cm_compile.h for the seam rationale. This TU includes cm_lower.h FIRST so
// its frontend `cm_type` -> `cm_fe_type` rename is in effect before any frontend
// header is pulled; after the rename block closes, `cm_type` denotes the CMIR
// type and the IR/backend headers compile normally. The driver (cmcc_main.c,
// which includes cm_sema.h) never sees the CMIR side; it calls cm_compile_tu.

#include "cm_lower.h"   // MUST be first: owns the cm_type rename + pulls cm_ast.h/cm_target_layout.h

#include <string.h>

#include "cm_compile.h"

#include "cm_target.h"
#include "cm_codegen.h"
#include "cm_arm64.h"
#include "cm_irverify.h"
#include "cm_irprint.h"
#include "cm_bytesink.h"
#include "cm_pipeline.h"   // cm_opt_run / cm_opt_level (CMIR-side: safe after the rename block)
#include "cm_objemit.h"    // integrated emitter seam (neutral; no cm_object/cm_ir clash)

static cm_opt_level cm_compile_map_optlevel(cm_compile_optlevel l) {
    switch (l) {
        case CM_COMPILE_O0:    return CM_OPT_O0;
        case CM_COMPILE_O1:    return CM_OPT_O1;
        case CM_COMPILE_O2:    return CM_OPT_O2;
        case CM_COMPILE_O3:    return CM_OPT_O3;
        case CM_COMPILE_OS:    return CM_OPT_OS;
        case CM_COMPILE_OZ:    return CM_OPT_OZ;
        case CM_COMPILE_OFAST: return CM_OPT_OFAST;
    }
    return CM_OPT_O0;
}

// GCC-style -f flag key -> cm_ub_assumption bit. Keys WITHOUT the -f/-fno-
// prefix. The set mirrors the §9.1-relevant flags; the frontend may surface
// any of these as -fKEY / -fno-KEY. Stable, sorted-by-bit for readability.
static bool cm_compile_ub_lookup(const char *key, cm_ub_assumption *out) {
    static const struct { const char *key; cm_ub_assumption bit; } tbl[] = {
        { "strict-overflow",      CM_UB_STRICT_OVERFLOW },
        { "strict-aliasing",      CM_UB_STRICT_ALIASING },
        { "finite-math-only",     CM_UB_FINITE_MATH },
        { "associative-math",     CM_UB_ASSOC_MATH },
        { "reciprocal-math",      CM_UB_RECIP_MATH },
        { "no-signed-zeros",      CM_UB_NO_SIGNED_ZEROS },
        { "trapping-math",        CM_UB_NO_TRAPPING_MATH }, // -fno-trapping-math => assume no trap; handled below
        { "strict-restrict",      CM_UB_STRICT_RESTRICT },
        { "strict-enums",         CM_UB_STRICT_ENUMS },
        { "delete-null-pointer-checks", CM_UB_DELETE_NULL_DEREF },
    };
    for (size_t i = 0; i < sizeof tbl / sizeof tbl[0]; i++) {
        if (strcmp(key, tbl[i].key) == 0) { *out = tbl[i].bit; return true; }
    }
    return false;
}

uint32_t cm_compile_resolve_ub(cm_compile_optlevel lvl,
                               const cm_compile_ub_override *ov, size_t n) {
    cm_opt_level olvl = cm_compile_map_optlevel(lvl);
    cm_ub_set s = cm_opt_default_assumptions(olvl);
    for (size_t i = 0; i < n; i++) {
        cm_ub_assumption bit;
        if (!cm_compile_ub_lookup(ov[i].key, &bit)) continue;  // ignore unknown
        bool on = ov[i].on;
        // -ftrapping-math / -fno-trapping-math: GCC sense is inverted vs our
        // NO_TRAPPING_MATH bit (-fno-trapping-math => assume no traps => bit ON).
        if (bit == CM_UB_NO_TRAPPING_MATH) on = !on;
        s = on ? cm_ub_add(s, bit) : cm_ub_remove(s, bit);
    }
    return s.bits;
}

cm_status cm_compile_tu(cm_arena *arena, cm_ast_ctx *ast_ctx, cm_interner *in,
                        cm_ast_node *tu, const cm_compile_opts *opts,
                        cm_bytes *out, cm_diag_engine *diag) {
    if (!arena || !ast_ctx || !in || !tu || !opts || !out)
        return CM_ERR_INVALID_ARG;

    cm_target_id tid = (opts->target == CM_COMPILE_AARCH64_LINUX)
                           ? CM_TARGET_ARM64_LINUX
                           : CM_TARGET_X86_64_LINUX;

    cm_target_layout tgt;
    if (!cm_target_layout_init(&tgt, tid))
        return CM_ERR_INVALID_ARG;

    cm_type_ctx *types = cm_ast_ctx_types(ast_ctx);

    // --- AST -> CMIR -----------------------------------------------------
    cm_module *m = nullptr;
    cm_lower_opts lo = cm_lower_opts_default();
    cm_status st = cm_lower_tu(arena, types, in, &tgt, diag, tu, &lo, &m);
    if (st != CM_OK || !m)
        return st == CM_OK ? CM_ERR_INTERNAL : st;

    // --- Verify the freshly-lowered IR (HARD error: no silent miscompile) --
    cm_verify_level lvl = opts->verify_full ? CM_VERIFY_FULL : CM_VERIFY_FAST;
    cm_verify_result vr = cm_ir_verify(m, lvl, diag);
    if (!vr.ok)
        return CM_ERR_VERIFY;

    // --- Optimizer (docs/06): -O level pipeline + resolved assumption set.
    // cm_opt_run bakes ub_bits into module->assumptions, runs the §9.2 pipeline,
    // and (in CM_VERIFY_EACH) verifies between every changed pass; it returns
    // CM_ERR_VERIFY on any malformed IR. -O0 still runs (mem2reg only).
    {
        cm_opt_level olvl = cm_compile_map_optlevel(opts->optlevel);
        cm_ub_set ub = { .bits = opts->ub_bits };
        cm_verify_mode vmode = opts->verify_each ? CM_VERIFY_EACH
                                                 : CM_VERIFY_BOUNDARY;
        cm_status ost = cm_opt_run(m, olvl, ub, diag, vmode, opts->debug);
        if (ost != CM_OK)
            return ost;
    }

    // --- Stage output ----------------------------------------------------
    if (opts->stage == CM_STAGE_DUMP_CMIR) {
        cm_ir_print(m, out, cm_ir_print_opts_default());
        return CM_OK;
    }

    const cm_target_desc *td = (opts->target == CM_COMPILE_AARCH64_LINUX)
                                   ? cm_target_arm64_linux()
                                   : cm_target_x86_64_linux();
    if (!td)
        return CM_ERR_INTERNAL;

    // CM_STAGE_OBJECT: the M6 default -c fast path. Lower MIR through the shared
    // MC encoder into a neutral cm_emit_unit, then serialize to ELF/CMO.
    //
    // ASM-PATH EQUIVALENCE STATUS (see Phase-4 review): on x86_64 the -c .text
    // bytes and relocations are identical to `cmcc -S | cmas` for the exec
    // corpus (only local .L label symbols differ in the symtab). On aarch64 the
    // -c encoder and the -S text emitter currently DIVERGE in prologue/epilogue
    // form (pre/post-index stp/ldp inline vs sub-sp + shared .L_epilogue branch)
    // and frame base register (sp vs x29); both are correct and run, but they
    // are NOT byte-identical. Unifying the aarch64 -S emitter onto the encoder's
    // prologue/epilogue/frame policy is required for M7 self-host determinism and
    // is tracked as an open aarch64 codegen item — it does not affect the default
    // -c object/link path used by the M6 gate.
    if (opts->stage == CM_STAGE_OBJECT) {
        cm_emit_unit unit;
        memset(&unit, 0, sizeof unit);
        cm_debug_opts dbg = {
            .enabled = opts->debug,
            .srcmgr = opts->srcmgr,
            .main_file = opts->debug_main_file,
            .comp_dir = opts->debug_comp_dir,
            .producer = opts->debug_producer };
        CM_TRY(cm_emit_lower_module(arena, td, m, &unit, diag, &dbg));
        const uint8_t *data = nullptr; size_t len = 0;
        cm_emit_format ef = (opts->objfmt == CM_OBJFMT_CMO)   ? CM_EMIT_FMT_CMO
                          : (opts->objfmt == CM_OBJFMT_MACHO) ? CM_EMIT_FMT_MACHO
                          : (opts->objfmt == CM_OBJFMT_COFF)  ? CM_EMIT_FMT_COFF
                                                              : CM_EMIT_FMT_ELF;
        CM_TRY(cm_emit_write_object(arena, &unit, ef, &data, &len));
        cm_bytes_write(out, data, len);
        return CM_OK;
    }

    // CM_STAGE_ASM: dispatch to the co-equal backend for this target (-S text).
    if (opts->target == CM_COMPILE_AARCH64_LINUX) {
        if (!cm_arm64_emit_module(arena, td, m, out, diag))
            return CM_ERR_INTERNAL;
        return CM_OK;
    }
    return cm_x86_emit_module(arena, td, m, out, diag);
}
