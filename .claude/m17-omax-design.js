export const meta = {
  name: 'cm-m17-omax-design',
  description: 'Flesh out the -Omax offline optimization tier (X1-X7 + translation validation): a parallel design fan-out producing a concrete, cm-IR-grounded spec for each X-item (interface, v1 scope, effort/risk, dependencies), PLUS build the foundational measurement substrate (tests/bench/) that X4 autotuning + X7 profiling + extraction-by-measurement all depend on. Design + one real artifact; no optimizer behavior change on main.',
  phases: [
    { title: 'BenchHarness', detail: 'build tests/bench/ : a cm-vs-gcc-vs-clang perf+size differential (compile, run in VM, measure cycles + .text bytes) + a candidate compile-run-measure API the -Omax search loops (X4 autotuning, extraction-by-measurement) will call. The load-bearing substrate. Verified, committed-ready, no src/ change.' },
    { title: 'DesignFanout', detail: 'one design agent per X-item (X1 optimal regalloc, X2 superoptimization, X4 autotuning, X5 optimal scheduling, X6 whole-program, X7 profiling, + the Alive2-style translation validator); each returns a concrete spec grounded in cm\'s actual IR/codegen, a v1 scope, effort/risk, and a feasibility note. (X3 equality-saturation handled by a separate research+prototype track.)' },
    { title: 'Synthesize', detail: 'collate the specs + the bench harness into an -Omax design dossier (docs/PLAN-omax-design.md): per-X spec, dependency order, what to prototype first, realistic effort. Commit the bench harness + the dossier.' },
  ],
}

const ROOT = '/Users/forrest/c'

const COMMON = `
You are designing the **-Omax offline optimization tier** for the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — never regress). It has an 18-pass mid-level SSA optimizer + linear-scan regalloc + x86-64/arm64 isel + LTO plumbing (src/ld/cmld_lto.c) + a dual-oracle (gcc&clang) differential harness (tests/diff/) + a QEMU VM to run compiled ELFs (/Users/forrest/cm-vm/run-elf.sh x86_64; user cm@127.0.0.1 key id_cm port 2322).

THE -Omax IDEA (read docs/PLAN-optimization-dominance.md, the "-Omax offline tier" section): for TRULY OFFLINE compiles (release builds, shipped binaries, kernel, hot libraries), cm may spend HOURS-TO-A-DAY per TU. gcc/clang can't — they ship HEURISTICS where the OPTIMAL algorithm is too slow. -Omax runs the optimal/search-based algorithm instead. Governing principle: **replace every heuristic/cost-model with SEARCH + real MEASUREMENT** (cm has the VM + harness to compile-run-measure candidates and pick the empirically fastest). This is the path to BEATING gcc/clang on offline workloads. All correctness invariants UNCHANGED; every sub-problem time-boxed with heuristic fallback.

The X-items (from the plan): X1 optimal/ILP-or-PBQP register allocation; X2 superoptimization of hot regions (Souper SMT-synthesis / STOKE stochastic); X3 equality saturation / e-graphs (separate track); X4 exhaustive autotuning (try every unroll/VF/inline/tile, RUN+measure, keep fastest); X5 ILP/SMT-optimal instruction scheduling; X6 whole-program exhaustive IPO/LTO; X7 profiling as first-class build input; + cross-cutting Alive2-style translation validation (SMT-verify each transform input≡output).

cm SUBSTRATE FACTS (verify in-tree): SSA IR src/ir/cm_ir.h; mid-level passes src/opt/ wired via src/opt/cm_pipeline.c (FUNC_PASS/SEQ per -O level); linear-scan regalloc src/codegen/cm_regalloc.c (~520 lines); isel src/codegen/cm_x86_isel.c + cm_arm64_isel.c; machine IR cm_mir.{h,c}; NO scheduler (greenfield); NO profiling/PGO (greenfield); LTO src/ld/cmld_lto.c; the -O level enum CM_OPT_O0..OFAST in cm_pipeline.c (an -Omax level would extend this).

BUILD: ./build (host clang), warning-clean. HYGIENE: timeouts on every cmd; CM_ARENA_MAX_MB=1500 on fuzz; the VM is shared (don't run two VM-heavy jobs at once). DESIGN WORK MUST NOT change optimizer behavior on main or regress self-host/gates — specs are docs; the only code artifact this workflow lands is the tests/bench/ harness (test-only).
`

