export const meta = {
  name: 'cm-m16-opt-passes',
  description: 'A2-A4 Opt&Correctness: develop 7 NEW optimization passes in parallel, each in an isolated git worktree, each implemented + wired + verified against the dual-oracle harness (gcc&clang) at all -O levels with NO self-host regression. Returns per-pass results for serial integration into main.',
  phases: [
    { title: 'DevelopPasses', detail: '7 worktree-isolated agents, one per new pass (peephole/isel, reassociation, jump-threading, tail-call, loop strength reduction, mem-idioms, if-conversion/cmov); each implements, wires into the pipeline, and verifies correctness via the dual-oracle harness + self-host' },
    { title: 'Report', detail: 'collate per-pass results: did it build, is it correct (0 oracle-confirmed miscompiles all -O levels), does self-host stay byte-identical, measured code-size/quality delta, and whether it is integration-ready or must be dropped' },
  ],
}

const ROOT = '/Users/forrest/c'

const COMMON = `
You are adding a NEW optimization pass to the **cm** C toolchain (pure C23). cm is SELF-HOSTING (run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3") with a 12-pass mid-level SSA optimizer (mem2reg, sccp, instcombine, simplifycfg, dce, cse, gvn, licm, inline, unroll, adce, globaldce) + linear-scan regalloc + x86-64/arm64 isel. This is the Optimization & Correctness milestone: every -O level must be as correct as -O0; a pass that introduces ANY miscompile is DROPPED, not shipped.

YOU WORK IN AN ISOLATED GIT WORKTREE (your own copy of the repo) so you do not collide with the other pass-development agents. Build and test entirely within your worktree. Do NOT touch other passes.

THE PASS INTERFACE:
- Pass impl lives in src/opt/cm_<name>.c. Declare it in src/opt/cm_pipeline.c with FUNC_PASS(P_<name>, "<name>", <requires_an>, <preserves_an>, cm_pass_<name>_run) (or MOD_PASS for module-level), add &P_<name> to k_all_passes[], and SEQ(...) it into the -O2 and/or -O3 pipeline in cm_opt_build_pipeline at the right point.
- It MUST be registered in build.c: add an OPT_<name>_in/out pair (mirroring OPT_cse_in/out at build.c:388-391) AND add out/cm_<name>.o to whatever links cmcc (find where cm_cse.o is linked and add yours alongside). Without the build.c wiring it won't compile/link.
- Operate on the CMIR SSA (cm_func / cm_mir as appropriate — match how the existing similar pass does it; read a neighbor pass like cm_instcombine.c or cm_gvn.c for the idioms: iterating blocks/insts, building/using analyses via cm_pm_*, rewriting SSA, preserving the verifier).
- The CMIR verifier (-fverify-each) must accept your output. Determinism is mandatory (no pointer-order/hash-order dependence in emitted code).

CORRECTNESS GATING (non-negotiable): after implementing, verify with the dual-oracle harness in ${ROOT}/tests/diff/ : run a csmith + yarpgen batch through tests/diff/run.sh (or diff_one.sh per program) at ALL -O levels (-O0..-Os); the gcc-AND-clang agreement filter must report 0 cm value-miscompiles attributable to your pass. Then run_selfhost.sh must stay BYTE-IDENTICAL and the 4 gates (cpp/sema/parse/codegen) + torture ratchet (floor 1468, 0 miscompiles) must hold. If your pass causes ANY miscompile or self-host divergence you cannot fix cleanly, DISABLE it (leave the code but don't SEQ it into the pipeline) and report that honestly — a dropped correct-but-unintegrated pass is fine; a shipped miscompile is not.

BUILD: ./build (host clang) inside your worktree. 'rm -rf out && ./build' before measuring. Warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). cm_*/CM_*. NOTE: codegen gate false-fails unless out/ir_serial_roundtrip built first (./build test/ir_serial_roundtrip).
HYGIENE: timeouts on EVERY cmcc/VM/fuzz command; CM_ARENA_MAX_MB=1500 on fuzz input; stop VMs after a batch. NOTE: the single shared VM (port 2322) may be contended by sibling agents — prefer host-runnable oracle checks + targeted small VM runs; keep VM use short; if the VM is flaky, rely on self-host byte-identity + the harness's host-side oracle agreement as the primary correctness signal and note VM contention.
HARD RULES: DO NOT regress self-host or the 4 gates or torture (1468) or M8/M9/sanitizers/driver/unwinding. Determinism. Correctness strictly over code-quality: a smaller .text that miscompiles is a FAILURE.
MEASURE: report code-size (.text bytes or instruction count) and any spill/quality delta vs the pass OFF, on a small sample, so integration can judge value.
`

