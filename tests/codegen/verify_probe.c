// verify_probe.c — adversarial verifier soundness probe (M4 phase-4 review).
#include <stdio.h>
#include "cm_arena.h"
#include "cm_ir.h"
#include "cm_irbuilder.h"
#include "cm_irverify.h"

static int total = 0, passed = 0;

static void expect_reject(const char *name, cm_module *m) {
    total++;
    cm_verify_result vr = cm_ir_verify(m, CM_VERIFY_FULL, nullptr);
    bool rejected = !vr.ok && vr.error_count > 0;
    printf("%-40s %s (errs=%u)\n", name, rejected ? "REJECTED ok" : "*** ACCEPTED BAD ***", vr.error_count);
    fflush(stdout);
    if (rejected) passed++;
}
static void expect_accept(const char *name, cm_module *m) {
    total++;
    cm_verify_result vr = cm_ir_verify(m, CM_VERIFY_FULL, nullptr);
    printf("%-40s %s (errs=%u)\n", name, vr.ok ? "accepted ok" : "*** REJECTED GOOD ***", vr.error_count);
    fflush(stdout);
    if (vr.ok) passed++;
}

static cm_module *newmod(cm_arena *a) {
    return cm_module_new(a, "x86_64-unknown-linux-gnu", "e", (cm_ub_set){0});
}
static cm_module *newmod_arm(cm_arena *a) {
    return cm_module_new(a, "aarch64-unknown-linux-gnu", "e", (cm_ub_set){0});
}

