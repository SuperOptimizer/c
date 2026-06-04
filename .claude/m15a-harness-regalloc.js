export const meta = {
  name: 'cm-m15a-harness-regalloc',
  description: 'Opt&Correctness phase A1: build the dual-oracle (gcc&clang) differential+autoreduce harness with csmith/yarpgen/AFL++ wired in, THEN implement graph-coloring register allocation (replace linear-scan) gated by that harness at every -O level. No self-host regression.',
  phases: [
    { title: 'Harness', detail: 'dual-oracle (gcc AND clang agreement) differential + auto-reduce harness; wire csmith (installed) + build yarpgen + AFL++ (cmcc-as-target, C-grammar) for ICEs; UB-quarantine via oracle disagreement; ratchet' },
    { title: 'GraphColorRegalloc', detail: 'graph-coloring register allocator (build interference graph, simplify/spill/select, coalescing) replacing linear-scan; both backends; smaller/faster code' },
    { title: 'Verify', detail: 'csmith+yarpgen 0 miscompiles all -O levels, AFL++ 0 new ICEs, torture ratchet up, code-size/spill improvement measured; self-host byte-identical' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'
const CORPUS = '/Users/forrest/cm-testcorpus'

const COMMON = `
You are starting the OPTIMIZATION & CORRECTNESS milestone of the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (M7: run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — DO NOT REGRESS) with M8+M9+kernel-ready 3a/3b+torture-hardening+sanitizers+driver+unwinding done. This milestone hardens cm to be DEMONSTRABLY EXCELLENT before the kernel: every -O level as correct as -O0, miscompiling opts REVERTED not patched.

THIS PHASE (A1): build the correctness HARNESS first, then the biggest code-quality lever (graph-coloring regalloc), gated by the harness from instruction one.

DUAL-ORACLE HARNESS (the load-bearing mechanism): for each test, compile+run with cm AND gcc AND clang at each -O level (-O0/-O1/-O2/-O3/-Os). If gcc==clang and cm differs -> REAL cm bug. If gcc!=clang -> presumed UB -> QUARANTINE (don't flag cm). This agreement filter lets ANY generator feed it without proving UB-freedom by hand. Run the gating comparison in a defined-behavior mode (no aggressive overflow/strict-aliasing exploitation) so legit UB-exploitation differences aren't false bugs. Tools: csmith (INSTALLED, /opt/homebrew/bin/csmith) for broad miscompile-differential; yarpgen (cloned at ${CORPUS}/tools/yarpgen — build it with cmake/ninja) for loop/arith/vector optimizer-stress; AFL++ (INSTALLED: afl-fuzz/afl-clang-fast) fuzzing CMCC ITSELF (input=C source) for ICEs/crashes/hangs (build cmcc with afl-clang-fast OR QEMU-mode; seed with the torture corpus; a C grammar via the custom-mutator iface is ideal but a corpus-seeded run is a fine start — goal: cmcc never crashes). Auto-reduce divergences (C-Reduce if available, else a simple line/function bisector). gcc+clang both on host; gcc in the VM. cm programs run in the VM (${VM}); compile cm -c on host -> link -> run in VM, gcc/clang oracle compiled+run in VM (or host clang for host-runnable).

BUILD: ./build (host clang). 'rm -rf out && ./build' before measuring. Warning-clean. cm_*/CM_*. Host shell ZSH (explicit flags/bash). NOTE: codegen gate false-fails unless out/ir_serial_roundtrip is built first.
HYGIENE: timeouts on EVERY cmcc/VM/fuzz command; stop VMs after a batch (sh /Users/forrest/cm-vm/stop-vm.sh {aarch64,x86_64}); never two VM-heavy jobs at once.
ABSOLUTE RAM RULE — NEVER OOM THE HOST: EVERY cmcc invocation on fuzz/csmith/yarpgen/AFL input MUST set env CM_ARENA_MAX_MB=1500 AND a 'timeout' wrapper (e.g. timeout 30). The arena cap (cm_arena_grow, committed 9c47e94) aborts cleanly at the limit instead of mmap-until-OOM; 1500 is above any real TU but low enough that parallel runaways can't take down the macOS host (which has no ulimit -v). Never run cmcc uncapped on generator output. A recent dense-switch O(N^2) balloon (fixed 04318fa) is exactly the failure mode this guards against.
HARD RULES: DO NOT regress self-host (run_selfhost.sh -> BYTE-IDENTICAL) or the 4 gates or M8/M9/3a/3b/sanitizers/driver/unwinding or the torture ratchet (floor 1468). A new optimization that introduces ANY miscompile (csmith/yarpgen/torture) is REVERTED, not patched. Determinism preserved. Every -O level must stay as correct as -O0.
`

phase('Harness')
const harness = await agent(`${COMMON}

PHASE 1 — BUILD THE DUAL-ORACLE CORRECTNESS HARNESS. Create tests/diff/ : a differential runner that takes a C program, compiles+runs it with cm (each -O level), gcc, and clang, applies the gcc-AND-clang agreement filter (cm-differs-when-oracles-agree = bug; oracles-disagree = quarantine UB), and on a real divergence auto-reduces (C-Reduce if present, else a built-in line/function bisector) to a minimal repro. Wire the feeders: (a) csmith batches (installed); (b) build yarpgen (${CORPUS}/tools/yarpgen via cmake) and add its batches (loop/arith/vector); (c) an AFL++ run with cmcc as the target (input=C source, seeded by the torture corpus, timeout-bounded) collecting any cmcc crash/hang -> minimized ICE repro. Add a ratchet (tests/diff/run.sh) recording: 0 miscompiles across N csmith+yarpgen programs at all -O levels, 0 cmcc ICEs from the fuzz soak. RUN A FIRST BASELINE BATCH (e.g. 300 csmith + 200 yarpgen + a short AFL soak) on the CURRENT compiler and report: any miscompiles? any ICEs? (these are pre-existing bugs to note, not necessarily fix now). Keep self-host byte-identical (harness is test-only).
Return JSON: files_changed, oracle_filter_works, csmith_wired, yarpgen_built, afl_wired, baseline_miscompiles, baseline_ices, autoreduce, notes.`,
  { label: 'harness', phase: 'Harness', schema: {
    type: 'object', required: ['files_changed', 'oracle_filter_works', 'csmith_wired', 'yarpgen_built', 'afl_wired', 'baseline_miscompiles', 'baseline_ices', 'autoreduce', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, oracle_filter_works: { type: 'boolean' }, csmith_wired: { type: 'boolean' }, yarpgen_built: { type: 'boolean' },
      afl_wired: { type: 'boolean' }, baseline_miscompiles: { type: 'string' }, baseline_ices: { type: 'string' }, autoreduce: { type: 'boolean' }, notes: { type: 'string' } } } })
log(`Harness: oracle=${harness && harness.oracle_filter_works} csmith=${harness && harness.csmith_wired} yarpgen=${harness && harness.yarpgen_built} baseline_miscompiles=${harness ? harness.baseline_miscompiles : '?'}`)

phase('GraphColorRegalloc')
const ra = await agent(`${COMMON}

Harness status: ${harness ? JSON.stringify(harness) : '?'}.
PHASE 2 — GRAPH-COLORING REGISTER ALLOCATION. Replace the linear-scan allocator (src/codegen/cm_regalloc.c, ~449 lines) with a graph-coloring allocator: build the interference graph from live ranges, do simplify/potential-spill/select with Chaitin-Briggs-style optimistic coloring, MOVE COALESCING (Briggs/George conservative coalescing to kill register-to-register copies), and proper spill-code insertion with spill-cost heuristics. Keep the same cm_mir interface so both backends (x86-64 + arm64) use it; respect each target's register classes (GR + XMM/FP) + ABI-reserved/callee-saved regs + the existing PEI/frame interaction. The result must be CORRECT first (gated by the harness) and BETTER (fewer spills, fewer moves, smaller .text) than linear-scan. AFTER each iteration run the dual-oracle harness (csmith+yarpgen all -O levels) + torture + self-host — if ANY miscompile appears, fix or REVERT before proceeding. Measure code-size + spill-count vs linear-scan on a sample.
Return JSON: files_changed, allocator_works, coalescing, correct_via_harness (csmith/yarpgen 0 miscompiles?), code_size_delta, spill_delta, selfhost_byte_identical, gates, notes.`,
  { label: 'graphcolor-ra', phase: 'GraphColorRegalloc', schema: {
    type: 'object', required: ['files_changed', 'allocator_works', 'coalescing', 'correct_via_harness', 'code_size_delta', 'spill_delta', 'selfhost_byte_identical', 'gates', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, allocator_works: { type: 'boolean' }, coalescing: { type: 'boolean' }, correct_via_harness: { type: 'string' },
      code_size_delta: { type: 'string' }, spill_delta: { type: 'string' }, selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, notes: { type: 'string' } } } })
log(`Regalloc: works=${ra && ra.allocator_works} correct=${ra ? ra.correct_via_harness : '?'} size=${ra ? ra.code_size_delta : '?'}`)

phase('Verify')
const verify = await agent(`${COMMON}

Harness: ${harness ? JSON.stringify(harness) : '?'} ; Regalloc: ${ra ? JSON.stringify(ra) : '?'}.
PHASE 3 — VERIFY A1 + RATCHET. Run the full correctness gate on the new graph-coloring allocator: a LARGE csmith+yarpgen batch (>=1000 programs) at ALL -O levels through the dual-oracle filter -> must be 0 miscompiles (auto-reduce + report any); an AFL++ soak -> 0 new cmcc ICEs; the gcc-torture execute ratchet must hold or RISE (floor was 1468); measure + report the code-size and spill improvement of graph-coloring vs the old linear-scan across the toolchain's own objects. CONFIRM NO REGRESSION (clean rebuild): self-host BYTE-IDENTICAL; 4 gates; sanitizers/driver/unwinding/M8/M9 intact. Update the ratchet floors. Stop VMs after. Report the correctness numbers + the measured improvement + anything deferred to later opt phases (peephole/isel A2, -Os/IPO A3, vectorize/schedule A4).
Return JSON: csmith_yarpgen_clean (count + 0 miscompiles?), afl_ices, torture_floor, code_size_improvement, self_host_byte_identical, gates_green, ratchet_updated, deferred, summary.`,
  { label: 'verify', phase: 'Verify', schema: {
    type: 'object', required: ['csmith_yarpgen_clean', 'afl_ices', 'torture_floor', 'code_size_improvement', 'self_host_byte_identical', 'gates_green', 'ratchet_updated', 'deferred', 'summary'],
    properties: { csmith_yarpgen_clean: { type: 'string' }, afl_ices: { type: 'string' }, torture_floor: { type: 'string' }, code_size_improvement: { type: 'string' },
      self_host_byte_identical: { type: 'boolean' }, gates_green: { type: 'boolean' }, ratchet_updated: { type: 'boolean' }, deferred: { type: 'string' }, summary: { type: 'string' } } } })

return { harness, ra, verify }
