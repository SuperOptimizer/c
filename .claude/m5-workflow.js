export const meta = {
  name: 'cm-m5-optimizer',
  description: 'Implement M5: pass manager + mid-level SSA pipeline to -O2, flag-tagged UB, csmith-diff clean on both targets, per docs/06',
  phases: [
    { title: 'PassSeam', detail: 'pass manager + analyses (domtree/loopinfo/alias) + assumption-flag predicate + verify-between-passes + -O mapping' },
    { title: 'Passes', detail: 'scalar (mem2reg/sccp/instcombine/dce/simplifycfg), redundancy (gvn/cse+alias), loop+module (licm/unroll/inline/globaldce) — parallel' },
    { title: 'Integrate', detail: 'cmcc -O0/1/2 + -f flag plumbing, pipeline assembly, csmith-diff harness both arches, opt-quality bands' },
    { title: 'Review', detail: 'adversarial: miscompile hunt via csmith, UB-flag tagging discipline, determinism under transforms, verify-between-passes' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'

const COMMON = `
You are implementing M5 of the **cm** C toolchain in pure C23. Working dir: ${ROOT}.
Authoritative spec: docs/06-optimizer.md (§4 pass manager, §5 assumption-flag predicate, §6 the pass set, §7 analysis/preserve matrix, §8 verify-after-every-pass, §9.1 the -O->assumption default table, §10 invariants, §12 LTO), docs/05-cmir.md (§11 verifier, §12 the cm_ub_assumption enum + cm_ub_set), docs/13-resolutions.md (locked: GCC-compatible -O2 UB defaults; narrow CM_UB_C11_FORWARD_PROGRESS on at -O2, aggressive infinite-loop UB -Ofast only §05-OQ6; CMIR assumption-region scope construct with sound intersection fallback §06-Q3; v1 alias oracle = TBAA + distinct-alloca + no-capture §06-Q4; defined-behavior-only csmith gating config §11-OQ3).

GOAL OF M5 (docs/12 M5 gate): a real pass manager + the standard mid-level SSA pipeline up to -O2, CORRECTNESS-FIRST. Each transform is TAGGED to the UB assumption flag it requires (brief §UB policy); -O levels only set defaults via the §9.1 table. The exit gate is csmith-diff CLEAN (zero miscompiles) on a large randomized corpus differentially vs a reference cc, on BOTH x86-64 and arm64; exec-conformance ratcheted up; -O2 codegen within opt-quality bands; per-pass CMIR dumps byte-stable; the CMIR verifier runs BETWEEN EVERY PASS (CI mode). LTO scaffolding may begin but is NOT gated here.

M0-M4 ARE DONE AND COMMITTED -- build on them, do not reimplement.
- M0 src/support/: arenas, vectors, hashmap, interner, sort, apint/apfloat, textout, io. src/diag/: diag engine.
- M1 src/cpp/, M2 src/parse/, M3 src/sema/: the frontend -> verified typed AST.
- M4 src/ir/: CMIR (cm_ir.h: module/func/block/value/inst; opcodes; cm_irbuilder.h; cm_irprint.h print/parse byte-identical round-trip; cm_irverify.h cm_ir_verify -- the verifier, HARD error on malformed IR). src/codegen/: cm_lower (AST->CMIR, currently -O0 alloca/load/store for ALL locals so NO phis exist yet -- mem2reg is THE first M5 pass and will create phis), cm_target (dual-target desc), cm_mir + cm_regalloc (target-neutral linear-scan) + x86/arm64 isel+emit (-S text), cm_compile (frontend<->backend seam). out/cmcc: -S/-c/-o/--dump-cmir/-target, drives lower->verify->backend->scaffold clang-as->ld.lld static.
- The CMIR carries a module-scope assumption set (cm_ub_set of cm_ub_assumption / CM_UB_*). If the enum/set doesn't exist yet in src/ir, CREATE it per docs/05 §12.1 (serialized, stable-numbered) as part of the seam.
- Execution: ${VM} <x86_64|aarch64> <static-elf> -> exits with the ELF's exit code. Build path: cmcc -S -target T-linux -> clang -target T-linux-gnu -c -> ld.lld -static with src/rt/crt0_T.s. Both VMs work.
- csmith 2.3.0 is installed at /opt/homebrew/bin/csmith; headers at /opt/homebrew/include/csmith-2.3.0 (csmith.h). It is third-party test tooling (allowed, docs/13 §11-OQ2), never in the build path.
- build.c is the declarative-C-graph build tool; extend node tables in the existing style.

HARD RULES: pure C23, clang -std=c23 -pedantic-errors -Wall -Wextra ZERO warnings. cm_*/CM_*. No global mutable state, no static non-const state-carrying locals. [[nodiscard]]+cm_status+CM_TRY. DETERMINISM (docs/02 §7, docs/06 §10): the pipeline is a FIXED ordered list (no dynamic reordering); worklists seeded deterministically (reverse-RPO / dominator-preorder, NEVER hash-map iteration order); per-pass --dump-cmir byte-stable + byte-identical across a double run; no host qsort/printf(%g)/time reaching output. CORRECTNESS over cleverness: a transform that needs an assumption MUST check cm_assume_active(ctx, CM_UB_X) before applying it -- an untagged UB assumption is a csmith-diff time bomb. The verifier runs after every pass in CI mode; a pass that produces malformed IR is a hard failure, never silently accepted.

New code lives under src/opt/. Write real, compiling, warning-clean C23.
`

// ---------------------------------------------------------------------------
phase('PassSeam')

const seam = await agent(`${COMMON}

PHASE 1 — THE PASS-MANAGER SEAM (you run alone; all passes build on this). Get the pass/analysis/assumption interfaces + verify-between-passes right.

Read docs/06 §4 (pass manager: registry by stable name, FIXED deterministic pipeline, analysis cache keyed by (unit, analysis-id), invalidation engine where transforms declare preserved analyses, per-pass dump/trace/timing hooks, post-pass verification driver), §4.2 (two unit kinds: CM_PASS_MODULE, CM_PASS_FUNC; loop passes are FUNC passes consuming LoopInfo), §4.3 (analysis vs transform passes; analysis takes const, transform returns cm_changed + declares required/preserved analyses + required assumption flags), §5 (the cm_assume_active(ctx, CM_UB_X) predicate; module-scope assumption set), §7 (analysis/preserve matrix), §8 (verify after every pass), §9.1 (the -O -> assumption default table). Also docs/05 §12.1 for cm_ub_assumption/cm_ub_set if not present.

Produce:
1. (if absent) src/ir/cm_ub.h / cm_ub.c — enum cm_ub_assumption { CM_UB_STRICT_OVERFLOW, CM_UB_STRICT_ALIASING, CM_UB_DELETE_NULL_DEREF, CM_UB_DEFINED_OOB_NONE, CM_UB_INFINITE_LOOPS_UB, CM_UB_C11_FORWARD_PROGRESS, CM_UB_FINITE_MATH, CM_UB_ASSOC_MATH, CM_UB_NO_TRAPPING_MATH, CM_UB_NO_SIGNALING_NAN, CM_UB_INT_DIV_NONNEG_OK, CM_UB_NO_OBJECT_LIFETIME_UB } (stable-numbered, serialized) + cm_ub_set (bitset) with set/test/union/intersect. Wire it into the cm_module's module-scope assumption set if not already there. (If src/ir already defines these, reuse; do not duplicate.)
2. src/opt/cm_pass.h / cm_pass.c — the pass + pass-manager core: cm_pass (kind FUNC/MODULE, stable name, fn ptr, required/preserved analysis ids, required assumption flags), cm_pass_ctx (gives cm_assume_active + access to the analysis cache + the diag engine + arena), cm_pass_manager (registry, an ordered pipeline, the analysis cache + invalidation, run-with-verify-between-passes driver: after each transform that reports changed, run cm_ir_verify in CI/debug mode and HARD-fail on malformed IR; invalidate non-preserved analyses).
3. src/opt/cm_analysis.h / cm_analysis.c — the analysis framework + these analyses: CM_AN_DOMTREE (dominator tree, iterative, deterministic), CM_AN_LOOPINFO (natural loops from the dom tree, outer-to-inner deterministic order), CM_AN_ALIAS (the v1 oracle per docs/13 §06-Q4: type-based gated by CM_UB_STRICT_ALIASING + distinct-alloca + no-capture/no-escape -- designed so a more precise impl can replace it without touching consumers). Analyses are pure, cached, recomputed on miss.
4. src/opt/cm_pipeline.h / cm_pipeline.c — the -O level -> (pipeline + default assumption set) mapping per docs/06 §9.1 EXACTLY (O0 minimal, O1, O2 gcc-ish with the cheap-safe assumptions on, O3, Os, Oz, Ofast all-on); the driver resolution of -O plus -f.../-fno-... overrides into the active cm_ub_set and the ordered pass list. Provide cm_opt_run(module, opt_level, ub_set, diag, verify_mode) -> cm_status as the entry the driver calls. For the M5 gate the pipeline at each level lists the passes the next phase implements; stub-reference any not-yet-built pass so the seam links, and the integrator fills the real list.

VERIFY: every new .c compiles -fsyntax-only clean (-Isrc/support -Isrc/diag -Isrc/ir -Isrc/codegen -Isrc/opt). Scratch test: build a tiny CMIR module, register a no-op pass, run the manager with verify-between-passes, confirm the verifier runs and the analysis cache invalidates. Delete scratch before returning.

Return JSON: files; verbatim cm_pass / cm_pass_ctx / cm_pass_manager APIs; the analysis API (how a pass requests CM_AN_DOMTREE/LOOPINFO/ALIAS); the cm_assume_active signature; the cm_opt_run signature + how a pass is registered into a pipeline; and the cm_ub_assumption enum location. Be precise -- pass agents implement against these.`,
  { label: 'pass-seam', phase: 'PassSeam', schema: {
    type: 'object', required: ['ok', 'files', 'pass_api', 'analysis_api', 'assume_api', 'pipeline_api', 'notes'],
    properties: {
      ok: { type: 'boolean' }, files: { type: 'array', items: { type: 'string' } },
      pass_api: { type: 'string' }, analysis_api: { type: 'string' }, assume_api: { type: 'string' },
      pipeline_api: { type: 'string', description: 'cm_opt_run + how a pass registers into a pipeline + -O/-f resolution' },
      notes: { type: 'string' },
    },
  }})

if (!seam || !seam.ok) { log('PASS SEAM FAILED — aborting M5.'); return { aborted: 'pass-seam', seam } }
log('Pass-manager seam done. Pass agents build on it.')

const SHARED = `
The pass-manager seam is done. USE THESE REAL APIs verbatim:
== pass / pass-manager == ${seam.pass_api}
== analysis (domtree/loopinfo/alias) == ${seam.analysis_api}
== assumption predicate == ${seam.assume_api}
== pipeline (cm_opt_run + registration + -O/-f) == ${seam.pipeline_api}
Seam files: ${JSON.stringify(seam.files)}
Each pass: a cm_pass with a stable name, declared required/preserved analyses + required assumption flags, implemented in a NEW src/opt/*.c, registered so the pipeline can schedule it. A transform MUST guard any UB-dependent rewrite with cm_assume_active(ctx, CM_UB_X). Keep the seam compiling.
`

// ---------------------------------------------------------------------------
phase('Passes')

const SETS = [
  { key: 'scalar', prompt: `${COMMON}\n${SHARED}

PHASE 2 — SET A: scalar passes — mem2reg, sccp, instcombine, dce, simplifycfg.
Read docs/06 §6.1 (mem2reg: SSA construction -- promote promotable allocas to SSA values + insert phis via dominance frontiers; THIS creates the first phis in the toolchain -- the verifier's phi/SSA rules now get exercised), §6.6 (sccp: sparse conditional constant propagation), §6.9 (instcombine/peephole: algebraic simplification -- MANY rewrites are UB-tagged: e.g. 'x+1>x => true' needs CM_UB_STRICT_OVERFLOW; guard each), §6.3 (dce: dead code elim, deterministic reverse-RPO worklist), §6.10 (simplifycfg: merge/remove blocks, fold trivial branches). Implement each as a cm_pass in src/opt/cm_mem2reg.c, cm_sccp.c, cm_instcombine.c, cm_dce.c, cm_simplifycfg.c. mem2reg is the priority and must be rock-solid (it underpins everything). Tag every UB-dependent instcombine rewrite to its CM_UB_* flag. Worklists deterministic.
VERIFY -fsyntax-only clean; if feasible run mem2reg on a small module and verify the result. Return JSON {files, compile_ok, ub_tags, summary}.` },
  { key: 'redundancy', prompt: `${COMMON}\n${SHARED}

PHASE 2 — SET B: redundancy passes — cse / gvn (with redundant-load elimination), plus any alias-consuming helper.
Read docs/06 §6.4 (cse = local/dominator value numbering; gvn = global, dominator-based, with redundant-load elimination requiring CM_AN_ALIAS; load elimination across stores is SOUND only under the alias oracle's guarantees -- and TBAA-based disambiguation requires CM_UB_STRICT_ALIASING, so guard type-based load forwarding with cm_assume_active). Implement in src/opt/cm_gvn.c (and cm_cse.c if you split them). Requires CM_AN_DOMTREE; gvn also CM_AN_ALIAS. Deterministic value numbering (no hash-order). Be CONSERVATIVE: when the alias oracle says 'may alias', do NOT forward/eliminate. Correctness over coverage -- this is a prime csmith-diff miscompile source.
VERIFY -fsyntax-only clean. Return JSON {files, compile_ok, ub_tags, summary}.` },
  { key: 'loop-module', prompt: `${COMMON}\n${SHARED}

PHASE 2 — SET C: loop + module passes — licm, (light) unroll, inline, globaldce/internalize.
Read docs/06 §6.7 (licm: hoist loop-invariant code, requires CM_AN_LOOPINFO+CM_AN_DOMTREE; hoisting a possibly-trapping op out of a loop that might not execute needs care -- only hoist if guaranteed-to-execute or the op is safe-to-speculate; division/load hoisting is UB/fault-sensitive, guard appropriately), §6.8 (unroll: light, deterministic trip-count-based only in v1), §6.5 (inline: cost-model-driven MODULE pass -- callee instr count threshold per -O level, single-call-site always-inline then delete callee; the assumption-region intersection rule per docs/13 §06-Q3 when caller/callee UB sets differ), §6.10 (globaldce/internalize: remove unreferenced internal functions). Implement in src/opt/cm_licm.c, cm_unroll.c, cm_inline.c, cm_globaldce.c. Cost models STATIC + deterministic (no profiles -- docs/13 §06-Q5).
VERIFY -fsyntax-only clean. Return JSON {files, compile_ok, ub_tags, summary}.` },
]

const passes = await pipeline(
  SETS,
  p => agent(p.prompt, { label: `impl:${p.key}`, phase: 'Passes', schema: {
    type: 'object', required: ['files', 'compile_ok', 'summary'],
    properties: { files: { type: 'array', items: { type: 'string' } }, compile_ok: { type: 'boolean' }, ub_tags: { type: 'string' }, summary: { type: 'string' } },
  }}).then(r => ({ ...r, key: p.key })),
)
log(`Pass sets: ${passes.filter(Boolean).map(r => `${r.key}:${r.compile_ok?'ok':'FAIL'}`).join(' ')}`)

// ---------------------------------------------------------------------------
phase('Integrate')

const integrate = await agent(`${COMMON}\n${SHARED}

PHASE 3 — INTEGRATION: -O plumbing, assemble the pipeline, and pass csmith-diff CLEAN on both arches.
Pass sets delivered:
${passes.filter(Boolean).map(r => `- ${r.key}: ${JSON.stringify(r.files)} compile_ok=${r.compile_ok}\n  ${r.summary}`).join('\n')}

Steps:
1. Register all passes into the -O0/-O1/-O2/-O3/-Os/-Oz/-Ofast pipelines per docs/06 §9.1 (real ordered lists now, not stubs). Resolve all cross-pass seam errors. Wire cm_opt_run into cmcc between lower and backend: add -O0/-O1/-O2/-O3/-Os/-Oz/-Ofast and -f.../-fno-... flags resolving into the active cm_ub_set (per the §9.1 table); default remains -O0. --dump-cmir after the pipeline must be byte-stable; add a -fverify-each (or always-on in CI) that runs the verifier between every pass and hard-fails on malformed IR.
2. Edit build.c: add src/opt/*.c (and src/ir/cm_ub.c if new) nodes (-Isrc/opt), link into cmcc, add an opt test node + the csmith-diff harness node. Existing node-table style.
3. exec-conformance at -O2: re-run the M4 tests/codegen suite at -O2 on BOTH arches (cmcc -O2 -S ...). All must still produce the right exit codes -- this is the first proof the optimizer doesn't miscompile the known-good corpus. Also re-run at -O0 to confirm no regression.
4. csmith-diff harness (tests/opt/csmith_diff.sh): the GATE. Loop N times (default e.g. 200, parameterizable): csmith --no-... generates a DEFINED-BEHAVIOR-biased program (use csmith flags that minimize UB; per docs/13 §11-OQ3 run the gating differential in a defined-behavior-only config) with -I/opt/homebrew/include/csmith-2.3.0; compile it with the host clang as the REFERENCE (native, run directly) AND with our cmcc -O2 for x86_64 and aarch64 (-> assemble -> ld.lld -static -> run via ${VM}); the programs print a final checksum and exit -- compare our exit/stdout against the reference. ZERO miscompiles required. On a mismatch, save the seed + .c for triage. Make it deterministic-seeded so failures reproduce. (If csmith programs need libc beyond the freestanding crt0, link with the VM's musl: simplest is to compile csmith output to an object with our cmcc and link with the Alpine toolchain INSIDE the VM, OR restrict csmith to a libc-free subset that returns its checksum as the process exit code. Pick the approach that actually runs; document it. The point is a real differential.) Run a smaller batch (e.g. 30) in this integration to PROVE the harness works and is clean; the full batch can be a longer CI run.
5. opt-quality: a few size/perf sanity checks that -O2 output is in-band (e.g. -O2 produces fewer instructions than -O0 on a loop kernel); not required to beat the reference.

Do real edits until: ./build clean (zero warnings); exec-conformance passes at -O0 AND -O2 on both arches; the csmith-diff smaller batch is CLEAN (zero miscompiles) on both arches; verifier runs between passes; --dump-cmir byte-stable + double-run identical; no regression (cpp-torture/parse/sema/ir-roundtrip green); second ./build up-to-date.
Return JSON -- report the csmith batch size run, miscompiles found (must be 0), and which arches were differentially tested.`,
  { label: 'integrate', phase: 'Integrate', schema: {
    type: 'object', required: ['builds', 'exec_O0', 'exec_O2', 'csmith_batch', 'csmith_miscompiles', 'csmith_arches', 'verify_between_passes', 'determinism_pass', 'no_regression', 'remaining_issues', 'summary'],
    properties: {
      builds: { type: 'boolean' }, exec_O0: { type: 'boolean' }, exec_O2: { type: 'boolean' },
      csmith_batch: { type: 'number' }, csmith_miscompiles: { type: 'number' }, csmith_arches: { type: 'string' },
      verify_between_passes: { type: 'boolean' }, determinism_pass: { type: 'boolean' },
      no_regression: { type: 'boolean' }, remaining_issues: { type: 'array', items: { type: 'string' } }, summary: { type: 'string' },
    },
  }})

// ---------------------------------------------------------------------------
phase('Review')

const review = await agent(`${COMMON}\n${SHARED}

PHASE 4 — ADVERSARIAL REVIEW of M5. The optimizer is the #1 silent-miscompile source. Read src/opt/ and HUNT miscompiles via csmith + targeted probes.
Integration report: ${JSON.stringify(integrate)}

Priority checks:
1. MISCOMPILE HUNT (the gate): run csmith-diff yourself with a FRESH batch (e.g. 50-100 new seeds, defined-behavior-biased) at -O2 on BOTH x86_64 and aarch64 vs host clang reference. ANY mismatch is a blocker -- triage to the offending pass, minimize, fix. Also hand-craft adversarial cases for the classic optimizer bugs: signed-overflow assumption applied without CM_UB_STRICT_OVERFLOW active; load forwarding across an aliasing store; GVN merging values that differ in NaN/sign-of-zero; LICM hoisting a trapping div out of a never-executed loop; mem2reg mishandling a partially-initialized alloca or address-taken local (must NOT promote address-escaping allocas); inline breaking when caller/callee UB sets differ (intersection rule).
2. UB-FLAG TAGGING DISCIPLINE: grep every pass for rewrites that assume no-signed-overflow / strict-aliasing / no-null-deref / finite-math etc. and confirm EACH is guarded by cm_assume_active(ctx, CM_UB_X). An untagged UB assumption is the bug. List every UB-dependent rewrite and its guard.
3. DETERMINISM under transforms: --dump-cmir after -O2 byte-identical across a double run (re-run yourself); worklists seeded reverse-RPO/dom-order not hash-order; pipeline fixed/ordered; no host qsort/printf(%g)/time.
4. VERIFY-BETWEEN-PASSES actually runs and catches: temporarily make a pass emit malformed IR (in a scratch copy) and confirm the manager hard-fails; revert.
5. mem2reg correctness (it creates the first phis): phis correct at dominance frontiers; address-taken/volatile/escaping allocas NOT promoted; the verifier's SSA/phi rules pass on promoted output.
6. -O level fidelity: -O0 still runs minimal pipeline (debuggable, no UB weaponization); -O2 matches the §9.1 default assumption set (gcc-ish); -Ofast turns on all. Spot-check the resolved cm_ub_set per level.
7. No regression: exec-conformance at -O0 and -O2 both arches; cpp-torture/parse/sema/ir-roundtrip green; warning-clean; no global mutable / static state-carrying locals.

For each finding: file:line, severity, fix. Fix blockers/majors (ESPECIALLY any miscompile) yourself and re-verify build + csmith-diff clean + exec-conformance + no-regression. Report fixed vs remaining, the csmith batch size you ran, and miscompiles found/fixed.
Return JSON.`,
  { label: 'review', phase: 'Review', schema: {
    type: 'object', required: ['verdict', 'findings', 'fixed', 'still_builds', 'csmith_clean', 'csmith_batch_reviewed', 'summary'],
    properties: {
      verdict: { type: 'string', enum: ['clean', 'fixed-all-blockers', 'blockers-remain'] },
      findings: { type: 'array', items: { type: 'object', properties: {
        file: { type: 'string' }, severity: { type: 'string' }, issue: { type: 'string' }, status: { type: 'string' } } } },
      fixed: { type: 'array', items: { type: 'string' } },
      still_builds: { type: 'boolean' }, csmith_clean: { type: 'boolean' },
      csmith_batch_reviewed: { type: 'number' }, summary: { type: 'string' },
    },
  }})

return {
  pass_seam: { ok: seam.ok, files: seam.files },
  passes: passes.filter(Boolean).map(r => ({ key: r.key, compile_ok: r.compile_ok, files: r.files })),
  integrate, review,
}