phase('BenchHarness')
const bench = await agent(`${COMMON}

PHASE 1 — BUILD THE MEASUREMENT SUBSTRATE (tests/bench/). This is the load-bearing foundation: X4 autotuning, X7 profiling, and extraction-by-measurement (X3) ALL need to compile a candidate, run it, and measure. Build tests/bench/ :
1. A small benchmark corpus (a handful of self-contained C programs: an integer kernel, a memory/array loop, a branchy program, a recursion/call-heavy one — things that stress different optimizations; deterministic, print a checksum, run in bounded time). Put them in tests/bench/progs/.
2. A runner tests/bench/run.sh that for each program compiles with cm (each -O level), gcc -O2/-O3, and clang -O2/-O3, RUNS each in the VM (cm ELFs) / host (gcc/clang) with timing, and reports **runtime (best-of-N, cycles or ns)** and **code size (.text bytes)**, printing cm-as-%-of-gcc per program. Reuse tests/diff/lib.sh patterns (cmld + cmlibc link, run-elf.sh) for the cm path. Control measurement noise (repeat, take min, pin if possible).
3. A reusable "candidate measurement" entry point (a shell function or small script) the -Omax search loops will call: given a source + a set of cm flags, returns measured runtime + size — the primitive that lets a search loop pick the empirically fastest variant. Document its interface.
Keep it TEST-ONLY (no src/ change; self-host unaffected). Verify it runs end-to-end and prints a real cm-vs-gcc-vs-clang table. Report the baseline numbers (how does cm -O2/-O3 actually compare to gcc/clang -O2/-O3 right now — the first real performance scoreboard).
Return JSON: files_created, corpus_size, runner_works, candidate_api_described, baseline_cm_vs_gcc (the measured table summary), selfhost_unaffected, notes.`,
  { label: 'bench-harness', phase: 'BenchHarness', schema: {
    type: 'object', required: ['files_created', 'corpus_size', 'runner_works', 'candidate_api_described', 'baseline_cm_vs_gcc', 'selfhost_unaffected', 'notes'],
    properties: { files_created: { type: 'array', items: { type: 'string' } }, corpus_size: { type: 'string' }, runner_works: { type: 'boolean' }, candidate_api_described: { type: 'boolean' },
      baseline_cm_vs_gcc: { type: 'string' }, selfhost_unaffected: { type: 'boolean' }, notes: { type: 'string' } } } })
log(`Bench: runner=${bench && bench.runner_works} baseline=${bench ? bench.baseline_cm_vs_gcc : '?'}`)

