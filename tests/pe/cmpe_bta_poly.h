/* cmpe_bta_poly.h — POLYVARIANT binding-time analysis for CMsub (research
 * route 2). A SOUND generalization of the monovariant BTA in cmpe_bta.c:
 *
 *   monovariant: var_bt[func][name]            -- ONE binding-time per var
 *   polyvariant: var_bt[(func, param-BT-pattern)][name]
 *                                              -- one division per CONTEXT
 *
 * The CONTEXT is the binding-time pattern of the function's parameters (a bit
 * per param: S=0/D=1). A function is analyzed once per distinct param-BT-pattern
 * it is called with (polyvariance by param division — Bulyonkov/Consel; the
 * Unmix architecture). This lets a callee used in several binding-time contexts
 * (e.g. a helper called once with (S,D) and once with (D,D)) get a PRECISE,
 * separately congruent division per context, rather than the monovariant join.
 *
 * TERMINATION: the 2-point domain S<D makes the per-function pattern space FINITE
 * (2^nparams). Polyvariance by BT-pattern therefore terminates by construction:
 * each (func, pattern) is a distinct, finitely-many analysis context, discovered
 * by a worklist; the within-context fixpoint is the same monotone S<D fixpoint.
 *
 * CONGRUENCE preserved per context: each (func,pattern) division is computed by
 * the SAME congruent transfer as the monovariant BTA, so a D input never feeds an
 * S node WITHIN a context. Soundness is identical to monovariant, refined by
 * context. (Where polyvariance discovers no extra contexts — e.g. a function
 * called with a single pattern, or main — it coincides exactly with monovariant.)
 *
 * This header is ADDITIVE; it does not touch cmpe_bta.{h,c}.
 */
#ifndef CMPE_BTA_POLY_H
#define CMPE_BTA_POLY_H

#include "cmpe_bta.h"   /* BT, BTDivision, Program, Expr */

typedef struct BTAP BTAP;

/* Run the polyvariant congruent BTA. `div` gives main's static params (as in the
 * monovariant bta_run). Discovers, by worklist over (func, param-BT-pattern)
 * contexts reachable from main, a separately-congruent division per context. */
BTAP *btap_run(Program *p, const BTDivision *div);

/* Number of distinct (func, pattern) contexts discovered. */
int  btap_ncontexts(const BTAP *b);

/* For a given function, how many distinct param-BT-patterns were realized. */
int  btap_npatterns(const BTAP *b, const char *fname);

/* The binding time of node e / var, in context ctx (0..ncontexts-1). */
BT   btap_of_expr_ctx(const BTAP *b, int ctx, const Expr *e);
BT   btap_of_var_ctx (const BTAP *b, int ctx, const char *fname, const char *var);

/* Monovariant-equivalent queries: the division of the UNIQUE context reached for
 * `fname` (asserts the function is single-pattern; main is always single). For a
 * multi-pattern function use the _ctx forms. */
BT   btap_of_var (const BTAP *b, const char *fname, const char *var);
BT   btap_of_param(const BTAP *b, const char *fname, int i);

/* Per-context congruence check: every (func,pattern) division must be congruent. */
bool btap_check_congruent(const BTAP *b, Program *p);

void btap_free(BTAP *b);

#endif
