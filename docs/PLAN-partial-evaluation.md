# cm — Self-Applicable C Partial Evaluator (the Futamura capstone)

**Goal (user-committed, 2026-06-05):** build a **self-applicable partial evaluator for a subset of C**, inside cm, enabling all three Futamura projections:
- **1st projection** — specialize an interpreter to a source program → a *compiled program*.
- **2nd projection** — specialize `mix` to an interpreter → a *generated compiler*.
- **3rd projection** — specialize `mix` to itself → a *compiler generator (cogen)*.

The user explicitly accepts this is "a research career" in scope. This is the cm toolchain's intellectual capstone — and cm is unusually suited: it is **self-hosting** (so "self-applicable" is native), and it already has the specialization substrate (e-graph X3, superoptimizer X2, SCCP, inliner, autotuning).

## The core equation (`mix`)
A specializer `mix` satisfies: `[[mix]](p, s) = p_s` where `[[p_s]](d) = [[p]](s, d)`.
- `p` = a program (in the supported C subset), `s` = its static (known-now) inputs, `d` = dynamic (known-later) inputs.
- `p_s` = the **residual program** — `p` with everything depending only on `s` precomputed.

The three projections fall out by choosing what `p`, `s`, `d` are:
- `mix(interp, source)` = compiled `source` (1st).
- `mix(mix, interp)` = a compiler for `interp`'s language (2nd) — **requires `mix` to specialize itself applied to `interp`**.
- `mix(mix, mix)` = cogen, a compiler generator (3rd) — **requires full self-application**.

## Why self-application is the hard ingredient
The 2nd/3rd projections require `mix` to be applied to (a program containing) `mix` itself. Historically (Jones/Gomard/Sestoft, the Copenhagen "Mix"), this only worked with **OFFLINE** partial evaluation: a separate **binding-time analysis (BTA)** annotates every construct static/dynamic *before* specialization, so the specializer's own actions are predictable enough to be specialized. Online PE (decide static/dynamic on the fly) is more precise but resists self-application. **Decision: cm's `mix` is OFFLINE with explicit BTA** — the path proven to be self-applicable.

## What cm already has (the substrate to reuse)
- **SCCP / constant propagation** (src/opt/cm_sccp.c) — the static-value lattice; BTA is a binding-time variant of this.
- **The inliner** (src/opt/cm_inline.c) — *unfolding* (the PE term for inlining a call during specialization).
- **The e-graph** (src/opt/cm_egraph.c) — residual-code simplification + equality-based extraction.
- **The superoptimizer** (src/opt/cm_superopt.c) — proves residual fragments minimal/equivalent (Jones-optimality lever).
- **CMIR + the self-hosting harness** — `mix` written in cm's own C subset is specializable by `mix`; the bootstrap discipline (stage2==stage3) is the natural correctness analog (specialize-then-run must match run).

## Staged plan (each stage independently verifiable; correctness via differential `[[mix]](p,s)` vs `[[p]](s,·)`)

### PE0 — The C subset + the interpreter target
- Define **CMsub**: a clean, total-ish subset of C the PE handles (first-order functions, ints, arrays/structs, loops, no UB-laden corners; the subset both the example interpreters AND `mix` itself are written in). Pin it precisely — self-application requires `mix ∈ CMsub`.
- Write a small **reference interpreter** in CMsub for a tiny language (e.g. a stack/bytecode VM or a Turing-machine/while-language) — the first-projection test target.

### PE1 — Online specializer (`mix_v0`), NOT yet self-applicable
- Build the simplest correct specializer: given `p ∈ CMsub` + static args, produce residual `p_s`. Online (decide static/dynamic during specialization), polyvariant function specialization + memoization, unfolding, constant folding (reuse SCCP/e-graph). 
- **Correctness gate (the PE analog of self-host):** for many (p, s, d), `[[mix(p,s)]](d) == [[p]](s,d)`. A differential harness like tests/diff but for specialization.
- Demonstrate the **1st projection**: `mix(interp, prog)` runs and equals `interp(prog, ·)`, and is FASTER (interpretive overhead removed). Measure the speedup.

### PE2 — Offline + binding-time analysis (the self-application enabler)
- Add a **BTA**: annotate CMsub programs static/dynamic (a 2-point domain to start; monovariant BTA first, polyvariant later). Re-cast `mix` as offline: it consumes BT-annotated programs.
- This is the pivotal stage — offline+BTA is what made historical `mix` self-applicable.

### PE3 — Self-application → 2nd & 3rd projections
- Ensure `mix` itself is written in CMsub and BT-analyzable. Then:
  - `mix(mix, interp)` → a **generated compiler** (2nd projection). Verify the generated compiler compiles programs correctly (vs the interpreter).
  - `mix(mix, mix)` → **cogen** (3rd projection). Verify cogen(interp) == the compiler from the 2nd projection.