phase('DesignFanout')
const XITEMS = [
  { key: 'X1-regalloc', title: 'X1 — optimal register allocation',
    spec: 'Design an OPTIMAL (or near-optimal) register allocator for the -Omax tier: ILP-based or PBQP branch-and-bound, minimizing true spill cost + coalescing, replacing linear-scan ONLY at -Omax (greedy/linear-scan stays at -O0..-O3). Lit: PBQP B&B solved 97.4% of SPEC2000 functions optimally (3-4x slower — fine offline). Ground it in cm: how it plugs into cm_regalloc.c\'s interface (the cm_mir vreg/preg model, register classes GR+XMM, ABI-reserved/callee-saved, the PEI/frame interaction), what solver (a small embedded ILP/PBQP solver vs shelling to one), the per-function time-box + linear-scan fallback. v1 scope, effort, risk.' },
  { key: 'X2-superopt', title: 'X2 — superoptimization of hot regions',
    spec: 'Design superoptimization for -Omax: for PROFILED hot instruction sequences, synthesize a provably-equivalent cheaper sequence. Two flavors: Souper-style SMT-backed peephole SYNTHESIS (enumerate/synthesize candidates, verify equivalence with an SMT solver — correct by construction) and STOKE-style STOCHASTIC search (MCMC over instruction space, validate against original). Ground in cm: operate on cm_mir machine IR for a hot region; what SMT encoding of cm_mir semantics is needed; how to bound the search; build/cache a superopt peephole DB from the program\'s own hot code. Needs X7 profiling to find hot regions. v1 scope (e.g. short straight-line integer sequences only), effort, risk.' },
  { key: 'X4-autotune', title: 'X4 — exhaustive autotuning',
    spec: 'Design the autotuning search: every cost-model decision becomes an EMPIRICAL search — try all unroll factors, vectorization widths, interleave factors, per-callsite inline yes/no, loop tile sizes, -march subsets; compile each candidate, RUN it (via the tests/bench candidate-measurement API from Phase 1), measure cycles, keep the fastest. This is iterative compilation / autotuning (OpenTuner/ATLAS-style). Ground in cm: which knobs are reachable today (unroll factor in cm_unroll.c, inline threshold in cm_inline.c, -O level, future VF), how to expose them as a search space (env/flags the driver threads to the passes), the outer search strategy (exhaustive for small spaces, hill-climb/genetic for large), per-TU time budget. This is the CHEAPEST -Omax win (reuses Phase-1 harness) — make the v1 concrete and near-buildable. effort, risk.' },
  { key: 'X5-schedule', title: 'X5 — optimal instruction scheduling',
    spec: 'Design optimal instruction scheduling for -Omax (cm has NO scheduler today — greenfield). ILP/SMT-optimal list scheduling + optimal modulo scheduling (software pipelining) for hot loops, minimizing true MII=Max(ResMII,RecMII) with a per-target microarch model (latencies, exec ports, issue width). Ground in cm: where a scheduler slots in (post-isel on cm_mir, pre- or post-regalloc — discuss), what microarch model cm needs (a per-target table), the ILP formulation, time-box + a simple heuristic list-scheduler fallback (which would ALSO be the conventional-tier O5 scheduler). Note: matters most for in-order/latency-bound loops; weigh value. v1 scope, effort, risk.' },
  { key: 'X6-wholeprog', title: 'X6 — whole-program exhaustive IPO/LTO',
    spec: 'Design whole-program -Omax optimization on top of cm\'s LTO plumbing (src/ld/cmld_lto.c). Monolithic (not Thin) LTO with EXHAUSTIVE inlining search (try the inline decision, measure, backtrack), cross-module superopt + equality saturation where budget allows, aggressive IPO (interprocedural const-prop, function specialization/cloning, devirt/indirect-call-promotion). Ground in cm: what cmld_lto.c currently does (read it), how -Omax would drive whole-program search over the merged module, the inlining-search formulation, time budget. v1 scope, effort, risk.' },
  { key: 'X7-profile', title: 'X7 — profiling as first-class build input',
    spec: 'Design profiling for -Omax (cm has NO PGO today — greenfield) — AND for the conventional tier as O7. Instrumentation-based (edge/block counters: -fprofile-generate inserts counters, run, -fprofile-use feeds decisions) and/or sample-based. Ground in cm: where instrumentation is inserted (cm_mir or IR-level counter increments + a runtime to dump counts), the profile data format, how the profile feeds inlining/block-layout/hot-cold-splitting and (for -Omax) directs the X2/X4 search at hot code. cm can PROFILE THE PROGRAM ITSELF as part of an -Omax build (run its test suite / representative inputs in the VM, close the loop automatically). v1 scope, effort, risk. Lit: AutoFDO recovers ~85% of instrumentation-PGO gains, ~10% absolute.' },
  { key: 'TV-validator', title: 'Cross-cutting — Alive2-style translation validator',
    spec: 'Design a translation-validation correctness oracle for -Omax: given a function before and after a transform (or a whole pass), SMT-verify input≡output (refinement, accounting for UB/poison) — turning "we tested it" into "we proved it." This is the correctness substrate for aggressive -Omax search (superopt is already SMT-verified by construction; extend that rigor everywhere). Ground in cm: an SMT encoding of cm IR semantics (which ops, integer/memory model, UB/poison), shelling to an SMT solver (Z3/cvc5) vs embedding, where it hooks (a -fverify-translation mode comparing pre/post a pass), and how it complements (not replaces) the dual-oracle harness. v1 scope (e.g. integer SSA, no memory first), effort, risk. Lit: Alive2 found dozens of real LLVM miscompiles.' },
]
const designs = await parallel(XITEMS.map((x) => () =>
  agent(`${COMMON}

Bench-harness substrate status: ${bench ? JSON.stringify(bench) : 'being built in parallel'}.
DESIGN THIS -Omax ITEM: **${x.title}**.
${x.spec}

Produce a CONCRETE design grounded in cm's actual code (read the relevant src/ files named above — don't hand-wave). Cover: (a) the precise interface/seam in cm where it plugs in (file + function + IR level); (b) the algorithm/formulation; (c) a minimal v1 scope that is actually buildable and demonstrably useful; (d) the per-TU time-box + heuristic fallback; (e) dependencies on other X-items or substrate; (f) realistic effort (rough) and the top correctness/blowup risks; (g) one concrete "first prototype" you'd build to derisk it. Be honest where cm lacks substrate (greenfield items). Do NOT change any source (design only) — though you MAY read/build the tree to ground claims.
Return JSON: x_item, plugs_in_where, algorithm, v1_scope, time_box_fallback, dependencies, effort, top_risks, first_prototype, notes.`,
    { label: x.key, phase: 'DesignFanout', schema: {
      type: 'object', required: ['x_item', 'plugs_in_where', 'algorithm', 'v1_scope', 'time_box_fallback', 'dependencies', 'effort', 'top_risks', 'first_prototype', 'notes'],
      properties: { x_item: { type: 'string' }, plugs_in_where: { type: 'string' }, algorithm: { type: 'string' }, v1_scope: { type: 'string' }, time_box_fallback: { type: 'string' },
        dependencies: { type: 'string' }, effort: { type: 'string' }, top_risks: { type: 'string' }, first_prototype: { type: 'string' }, notes: { type: 'string' } } } })
))

