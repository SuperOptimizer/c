// superopt_demo.c — PROTOTYPE demonstration driver for the X2 superoptimizer.
//
// Builds a pure-integer function by hand, prints the CMIR, runs ONLY the
// "superopt" pass (with CM_SUPEROPT=1 set by this driver) over it, verifies, and
// prints the result. Demonstrates that the SEARCH+VERIFY loop finds a strictly
// cheaper PROVEN-equivalent form the existing fixed-rule passes (instcombine /
// reassociate / egraph) do NOT have a rule for.
//
// Demonstrated identity:  (x | y) - (x & y)  ==  x ^ y    (3 ops -> 1 op)
// proven for ALL inputs by exhaustive evaluation over the complete i8xi8 domain
// (2^16 input vectors). A sanity CHECK against the C identity is also printed,
// but soundness comes from the all-inputs proof inside the pass, not the sample.
//
// Not part of the gate; a targeted derisking demo.
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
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

// Count modelled integer ops in the (single) function block (rough op-count).
static uint32_t count_int_ops(cm_func *f) {
    uint32_t n = 0;
    for (uint32_t bi = 0; bi < f->nblocks; bi++)
        for (cm_inst *i = f->blocks[bi]->first; i; i = i->next)
            if (i->result && i->result->type->kind == CM_TY_INT &&
                i->num_operands == 2)
                n++;
    return n;
}

int main(void) {
    cm_arena *a = cm_arena_create(0);
    cm_module *m = cm_module_new(a, "x86_64-unknown-linux-gnu", "", cm_ub_set_empty());
    const cm_type *i8 = cm_ty_int(m, 8);

    // int8 f(int8 a, int8 b) { return (a | b) - (a & b); }   // == a ^ b
    const cm_type *params[2] = { i8, i8 };
    const cm_type *fnty = cm_ty_func(m, i8, params, 2, false);
    cm_func *f = cm_func_create(m, "f", fnty, CM_LINK_EXTERNAL, true);
    f->nparams = 2;
    f->params = CM_ARENA_NEW_N(a, cm_value *, 2);
    for (uint32_t i = 0; i < 2; i++) {
        cm_value *arg = CM_ARENA_NEW(a, cm_value);
        *arg = (cm_value){ .kind = CM_VAL_ARG, .type = i8 };
        arg->u.arg.func = f; arg->u.arg.index = i; arg->id = f->next_value_id++;
        f->params[i] = arg;
    }
    cm_block *entry = cm_block_create(f, "entry");
    cm_builder *bld = cm_builder_new(f);
    cm_builder_set_insert(bld, entry);

    const cm_value *a0 = f->params[0], *b0 = f->params[1];
    const cm_value *t_or  = cm_build_or (bld, a0, b0);          // a | b
    const cm_value *t_and = cm_build_and(bld, a0, b0);          // a & b
    const cm_value *t_sub = cm_build_sub(bld, t_or, t_and, 0);  // (a|b) - (a&b)
    cm_build_ret(bld, t_sub);

    dump("BEFORE (input CMIR)", m);
    uint32_t ops_before = count_int_ops(f);

    // Enable the superoptimizer for this run (default-off otherwise).
#if defined(_WIN32)
    _putenv("CM_SUPEROPT=1");
#else
    setenv("CM_SUPEROPT", "1", 1);
#endif

    cm_pass_manager pm;
    if (cm_pm_init(&pm, a) != CM_OK) { printf("pm init failed\n"); return 1; }
    if (cm_opt_build_pipeline(&pm, CM_OPT_O2, false) != CM_OK) { printf("build pipeline failed\n"); return 1; }
    cm_pm_pipeline_clear(&pm);
    if (cm_pm_pipeline_append(&pm, "superopt") != CM_OK) { printf("append superopt failed\n"); return 1; }
    // dce reaps the now-dead original instructions the superopt pass RAUW'd away.
    if (cm_pm_pipeline_append(&pm, "dce") != CM_OK) { printf("append dce failed\n"); return 1; }
    cm_status st = cm_pm_run(&pm, m, cm_ub_set_empty(), CM_VERIFY_EACH, nullptr);
    if (st != CM_OK) { printf("pass run failed: status=%d\n", (int)st); return 1; }

    dump("AFTER (superopt-simplified CMIR)", m);
    uint32_t ops_after = count_int_ops(f);

    cm_verify_result vr = cm_ir_verify(m, CM_VERIFY_FULL, nullptr);
    printf("verify: ok=%d errors=%u\n", vr.ok, vr.error_count);
    printf("op-count: before=%u after=%u  (strict win=%s)\n",
           ops_before, ops_after, ops_after < ops_before ? "YES" : "no");

    // Independent host-side SANITY check of the identity over the full i8 domain
    // (this is a sanity sample, NOT the soundness argument — the pass already
    // proved it over the same domain before rewriting).
    int mism = 0;
    for (int x = 0; x < 256; x++)
        for (int y = 0; y < 256; y++) {
            unsigned char want = (unsigned char)((x | y) - (x & y));
            unsigned char got  = (unsigned char)(x ^ y);
            if (want != got) mism++;
        }
    printf("identity sanity over full i8xi8 domain: mismatches=%d\n", mism);

    bool pass = vr.ok && ops_after < ops_before && mism == 0;
    printf("RESULT: %s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