- **Termination:** generalization + bounded unfolding + the BTA "binding-time improvement" craft so specialization always terminates (the central practical hazard — code explosion / infinite specialization).

### PE4 — Jones-optimality
- The bar: specializing a **self-interpreter** for CMsub should yield a target program **as good as the original** — i.e. `mix` removes the *entire* interpretive layer, not just some of it. Use the e-graph + superoptimizer on residual code to hit this. Measure: residual self-interp(p) vs p (instruction count / runtime; Jones-optimal ⇒ ~parity).

## Honest reality + verified research (landscape pass wqzu0rjm2, 9 findings 3-0 verified; construction pass wqx0e8o2z pending)
VERIFIED NUMBERS / FACTS (primary sources: Futamura 1971, Jones/Gomard/Sestoft, Jones's optimality slides, Truffle PLDI'17, Mix paper):
- **The mix equation** confirmed: `[[p]](s,d) = [[ [[spec]](p,s) ]](d)`. **Offline = BTA-first**: binding-time analysis classifies every op static/dynamic, THEN specialization evaluates static / residualizes dynamic. Offline's predictability is what enables self-application (online does not self-apply cleanly).
- **The 3 projections** confirmed verbatim: target=mix(int,src); compiler=mix(mix,int); cogen=mix(mix,mix). "For compiler generation the partial evaluator MUST be self-applicable." First realized: Copenhagen self-applicable Mix, 1984 — **~8.1× speedup** (≈1 order of magnitude) from removing interpretive overhead.
- **Jones-optimality** = specialize a self-interpreter and the target is **no slower than the original** (the whole interpretive layer removed). Extended to TYPED languages by Makholm (2000) — who proved **JGS-1993's original optimality definition is IMPOSSIBLE for typed languages** and gave a corrected one — and to typed, self-applicable, type-correct-by-construction by **Brown & Palsberg (POPL 2018)**. ★ This typed result matters: C is typed, so cm targets the corrected/typed optimality notion, not the 1993 one.
- **Truffle/GraalVM** = the dominant modern route: 1st projection AT RUNTIME by partial-evaluating a self-optimizing AST interpreter + the Graal JIT. Measured: **0.83× V8 (JS), 3.8× faster than JRuby, 5× faster than GNU R**. PyPy/RPython reaches the same 1st projection via **meta-tracing** (trace the interpreter) instead of PE.
- ★ **THE LOGEN FORK (key strategic finding):** a **hand-written cogen** (LOGEN-style) sidesteps self-application entirely — you write the compiler-generator directly rather than deriving it as `mix(mix,mix)`. The research explicitly flags this as likely **more tractable for a from-scratch toolchain** than building a self-applicable `mix`. DECISION: pursue self-applicable `mix` as the headline goal (PE3) BUT keep hand-written-cogen as the pragmatic fallback that still delivers the 2nd/3rd-projection *capability* (generated compilers) if self-application proves too brittle. Both give "compiler from interpreter"; only true self-application gives it "for free."

IMPLICATIONS FOR cm:
- **PE1 (online, 1st projection) is the high-value tractable win** — compile-an-interpreter, a striking result on its own (the ~8× class of speedup). Build it first.
- **PE2–PE4 (self-application, Jones-optimality) are the research frontier** the user signed up for. cm's **superoptimizer (X2) + e-graph (X3) + real alias analysis (O1)** are the differentiators for the historical weak points: residual-code QUALITY (superopt/e-graph clean up residual code → Jones-optimality) and C-POINTER BTA (O1's alias analysis is exactly what C-Mix struggled with — the partially-static heap).
- Where it beats a conventional compiler: generating efficient compilers/executables for *new little languages* from a clear interpreter, far cheaper than a bespoke compiler. Where it doesn't: as a general optimizer for arbitrary C.
- OPEN (construction pass wqx0e8o2z will answer): exact BTA algorithm + two-level AST, C-Mix/Tempo pointer-handling specifics, the FCL pedagogical mix, whether cogen-route beats self-applicable-mix for cm.

## Correctness discipline (same as the rest of cm)
- A **specialization differential harness**: `[[mix(p,s)]](d) == [[p]](s,d)` over a corpus, at every stage. This is the PE analog of the self-host gate.
- Self-host stays BYTE-IDENTICAL; the PE is a new tool (its own binary / mode), never perturbs the default toolchain until proven.
- Revert-don't-ship anything where the residual program disagrees with the original.

## Next action
Grounded by deep-research pass wqzu0rjm2 (Futamura 1971, Jones/Gomard/Sestoft, Truffle PLDI'17, PyPy meta-tracing, C-Mix/Tempo). Then: define CMsub + the reference interpreter (PE0) and build mix_v0 (PE1, online, 1st projection).
