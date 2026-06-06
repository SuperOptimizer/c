# cm — Self-Applicable C Partial Evaluator (the Futamura capstone)

**★ END GOAL (user-committed, 2026-06-05): a TRUE FULL-C self-applicable partial evaluator.** Not a toy-language PE — a `mix` for real C, self-applicable (`mix(mix,mix)` on full C), so any C interpreter can be self-applied into a real compiler. This is BEYOND the published state of the art: C-Mix and Tempo are offline PEs for ~full ANSI C but DELIBERATELY DID NOT self-apply — they retreated to hand-written cogen, defeated by the universal-encoding blowup + the partially-static heap (pointers). So the last rungs of this ladder are UNCLIMBED, not merely laborious. The user accepts "research career" scope.

CMsub (the tiny s-expr subset) is RUNG ONE, not the destination — the existence proof that the machinery self-applies, to be grown toward full C.

The three Futamura projections (the per-rung milestone): 1st = `mix(interp,source)` = compiled program; 2nd = `mix(mix,interp)` = a compiler; 3rd = `mix(mix,mix)` = cogen. There is NO 4th — three is structurally the whole ladder (mix applied to mix on both sides is the fixpoint).

**Why cm is the toolchain that could actually summit this** — each wall maps to something cm BUILT this session (the `-Omax` optimization campaign was not a detour; it was building the backend the full-C PE needs):
| Wall (the order they hit) | Why hard | cm's weapon |
|---|---|---|
| Pointers / partially-static heap | a pointer mixes static+dynamic targets; BTA must track it. THE wall that stopped C-Mix from self-applying. | **O1 alias analysis** (real points-to driving the BTA) — exactly what C-Mix lacked. cm starts where they got stuck. |
| Self-applying a full-C `mix` w/o blowup | mix-for-C is huge; binding-time-improvement craft at scale | self-hosting discipline + **superoptimizer(X2)/e-graph(X3)** keep residual code from degenerating |
| Generated code being GOOD | a correct compiler-from-interpreter that emits bad code is useless | **the whole `-Omax` backend** — residual → CMIR → cm's optimizer (the Truffle move) |

THE STAIRCASE (multi-year, honest): (1) CMsub `mix(mix,mix)` — ✅ **DONE (b67b6a9)**: the existence proof is banked — all 3 Futamura projections, mirage-verified runnable cogen, for the WHOLE first-order imperative language INT/VAR/BINOP/LET/DO/PRINT/SET/IF/WHILE/CALL/recursion/ARRAYS. (2) Residual → CMIR so generated compilers inherit cm codegen (Path C, the Truffle move) — ✅ **DONE (bf04dd0)**: PE residuals lower to CMIR and run through cm's real -O0/-Omax backend to native ELF, 10/10 native==oracle, 0 miscompiles; the PE and -Omax campaigns have converged. (3) Grow CMsub→C one feature at a time, each RE-PASSING self-application: structs/partially-static data → **POINTERS (the wall, O1-alias-driven — a never-done result on its own; CONCRETE PLAN now in docs/pe/POINTERS.md — literal self-app WITH pointers is UNPUBLISHED)** → function pointers → floats → corners. (4) `mix` written in the growing real-C subset until the subset IS full C and `mix ∈ C` ⇒ `mix(mix,mix)` on full C = the goal. NOT doing: a full-C→CMsub front-end (buys syntax not semantics — C's hard features are exactly what CMsub can't represent).

This is the cm toolchain's intellectual capstone — and cm is uniquely suited: it is **self-hosting** (so "self-applicable" is native) and it has the specialization substrate (e-graph X3, superoptimizer X2, SCCP, inliner) PLUS the alias analysis (O1) + full optimizer (`-Omax`) the historical C PE systems lacked.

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

### PE3 — LITERAL, PRACTICAL SELF-APPLICATION (the non-negotiable goal)
**User directive (2026-06-05): achieve literal practical self-application — NOT the cogen shortcut.** The deliverable is genuine `comp = [[mix]](mix, int)` and `cogen = [[mix]](mix, mix)`, where `mix` is written in CMsub and specializes a CMsub-encoded `mix`. The 1990s C systems (C-Mix, Tempo) *fled* to hand-written cogen because their specializers weren't Jones-optimal; cm does NOT take that exit.

WHY IT'S HARD (the precise obstacle, verified): the **universal-encoding generator-size problem** — when `mix` self-applies it must interpret an *encoding* of the subject program, and if that self-interpretive layer survives into the residual, the generated compiler is HUGE and SLOW. This is the wall C-Mix/Tempo hit.

