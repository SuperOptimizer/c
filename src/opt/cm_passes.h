// cm_passes.h — internal declarations for the concrete v1 transform passes
// (docs/06 §6). Each transform lives in its own src/opt/cm_<pass>.c and exposes
// a single run entry point with the cm_pass run_func / run_module signature; the
// pipeline (cm_pipeline.c) references these from its static cm_pass descriptors
// under the stable kebab-case names of §9.2.
//
// This header is the seam between the pipeline's descriptor table and the pass
// bodies — it carries no state and declares only the run entry points. Passes
// that are still no-op stubs are NOT declared here (they stay local to
// cm_pipeline.c); only the implemented Set-C passes (licm, unroll, inline,
// globaldce) are exported.
#ifndef CM_OPT_CM_PASSES_H
#define CM_OPT_CM_PASSES_H

#include "cm_pass.h"

// ===========================================================================
// Set A — scalar passes (docs/06 §6.1, §6.6, §6.9, §6.3, §6.10).
// ===========================================================================

// §6.1 — SSA construction / promotion (FUNC). Promotes alloca-backed scalar
// locals whose every user is a direct load/store into SSA values, inserting
// phis via dominance frontiers. THE first phi-creating pass. Always sound (no
// UB assumption). Requires CFG+DOMTREE; preserves CFG+DOMTREE+POSTDOM.
[[nodiscard]] cm_pass_result cm_pass_mem2reg_run(cm_pass_ctx *ctx, cm_func *f);

// §6.6 — sparse conditional constant propagation (FUNC, Wegman-Zadeck). Folds
// constant values and resolves branches, deleting unreachable blocks. Requires
// CFG; preserves nothing when it folds a branch (reported at runtime).
[[nodiscard]] cm_pass_result cm_pass_sccp_run(cm_pass_ctx *ctx, cm_func *f);

// §6.9 — algebraic simplification / peephole (FUNC). Ordered pattern table run
// to a bounded fixpoint. Many rewrites are UB-tagged (each guarded at its site
// via cm_assume_active). Preserves CFG/DOMTREE unless it folds condbr(const).
[[nodiscard]] cm_pass_result cm_pass_instcombine_run(cm_pass_ctx *ctx, cm_func *f);

// §6.3 — dead code elimination (FUNC, mark-and-sweep, reverse-RPO worklist).
// Deleting a side-effect-free infinite loop is gated on CM_UB_INFINITE_LOOPS_UB;
// pure dead-value DCE is unconditional. Preserves DOMTREE/LOOPINFO if no block
// is removed (reported at runtime).
[[nodiscard]] cm_pass_result cm_pass_dce_run(cm_pass_ctx *ctx, cm_func *f);

// §6.3 — dead store elimination (FUNC, block-local, alias-gated). Removes a
// store fully overwritten by a later MUST-alias store before any may-alias read.
// Requires CM_AN_ALIAS; preserves everything (only deletes resultless stores).
[[nodiscard]] cm_pass_result cm_pass_dse_run(cm_pass_ctx *ctx, cm_func *f);

// §6.10 — control-flow simplification (FUNC). Folds constant conditional
// branches, removes unreachable/empty blocks, merges single-pred/single-succ
// chains. No UB assumptions. Invalidates CFG/DOM/LOOP when it changes the CFG.
[[nodiscard]] cm_pass_result cm_pass_simplifycfg_run(cm_pass_ctx *ctx, cm_func *f);

// §6 — integer reassociation (FUNC). Canonicalizes associative+commutative
// integer op trees (+,*,&,|,^): groups+folds constants and orders variable
// leaves deterministically so gvn/cse see more redundancy. Value-preserving at
// two's-complement wrap semantics (no UB assumption); drops NSW/NUW on rewritten
// nodes (sound). FP is never touched. Preserves CFG/DOMTREE (pure value rewrite).
[[nodiscard]] cm_pass_result cm_pass_reassociate_run(cm_pass_ctx *ctx, cm_func *f);

// jump threading (FUNC). When a block's conditional branch tests one of its own
// phis and that phi is constant on an incoming edge, that predecessor edge is
// threaded directly to the resolved branch target, bypassing the redundant test.
// No UB assumptions. Invalidates CFG/DOM/LOOP when it changes the CFG.
[[nodiscard]] cm_pass_result cm_pass_jumpthread_run(cm_pass_ctx *ctx, cm_func *f);

// §6.7 — loop-invariant code motion (FUNC). Hoists loop-invariant, always-safe
// (or assumption-gated speculatable) computations into a freshly-materialized
// loop preheader. Requires LOOPINFO+DOMTREE+ALIAS; preserves LOOPINFO+DOMTREE.
[[nodiscard]] cm_pass_result cm_pass_licm_run(cm_pass_ctx *ctx, cm_func *f);

// §6.9 — memory-idiom recognition (FUNC). Detects single-block counted loops
// implementing memset/memcpy over a contiguous unit-stride range (the loop-idiom
// analogue of LLVM's LoopIdiom). v1: recognizes the idiom but applies NO mutation
// (the loop->libc-call rewrite needs an exact SCEV trip count + overlap proof,
// both deferred); declining is always sound. Requires LOOPINFO+DOMTREE+ALIAS;
// preserves everything (no IR change in v1).
[[nodiscard]] cm_pass_result cm_pass_memidiom_run(cm_pass_ctx *ctx, cm_func *f);

