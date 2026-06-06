/* cmpe_cmir.h — Path C: lower a CMsub PE residual to CMIR (cm's own SSA IR).
 *
 * THE TRUFFLE MOVE. A residual Program (what mix_offline / cmpe_interp produce)
 * is lowered into a real cm_module so it goes through cm's REAL backend
 * (isel + regalloc + -Omax) and emits native machine code, instead of being
 * tree-walked by cmpe_interp.
 *
 * ADDITIVE: this TU only CALLS the public cm IR/codegen API (cm_ir.h,
 * cm_irbuilder.h, cm_objemit.h, cm_pipeline.h). It never edits src/.
 *
 * The lowered module contains:
 *   - pe_main(i64 a0, .., i64 a{ndyn-1}) -> i64   : the residual's `main` body.
 *   - variant_k(i64 ...) -> i64                   : each residual variant fn.
 *   - main() -> i32 (the C entry)                 : a DRIVER baked from a table
 *       of dynamic-arg vectors; for each vector it calls pe_main and prints the
 *       oracle-shaped transcript ("P <v>\n" per PRINT in order, then "R <ret>\n")
 *       via an external putchar. This transcript is compared byte-for-byte
 *       against interp_program() — the ORACLE.
 *
 * Residual semantics matched EXACTLY to cmpe_interp.c (the oracle):
 *   - DIV/MOD by 0 -> 0 ; INT64_MIN / -1 -> INT64_MIN ; INT64_MIN % -1 -> 0
 *   - +,-,* wrap (two's complement); comparisons yield 0/1
 *   - arrays: OOB read -> 0, OOB write -> no-op; length carried per array
 *   - PRINT records its value into the trace and returns it
 *
 * The lowering is deterministic and warning-clean.
 */
#ifndef CMPE_CMIR_H
#define CMPE_CMIR_H

#include "cmpe.h"

/* Opaque forward decls so this header does not pull cm_ir.h into the PE TUs
 * that only want the driver entry (the gate TU includes cm_ir.h itself). */
typedef struct cm_module cm_module;
typedef struct cm_arena  cm_arena;

/* A baked driver vector set: nvec rows, each ndyn i64 inputs to pe_main. */
typedef struct {
    const int64_t *vecs;   /* nvec * ndyn row-major */
    int            nvec;
    int            ndyn;
} PeDriverVecs;

/* Build a cm_module from `residual`, plus a baked driver over `dv`.
 * Returns the module (arena-owned by `arena`), or NULL on an unlowerable node
 * (writes a reason to stderr). `*out_pe_insts` (nullable) receives a rough
 * count of CMIR instructions built for pe_main+variants (pre-opt), for report.
 */
cm_module *lower_residual_to_cmir(Program *residual, cm_arena *arena,
                                  const PeDriverVecs *dv, long *out_pe_insts);

#endif /* CMPE_CMIR_H */