WHY cm CAN BREAK THROUGH IT (where C-Mix could not): literal self-application *was* achieved practically — for the **FCL flowchart language** (JGS Ch.4) and **Unmix** (Scheme). The enablers, all of which cm targets:
1. A **small, clean, BT-analyzable language** — CMsub already is this (the s-expr design was chosen precisely so `mix`'s output language ⊆ its input language and `mix ∈ CMsub`).
2. A **congruent offline BTA** — the predictability that lets `mix` specialize itself (PE2). Any var depending on a dynamic var is dynamic.
3. **★ JONES-OPTIMALITY is the linchpin** — `mix` must be strong enough to BURN AWAY its own self-interpretive layer. This is EXACTLY the universal-encoding overhead. C-Mix's residual code was bloated → they couldn't self-apply → cogen. **cm's SUPEROPTIMIZER (X2) + E-GRAPH (X3) make residual code minimal — the Jones-optimality lever C-Mix lacked.** This is the bet: cm's optimization substrate is what makes literal practical self-application achievable for C where it wasn't before.

PLAN:
- Write `mix` itself in CMsub (it must be — self-application requires `mix ∈ CMsub`). Keep CMsub's core just expressive enough to write `mix`.
- BTA-annotate `mix`: when specializing `mix(mix, p)`, the *subject program* p is static (known), its static-input VALUES are dynamic. A congruent, well-engineered division here is the whole game.
- `comp = mix(mix, int)` (2nd projection): verify the generated compiler compiles CMsub-object-programs CORRECTLY (vs the interpreter) AND is a real compiler (no residual interpreter dispatch).
- `cogen = mix(mix, mix)` (3rd projection): verify `cogen(int) == comp` and `cogen(p)` is the generating extension of p, for several p. THE capstone result.
- **Jones-optimality gate (PE4) is a PREREQUISITE, not a follow-on:** without it the self-applied compiler is too bloated to be "practical." Run the superoptimizer + e-graph on residual code AS PART of mix so self-application produces clean output. Measure the generated compiler's size/speed — "practical" means it's a reasonable compiler, not an exponential blowup.

COGEN AS DIAGNOSTIC BASELINE ONLY: a hand-written cogen may be built ALONGSIDE purely as an oracle — `cogen_handwritten(p)` should be extensionally equal to `mix(mix,p)`; any divergence localizes a self-application bug. It is NOT the deliverable.

- **Termination/code-explosion** (the central hazard): generalization (widen static→dynamic when polyvariance diverges), bounded unfolding, bounding polyvariance, the memo seen-set. BTA precision craft: **eta-expansion** (binding-time coercion), **"The Trick"** (a dynamic value known to be one of finitely many statics → switch so each arm is static). These are what keep self-application from blowing up.

## ★ THE CRUX: how to achieve literal self-application + Jones-optimality (crux research w13bhut3w, 24/25 claims 3-0)
This section answers "we need to figure that out." Verified mechanisms, actionable:

**(A) Why OFFLINE BTA is the MECHANISM (not just nicer):** online binding-time classification **copies the reduction procedure per operator occurrence → the residual compiler grows EXPONENTIALLY in interpreter-expression nesting**. Offline BTA computes the division STATICALLY in a separate phase → a two-level annotated program the specializer obeys BLINDLY → no copying → bounded compiler. ⇒ PE1's online mix CANNOT self-apply practically; PE2's offline BTA is the thing that makes `mix(mix,·)` not explode. Non-negotiable.

**(B) `mix` must be written in its own input language (S = L):** so `mix(mix,int)`=compiler and `mix(mix,mix)`=cogen are even expressible. ⇒ `mix.cm` (mix written in CMsub) is mandatory. The two routes (compiler via 2nd projection vs cogen-then-apply) produce TEXTUALLY IDENTICAL programs; applying cogen is faster.

**(C) "THE TRICK" — the central binding-time improvement that separates "self-applicable but useless" from practical:** when mix specializes an interpreter, the function/var NAME looked up in the environment is naively DYNAMIC (it comes from the dynamic 'pending' list) → the looked-up expression `e` becomes dynamic → `reduce` can't decompose it → **THE ENTIRE UNMODIFIED INTERPRETER gets embedded in the "compiler"** (degenerates to trivial general PE — the universal-encoding blowup). THE FIX: exploit that the name is of **BOUNDED STATIC VARIATION** (one of finitely many static names) — switch/dispatch over the finite set so each arm is static; move post-lookup work into the lookup body (the `generate` function, a CPS special case); and **SPLIT the environment into a STATIC name-list `vn` and a DYNAMIC value-list `vv`** (so names/structure are static, only values are dynamic). This is THE technique to implement in mix.cm + the BTA.

**(D) CONGRUENCE + finite divergence (termination of mix on itself):** the division must be CONGRUENT — if `exp` is dynamic in `X := exp` then `X` is dynamic; any var depending on a dynamic var is dynamic (uniform). And finitely divergent (bounded static variation) so polyvariant specialization terminates. cm's SCCP lattice + the PE1 went-dynamic fixpoint already compute exactly this reactively — PE2 lifts it to a separate congruent BTA pass.

**(E) JONES-OPTIMALITY is ORTHOGONAL and CANNOT BE FAKED:** mix is Jones-optimal iff `mix(sint,p)=p'` with `t_p'(d) ≤ t_p(d)` and p' ≡ p up to renaming/reordering — the WHOLE self-interpretation layer removed. ★ A non-Jones-optimal specializer is STRICTLY WEAKER — **no amount of binding-time improvement on the subject program can compensate.** So we must genuinely achieve it. ⇒ build `sint.cm` (self-interpreter in CMsub) as the test target; `mix(sint,p)` must reduce to p-up-to-renaming.

**(F) CAN cm's SUPEROPTIMIZER/E-GRAPH substitute for the hand BT-improvement craft? (cm's bet):** Jones-optimality is achieved by mix REDUCING AWAY the interpreter, NOT by post-hoc cleanup — so superopt/e-graph CANNOT by themselves make a non-optimal mix optimal (research is clear: it's about the specializer's reduction power, the BTA + the trick). BUT they ARE valuable: they minimize residual fragments (tidy the output), and can recover SOME overhead. HONEST CONCLUSION: the trick + congruent BTA + arity raising do the heavy lifting for optimality; superopt/e-graph are a complementary residual-cleanup, not a substitute. (This corrects an earlier over-optimistic framing.)