// §6.8 — light loop unrolling (FUNC). v1: full unroll only, for a statically
// known small constant trip count within the per-level budget. Requires
// LOOPINFO+DOMTREE; preserves nothing (rewrites the CFG + loop structure).
[[nodiscard]] cm_pass_result cm_pass_unroll_run(cm_pass_ctx *ctx, cm_func *f);

// §6.8 — loop strength reduction (FUNC). For a basic affine IV `i = {s,+,k}`
// recognized by CM_AN_SCEV, replaces an in-loop derived multiply `i * C` (C a
// loop-invariant integer constant) that feeds a use with a fresh additive IV
// `j = {s*C, +, k*C}`: the per-iteration MUL becomes dead (later DCE removes
// it) and is replaced by a back-edge ADD. Only fires when it is a clear win
// (one MUL eliminated for one ADD + one phi, the phi sharing the IV's existing
// back edge). Requires LOOPINFO+DOMTREE+SCEV; preserves nothing structural
// (it inserts a header phi). Sound unconditionally (pure arithmetic identity
// in two's-complement wrap semantics; no UB assumption).
[[nodiscard]] cm_pass_result cm_pass_lsr_run(cm_pass_ctx *ctx, cm_func *f);

// §6.5 — function inlining (MODULE). Cost-model-driven; single-call-site
// always-inline then delete the (internal) callee. Carries callee assumption
// metadata into the caller via the §06-Q3 intersection fallback when the
// caller/callee assumption sets differ. Requires CALLGRAPH; preserves nothing.
[[nodiscard]] cm_pass_result cm_pass_inline_run(cm_pass_ctx *ctx, cm_module *m);

// §6 — if-conversion / branch-to-select (FUNC). Converts an empty control-flow
// diamond (if(c) x=a; else x=b;) whose merge is a phi into a branchless
// `select` (cmov/csel), removing a hard-to-predict branch. Pure control->data
// conversion; needs NO UB assumption (empty arms => nothing speculated).
// Invalidates CFG/DOM/LOOP (it deletes edges + phis); a later simplifycfg pass
// reclaims the now-unreachable arm blocks.
[[nodiscard]] cm_pass_result cm_pass_ifconvert_run(cm_pass_ctx *ctx, cm_func *f);

// §6.10 — global dead-code / internalize (MODULE). Removes unreferenced internal
// functions (post-inline cleanup; LTO-critical). Requires CALLGRAPH; preserves
// nothing at module granularity.
[[nodiscard]] cm_pass_result cm_pass_globaldce_run(cm_pass_ctx *ctx, cm_module *m);

// Tail-call optimization (FUNC). Turns SELF-recursive tail calls into a loop
// back to the function entry (the provably-safe subset of TCO; general tail
// calls are left to a future backend tail-marker). No UB assumptions; bails to
// a no-op on any doubt. Rewrites the CFG (new pre-header + back edges) so it
// preserves nothing.
[[nodiscard]] cm_pass_result cm_pass_tailcall_run(cm_pass_ctx *ctx, cm_func *f);

// X3 PROTOTYPE — e-graph / equality-saturation simplification of pure integer
// expression DAGs (FUNC). Builds an egg-style acyclic e-graph per block over the
// side-effect-free integer ops, saturates a SOUND rule set (identities, strength
// reduction, constant folding) with deferred rebuilding, extracts the lowest-cost
// form, and rewrites on a strict op-count win. Value-preserving at two's-complement
// wrapping semantics (no UB assumption; drops nsw/nuw). Registered but left OUT of
// the default pipeline (prototype). Preserves CFG/DOMTREE (pure value rewrite).
[[nodiscard]] cm_pass_result cm_pass_egraph_run(cm_pass_ctx *ctx, cm_func *f);

// X2 PROTOTYPE — peephole SUPEROPTIMIZER (FUNC). For a short pure-integer
// expression sub-DAG rooted at a block instruction, SEARCHES candidate
// straight-line sequences (add/sub/mul/and/or/xor/shl-by-const/neg/not) for a
// strictly-cheaper form and PROVES equivalence for ALL inputs by EXHAUSTIVE
// evaluation over the complete (finite) input domain — admitted only when that
// domain is enumerable (inputs*bits within a fixed budget); otherwise it declines
// (sound). No sampling, no external SMT dependency. Value-preserving at
// two's-complement wrapping semantics (no UB assumption; drops nsw/nuw; excludes
// div/rem, out-of-range shifts, FP, memory). Gated default-OFF: runs only when
// env CM_SUPEROPT=1; registered but NOT sequenced into any -O level (prototype).
// Preserves CFG/DOMTREE (pure value rewrite).
[[nodiscard]] cm_pass_result cm_pass_superopt_run(cm_pass_ctx *ctx, cm_func *f);

#endif // CM_OPT_CM_PASSES_H
