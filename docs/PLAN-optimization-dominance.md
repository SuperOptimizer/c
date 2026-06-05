# cm — Optimization Dominance Campaign (post-kernel)

Goal: take cm from a competent ~student `-O2` to **performance-competitive with gcc/clang `-O2`/`-O3`**, then push for parity-or-better on targeted workloads. Honest baseline: cm today is typically **1.5–3× slower** than gcc/clang `-O2` on real code, and **has no SIMD** (loses 4–8× on hot array loops). Closing that is a multi-year-of-compiler-work effort, compressed by parallel workflows but **not** eliminated.

**Two tiers, two contracts.** This plan has a conventional tier (`-O0..-O3`, compile in seconds-to-minutes, the kernel/everyday contract) AND a separate **`-Omax` offline tier** that may spend **hours-to-a-day per translation unit** — used only for genuinely offline jobs (release builds, shipped binaries, kernels, hot libraries). The offline tier is cm's structural advantage: gcc/clang are bound by an implicit "fast compile" contract and therefore ship *heuristics* where the *optimal* algorithm exists but is too slow. cm under `-Omax` can run the optimal/search-based algorithm instead. **This is the realistic path to *beating* gcc/clang (not just matching) on workloads where a long compile is acceptable.** See the `-Omax` tier section below; it reuses every milestone's analysis but swaps heuristics for search + measurement.

## Non-negotiable invariants (every milestone)
- **Self-host stays BYTE-IDENTICAL** (stage2==stage3). The gate that can't be parallelized.
- **Every -O level as correct as -O0.** A miscompiling optimization is **REVERTED, not patched** (proven this session: LICM load-hoist, graph-coloring regalloc).
- **Dual-oracle (gcc∧clang) differential** gates every pass at all -O levels. csmith + yarpgen + AFL, auto-reduce.
- **Determinism** preserved; cmcc **never crashes**.
- New gate to add: a **performance ratchet** (see O0 below) — code must get faster *and stay correct*, and never regress speed silently.

## The honest dependency graph (why order matters)
Most high-value optimizations are **gated on proving memory doesn't alias**. cm's v1 alias oracle is the bottleneck — LICM's load-hoisting was *removed* this session precisely because there was no working per-site alias check. So **alias analysis is the keystone**: it unlocks LICM (loads), GVN of memory, store-to-load forwarding, vectorization legality, and LSR. Build the enablers before the consumers.

Likewise, raw throughput on numeric code is **dominated by vectorization**, and vectorization legality is dominated by alias + dependence analysis. So the spine is: **measurement → alias/dependence → memory opts → vectorization → backend quality → PGO/IPO → micro-arch tuning.**

---

## O0 — Measurement & infrastructure (do FIRST; everything is judged by it)
Without numbers we optimize blind. This milestone builds the scoreboard.
- **`tests/bench/` perf-differential harness**: compile a benchmark corpus with cm vs `gcc -O2/-O3` vs `clang -O2/-O3`; measure **runtime** (cycles, repeated, noise-controlled in the VM) and **code size** (.text bytes, instruction count). Report cm-as-%-of-gcc per benchmark.
- **Benchmark corpus**: start with a curated set (Stanford/LLVM single-source benchmarks, a few SPEC-int-like kernels we can legally use, dhrystone/coremark, plus hot-loop microbenchmarks). Numeric + integer + branchy + memory-bound buckets so we see *where* we lose.
- **Performance ratchet** (sibling to the torture ratchet): record cm-vs-gcc ratios; CI fails if any benchmark regresses speed beyond noise. Every later milestone must move ratios down or hold.
- **Compile-time budget tracking**: optimizations cost compile time; track it so cm doesn't become unusably slow.
Exit: a one-command `bench/run.sh` printing "cm is X% of gcc -O2 runtime, Y% of size" per benchmark, wired as a ratchet.