**(G) MODELS TO COPY:** **Unmix** (Romanenko — first-order Scheme; pipeline = BTA + residual generator + **ARITY RAISER**; first non-trivial polyvariant specializer with a FORMAL Jones-optimality proof) — closest to CMsub, copy its architecture. **lambda-mix** (Gomard/Jones — two-level terms annotated eliminable/residual + a syntactic "well-annotatedness" criterion). **ARITY RAISING** (splitting a structured value into separate static+dynamic components — exactly "the trick" generalized) is a named must-have.

**(H) PITFALLS that DESTROY self-applicability:** higher-order features in mix (keep mix FIRST-ORDER — CMsub is); non-congruent divisions; unbounded static stores (the static store must be finitely divergent); the function-name-dynamic trap (→ the trick).

## ★★ DEFEATING THE UNIVERSAL-ENCODING BLOWUP (SOTA research whgfjgxem, 11 findings 3-0) — the decision for the literal 3rd projection
STATUS: the 2nd projection LANDS clean (commit d86171f) — mix_sl.cm self-applies to a generated compiler, blowup GONE (5251→986 nodes, dispatch-free, correct). The literal `mix(mix,mix)` (prog DYNAMIC) blows up under the MONOVARIANT BTA: a dynamic subject prog forces the dispatch node-tag/PC dynamic → the whole AST-walk residualizes (verified mechanism: Henglein & Mossin ESOP'94 — "most BTAs are monovariant, allowing only one binding-time description per function").

THE THREE ESCAPE ROUTES (all primary-source-confirmed) + the decision for OUR case (small first-order imperative, 2nd projection already clean):

**① "THE TRICK" on the node-tag (the cheapest fix — DO THIS FIRST).** ★ Verified to DIRECTLY address the poisoned-dispatch case: "The Trick" (Danvy/Malmkjaer/Palsberg), implemented as eta-expansion on a disjoint-sum/finite type, processes a dynamic choice among FINITELY MANY static values by ENUMERATING them and plugging each into the context — turning the dynamic dispatch static. Our blocker is EXACTLY this: the node-tag is one of 0..12 (finite, bounded static variation). So even with `prog` dynamic, dispatch on `tag = prog[cnode]` can be made static by switching over the 13 tags (each arm static). This is a LOCAL fix to mix.cm's dispatch (the only poisoned point — value-plumbing already solved), not a whole-analysis rewrite. Lowest risk, highest fidelity-per-effort. PURSUE FIRST.

**② POLYVARIANT BTA (the canonical, faithful path).** Multiple binding-time divisions per program point (Bulyonkov; Consel; Romanenko's Unmix = the reference self-applicable polyvariant specializer: BTA + residual generator + a dedicated ARITY RAISER, provably Jones-optimal). This is what historically "tamed self-application" (JGS). ★ ELEGANT: polyvariant BTA can itself be realized via DOUBLE-APPLICATION of a polyvariant specializer — structurally the SAME mix-of-mix pattern as the 3rd projection (Henglein & Mossin offer binding-time polymorphism / inference-based). Cost: an analysis rewrite + termination care (bounded polyvariance). The right move IF The Trick alone doesn't fully land the literal 3rd projection. Model on Unmix.

**③ HANDWRITTEN COGEN / generating extension (the pragmatic SOTA winner — but it SIDESTEPS literal mix(mix,mix)).** Derive the compiler-generator DIRECTLY from a multi-level (BT-annotated) specializer (Thiemann "Cogen in Six Lines"; Birkedal & Welinder; endorsed by Amin & Rompf). Modern SOTA (Amin & Rompf "Collapsing Towers of Interpreters" POPL'18 — explicit multi-level STAGING, a single evaluator acts as interpreter OR compiler via a runtime binding-time/lifting parameter that makes dispatch static) confirms the staging/cogen route as the pragmatic winner. BUT: the user wants LITERAL self-application (`mix(mix,mix)`), and cogen sidesteps it. So cogen is the cm DIAGNOSTIC ORACLE (cogen(int) must == comp from the 2nd projection) + the pragmatic fallback for 2nd/3rd-projection CAPABILITY — NOT the headline deliverable.

**④ TYPE-DIRECTED (the deepest, for later).** Brown & Palsberg (POPL'18): the first TYPED self-applicable Jones-optimal PE (in F-omega), operating on typed representations whose type structure guarantees the encoding overhead stays out. Relevant when scaling toward typed real C (the end goal) — type-directed BTA helps keep the blowup out. A long-horizon technique for the full-C rungs.

DECISION / ORDER FOR cm: (1) apply THE TRICK to mix.cm's node-tag dispatch (switch over the 13 tags so dispatch is static even with dynamic prog) → attempt the literal `mix(mix,mix)`. (2) If incomplete, add POLYVARIANT BTA (Unmix-modeled, with arity raising). (3) Keep handwritten cogen as the oracle + capability fallback. (4) Type-directed BTA reserved for the full-C scale-up. Each gated by [[mix(p,s)]](d)==[[p]](s,d) + cogen(int)==comp + Jones-optimality (mix(sint,p)≡p).

### PE4 — Jones-optimality
- The bar: specializing a **self-interpreter** for CMsub should yield a target program **as good as the original** — i.e. `mix` removes the *entire* interpretive layer, not just some of it. Use the e-graph + superoptimizer on residual code to hit this. Measure: residual self-interp(p) vs p (instruction count / runtime; Jones-optimal ⇒ ~parity).

## Honest reality + verified research (2 deep passes: landscape wqzu0rjm2 (9 findings) + construction wqx0e8o2z (25 findings), all 3-0 verified)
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
CONSTRUCTION RESEARCH (wqx0e8o2z, 25/25 claims 3-0 verified — JGS book, Andersen C-Mix thesis, Tempo TOCS'01, UCLA TOPLAS'96, Unmix):
- **Architecture = two phases:** BTA produces a two-level (static/dynamic annotated) program; the specializer then reduces static / residualizes dynamic. Offline (BTA-first) makes self-application/cogen practical because the binding-time division is PRECOMPUTED → results much smaller/faster than online self-app.
- **Specialization algorithm = polyvariant program-point specialization:** poly-closure of (program-point, static-values); a memo table keyed by (pp, static store); worklist generates residual code per block; cache so each distinct static config → one residual variant. Dynamic `if` → residualize both branches; dynamic loop → residualize.
- **BTA = CONGRUENT division** (the soundness core): any var depending on a dynamic var is dynamic. Monovariant first, polyvariant for precision. Improve with eta-expansion + "The Trick". cm's SCCP lattice is the natural BTA substrate.
- **C pointers = the dominant difficulty** (the reason C-Mix/Tempo were hard): a SEPARATE inter-procedural constraint-based POINTS-TO analysis drives the binding-time + side-effect analyses (a partially-static heap); multi-level pointer aliasing is undecidable; conservative alias analysis tends to make everything dynamic (kills specialization). ★ cm's O1 alias analysis is exactly this substrate — cm starts ahead of where C-Mix started. (CMsub deliberately omits raw pointers for the early stages; arrays are the partially-static-data testbed; pointers enter only when scaling toward real C.)
- **Tempo** did both compile-time AND run-time specialization, with use-sensitive (forward+backward) BTA for precision — a later refinement, not v1.
- RESOLVED: cogen-route IS more tractable than literal self-app for C (the universal-encoding generator-size problem) → PE3 Route B is the scalable answer; Route A only for the small core.

## Correctness discipline (same as the rest of cm)
- A **specialization differential harness**: `[[mix(p,s)]](d) == [[p]](s,d)` over a corpus, at every stage. This is the PE analog of the self-host gate.
- Self-host stays BYTE-IDENTICAL; the PE is a new tool (its own binary / mode), never perturbs the default toolchain until proven.
- Revert-don't-ship anything where the residual program disagrees with the original.

## Next action
Grounded by deep-research pass wqzu0rjm2 (Futamura 1971, Jones/Gomard/Sestoft, Truffle PLDI'17, PyPy meta-tracing, C-Mix/Tempo). Then: define CMsub + the reference interpreter (PE0) and build mix_v0 (PE1, online, 1st projection).