const PASSES = [
  { key: 'peephole', title: 'Peephole/isel patterns',
    spec: 'A target-level PEEPHOLE / improved instruction-selection pass: fuse common patterns the current isel leaves suboptimal — address-mode folding (base+index*scale+disp into a single load/store / lea), redundant mov elimination, test/cmp+branch fusion, strength-reduce multiply-by-constant to shift/lea sequences, fold compare-with-zero into flag-setting ops, combine consecutive shifts/ands. Operate late (on cm_mir machine IR, after isel) for x86-64 AND arm64, respecting each ISA. This is pure local rewriting — high value, low risk if each rewrite is individually sound.' },
  { key: 'reassociate', title: 'Reassociation',
    spec: 'A REASSOCIATION pass on associative/commutative integer ops (+, *, &, |, ^): canonicalize operand order and tree shape (e.g. left-leaning, constants grouped) so that (a+1)+(b+2) -> a+b+3 and so CSE/GVN see more redundancy. Constant-fold the grouped constants. Must respect that floating-point and signed-overflow-sensitive reassociation is only legal under the right assumptions — restrict to integer ops where it is value-preserving (or wrapping ints). Pure scalar SSA pass; place BEFORE gvn/cse in the pipeline so they benefit.' },
  { key: 'jumpthread', title: 'Jump threading',
    spec: 'A JUMP-THREADING pass: when a conditional branch tests a value whose result is known on a particular incoming edge (e.g. a phi with a constant from one predecessor, or a condition implied by a dominating branch), thread that edge directly to the branch target, bypassing the redundant test. Update the CFG + phis correctly. This is classic simplifycfg-adjacent cleanup that exposes more straight-line code. Be careful with phi/CFG updates and verifier validity.' },
  { key: 'tailcall', title: 'Tail-call optimization',
    spec: 'A TAIL-CALL optimization: a call in tail position (immediately followed by a return of the call result, or a void tail call before return) is lowered to a jump rather than a call+return, reusing the current frame where ABI-legal. Cover SELF-recursive tail calls (turn into a loop back to the function entry, the highest-value case) and general tail calls where the ABI permits. Respect the x86-64 SysV and arm64 AAPCS calling conventions, callee-saved restore, and stack-arg cleanup — only TCO when provably safe. Self-recursive-to-loop is the safe subset if general TCO is risky.' },
  { key: 'lsr', title: 'Loop strength reduction',
    spec: 'A LOOP STRENGTH REDUCTION / induction-variable simplification pass: identify basic induction variables and derived IVs (i*C+D in a loop), replace expensive in-loop multiplies indexing memory with cheaper additive IVs (add a stride each iteration), and simplify/eliminate redundant IVs. Use the existing loop info / SCEV analysis (CM_AN_LOOPINFO / CM_AN_SCEV — see how cm_unroll.c uses them). Classic loop optimization; must preserve loop semantics exactly (gated hard by the oracle harness on loop-heavy csmith/yarpgen).' },
  { key: 'memidiom', title: 'mem-idiom recognition',
    spec: 'A MEMORY-IDIOM recognition pass: detect loops that implement memcpy / memset / memcmp (a simple counted loop copying/storing/comparing consecutive elements) and replace them with a call to the cmlibc builtin (or an optimized inline sequence). Must be conservative: only fire when the access pattern, bounds, and aliasing are provably the idiom (no overlap surprises, no volatile, contiguous, known direction). Verify the replacement is observably identical (the oracle harness will catch any off-by-one).' },
  { key: 'ifconvert', title: 'If-conversion / cmov',
    spec: 'An IF-CONVERSION pass: convert simple branch diamonds (if (c) x=a; else x=b;  -> x = c ? a : b) into branchless SELECT / conditional-move (cmov on x86-64, csel on arm64) when the two arms are cheap and side-effect-free. Reduces branch misprediction. Form the CMIR select; let isel lower it to cmov/csel. Only fire for safe, side-effect-free, cheap arms (no loads that could fault on the not-taken path unless provably safe). Pure correctness-preserving control->data conversion.' },
]