phase('Synthesize')
const ds = designs.filter(Boolean)
log(`Designs: ${ds.length}/${XITEMS.length} X-items specced`)
const synth = await agent(`${COMMON}

You have the -Omax bench harness (Phase 1: ${bench ? JSON.stringify(bench) : '?'}) and ${ds.length} X-item design specs:
${ds.map(d => `\n### ${d.x_item}\nplugs in: ${d.plugs_in_where}\nv1: ${d.v1_scope}\neffort: ${d.effort}\ndeps: ${d.dependencies}\nrisks: ${d.top_risks}\nfirst prototype: ${d.first_prototype}`).join('\n')}

SYNTHESIZE the -Omax design dossier. Write docs/PLAN-omax-design.md: for each X-item, a tight spec (where it plugs into cm, v1 scope, effort, risk, first prototype); then a DEPENDENCY-ORDERED build sequence (what the measured substrate unblocks, what to prototype first — likely X4 autotuning since it reuses the bench harness for an immediate measured win, then X7 profiling, then X1/X5, with X2/X3/X6 later), and a one-paragraph honest reality-check on -Omax (huge scope, but the cheap items give real wins fast). Reference the bench harness as the foundation and the conventional O0-O8 plan + the literature appendix in docs/PLAN-optimization-dominance.md. Keep it actionable: each X-item should end with a concrete next-workflow description. Do NOT change source. Report the dossier path + the recommended first -Omax build step.
Return JSON: dossier_written, dossier_path, recommended_first_step, build_order, reality_check, notes.`,
  { label: 'synthesize', phase: 'Synthesize', schema: {
    type: 'object', required: ['dossier_written', 'dossier_path', 'recommended_first_step', 'build_order', 'reality_check', 'notes'],
    properties: { dossier_written: { type: 'boolean' }, dossier_path: { type: 'string' }, recommended_first_step: { type: 'string' }, build_order: { type: 'string' }, reality_check: { type: 'string' }, notes: { type: 'string' } } } })

return { bench, designs: ds, synth }