## O1 — Alias & dependence analysis (the keystone)
Re-enables a dozen optimizations that are currently unsafe/disabled.
- **Real alias analysis**: upgrade the v1 oracle to a proper **flow-insensitive points-to** (Andersen- or Steensgaard-style) + refined **TBAA** (a real type-based hierarchy, not pointer-identity) + field-sensitivity for structs. No-capture/escape analysis for allocas and globals.
- **Loop-carried dependence analysis** (GCD + range/SCEV-based) — the legality oracle for vectorization, LICM-of-loads, interchange, and LSR.
- **Re-enable LICM load hoisting** behind the new per-site alias gate (back out this session's conservative "never hoist loads" once provably safe).
Exit: alias queries answer may/no/must with field sensitivity; loop dependence answers "can iterations run in parallel"; LICM hoists loads safely (oracle-clean).

## O2 — Memory & scalar optimization depth
With real alias info, deepen the scalar/memory opts.
- **GVN over memory** (value-number loads, redundant-load elimination) + **store-to-load forwarding** + **dead-store elimination**.
- **Partial redundancy elimination (PRE)** / partial-dead-code, **global code motion (GCM)** — Click-style sea-of-nodes scheduling of computation to its best block.
- **Better SCCP** (conditional + range-aware), **correlated value propagation** (use dominating conditions to refine ranges/known-bits).
- **Stronger instcombine/reassociate** (known-bits, demanded-bits, the full algebraic-identity catalog).
Exit: redundant memory ops eliminated; range/known-bits propagation feeds downstream; measurable scalar-code-size + speed wins on the integer/branchy buckets.

## O3 — Loop nest optimization
The cache-and-throughput milestone (where SPEC-fp is won).
- **Loop strength reduction** (mature — the fan-out gives a v1), **IV canonicalization**, **unroll-and-jam**, **full unroll with cleanup**.
- **Loop interchange, fusion, distribution, tiling** (cache locality) — needs the dependence analysis from O1.
- **Loop unswitching, rotation, idiom recognition** (mem-idioms from the fan-out mature here).
- (Stretch) a **polyhedral** layer (Graphite/Polly-equivalent) for affine nests — large, optional, huge on dense numeric code.
Exit: loop benchmarks (matmul, stencils) within striking distance of gcc on the *scalar* loop shape, set up for vectorization.

## O4 — Auto-vectorization (the biggest raw-throughput lever)
cm has the IR opcodes (`extractelement/insertelement/shufflevector`) but **nothing produces vectors today**. This milestone is the single biggest win on numeric code (often 4–8×).
- **SLP vectorizer** (straight-line: pack isomorphic scalar ops into vectors) — easier, broadly applicable, do first.
- **Loop vectorizer** (widen a loop body by VF, generate prologue/remainder, handle reductions, masking) — gated by O1 dependence analysis.
- **Target lowering**: x86-64 **SSE/AVX(/AVX-512)**, arm64 **NEON(/SVE)** — vector regclasses in regalloc, vector calling convention, vector isel patterns. Cost model to decide when vectorizing pays.
- Reductions, gather/scatter (later), runtime alias checks (versioned loops) where static dependence is inconclusive.
Exit: hot countable loops vectorize to SIMD; numeric bucket jumps several× and approaches gcc/clang.

## O5 — Backend code quality
The "last 20–30%" that separates decent from great codegen.
- **Graph-coloring (Chaitin-Briggs) or PBQP register allocation** with coalescing + **rematerialization** + spill-cost modeling, replacing linear-scan. (Built+reverted this session for a fixed-PREG/two-address interference bug — retry here with that root cause known. **Punted to the very end per the user.**)
- **Instruction scheduling**: list scheduling with a per-microarchitecture model (latencies, execution ports, issue width) — pre-RA and post-RA.
- **Machine-level global isel / peephole maturity** (the fan-out gives a v1): full addressing-mode folding, flag reuse, BMI/LEA tricks, branch layout.
- **Better calling-convention / ABI codegen**: tail-call (fan-out v1), arg/return optimization, shrink-wrapping, frame elimination.
Exit: spill counts and instruction counts approach gcc -O2; scheduled code measurably faster on latency-bound loops.

## O6 — Interprocedural & whole-program
- **Aggressive inliner** with a real cost/benefit model + profile awareness; **partial inlining**, **inline-and-specialize**.
- **IPO**: interprocedural constant propagation, **function specialization/cloning**, argument promotion, dead-arg/return elimination, **devirtualization** (less relevant for C but indirect-call promotion is).
- **LTO optimization** (cm has LTO *plumbing* from M8; this adds the cross-module *optimization* on top): whole-program inlining, global DCE, **hot/cold splitting**, identical-code-folding.
Exit: cross-TU optimization quality comparable to gcc/clang -flto on multi-file programs.

## O7 — Profile-guided optimization (force multiplier — UN-punt PGO here)
PGO routinely buys gcc/clang **10–20%** by getting the decisions above *right* instead of heuristic.
- **Instrumentation-based PGO**: -fprofile-generate (edge/block counters) → profile → -fprofile-use feeding inlining, block layout, hot/cold splitting, register-allocation hints, branch prediction hints, vectorization decisions.
- (Stretch) **sample-based PGO** (perf-style) for zero-instrumentation profiling; **BOLT-style** post-link binary optimization.
Exit: PGO build of the benchmark corpus shows the expected 10–20% over cm -O2; cm self-PGO'd compiles faster.

## O8 — Microarchitectural tuning & polish
- **-march/-mtune** machinery: per-CPU scheduling models, feature gating (which ISA extensions), tuning flags.
- **Cost-model calibration** against the real bench corpus (vectorize/unroll/inline thresholds tuned to measured wins, not guesses).
- **Address remaining bench losses** one benchmark at a time (the long tail — this is what gcc/clang spent decades on).
Exit: cm -O2/-O3 is *competitive* (within ~10–20%) with gcc/clang -O2/-O3 across the corpus, and **wins** on some targeted workloads.

---

---

# The `-Omax` offline tier — cm's structural advantage (search + measurement, not heuristics)

**Premise:** for truly offline compilation (release builds, shipped binaries, the kernel, hot libraries, kernels-in-the-numeric-sense), a per-TU budget of **hours to ~a day** is acceptable. gcc/clang cannot use this budget — their users expect fast compiles, so they ship the *heuristic* approximation of problems whose *optimal* solution is known but too slow. cm's `-Omax` runs the optimal/search-based algorithm. **The governing idea: replace every heuristic and cost-model with search + real measurement.** A cost model is a guess about what's fast; with a day's budget, cm just runs it (it has the dual-oracle harness + VM to execute candidates) and *knows*. Correctness invariants are UNCHANGED — `-Omax` output is gated by the same dual-oracle + self-host + (ideally) translation-validation; a slow miscompile is still a miscompile and still reverts.

This tier is **not a new pipeline from scratch** — it reuses every O1–O8 analysis and swaps the decision procedure. Each item below is "the `-Omax` version of" a conventional milestone:

### X1 — Optimal register allocation (the `-Omax` form of O5)
- **Exact PBQP / ILP register allocation** via branch-and-bound or an ILP/SMT solver instead of the greedy heuristic. Lit pass found PBQP B&B solves **97.4% of SPEC2000 functions optimally** — gcc/clang skip this only because it's ~3–4× slower. Provably-minimal spills + optimal coalescing per function. Time-box per function, fall back to greedy past the box.

### X2 — Superoptimization of hot regions (new capability, no O-tier equivalent)
- **Souper-style SMT-backed peephole synthesis**: for hot instruction sequences, synthesize a provably-equivalent shorter/cheaper sequence, verified by an SMT solver (so it's correct by construction). Build/cache a superoptimized peephole database from the program's own hot code.
- **STOKE-style stochastic search** over the instruction space for the hottest inner loops — MCMC search for a faster equivalent, validated against the original. Minutes–hours per region, exactly what the budget is for.
- Scope to PROFILED hot regions only (needs X7 profiling) — superoptimizing cold code wastes the budget.

### X3 — Equality saturation / e-graph optimization (solves phase ordering — the `-Omax` form of O2/O3)
- Replace the fixed pass *pipeline* (where pass ordering determines outcome and pass A can starve pass B) with an **e-graph** that represents *all* equivalent program forms simultaneously, saturate it with rewrite rules, then **extract the globally optimal form** under a cost model (or under *measurement*). This directly attacks the phase-ordering problem every production compiler suffers. Expensive (e-graphs blow up) but bounded by the budget. (egg-style engine; cm would need an IR↔e-graph bridge + an extraction objective.)
- **DESIGN, grounded in verified literature (e-graph research pass, 25/25 claims verified 3-vote):**
  - **Engine = egg-style with DEFERRED REBUILDING** (Willsey et al., POPL'21): batch congruence maintenance instead of rebuilding the e-graph on every merge — measured **88× congruence / 21× overall geomean speedup**. This is *the* algorithm that made eqsat practical; cm's engine must do this, plus **e-class analyses** (attach a lattice value per e-class, e.g. constant/known-bits, updated on merge). egglog (PLDI'23) is a Datalog+eqsat successor with ~4.75× faster e-matching — a later refinement, not the v1.
  - **v1 ARCHITECTURE = Cranelift "aegraph" (acyclic e-graph), NOT full saturation** (Fallin, bytecodealliance RFC; egraphs2023): rewrite **once at node creation** rather than saturating to fixpoint — this **subsumes GVN + LICM + constant-folding + reassociation in one pass**, avoids the associativity/commutativity blowup, and measured **−13% runtime on Wasm SpiderMonkey** in a *production* compiler at acceptable compile cost. This is the pragmatic v1 for cm: dissolve phase-ordering for the GVN/LICM/instcombine/reassociate class without the unbounded e-graph explosion. Full saturation (for `-Omax`'s most aggressive setting) comes later.
  - **EXTRACTION is NP-hard with shared subexpressions** (Tate/Peggy, LMCS'11) → Peggy used **0-1 ILP** (Pueblo solver, ~1.5s/method — fine offline). cm's options: greedy bottom-up cost extraction (v1, fast), ILP extraction (`-Omax`), or **extraction-by-measurement** (compile several extractions, run them in the VM via the bench harness, keep the empirically fastest — cm's unique edge).
  - **EFFECTS/CONTROL via RVSDG** (Reissmann/Själander, TECS'20): pure e-graphs only model side-effect-free expressions; to handle memory/control, order side effects with **state edges** and encode control as **gamma (if) / theta (loop) regions**. jlm (an RVSDG C compiler) reached geomean **2.70× over -O0** (between -O1=2.49 and -O3=3.22). → cm v1 scopes to **side-effect-free expression DAGs only** (the safe, tractable subset), with RVSDG-style state edges as the v2 path to memory/loops.
  - **RULE SOUNDNESS**: each rewrite rule is a local equivalence — pair the rule set with the cross-cutting **Alive2-style translation validator** (SMT-verify each rule) so saturation is correct by construction. This is the natural home for that validator.
  - **v1 SCOPE for cm**: an acyclic e-graph over a function's pure integer expression DAG, egg-style deferred rebuilding + e-class const/known-bits analysis, a curated sound rule set (arithmetic identities, strength reduction, reassociation, the instcombine catalog), greedy cost extraction (ILP/measurement later). Derisk with a standalone engine + IR↔e-graph bridge before wiring into `-Omax`. **Blowup is the central risk** — the acyclic-aegraph choice is specifically what bounds it.

### X4 — Exhaustive autotuning of every knob (the `-Omax` form of O3/O4 cost models)
- Every cost-model decision becomes an **empirical search**: try all unroll factors, vectorization widths (VF), interleave factors, inline yes/no per call site, loop tile sizes, `-march` feature subsets — **compile each candidate, RUN it in the VM, measure cycles, keep the fastest.** This is iterative compilation / autotuning (ATLAS/OpenTuner-style). cm already has the harness to compile+run+measure candidates; `-Omax` just runs the outer search loop. Beats any static cost model *by construction* because it measures reality.
- Combine with **per-program PGO loops** (X7): compile → profile → re-decide → recompile → converge.

### X5 — Optimal instruction scheduling (the `-Omax` form of O5 scheduling)
- **ILP/SMT-optimal list/modulo scheduling** instead of heuristic list scheduling — minimize the true `MII = Max(ResMII, RecMII)` exactly for software-pipelined loops, optimal port/issue assignment for the target. Most valuable for in-order/latency-bound hot loops.

### X6 — Whole-program, no-budget-limit IPO/LTO (the `-Omax` form of O6)
- Full monolithic LTO with *exhaustive* inlining search (try the inlining decision, measure, backtrack) rather than ThinLTO's scalable-but-approximate summaries. Whole-program superopt + cross-module equality saturation where it fits the budget.

### X7 — Profiling as a first-class input (feeds X2/X4/X6)
- `-Omax` assumes it can **profile the program itself** as part of the build (representative inputs, or the program's own test suite, run in the VM) — closing the PGO loop automatically rather than requiring a separate `-fprofile-generate`/`use` dance. Profiles direct the expensive search (X2/X4) at the code that matters.

### Cross-cutting `-Omax` correctness: translation validation
- With aggressive search-based transforms, the dual-oracle catches *behavioral* divergence but not all latent bugs. Adopt an **Alive2-style translation validator** (verify each transform's input≡output with an SMT solver) as the `-Omax` correctness oracle — turning "we tested it" into "we proved this transform." (Alive2 found dozens of real miscompiles in LLVM; as a tool it directly serves our revert-don't-patch discipline.) Superoptimization (X2) is *already* SMT-verified by construction; extend that rigor to the rest of `-Omax`.

### `-Omax` reality
- **This is where cm can genuinely WIN vs gcc/clang** — on the specific offline workloads where a day-long compile is fine, optimal/search-based beats heuristic. It is NOT a general-purpose mode (nobody edits-compiles-debugs at `-Omax`).
- Each X-item is a large project; sequence them AFTER the conventional O-tier exists (you need the O-tier analyses + the bench harness + the VM-measurement loop as substrate). Rough order: X4 autotuning + X7 profiling first (cheapest to stand up, immediate measured wins, reuses existing harness) → X1 optimal regalloc → X2 superoptimization → X5 optimal scheduling → X3 equality saturation → X6 whole-program. Translation validation (Alive2-style) runs alongside from X1 on.
- Compile-time is explicitly UNBOUNDED here (well, ~1 day/TU) — but still **time-boxed per sub-problem** with heuristic fallback, so a pathological function can't hang the whole build.

## Workflow strategy (how we actually build it)
- **Parallel fan-out per milestone** (like m16): independent passes/analyses developed in isolated worktrees, each gated by the dual-oracle harness + self-host, integrated **serially** into main (self-host can't be parallelized). Auto-push each integrated pass.
- **Adversarial verification**: every new opt gets a csmith/yarpgen soak + AFL ICE soak; revert-don't-patch on any miscompile.
- **Measurement-driven**: the O0 perf ratchet decides what's worth keeping. A pass that doesn't move the numbers (or costs too much compile time) is dropped.
- **Correctness campaigns interleaved**: periodically clear the tracked pre-existing bugs (cs_5, 970217-1) and re-baseline torture, so the opt work builds on a clean floor.

## Reality check
- This is **O1→O8 ≈ a multi-quarter campaign** even with heavy parallelism. gcc/clang are ~hundreds of person-years each.
- **"Beat gcc/clang everywhere" is unlikely**; **"competitive on -O2 and winning on targeted workloads (specific loop kernels, with PGO, on a tuned microarch)" is achievable.** Set the bar there.
- For the **kernel goal, none of this is required** — a correct, complete, 2×-slower -O2 boots Linux fine. This campaign is the *ambition* track, run after the capstone.

## Ordering rationale (one line)
Measure (O0) → make memory analyzable (O1) → exploit it scalar+loop (O2,O3) → widen to SIMD (O4) → squeeze the backend (O5) → go whole-program (O6) → let profiles drive it all (O7) → tune to the metal (O8). Keystone is O1 alias/dependence; biggest single lever is O4 vectorization; force multiplier is O7 PGO; the "punted to the end" regalloc lives in O5.

---

# Appendix — Literature review (SOTA techniques, primary sources)

Deep-research pass, 2026-06-04 (29 sources fetched, 122 claims extracted, 25 adversarially verified 3-vote, 24 confirmed / 1 refuted). Findings that **directly shape the milestones**, with measured impact and citations. Coverage was strong for alias/vectorization/regalloc/scheduling; **weak/absent** (no verified magnitudes) for PGO/AutoFDO, BOLT, ThinLTO/IPO, polyhedral, and superopt/ML/Alive2 — those need a dedicated follow-up search before O6/O7 are scoped quantitatively.

### O1 (alias) — VALIDATED, and a better design surfaced
- **Demand-driven alias analysis via CFL-reachability** (Zheng & Rugina, *Demand-Driven Alias Analysis for C*, POPL 2008): formulates may-alias queries as CFL-reachability over assignment/dereference graphs (mutually-recursive memory-alias `M` / value-alias `V` grammar) **without building or intersecting points-to sets**. On SPEC2000: **96% of queries in 0.52 ms/query, 65 KB**, and **~37× faster** than (and more accurate than) points-to-set intersection. → **Adopt demand-driven CFL-reachability as cm's alias oracle**, not whole-program Andersen/Steensgaard — it matches cm's query-based passes (LICM/GVN/vectorizer ask point queries) and is cheap. This is a refinement of O1's original "Andersen-style" plan.
- TBAA specifics, GCD/Omega/range dependence tests: in scope but **no verified primary claim returned** — confirm against the C "char aliases everything" rule + a real type hierarchy when implementing.

### O4 (vectorization) — VALIDATED architecture (model it on LLVM VPlan)
- **VPlan** (LLVM docs): an explicit first-class model of vectorization candidates; **Legal → Plan → Execute** workflow where **only Execute mutates IR**; candidates modeled as **"recipes"** so the cost model evaluates *exactly* the code that will be generated. → cm's loop vectorizer should use a VPlan-style plan/cost/execute split, not ad-hoc rewriting.
- **Runtime alias checks / loop versioning** are mandatory: emit checks that arrays are disjoint, fall back to the scalar loop on overlap (covers the cases O1 can't prove statically). Cost model picks **both VF (vectorization factor) and interleave/unroll factor**.
- **Reductions**: widen the accumulator, reduce lanes at loop exit; **FP reductions need relaxed-math** (`-fassociative-math -fno-signed-zeros -fno-trapping-math`) since FP add isn't associative — a legality gate, not a free transform.
- **SLP vectorizer is separate** from the loop vectorizer (bottom-up, basic-block granularity; Larsen & Amarasinghe PLDI'00). → keep cm's SLP and loop vectorizer as **two passes** (plan already does; do SLP first, it's easier).
- **Scalable vectors** (SVE/RVV): `<vscale x N x ty>`, one binary for many widths; LLVM gates via `-scalable-vectorization`. → a later add; fixed-width SSE/AVX/NEON first.
- **Cost model must be target-parameterized** (GCC `TARGET_VECTORIZE_BUILTIN_VECTORIZATION_COST`: vector-memory cost depends on vectype + misalignment). → cm needs per-target vector cost hooks.

### O5 (backend) — REFINES the regalloc choice
- **Greedy allocator** (LLVM RegAllocGreedy, Olesen): two backtracking mechanisms beat linear-scan's immediate spill — **(1) eviction** of lower-spill-weight ranges (second chance to assign), **(2) live-range splitting** into pieces re-queued; spill only when splitting won't help. Measured **1–2% smaller, up to 10% faster** than linear scan (LLVM 3.0/2011; "up to 10%" is best-case). *(One specific claim — that greedy processes ranges in decreasing-spill-weight order, big-first — was **refuted 0-3**; don't assume that ordering.)*
- **SSA-based linear scan** (Wimmer & Franz, CGO 2010): on SSA, lifetime intervals build **without dataflow analysis** (one def per var), and some intersection tests are skipped (SSA guarantees non-intersection); their SSA HotSpot allocator was **simpler/faster with equal-or-slightly-better code**. → **Strong signal: build cm's allocator on SSA form** (cm IR is already SSA), and consider **SSA-greedy (eviction + splitting)** rather than classic Chaitin-Briggs. Lower risk than the graph-coloring attempt that failed this session.
- **PBQP** (Hames & Scholz, JMLC 2006): near-optimal, **97.4% of SPEC2000 functions solved optimally** (branch-and-bound, ~3–4× slower — a yardstick, not production), heuristic **matches graph coloring on IA-32**. → a viable alternative allocator design if greedy stalls; keep in pocket.
- **Modulo scheduling** (software pipelining; Rau MICRO-27'94): throughput bound **MII = Max(ResMII, RecMII)**, `ResMII = max_r uses(r)/count(r)`, `RecMII = max_c delay(c)/distance(c)`. → the scheduling milestone's core formula. Note: on modern **out-of-order** cores, scheduling matters most for **in-order/latency-bound loops**; weigh effort accordingly.

### O7 (PGO) + O6 (LTO) — VALIDATED with measured magnitudes (2nd research pass)
- **AutoFDO** (Chen et al., CGO 2016): sample-based FDO **recovers ~85% of instrumentation-PGO gains**, geomean **10.5%** on Google benchmarks — no instrumented build needed, profile from production `perf` samples. → cm's O7 should offer **both**: instrumentation PGO (max gain) and a sample-based mode (deployable). Adding LIPO-style cross-module gave +5–10% historically.
- **BOLT** post-link (Panchenko et al., CGO 2019): stacks **on top of** PGO+LTO — avg **5.4%, up to 8.0%** on data-center apps over HFSort+LTO; **up to 20.4%** on the GCC/Clang compiler binaries over FDO+LTO (**52.1%** without FDO/LTO). Gains are **mostly better binary-level code layout** — the binary has *final addresses*, enabling more accurate hot/cold splitting + basic-block reordering than compile-time can. Key finding: **"compile-, link-, and post-link-time FDO are complementary; none supersedes the others."** → a **post-link optimizer is a distinct, additive milestone** (slot as O7b or an `-Omax` X-item — it's offline by nature). (Lightning-BOLT CC'21: 4.71× faster / 70.5% less memory *for BOLT itself*, not the output.)
- **ThinLTO** (Johnson et al., CGO 2017): compact per-module **summaries** drive a serial summary-only "thin-link" (no IR read/write), then importing + IPO run in **fully parallel backends** → **scales like a non-LTO build** while **matching (occasionally beating) full LTO's runtime** (the higher scalability permits a more aggressive backend pipeline). → cm's O6 should target the **ThinLTO architecture**, not monolithic LTO — better engineering and just as fast at runtime. (Full/monolithic LTO is the `-Omax` X6 form where compile time is unbounded.)

### O3 (loop/polyhedral) — VALIDATED envelope (know when NOT to)
- **Polly/GRAPHITE**: strong, **sometimes super-linear** speedups on **affine** PolyBench kernels (linear algebra / stencil / image / data-mining) via **tiling-driven locality**. BUT: dependence analysis is **O(n²) polyhedral ops per SCoP**, and SCoPs are **restricted to affine loop nests** (constant strides, affine bounds/subscripts, no side-effecting calls). → polyhedral helps dense-numeric affine code and **does NOT help general non-affine real-world code**. **Decision: keep polyhedral a STRETCH/optional sub-item of O3** (or an `-Omax` item), gated on detecting affine nests; do the *syntactic* loop transforms (interchange/tiling/fusion via dependence analysis) first — they cover more real code at far lower compile cost.

### Still open (3rd pass needed before scoping these quantitatively)
No surviving verified magnitudes for: **interprocedural per-pass attribution** (IPSCCP / function specialization / devirtualization / ICP); **Souper / STOKE / e-graphs / equality-saturation** concrete results; **Alive2** miscompile-bug count + use as a correctness oracle (still strongly worth adopting for `-Omax` per the design rationale — just lacks a cited magnitude here); **MLGO** size/perf wins; and the **quantitative -O0→-O2→-O3 per-pass attribution** + realistic from-scratch-compiler gap. These directly inform O6, the `-Omax` X2/X3 items, and the cross-cutting Alive2 validator — worth a third targeted pass when those milestones come up.

### One cross-cutting takeaway
The verified evidence concentrates the highest-leverage, best-evidenced milestones as: **(1) demand-driven alias analysis + TBAA (O1), (2) cost-model/VPlan loop vectorizer + SLP + runtime alias checks (O4), (3) SSA-based greedy register allocation with eviction + splitting (O5).** That is exactly the plan's keystone (O1) → biggest-lever (O4) → backend (O5) spine, now with primary-source backing and concrete designs.
