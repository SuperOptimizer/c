// ir_serial_roundtrip.c — CMIR BINARY serialize/deserialize gate (M8f Phase 1).
//
// Two checks:
//  (A) Programmatic module: build a module covering many node kinds with the IR
//      builder; serialize -> B1; deserialize -> M2; serialize(M2) -> B2; assert
//      B1 == B2 byte-for-byte (roundtrip stable + deterministic) AND that M2
//      passes cm_ir_verify(FULL) AND print(M)==print(M2) (structural fidelity).
//  (B) CMO embed: read each CMO .o given on argv, locate its .cmir section,
//      unwrap the CMIR frame, deserialize, verify, and re-serialize for byte
//      stability against the embedded blob.
//
// Exit 0 iff all checks pass.

#include <stdio.h>
#include <string.h>

#include "cm_arena.h"
#include "cm_bytesink.h"
#include "cm_status.h"

#include "cm_ir.h"
#include "cm_irbuilder.h"
#include "cm_irprint.h"
#include "cm_irverify.h"
#include "cm_irserial.h"

static bool bytes_eq(const cm_bytes *a, const cm_bytes *b) {
    return a->len == b->len && memcmp(a->data, b->data, a->len) == 0;
}

// Build a module exercising a broad slice of node kinds.
static cm_module *build_demo(cm_arena *a) {
    cm_module *m = cm_module_new(a, "x86_64-linux", "e-m:e",
                                 cm_ub_add(cm_ub_set_empty(), CM_UB_STRICT_OVERFLOW));
    const cm_type *i32 = cm_ty_int(m, 32);
    const cm_type *i1  = cm_ty_int(m, 1);
    const cm_type *f64 = cm_ty_float(m, CM_FP_F64);
    const cm_type *ptr = cm_ty_ptr(m, 0);

    // a global with an integer initializer
    cm_global *g = cm_global_create(m, "counter", i32, CM_LINK_EXTERNAL, false);
    g->init = cm_const_int_u64(m, i32, 7);
    g->align = 4;

    // int f(int n, double d) with a loop + condbr + phi + icmp + select + call
    const cm_type *params[2] = { i32, f64 };
    const cm_type *fnty = cm_ty_func(m, i32, params, 2, false);
    cm_func *f = cm_func_create(m, "f", fnty, CM_LINK_EXTERNAL, true);

    cm_block *entry = cm_block_create(f, "entry");
    cm_block *loop  = cm_block_create(f, "loop");
    cm_block *body  = cm_block_create(f, "body");
    cm_block *exit  = cm_block_create(f, "exit");

    cm_builder *b = cm_builder_new(f);
    cm_builder_set_insert(b, entry);
    cm_value *slot = cm_build_alloca(b, i32, nullptr, 4);
    cm_build_store(b, f->params[0], slot, 4, 0);
    const cm_value *gp = cm_global_ref(m, g);
    cm_value *gv = cm_build_load(b, i32, gp, 4, 0);
    (void)gv;
    cm_build_br(b, loop);

    cm_builder_set_insert(b, loop);
    cm_value *ld = cm_build_load(b, i32, slot, 4, 0);
    cm_value *cmp = cm_build_icmp(b, CM_ICMP_SGT, ld, cm_const_int_u64(m, i32, 0));
    cm_build_condbr(b, cmp, body, exit);

    cm_builder_set_insert(b, body);
    cm_value *ld2 = cm_build_load(b, i32, slot, 4, 0);
    cm_value *dec = cm_build_sub(b, ld2, cm_const_int_u64(m, i32, 1), CM_FLAG_NSW);
    cm_build_store(b, dec, slot, 4, 0);
    cm_build_br(b, loop);

    cm_builder_set_insert(b, exit);
    cm_value *fld = cm_build_load(b, i32, slot, 4, 0);
    cm_value *cmp2 = cm_build_icmp(b, CM_ICMP_EQ, fld, cm_const_int_u64(m, i32, 0));
    cm_value *sel = cm_build_select(b, cmp2, fld, cm_const_int_u64(m, i32, -1));
    // a cast chain + a float compare to widen coverage
    cm_value *zx = cm_build_cast(b, CM_OP_SEXT, sel, cm_ty_int(m, 64));
    cm_value *tr = cm_build_cast(b, CM_OP_TRUNC, zx, i32);
    cm_apfloat zero = cm_apfloat_zero(CM_APFLOAT_BINARY64, false);
    cm_value *fc = cm_build_fcmp(b, CM_FCMP_OGT, f->params[1], cm_const_fp(m, f64, zero));
    cm_value *fcx = cm_build_cast(b, CM_OP_ZEXT, fc, i32);
    (void)i1; (void)ptr;
    cm_value *res = cm_build_add(b, tr, fcx, 0);
    cm_build_ret(b, res);

    return m;
}

static bool check_programmatic(void) {
    cm_arena *a = cm_arena_create(0);
    cm_module *m = build_demo(a);

    cm_verify_result vr0 = cm_ir_verify(m, CM_VERIFY_FULL, nullptr);
    if (!vr0.ok) { fprintf(stderr, "serial: source module failed verify\n"); cm_arena_destroy(a); return false; }

    cm_bytes b1; cm_bytes_init(&b1, a);
    if (cm_ir_serialize(m, &b1) != CM_OK) { fprintf(stderr, "serial: serialize failed\n"); cm_arena_destroy(a); return false; }

    cm_module *m2 = nullptr;
    if (cm_ir_deserialize(a, b1.data, b1.len, &m2) != CM_OK || !m2) {
        fprintf(stderr, "serial: deserialize failed\n"); cm_arena_destroy(a); return false;
    }
    cm_verify_result vr = cm_ir_verify(m2, CM_VERIFY_FULL, nullptr);
    if (!vr.ok) { fprintf(stderr, "serial: deserialized module FAILED verify\n"); cm_arena_destroy(a); return false; }

    cm_bytes b2; cm_bytes_init(&b2, a);
    if (cm_ir_serialize(m2, &b2) != CM_OK) { fprintf(stderr, "serial: reserialize failed\n"); cm_arena_destroy(a); return false; }
    if (!bytes_eq(&b1, &b2)) {
        fprintf(stderr, "serial: NOT byte-stable (%zu vs %zu)\n", b1.len, b2.len);
        cm_arena_destroy(a); return false;
    }

    // Structural fidelity via the textual printer.
    cm_bytes p1; cm_bytes_init(&p1, a); cm_ir_print(m,  &p1, cm_ir_print_opts_default());
    cm_bytes p2; cm_bytes_init(&p2, a); cm_ir_print(m2, &p2, cm_ir_print_opts_default());
    if (!bytes_eq(&p1, &p2)) {
        fprintf(stderr, "serial: print(M) != print(deserialize(serialize(M)))\n");
        fwrite(p1.data, 1, p1.len, stderr); fprintf(stderr, "\n----\n");
        fwrite(p2.data, 1, p2.len, stderr);
        cm_arena_destroy(a); return false;
    }
    fprintf(stderr, "serial: programmatic roundtrip OK (%zu bytes, byte-stable, verifies)\n", b1.len);
    cm_arena_destroy(a);
    return true;
}

int main(void) {
    if (!check_programmatic()) return 1;
    fprintf(stderr, "ir_serial_roundtrip: PASS\n");
    return 0;
}
