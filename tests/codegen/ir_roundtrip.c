// ir_roundtrip.c — CMIR text round-trip + negative-verifier gate (docs/05 §10,
// §11; docs/12 M4). For each input .cmir file given on the command line:
//   1. parse it (cm_ir_parse);
//   2. print the parsed module (cm_ir_print) -> P1;
//   3. parse P1 and print again -> P2;
//   4. assert P1 == P2 BYTE-FOR-BYTE (print(parse(print(M)))==print(M)).
//   5. run the verifier (CM_VERIFY_FULL): well-formed input must pass.
// Then a NEGATIVE test: a hand-built malformed module must be REJECTED by the
// verifier with at least one diagnostic (lead axis: no silent miscompile).
//
// Exit 0 iff every file round-trips byte-identically, the verifier accepts each,
// AND the malformed module is rejected. No host printf reaches any compared
// output; all emission is via cm_textout/cm_bytes.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cm_arena.h"
#include "cm_bytesink.h"
#include "cm_io.h"
#include "cm_status.h"

#include "cm_ir.h"
#include "cm_irbuilder.h"
#include "cm_irprint.h"
#include "cm_irverify.h"

static bool roundtrip_file(const char *path) {
    cm_arena *a = cm_arena_create(0);
    if (!a) { fprintf(stderr, "oom\n"); return false; }

    cm_span src;
    if (cm_read_file(a, path, &src) != CM_OK) {
        fprintf(stderr, "roundtrip: cannot read %s\n", path);
        cm_arena_destroy(a); return false;
    }

    cm_ir_parse_result r1 = cm_ir_parse(a, (const char *)src.data, src.len, nullptr);
    if (!r1.module) {
        fprintf(stderr, "roundtrip: parse failed for %s\n", path);
        cm_arena_destroy(a); return false;
    }
    cm_bytes p1; cm_bytes_init(&p1, a);
    cm_ir_print(r1.module, &p1, cm_ir_print_opts_default());

    cm_ir_parse_result r2 = cm_ir_parse(a, (const char *)p1.data, p1.len, nullptr);
    if (!r2.module) {
        fprintf(stderr, "roundtrip: reparse failed for %s\n", path);
        cm_arena_destroy(a); return false;
    }
    cm_bytes p2; cm_bytes_init(&p2, a);
    cm_ir_print(r2.module, &p2, cm_ir_print_opts_default());

    bool ok = (p1.len == p2.len) && memcmp(p1.data, p2.data, p1.len) == 0;
    if (!ok) {
        fprintf(stderr, "roundtrip: NOT byte-identical for %s (%zu vs %zu)\n",
                path, p1.len, p2.len);
    }

    cm_verify_result vr = cm_ir_verify(r2.module, CM_VERIFY_FULL, nullptr);
    if (!vr.ok) {
        fprintf(stderr, "roundtrip: verifier REJECTED well-formed %s\n", path);
        ok = false;
    }

    cm_arena_destroy(a);
    return ok;
}

// Build a deliberately malformed module and assert the verifier rejects it.
// Malformation: a non-entry block with NO terminator (violates §11.2 block/
// terminator rules) and a ret whose value type mismatches the function return.
static bool negative_verifier_rejects(void) {
    cm_arena *a = cm_arena_create(0);
    if (!a) return false;
    cm_module *m = cm_module_new(a, "x86_64-unknown-linux-gnu",
                                 "e-m:e-p:64:64-i64:64-n8:16:32:64-S128",
                                 (cm_ub_set){ 0 });
    const cm_type *i32 = cm_ty_int(m, 32);
    const cm_type *fnty = cm_ty_func(m, i32, nullptr, 0, false);
    cm_func *f = cm_func_create(m, "bad", fnty, CM_LINK_EXTERNAL, true);

    cm_block *entry = cm_block_create(f, "entry");
    cm_block *dangling = cm_block_create(f, "dangling");
    (void)dangling;   // intentionally left with no terminator

    cm_builder *b = cm_builder_new(f);
    cm_builder_set_insert(b, entry);
    // ret with a 64-bit value where the function returns i32: type-mismatched
    // terminator (§11.1/§11.2). The 'dangling' block has no terminator at all.
    const cm_type *i64 = cm_ty_int(m, 64);
    cm_build_ret(b, cm_const_int_u64(m, i64, 0));

    cm_verify_result vr = cm_ir_verify(m, CM_VERIFY_FULL, nullptr);
    bool rejected = !vr.ok && vr.error_count > 0;
    if (!rejected)
        fprintf(stderr, "negative: verifier FAILED to reject malformed module\n");
    cm_arena_destroy(a);
    return rejected;
}

int main(int argc, char **argv) {
    bool ok = true;
    for (int i = 1; i < argc; i++)
        if (!roundtrip_file(argv[i])) ok = false;
    if (!negative_verifier_rejects()) ok = false;
    if (ok) fputs("ir_roundtrip: OK\n", stdout);
    return ok ? 0 : 1;
}
