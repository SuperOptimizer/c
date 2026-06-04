export const meta = {
  name: 'cm-m11-torture-hardening',
  description: 'Torture-hardening: fix the 6 cmcc ICEs (parser stack-overflow on deep nesting + asm-goto -O1/-O2), run the execute-mode gcc-torture sweep for the real miscompile/runtime-crash count, fix the top runtime bugs, wire a ratcheting gate. No self-host regression.',
  phases: [
    { title: 'FixICEs', detail: 'parser recursion-depth guard (no segfault on pathological nesting; clean "nesting too deep" diag) + asm-goto -O1/-O2 crash; the 6 baseline ICEs -> 0' },
    { title: 'ExecSweep', detail: 'compile+link+RUN gcc.c-torture/execute in the VM vs the gcc-exec convention (exit 0); get the real OK/MISCOMPILE/runtime-crash counts; triage' },
    { title: 'FixAndRatchet', detail: 'fix the top runtime miscompiles/crashes; re-sweep; wire a ratcheting torture gate that records the pass floor; self-host byte-identical' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'
const CORPUS = '/Users/forrest/cm-testcorpus'

const COMMON = `
You are running TORTURE-HARDENING of the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (M7: run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — DO NOT REGRESS) with M8 + M9 (full libc) + kernel-ready 3a/3b done. Goal: make the compiler robust + correct on the external adversarial corpora before the kernel.

CORPORA at ${CORPUS} (~30K cases): gcc.c-torture/{execute,compile}, gcc.dg, llvm-tests/clang/test, c-testsuite. A hardened sweep harness exists: ${CORPUS}/sweep.sh <compile|execute> <corpus-dir> [limit] [std]. compile-mode = host-only cmcc -c (FAST, ICE/crash/CE buckets to /tmp/sweep/); execute-mode = compile+link+RUN in the VM vs the gcc-exec convention (a correct program exits 0; gcc is the oracle). The harness is TIMEOUT-SAFE (per vm-and-process-hygiene memory) and the VM auto-stops when idle.

BASELINE (clean HEAD edf67c5, compile-only): gcc-execute 1475/1909 OK (gnu89), gcc-compile 1632/2003 OK, c-testsuite 202/220. ZERO crashes; 6 ICEs total (saved ${CORPUS}/baseline_ices.txt): 5x limits-*.c = PARSER STACK OVERFLOW (sig 139) on pathological nesting (limits-declparen.c is 10^6-deep nested '(*' — recursive-descent blows the 8MB stack); 1x asmgoto-4.c (sig 138) = asm-goto at -O1/-O2. CE is mostly old-C dialect (K&R identifier-list params under gnu89 — the big one).

BUILD: ./build (host clang). 'rm -rf out && ./build' before measuring. Warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). cm_*/CM_*. Host shell ZSH (explicit flags/bash). VM ${VM} <x86_64|aarch64>; ${SRX} sysroot. NOTE: codegen-conformance gate false-fails unless out/ir_serial_roundtrip is built first ('./build test/ir_serial_roundtrip').
HYGIENE: every cmcc/VM/sweep command wrapped in 'timeout'; stop VMs after a batch ('sh /Users/forrest/cm-vm/stop-vm.sh {aarch64,x86_64}'); never run a sweep concurrently with another workflow.
HARD RULES: DO NOT regress self-host (run_selfhost.sh -> BYTE-IDENTICAL) or the 4 gates (cpp 20/20, sema 28/28, parse 20/20 [out/cmparse], codegen both arches) or M8/M9/3a/3b. A robustness fix must keep all valid programs working. Determinism. Never silently miscompile (a torture miscompile is a kernel-killer).
`

phase('FixICEs')
const ice = await agent(`${COMMON}

PHASE 1 — FIX THE 6 ICEs (cmcc must never crash). (1) The 5 limits-*.c parser stack-overflows: add a RECURSION-DEPTH GUARD to the recursive-descent parser (the paren/declarator/expression/nesting recursion paths) so that beyond a generous limit it emits a clean "expression/declarator nesting too deep" FATAL diagnostic and stops, instead of segfaulting. Pick a limit high enough that NO real program (incl. cm's own source + the kernel) ever hits it, but bounded so 10^6 nesting is rejected gracefully. Verify all 5 limits-*.c now exit cleanly (diagnostic, not crash) AND a deeply-but-reasonably nested real program still compiles. (2) asmgoto-4.c (sig 138) at -O1/-O2: root-cause the asm-goto crash at the optimizer levels and fix it (or, if a real optimizer interaction, make it correct — asm goto's label edges must survive the opt passes). Re-run the compile-sweep: ICE count must be 0. Keep self-host BYTE-IDENTICAL + all gates green.
Return JSON: files_changed, ices_fixed (count, was 6), recursion_guard_added, asmgoto_fixed, real_programs_still_compile, selfhost_byte_identical, gates, notes.`,
  { label: 'fix-ices', phase: 'FixICEs', schema: {
    type: 'object', required: ['files_changed', 'ices_fixed', 'recursion_guard_added', 'asmgoto_fixed', 'real_programs_still_compile', 'selfhost_byte_identical', 'gates', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, ices_fixed: { type: 'string' }, recursion_guard_added: { type: 'boolean' },
      asmgoto_fixed: { type: 'boolean' }, real_programs_still_compile: { type: 'boolean' }, selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, notes: { type: 'string' } } } })
log(`FixICEs: fixed=${ice ? ice.ices_fixed : '?'}`)

phase('ExecSweep')
const sweep = await agent(`${COMMON}

ICEs fixed: ${ice ? JSON.stringify(ice) : '?'}.
PHASE 2 — EXECUTE-MODE SWEEP (the real correctness number). Run ${CORPUS}/sweep.sh execute on gcc.c-torture/execute (gnu89) — compile+link+RUN each in the VM vs the gcc oracle (correct = exit 0). This gives the REAL OK / MISCOMPILE (wrong exit) / CMCC_CRASH (runtime SIGSEGV/abort) counts on the runnable subset (the ones that link — many need libc, which cmlibc/the VM's musl provides via gcc-link). Report the buckets. Then TRIAGE: group the miscompiles + runtime crashes by root cause (codegen pattern). Identify the top 3-5 root causes by case count. (Stop the VM after the sweep — battery.)
Return JSON: exec_ok, exec_miscompile, exec_crash, exec_linkfail, top_root_causes (ranked), example_cases, notes.`,
  { label: 'exec-sweep', phase: 'ExecSweep', schema: {
    type: 'object', required: ['exec_ok', 'exec_miscompile', 'exec_crash', 'exec_linkfail', 'top_root_causes', 'example_cases', 'notes'],
    properties: { exec_ok: { type: 'number' }, exec_miscompile: { type: 'number' }, exec_crash: { type: 'number' }, exec_linkfail: { type: 'number' },
      top_root_causes: { type: 'string' }, example_cases: { type: 'string' }, notes: { type: 'string' } } } })
log(`ExecSweep: ok=${sweep ? sweep.exec_ok : '?'} miscompile=${sweep ? sweep.exec_miscompile : '?'} crash=${sweep ? sweep.exec_crash : '?'}`)

phase('FixAndRatchet')
const verify = await agent(`${COMMON}

Exec sweep: ${sweep ? JSON.stringify(sweep) : '?'}.
PHASE 3 — FIX TOP RUNTIME BUGS + RATCHET. Fix the top root-cause clusters from the exec sweep (the miscompiles first — a wrong-answer is worse than a crash — then the runtime crashes), each reduced to a minimal repro where possible, fixed at the codegen/sema root, with a regression test added to tests/codegen (run both arches). Re-run the execute sweep and report the improved counts. Then WIRE A RATCHETING GATE: a script (tests/torture/run.sh or similar) that runs the corpus sweep and asserts the pass count is >= a recorded floor (so future changes can't regress it); record the current floor. CONFIRM NO REGRESSION (clean rebuild): self-host BYTE-IDENTICAL; 4 gates; M8/M9/3a/3b intact. Stop the VMs after. Report the before/after torture numbers and what remains.
Return JSON: bugs_fixed (count + summary), exec_ok_after, miscompiles_remaining, ratchet_gate_wired, ratchet_floor, selfhost_byte_identical, gates_green, remaining, summary.`,
  { label: 'fix-ratchet', phase: 'FixAndRatchet', schema: {
    type: 'object', required: ['bugs_fixed', 'exec_ok_after', 'miscompiles_remaining', 'ratchet_gate_wired', 'ratchet_floor', 'selfhost_byte_identical', 'gates_green', 'remaining', 'summary'],
    properties: { bugs_fixed: { type: 'string' }, exec_ok_after: { type: 'number' }, miscompiles_remaining: { type: 'number' }, ratchet_gate_wired: { type: 'boolean' },
      ratchet_floor: { type: 'string' }, selfhost_byte_identical: { type: 'boolean' }, gates_green: { type: 'boolean' }, remaining: { type: 'string' }, summary: { type: 'string' } } } })

return { ice, sweep, verify }