int main(void) {
    // 1. ret type mismatch
    {
        cm_arena *a = cm_arena_create(0); cm_module *m = newmod(a);
        const cm_type *i32 = cm_ty_int(m,32), *i64 = cm_ty_int(m,64);
        cm_func *f = cm_func_create(m,"f",cm_ty_func(m,i32,nullptr,0,false),CM_LINK_EXTERNAL,true);
        cm_builder *b = cm_builder_new(f); cm_builder_set_insert(b, cm_block_create(f,"e"));
        cm_build_ret(b, cm_const_int_u64(m,i64,0));
        expect_reject("ret type mismatch", m); cm_arena_destroy(a);
    }
    // 2. missing terminator
    {
        cm_arena *a = cm_arena_create(0); cm_module *m = newmod(a);
        const cm_type *i32 = cm_ty_int(m,32);
        cm_func *f = cm_func_create(m,"f",cm_ty_func(m,i32,nullptr,0,false),CM_LINK_EXTERNAL,true);
        cm_builder *b = cm_builder_new(f); cm_block *e = cm_block_create(f,"e");
        cm_builder_set_insert(b, e);
        cm_build_add(b, cm_const_int_u64(m,i32,1), cm_const_int_u64(m,i32,2), 0);
        expect_reject("missing terminator", m); cm_arena_destroy(a);
    }
    // 3. type-mismatched binop operands
    {
        cm_arena *a = cm_arena_create(0); cm_module *m = newmod(a);
        const cm_type *i32 = cm_ty_int(m,32), *i64 = cm_ty_int(m,64);
        cm_func *f = cm_func_create(m,"f",cm_ty_func(m,i32,nullptr,0,false),CM_LINK_EXTERNAL,true);
        cm_builder *b = cm_builder_new(f); cm_builder_set_insert(b, cm_block_create(f,"e"));
        cm_value *r = cm_build_add(b, cm_const_int_u64(m,i32,1), cm_const_int_u64(m,i64,2), 0);
        cm_build_ret(b, cm_const_int_u64(m,i32,0)); (void)r;
        expect_reject("binop operand type mismatch", m); cm_arena_destroy(a);
    }
    // 4. call arity mismatch
    {
        cm_arena *a = cm_arena_create(0); cm_module *m = newmod(a);
        const cm_type *i32 = cm_ty_int(m,32);
        const cm_type *params[1] = { i32 };
        const cm_type *calleety = cm_ty_func(m,i32,params,1,false);
        cm_global *stub = cm_arena_alloc(a, sizeof *stub, alignof(cm_global));
        *stub = (cm_global){ .module = m, .name = "callee", .type = calleety, .linkage = CM_LINK_EXTERNAL };
        cm_func *f = cm_func_create(m,"f",cm_ty_func(m,i32,nullptr,0,false),CM_LINK_EXTERNAL,true);
        cm_builder *b = cm_builder_new(f); cm_builder_set_insert(b, cm_block_create(f,"e"));
        // call with 0 args to a 1-arg function
        cm_value *r = cm_build_call(b, calleety, cm_global_ref(m,stub), nullptr, 0, nullptr);
        cm_build_ret(b, r);
        expect_reject("call arity mismatch", m); cm_arena_destroy(a);
    }
    // 5. f80 on arm64
    {
        cm_arena *a = cm_arena_create(0); cm_module *m = newmod_arm(a);
        const cm_type *f80 = cm_ty_float(m, CM_FP_F80);
        cm_func *f = cm_func_create(m,"f",cm_ty_func(m,f80,nullptr,0,false),CM_LINK_EXTERNAL,true);
        cm_builder *b = cm_builder_new(f); cm_builder_set_insert(b, cm_block_create(f,"e"));
        cm_build_ret(b, cm_const_fp(m, f80, cm_apfloat_zero(CM_APFLOAT_X87_F80, false)));
        expect_reject("f80 on arm64", m); cm_arena_destroy(a);
    }
    // 6. use-before-def in same block (SSA dominance) -- builder may not allow; build manually-ish
    //    We build: use operand whose def instruction comes AFTER. Hard with builder; skip if infeasible.
    // 7. duplicate terminator (terminator mid-block)
    {
        cm_arena *a = cm_arena_create(0); cm_module *m = newmod(a);
        const cm_type *i32 = cm_ty_int(m,32);
        cm_func *f = cm_func_create(m,"f",cm_ty_func(m,i32,nullptr,0,false),CM_LINK_EXTERNAL,true);
        cm_block *e = cm_block_create(f,"e"); cm_block *e2 = cm_block_create(f,"e2");
        cm_builder *b = cm_builder_new(f); cm_builder_set_insert(b, e);
        cm_build_br(b, e2);
        cm_build_ret(b, cm_const_int_u64(m,i32,0)); // second terminator after br in same block
        cm_builder_set_insert(b, e2); cm_build_ret(b, cm_const_int_u64(m,i32,0));
        expect_reject("two terminators in block", m); cm_arena_destroy(a);
    }
    // 8. WELL-FORMED control: simple add+ret accepted
    {
        cm_arena *a = cm_arena_create(0); cm_module *m = newmod(a);
        const cm_type *i32 = cm_ty_int(m,32);
        cm_func *f = cm_func_create(m,"f",cm_ty_func(m,i32,nullptr,0,false),CM_LINK_EXTERNAL,true);
        cm_builder *b = cm_builder_new(f); cm_builder_set_insert(b, cm_block_create(f,"e"));
        cm_value *r = cm_build_add(b, cm_const_int_u64(m,i32,1), cm_const_int_u64(m,i32,2), 0);
        cm_build_ret(b, r);
        expect_accept("well-formed add+ret", m); cm_arena_destroy(a);
    }
    // 9. nsw without strict-overflow assumption
    {
        cm_arena *a = cm_arena_create(0); cm_module *m = newmod(a);
        const cm_type *i32 = cm_ty_int(m,32);
        cm_func *f = cm_func_create(m,"f",cm_ty_func(m,i32,nullptr,0,false),CM_LINK_EXTERNAL,true);
        cm_builder *b = cm_builder_new(f); cm_builder_set_insert(b, cm_block_create(f,"e"));
        cm_value *r = cm_build_add(b, cm_const_int_u64(m,i32,1), cm_const_int_u64(m,i32,2), CM_FLAG_NSW);
        cm_build_ret(b, r);
        expect_reject("nsw without strict-overflow", m); cm_arena_destroy(a);
    }

    printf("---- %d/%d malformed-rejected/wellformed-accepted\n", passed, total);
    return passed == total ? 0 : 1;
}