phase('DevelopPasses')
const results = await parallel(PASSES.map((p) => () =>
  agent(`${COMMON}

YOUR PASS: **${p.title}** (file src/opt/cm_${p.key}.c, pipeline name "${p.key}").
${p.spec}

Implement it end to end in YOUR worktree: write src/opt/cm_${p.key}.c, declare + register + SEQ it into the pipeline (cm_pipeline.c), wire it into build.c, build warning-clean. Then VERIFY per the gating rules: dual-oracle harness (csmith+yarpgen, all -O levels) shows 0 miscompiles attributable to your pass; self-host BYTE-IDENTICAL; 4 gates; torture floor 1468 with 0 miscompiles. Measure code-size/quality delta vs the pass disabled on a small sample. If anything miscompiles and you cannot fix it cleanly, leave the pass OUT of the pipeline (implemented but not SEQ'd) and report honestly. Report the exact git diff scope so it can be integrated into main.
Return JSON: pass_name, implemented, wired_into_pipeline, builds_clean, oracle_miscompiles (count + detail), selfhost_byte_identical, gates_green, torture_floor, code_size_delta, integration_ready (bool), files_changed, diff_summary, notes.`,
    { label: `pass:${p.key}`, phase: 'DevelopPasses', isolation: 'worktree', schema: {
      type: 'object', required: ['pass_name', 'implemented', 'wired_into_pipeline', 'builds_clean', 'oracle_miscompiles', 'selfhost_byte_identical', 'gates_green', 'torture_floor', 'code_size_delta', 'integration_ready', 'files_changed', 'diff_summary', 'notes'],
      properties: { pass_name: { type: 'string' }, implemented: { type: 'boolean' }, wired_into_pipeline: { type: 'boolean' }, builds_clean: { type: 'boolean' },
        oracle_miscompiles: { type: 'string' }, selfhost_byte_identical: { type: 'boolean' }, gates_green: { type: 'boolean' }, torture_floor: { type: 'string' },
        code_size_delta: { type: 'string' }, integration_ready: { type: 'boolean' }, files_changed: { type: 'array', items: { type: 'string' } }, diff_summary: { type: 'string' }, notes: { type: 'string' } } } })
))

phase('Report')
const ok = results.filter(Boolean)
const ready = ok.filter(r => r.integration_ready && r.selfhost_byte_identical)
const dropped = ok.filter(r => !r.integration_ready)
log(`Passes: ${ok.length} developed, ${ready.length} integration-ready, ${dropped.length} dropped/deferred`)
for (const r of ok) log(`  ${r.pass_name}: ready=${r.integration_ready} miscompiles=${r.oracle_miscompiles} selfhost=${r.selfhost_byte_identical} size=${r.code_size_delta}`)

return {
  developed: ok.length,
  integration_ready: ready.map(r => ({ pass: r.pass_name, files: r.files_changed, size: r.code_size_delta, diff: r.diff_summary })),
  dropped: dropped.map(r => ({ pass: r.pass_name, why: r.notes, miscompiles: r.oracle_miscompiles })),
  all: ok,
}
