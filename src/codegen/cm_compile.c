// cm_compile.c — backend half of cmcc: lower -> verify -> (-S text | dump CMIR).
//
// See cm_compile.h for the seam rationale. This TU includes cm_lower.h FIRST so
// its frontend `cm_type` -> `cm_fe_type` rename is in effect before any frontend
// header is pulled; after the rename block closes, `cm_type` denotes the CMIR
// type and the IR/backend headers compile normally. The driver (cmcc_main.c,
// which includes cm_sema.h) never sees the CMIR side; it calls cm_compile_tu.

#include "cm_lower.h"   // MUST be first: owns the cm_type rename + pulls cm_ast.h/cm_target_layout.h

#include "cm_compile.h"

#include "cm_target.h"
#include "cm_codegen.h"
#include "cm_arm64.h"
#include "cm_irverify.h"
#include "cm_irprint.h"
#include "cm_bytesink.h"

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

    // --- Verify (HARD error on malformed IR: no silent miscompile) -------
    cm_verify_level lvl = opts->verify_full ? CM_VERIFY_FULL : CM_VERIFY_FAST;
    cm_verify_result vr = cm_ir_verify(m, lvl, diag);
    if (!vr.ok)
        return CM_ERR_VERIFY;

    // --- Stage output ----------------------------------------------------
    if (opts->stage == CM_STAGE_DUMP_CMIR) {
        cm_ir_print(m, out, cm_ir_print_opts_default());
        return CM_OK;
    }

    // CM_STAGE_ASM: dispatch to the co-equal backend for this target.
    const cm_target_desc *td = (opts->target == CM_COMPILE_AARCH64_LINUX)
                                   ? cm_target_arm64_linux()
                                   : cm_target_x86_64_linux();
    if (!td)
        return CM_ERR_INTERNAL;

    if (opts->target == CM_COMPILE_AARCH64_LINUX) {
        if (!cm_arm64_emit_module(arena, td, m, out, diag))
            return CM_ERR_INTERNAL;
        return CM_OK;
    }
    return cm_x86_emit_module(arena, td, m, out, diag);
}
