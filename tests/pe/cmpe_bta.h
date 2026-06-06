/* cmpe_bta.h — OFFLINE binding-time analysis (BTA) for CMsub (PE2).
 *
 * A two-level (annotated) program = the CMsub AST + an S/D tag on every node.
 * BT (binding time) is the 2-point lattice  S < D  (S = static / known at
 * specialization time and evaluated then; D = dynamic / residualized).
 *
 * The BTA is a MONOTONE CONGRUENT fixpoint: start optimistic (everything S),
 * propagate D until stable. CONGRUENCE is the soundness core — any node that
 * depends on a D value is itself D. When unsure: D (sound, less specialization,
 * never wrong — the binding-time analog of "when unsure, MAY-alias").
 *
 * MONOVARIANT: one binding-time division per function (a param is S iff EVERY
 * call passes an S argument for it). Polyvariance is a later refinement.
 *
 * The annotation is stored OUT-OF-LINE (a map keyed by Expr* identity + a per-
 * function param/var division), so the AST itself is untouched and the existing
 * online mix / interpreter are unaffected.
 */
#ifndef CMPE_BTA_H
#define CMPE_BTA_H

#include "cmpe.h"

typedef enum { BT_S = 0, BT_D = 1 } BT;   /* S < D (monotone lattice)        */

/* A binding-time division for one entry: which of main's params are S/D.
 * The caller supplies the names of the STATIC params (the rest are D). */
typedef struct {
    const char *const *static_params;  /* names of main's static params      */
    int                nstatic;
} BTDivision;

/* The result of BTA: the two-level program. Opaque; query with bta_of_expr /
 * bta_of_param. Owns its internal maps; free with bta_free. */
typedef struct BTA BTA;

/* Run the congruent monotone BTA. `div` gives main's static params; every other
 * main param is dynamic. Computes, to fixpoint, a congruent S/D tag for every
 * expression node and every function parameter/variable. */
BTA *bta_run(Program *p, const BTDivision *div);

/* The binding time of an expression node (BT_S or BT_D). */
BT bta_of_expr(const BTA *b, const Expr *e);

/* The binding time of function f's parameter i (the monovariant param division).*/
BT bta_of_param(const BTA *b, const char *fname, int i);

/* The binding time of a variable (param/let/anew) `var` within function f.
 * This is the CONGRUENT var division: D iff it ever depends on a D value
 * (a D init, a D-valued set, an assignment under a D-trip loop, ...). The
 * offline specializer uses THIS (not the init's node BT) to decide whether a
 * let var is a static value or a residual variable. */
BT bta_of_var(const BTA *b, const char *fname, const char *var);

/* CONGRUENCE CHECKER: verify the annotation is congruent — assert that no S
 * node has a D sub-dependency, that an S binop has only S operands, that a
 * static `if` (S cond) is consistent, that a var's uses agree with its binding,
 * etc. Returns true if congruent; on failure writes a diagnostic to stderr.
 * This is a guard: a non-congruent division would let the offline mix produce a
 * residual computing a DIFFERENT function (the cardinal sin). */
bool bta_check_congruent(const BTA *b, Program *p);

/* Pretty-print the annotated program (each node tagged S/D) for inspection. */
char *bta_annotated_str(const BTA *b, Program *p);

void bta_free(BTA *b);

/* ---- the offline two-level specializer (cmpe_mix_offline.c) --------------
 * Specialize p using the precomputed congruent BTA + the entry binding values.
 * The bindings must match the BTA's entry division (static value <=> S param).
 * Obeys the annotation blindly; returns a residual CMsub program. */
Program *mix_offline(Program *p, const BTA *bta,
                     const Binding *binds, int nbinds, int unfold_budget);

#endif
