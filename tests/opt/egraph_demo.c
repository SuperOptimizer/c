// egraph_demo.c — PROTOTYPE demonstration driver for the X3 e-graph pass.
//
// Builds a pure-integer function by hand, prints the CMIR, runs ONLY the
// "egraph" pass over it, verifies, and prints the simplified CMIR. Demonstrates
// that the e-graph finds a better (lower op-count) form and that the result
// verifies. Not part of the gate; a targeted derisking demo.
#include <stdio.h>
#include <string.h>

#include "cm_arena.h"
#include "cm_bytesink.h"
#include "cm_ir.h"
#include "cm_irbuilder.h"
#include "cm_irprint.h"
#include "cm_irverify.h"
#include "cm_pass.h"
#include "cm_pipeline.h"

static void dump(const char *label, cm_module *m) {
    cm_bytes b; cm_bytes_init(&b, m->arena);
    cm_ir_print(m, &b, cm_ir_print_opts_default());
    printf("===== %s =====\n%.*s\n", label, (int)b.len, (const char *)b.data);
}

int main(void) {
    cm_arena *a = cm_arena_create(0);
    cm_module *m = cm_module_new(a, "x86_64-unknown-linux-gnu", "", cm_ub_set_empty());
    const cm_type *i32 = cm_ty_int(m, 32);

    // int f(int a, int b) { return (a+1)+(a+2) + (a*0) + (b<<1); }
    const cm_type *params[2] = { i32, i32 };
    const cm_type *fnty = cm_ty_func(m, i32, params, 2, false);
    cm_func *f = cm_func_create(m, "f", fnty, CM_LINK_EXTERNAL, true);
    // params as SSA args
    f->nparams = 2;
    f->params = CM_ARENA_NEW_N(a, cm_value *, 2);
    for (uint32_t i = 0; i < 2; i++) {
        cm_value *arg = CM_ARENA_NEW(a, cm_value);
        *arg = (cm_value){ .kind = CM_VAL_ARG, .type = i32 };
        arg->u.arg.func = f; arg->u.arg.index = i; arg->id = f->next_value_id++;
        f->params[i] = arg;
    }
    cm_block *entry = cm_block_create(f, "entry");
    cm_builder *bld = cm_builder_new(f);
    cm_builder_set_insert(bld, entry);

    const cm_value *a0 = f->params[0], *b0 = f->params[1];
    const cm_value *c1 = cm_const_int_u64(m, i32, 1);
    const cm_value *c2 = cm_const_int_u64(m, i32, 2);
    const cm_value *c0 = cm_const_int_u64(m, i32, 0);
    const cm_value *t1 = cm_build_add(bld, a0, c1, 0);   // a+1
    const cm_value *t2 = cm_build_add(bld, a0, c2, 0);   // a+2
    const cm_value *t3 = cm_build_add(bld, t1, t2, 0);   // (a+1)+(a+2)
    const cm_value *t4 = cm_build_mul(bld, a0, c0, 0);   // a*0
    const cm_value *t5 = cm_build_add(bld, t3, t4, 0);   // ... + a*0
    const cm_value *t6 = cm_build_shl(bld, b0, c1, 0);   // b<<1
    const cm_value *t7 = cm_build_add(bld, t5, t6, 0);   // ... + (b<<1)
    cm_build_ret(bld, t7);

    dump("BEFORE (input CMIR)", m);

    // Run ONLY the egraph pass.
    cm_pass_manager pm;
    if (cm_pm_init(&pm, a) != CM_OK) { printf("pm init failed\n"); return 1; }
    if (cm_opt_build_pipeline(&pm, CM_OPT_O2, false) != CM_OK) { printf("build pipeline failed\n"); return 1; }
    cm_pm_pipeline_clear(&pm);
    if (cm_pm_pipeline_append(&pm, "egraph") != CM_OK) { printf("append egraph failed\n"); return 1; }
    // dce reaps the now-dead original instructions the egraph pass RAUW'd away
    // (the pass itself only rewrites uses; cleanup is DCE's job — the realistic
    // pipeline shape). This makes the op-count reduction visible.
    if (cm_pm_pipeline_append(&pm, "dce") != CM_OK) { printf("append dce failed\n"); return 1; }
    cm_status st = cm_pm_run(&pm, m, cm_ub_set_empty(), CM_VERIFY_EACH, nullptr);
    if (st != CM_OK) { printf("pass run failed: status=%d\n", (int)st); return 1; }

    dump("AFTER (egraph-simplified CMIR)", m);

    cm_verify_result vr = cm_ir_verify(m, CM_VERIFY_FULL, nullptr);
    printf("verify: ok=%d errors=%u\n", vr.ok, vr.error_count);
    return vr.ok ? 0 : 1;
}
