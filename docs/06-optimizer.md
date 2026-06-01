# 06 — Optimizer: Pass Manager, Passes, LTO

> Status: design (pre-implementation). Authoritative source of truth is
> `DECISIONS.md`. This document specifies the middle-end of `cmcc`: the pass
> manager, the analysis/transform pass set, the optimization-level → pipeline
> mapping, the **assumption-flag predicate** model that keeps UB exploitation
> flag-gated, and the link-time optimization (LTO) plumbing shared with
> `cmld`/`libcm_object`.
>
> Implemented in **pure C23**. All symbols are `cm_opt_*`, macros `CM_OPT_*`,
> the library is part of/alongside `libcm_ir` (see `05-cmir.md`). C only,
> forever (`DECISIONS.md` §Implementation language).

---

## 1. Purpose & scope

The optimizer consumes **CMIR** — the C-shaped SSA IR defined in `05-cmir.md`
— and produces semantically equivalent CMIR that is faster and/or smaller,
subject to the **UB-assumption policy** in `DECISIONS.md` §"UB / optimization
policy". It sits between sema/IR-gen (`04-frontend.md`, `05-cmir.md`) and the
backend (`07-backend.md`):

```
   frontend          libcm_ir            optimizer (THIS DOC)        backend
  ┌────────┐  CMIR  ┌─────────┐  CMIR  ┌──────────────────────┐ CMIR ┌────────┐
  │  sema  │ ─────► │ verifier│ ─────► │ pass manager + passes│ ───► │ select │
  └────────┘        └─────────┘        │  (analysis+transform)│      │ regalloc│
                         ▲             └──────────┬───────────┘      └────────┘
                         │  re-verify after each transform │
                         └─────────────────────────────────┘
```

In scope for THIS doc:

1. The **pass manager** — registration, scheduling, dependency resolution,
   analysis caching/invalidation, deterministic ordering, per-pass introspection
   and independent testability via IR golden tests (`05-cmir.md`).
2. The **assumption-flag predicate** interface — each transform declares the
   UB-assumption flags it requires; passes never assume UB freely.
3. The **initial pass set** (mem2reg/SSA, constant folding & propagation, DCE,
   CSE/GVN, inlining, SCCP, LICM, loop unrolling, peephole/instcombine).
4. The **`-O`-level → pipeline + default-assumption-flag mapping** for
   `-O0/-O1/-O2/-O3/-Os/-Oz/-Ofast`.
5. **LTO plumbing**: CMIR serialized into objects (CMIR-in-object container via
   `libcm_object`, see `08-formats-binutils.md`), and `cmld` invoking cross-TU
   optimization at link time (see `09-as-ld-loader.md`).

**Out of scope** (referenced, not specified here):
- CMIR opcode set, type system, SSA form, dominance, verifier rules → `05-cmir.md`.
- Instruction selection, register allocation, machine-level peepholes, ABI →
  `07-backend.md`.
- Object/archive/CMIR-container byte format → `08-formats-binutils.md`.
- Linker driver, symbol resolution, LTO orchestration on the link side →
  `09-as-ld-loader.md`.
- Diagnostic rendering, `--debug-X` plumbing, trace/replay → `03-diagnostics.md`.

---

## 2. Design tenets (inherited from DECISIONS.md)

- **Lead axis = diagnostics + self-debugging** (`DECISIONS.md` §Lead axis).
  Every pass is independently dumpable (`--debug-pass=NAME`,
  `--dump-ir-before=NAME`, `--dump-ir-after=NAME`), produces stable textual
  CMIR (round-trippable, see `05-cmir.md`), and is testable in isolation.
- **Verifier at every stage boundary** (`DECISIONS.md` §Lead axis). The CMIR
  verifier (`05-cmir.md`) runs **after every transform pass** in debug builds
  and at pass-pipeline boundaries always; malformed IR is a hard error, never a
  silent miscompile.
- **Total bit-identical reproducibility** (`DECISIONS.md` §Determinism). No
  hash-ordered iteration; all worklists, pass schedules, and emitted collections
  are ordered by stable keys (value IDs, block IDs, deterministic insertion
  order). Same input + same flags ⇒ byte-identical CMIR out, on any machine.
- **UB exploitation is flag-gated and scales with `-O`** (`DECISIONS.md` §UB
  policy). The `-O` level only sets *defaults*; each exploiting assumption is an
  individually toggleable `-f…/-fno-…`. This is enforced structurally by the
  assumption-flag predicate (§5), not by convention.
- **CMIR is C-shaped** (`DECISIONS.md` §Architecture posture): no C++ exception
  edges/invoke/landingpad. The optimizer reasons about `setjmp`/`longjmp` and
  `__attribute__((cleanup))`/DWARF-EH cleanup edges only as far as `05-cmir.md`
  models them; it does not model two-phase EH.
- **Pure C23**, arena-allocated (`libcm_support`, see
  `02-support-and-determinism.md`). The optimizer owns no global mutable state;
  all working state lives in a per-module/per-pipeline context.

---

## 3. Vocabulary & IR assumptions (from 05)

This doc assumes the following CMIR concepts (defined in `05-cmir.md`); names
are illustrative:

- `cm_module` — a translation unit's worth of CMIR: functions, globals, target
  triple, data layout, and the **module-level assumption flag set** baked in at
  IR-gen time (the flags in effect for that TU; see §5.4).
- `cm_func` — a function: parameters, an entry `cm_block`, a list of blocks in
  RPO-stable order, attributes, and a `cm_func`-local value-id counter.
- `cm_block` — a basic block: a list of `cm_inst`, ending in exactly one
  terminator (`br`, `condbr`, `switch`, `ret`, `unreachable`, `longjmp`-ish).
- `cm_inst` — an SSA instruction; results are SSA values with stable numeric IDs.
- `cm_value` — an SSA value (instruction result, parameter, or constant).
- `phi` — SSA φ-nodes at block heads (post-mem2reg).
- The **verifier** `cm_ir_verify(module, &diag)` and the textual printer/parser
  `cm_ir_print` / `cm_ir_parse` (round-trip; the basis of golden tests).

If anything below appears to require IR machinery not yet in `05-cmir.md`, it is
flagged in §13 (Open questions) rather than silently assumed.

---

## 4. The pass manager

### 4.1 Responsibilities

```
┌───────────────────────────────────────────────────────────────────┐
│ cm_pass_manager                                                    │
│  - registry of passes (analysis + transform), by stable name       │
│  - a fixed, deterministic pipeline (ordered list of pass refs)     │
│  - analysis result cache keyed by (unit, analysis-id)              │
│  - invalidation engine (transforms declare what they preserve)     │
│  - per-pass introspection hooks (dump/trace/timing)                │
│  - post-pass verification driver (ties to 05 verifier)             │
└───────────────────────────────────────────────────────────────────┘
```

The pass manager is **explicit and static**: a pipeline is a flat, ordered list
of pass instances chosen by the `-O`-level mapping (§9) plus any
`-fpass-...`/`-fno-...` overrides. There is no implicit reordering, no dynamic
"add this pass if profitable" — determinism (`DECISIONS.md`) forbids it. A pass
may *iterate to fixpoint internally*, but the schedule of passes is fixed before
execution begins.

### 4.2 Pass granularity (unit kinds)

CMIR is optimized at two granularities. We deliberately keep only two to bound
invalidation complexity:

| Unit kind        | Operates over            | Examples                         |
|------------------|--------------------------|----------------------------------|
| `CM_PASS_MODULE` | a whole `cm_module`      | inliner, global DCE, internalize |
| `CM_PASS_FUNC`   | one `cm_func`            | mem2reg, SCCP, GVN, LICM, DCE…   |

Loop passes (LICM, unrolling) are **function passes that consume a `LoopInfo`
analysis** rather than a separate "loop pass manager" tier — this keeps the
invalidation model two-dimensional. A function pass may be *driven per-loop
internally* by walking `LoopInfo` in a deterministic (outer-to-inner,
dominator-preorder) order.

Module passes may request function-level analyses on demand; the cache (§4.6) is
keyed so this is sound.

### 4.3 Analysis vs transform passes

Two disjoint kinds:

- **Analysis pass** — computes a derived, read-only fact about a unit (e.g.
  dominator tree, loop info, alias info). Produces a `cm_analysis_result`. **Must
  not mutate** IR. Cached. Recomputed lazily on cache miss.
- **Transform pass** — mutates IR. Returns a `cm_changed` flag (did it modify
  anything?). Declares **required analyses**, **preserved analyses**, and
  **required assumption flags** (§5). May request analyses; on completion its
  non-preserved analyses are invalidated.

The split is enforced by the type system: analysis entry points take a
`const cm_func *` / `const cm_module *`; transform entry points take a mutable
pointer. (C23 `const`-correctness is load-bearing here.)

### 4.4 Pass descriptor (public API sketch)

```c
// cm_opt.h  — illustrative C23, not final.

typedef enum cm_pass_kind {
    CM_PASS_ANALYSIS,
    CM_PASS_TRANSFORM,
} cm_pass_kind;

typedef enum cm_pass_unit {
    CM_PASS_MODULE,
    CM_PASS_FUNC,
} cm_pass_unit;

// Stable, unique analysis identifiers (one bit each → preserve/invalidate sets).
typedef enum cm_analysis_id : uint8_t {
    CM_AN_DOMTREE,        // dominator tree
    CM_AN_POSTDOM,        // post-dominator tree
    CM_AN_LOOPINFO,       // natural loops, nesting, preheaders
    CM_AN_CFG,            // CFG shape / RPO numbering / reachability
    CM_AN_ALIAS,          // alias / memory-disjointness facts
    CM_AN_SCEV,           // scalar evolution (induction variables)  [later]
    CM_AN_CALLGRAPH,      // module-level call graph
    CM_AN__COUNT
} cm_analysis_id;

static_assert(CM_AN__COUNT <= 64, "analysis preserve-set is a uint64 bitset");
typedef uint64_t cm_analysis_set;   // bit i == (1u<<CM_AN_<i>)

#define CM_AN_BIT(id)  ((cm_analysis_set)1u << (unsigned)(id))
#define CM_AN_ALL      (~(cm_analysis_set)0)
#define CM_AN_NONE     ((cm_analysis_set)0)

typedef struct cm_pass_ctx cm_pass_ctx;   // opaque; carries arena, diag, caches
typedef struct cm_func     cm_func;
typedef struct cm_module   cm_module;

// Result of a transform run.
typedef struct cm_pass_result {
    bool            changed;        // did this run mutate IR?
    cm_analysis_set preserved;      // analyses still valid after this run
                                    // (may be narrower than the static
                                    //  `preserves` if the pass chose to)
} cm_pass_result;

typedef struct cm_pass {
    const char        *name;        // stable, kebab-case, e.g. "mem2reg"
    cm_pass_kind       kind;
    cm_pass_unit       unit;

    // Static dependency declarations:
    cm_analysis_set    requires_an; // analyses this pass reads
    cm_analysis_set    preserves;   // analyses guaranteed valid afterwards
    cm_ub_set          requires_fl; // §5: UB-assumption flags this pass needs

    // Entry points (exactly one is non-NULL per `unit`):
    //   transform funcs return cm_pass_result; analysis funcs return result obj.
    union {
        cm_pass_result (*run_func)  (cm_pass_ctx *, cm_func *);
        cm_pass_result (*run_module)(cm_pass_ctx *, cm_module *);
        cm_analysis_result *(*compute_func)  (cm_pass_ctx *, const cm_func *);
        cm_analysis_result *(*compute_module)(cm_pass_ctx *, const cm_module *);
    } fn;
} cm_pass;
```

Notes:
- `name` is the stable key used by `-fpass=`, `--debug-pass=`, golden test files,
  and trace output. Names are sorted for any listing (`--list-passes`).
- A transform's static `preserves` is an *upper bound*; at runtime a pass may
  return a narrower `preserved` set in `cm_pass_result` (e.g. "I preserved the
  CFG only because I happened not to delete a block this run"). The PM uses the
  runtime value when present, defaulting to the static `preserves`.

### 4.5 Scheduling & dependency resolution

The pipeline is a **flat ordered list**, *not* a dependency graph to be
topologically sorted at run time (topo sort would introduce ordering ambiguity →
nondeterminism risk). Dependencies are resolved as follows:

1. **Analysis dependencies are pulled, not pushed.** When a transform declares
   `requires_an` containing `CM_AN_LOOPINFO`, it calls
   `cm_pm_get_analysis(ctx, CM_AN_LOOPINFO, func)`; the PM returns the cached
   result or *computes it on demand* (lazily, by running the registered analysis
   pass for that id). Analyses may themselves require other analyses (e.g.
   `LOOPINFO` requires `DOMTREE`); this recursion is acyclic by construction and
   asserted at registration.
2. **Transform ordering is the author-specified pipeline order.** The `-O`
   mapping (§9) is the single source of truth for *what runs in what order*.
3. **A `requires_an`/`preserves` validation pass runs at pipeline-build time** in
   debug builds: it checks that the pipeline never *requires* a flag/analysis it
   cannot satisfy, and warns on obviously redundant adjacent passes.

The analysis dependency graph (acyclic) — illustrative:

```
   CFG ──► DOMTREE ──► LOOPINFO ──► SCEV
            │             ▲
            └──► POSTDOM   │
   ALIAS ───────────────────┘ (LICM uses LOOPINFO + ALIAS)
   CALLGRAPH (module)  ── used by inliner
```

### 4.6 Analysis caching & invalidation

- Each analysis result is cached in `cm_pass_ctx` keyed by
  `(unit-identity, cm_analysis_id)`. For function analyses the key is the
  `cm_func *` identity (stable for the function's lifetime); for module
  analyses, the `cm_module *`.
- After a transform `P` on unit `U` returns with `changed == true`, the PM
  **invalidates** every cached analysis for `U` whose bit is **not** in `P`'s
  effective `preserved` set. Module-level transforms additionally invalidate the
  relevant function-level caches (e.g. the inliner invalidates DOMTREE/LOOPINFO
  for any function it modified — it reports the set of touched functions).
- `changed == false` ⇒ **no invalidation** (a no-op pass is required to preserve
  everything; the verifier-in-debug confirms the IR is byte-identical via the
  textual printer hash when `--paranoid-passes` is set).
- Invalidation is **conservative and explicit**. The default `preserves` for a
  transform is `CM_AN_NONE` (invalidate everything). A pass *opts in* to
  preserving analyses, and the verifier (debug) can cross-check a claimed
  preservation by recomputing and comparing — see §11.4.

### 4.7 Fixpoint / pass repetition

Some passes are run multiple times in a pipeline (e.g. `instcombine` after
`inline`). Repetition is **explicit in the pipeline list**, not an automatic
"run to fixpoint over the whole pipeline" loop (which would be nondeterministic
in cost and hard to reproduce). A bounded fixpoint *within a single pass* (e.g.
SCCP's worklist, GVN's iteration) is fine and internal.

For convenience the pipeline DSL (§9.3) allows a `repeat(N) { … }` grouping that
expands to N literal copies at pipeline-build time, preserving the "flat list"
invariant.

### 4.8 Worklist determinism

All intra-pass worklists are deterministic:
- Seed order = stable IR order (block RPO index, then instruction index, then
  SSA value id). Never pointer order, never hash iteration.
- Worklists are FIFO/priority queues keyed by those stable indices.
- Any "visited" sets are bitsets indexed by stable ids, never hash sets keyed by
  pointers. (Containers from `libcm_support`, see
  `02-support-and-determinism.md`.)

This is the determinism contract (`DECISIONS.md` §Determinism) applied to the
middle-end.

---

## 5. The ASSUMPTION-FLAG PREDICATE interface (core)

This is the structural mechanism that makes UB exploitation flag-gated rather
than baked into passes (`DECISIONS.md` §UB policy: "The optimizer must **tag
each transform to the assumption flag it requires**, rather than assuming UB
freely.").

### 5.1 Assumption flags

An **assumption flag** names a class of undefined/implementation behavior the
optimizer is *permitted to assume does not happen* when the flag is ON. Each
maps 1:1 to a user-visible `-f…/-fno-…`. Initial set:

The assumption enum is **owned by `05-cmir.md` §12.1** (`cm_ub_assumption`,
`CM_UB_*`), because the set is serialized into the module and round-tripped; the
optimizer consumes it **by include**, not by redefinition. There is no separate
`cm_assume_id` in this doc.

```c
// Consumed from 05-cmir.md §12.1 — do NOT redefine here.
#include "cm/cmir/ub_assumption.h"   // enum cm_ub_assumption { CM_UB_* }, cm_ub_set
```

The list is extensible; each addition is a `-f…` flag (`04-frontend.md` owns the
driver flag table; `05` owns the enum and its stable numbering; this doc owns the
*semantics* of each assumption for the optimizer). **`-Ofast` turns ON every
assumption flag in the §9.1 default-set table** (no exceptions among the listed
bits — the §9.1 `Ofast` column is all `✓`); `-O0` turns all OFF
(`DECISIONS.md` §UB policy). As always, each individual bit remains
`-fno-…`-overridable on the command line, so a user may dial any single
assumption back off without leaving `-Ofast` — which is what `DECISIONS.md`'s
"individually toggleable" mandate requires. (The earlier informal "almost all"
phrasing is superseded by this precise statement and the §9.1 table.)

### 5.2 The predicate

The active assumption set lives at **module scope** (it is the set of `-f…`
flags that were in effect when the TU was compiled; baked into the `cm_module`
at IR-gen — see §5.4 and `05-cmir.md`). The PM exposes:

```c
// Is assumption `a` permitted in the module currently being optimized?
// (`cm_ub_assumption`/`cm_ub_set` are owned by 05-cmir.md §12.1.)
bool cm_assume_active(const cm_pass_ctx *ctx, cm_ub_assumption a);

// All currently-active assumptions (module set, possibly refined per-fn).
cm_ub_set cm_ub_set_of(const cm_pass_ctx *ctx);
```

**Rule (the invariant, §10-I1):** a transform may apply a rewrite that is only
sound under assumption `a` **iff** `cm_assume_active(ctx, a)` is true. A pass
declares its *coarse* requirements statically in `cm_pass.requires_fl`, but the
real enforcement is **per-rewrite**: at each individual rewrite site the pass
calls `cm_assume_active` (or a helper) before exploiting the assumption.

Two-level design rationale:
- `cm_pass.requires_fl` is a *documentation + scheduling* aid: the `-O` mapping
  can skip a pass entirely if *none* of its assumptions are active (e.g. don't
  schedule a pure FP-reassociation pass when no FP assumption is on). It is a
  **superset hint**, never the gate.
- The **gate is the per-site `cm_assume_active` call.** A pass that does both
  always-sound rewrites (e.g. `x*1 → x`) and assumption-gated rewrites (e.g.
  `(x+c1)+c2 → x+(c1+c2)` for signed `x`, gated on `CM_UB_STRICT_OVERFLOW`) checks
  the flag only for the gated rewrites.

### 5.3 Helper macros to make misuse hard

To prevent "assuming UB freely," gated rewrites are written through a guard that
is grep-able and (in debug) records *which* assumption justified *which*
rewrite, for `--explain-opt` (ties to `03-diagnostics.md`):

```c
// Apply `rewrite` only if assumption `a` is active; otherwise fall through.
// In debug builds, logs (site, a, rewrite-name) into the opt-remarks stream.
#define CM_IF_ASSUME(ctx, a, remark) \
    if (cm_assume_active((ctx), (a)) && cm_opt_remark((ctx),(a),(remark)))
```

Code review / lint rule (enforced in `11-build-and-test.md` CI): **no transform
may special-case signed overflow, aliasing, FP reassociation, null-deref, or
loop termination without going through `CM_IF_ASSUME` / `cm_assume_active`.** A
static checker greps for the gated operation families and asserts a guarded
call dominates them. This is how "passes never assume UB freely" becomes a
checkable property rather than a hope.

### 5.4 Where assumptions come from, and the LTO problem

- At compile time, the driver computes the per-TU assumption set from
  `-O`-defaults (§9) plus explicit `-f…` overrides, and **stores it in the
  `cm_module`** (and serializes it into the CMIR-in-object container for LTO —
  `08-formats-binutils.md`).
- **Per-function refinement:** functions may carry attributes (e.g. from
  `#pragma`, `__attribute__((optimize(...)))`, or `[[…]]`) that narrow or widen
  the set for that function. The PM intersects/overrides module set with the
  function's set when entering a function pass; `cm_assume_active` reflects the
  *effective* set for the current unit.
- **LTO invariant (§10-I7):** when CMIR from multiple TUs is combined for LTO
  (§12), each function **retains the assumption set it was compiled under**. The
  optimizer must never apply TU-A's aggressive assumptions to TU-B's code. This
  means assumption sets are **per-function metadata that survives serialization**
  and inlining: when callee `g` (compiled `-O2`, strict-aliasing off) is inlined
  into caller `f` (compiled `-Ofast`), the inlined body keeps `g`'s assumption
  set on its instructions (see §6 inliner, §10-I7). The mechanism: assumption
  sets are attached at function granularity, and inlining tags the spliced
  region with the callee's set; `cm_assume_active` is therefore evaluated at
  **instruction/region granularity**, falling back to function then module.

> This per-region assumption tracking is the single most subtle part of the
> design. See §13 Open Q3 for the metadata-representation question deferred to
> `05-cmir.md`.

---

## 6. Initial pass set

Each pass below is **independently testable** via IR golden tests (§11): a
`.cmir` input, the pass name, and an expected `.cmir` output produced through
`cm_ir_print` (round-trippable per `05-cmir.md`). Names are stable keys.

### 6.1 `mem2reg` — SSA construction / promotion (FUNC)
- **Purpose:** promote `alloca`-backed scalar locals that are only accessed by
  direct load/store (no escaping address) into SSA values + φ-nodes.
- **Requires:** `CM_AN_DOMTREE`, `CM_AN_CFG`. **Preserves:** `CFG`, `DOMTREE`,
  `POSTDOM` (CFG shape unchanged). **Assumptions:** none (always sound).
- **Algorithm:** classic Cytron et al. dominance-frontier φ placement, with the
  pruned-SSA refinement (only insert φ where a use is live). Promotable =
  `alloca` whose every user is a `load`/`store` with the alloca as the pointer
  operand directly (no GEP-escape, no address taken). Determinism: iterate
  allocas in definition order; insert φ-nodes in block-RPO order; rename via a
  stack-based dominator-tree preorder walk.
- **Why first:** almost every later pass assumes SSA scalars rather than
  memory traffic. `-O0` runs a *minimal* mem2reg (trivially-promotable only) so
  debug info stays sane; higher levels run full promotion.

### 6.2 `constfold` + `constprop` — constant folding & propagation (FUNC)
- **Purpose:** fold instructions with constant operands; propagate constants to
  users. Folding is also a **utility library** (`cm_constfold_inst`) reused by
  every other pass, not only this standalone pass.
- **Requires:** none. **Preserves:** `CFG` if it doesn't fold a `condbr` to a
  `br`; otherwise invalidates CFG/DOM/LOOP. **Assumptions:** integer wrap folding
  for signed types is gated on `CM_UB_STRICT_OVERFLOW`; FP folding honors
  rounding/exceptions unless `CM_UB_NO_TRAPPING_MATH` /
  `CM_UB_FINITE_MATH`. **All non-trapping, well-defined folds are
  unconditional.**
- **Algorithm:** single forward pass over instructions in RPO; a small constant
  evaluator covering integer (`_BitInt`/`__int128` aware, see
  `04-frontend.md`/`05-cmir.md`), float (correctly-rounded per IEEE-754 with
  current `-frounding-math` setting), and pointer-offset constants.

### 6.3 `dce` — dead code elimination (FUNC)
- **Purpose:** remove instructions whose results are unused and that have no side
  effects; remove unreachable blocks (this overlaps `simplifycfg`, but `dce`
  itself only does trivial unreachable removal).
- **Requires:** none. **Preserves:** `DOMTREE`/`LOOPINFO` only if no block
  removed. **Assumptions:** `CM_UB_INFINITE_LOOPS_UB` is required to delete a
  *side-effect-free infinite loop*; without it such loops are kept (C++-style
  forward-progress is **not** assumed by default — C has weaker guarantees;
  see §13 Open Q4). Pure DCE of side-effect-free dead values is unconditional.
- **Algorithm:** mark-and-sweep. Seed live set with side-effecting/terminator
  instructions; propagate liveness backward over operands until fixpoint
  (deterministic worklist seeded in reverse-RPO). Aggressive DCE (`adce`,
  removes blocks made dead by control dependence) is a higher-`-O` variant that
  uses `CM_AN_POSTDOM`.

### 6.4 `cse` / `gvn` — common-subexpression elimination / global value numbering (FUNC)
- **Purpose:** eliminate redundant computations. `cse` is the cheap local/EBB
  form; `gvn` is the dominator-based global form with redundant-load elimination.
- **Requires:** `CM_AN_DOMTREE`; `gvn` additionally `CM_AN_ALIAS` for load
  elimination. **Preserves:** CFG/DOM (no block changes); invalidates `ALIAS`
  facts it consumed only if it removes memory ops (it reports this).
- **Assumptions:** redundant **load** elimination across potentially-aliasing
  stores is gated on `CM_UB_STRICT_ALIASING` for type-based disambiguation;
  purely identical SSA-value CSE is unconditional. Reassociating FP to expose
  CSEs is gated on `CM_UB_ASSOC_MATH`.
- **Algorithm:** value numbering via a deterministic hash-cons keyed by
  (opcode, canonicalized operand value-numbers, type) — *the hash is used for
  bucketing only; iteration/replacement order is by stable value id* to preserve
  determinism. Dominator-based availability: an expression is available at a use
  if its defining expression dominates the use.

### 6.5 `inline` — function inlining (MODULE)
- **Purpose:** replace call sites with callee bodies when profitable.
- **Requires:** `CM_AN_CALLGRAPH`. **Preserves:** nothing for modified callers
  (it rewrites CFG); reports the set of functions it modified for targeted
  invalidation. **Assumptions:** inlining itself is sound without any UB
  assumption; but it must **carry callee assumption metadata into the caller**
  (§5.4 / §10-I7) — the spliced body keeps the callee's `cm_ub_set`.
- **Cost model (deterministic, integer-only):** a size/benefit heuristic over
  callee instruction count, call-site argument constants (enables post-inline
  folding), single-call-site (always inline → callee may be deleted), and a
  per-`-O` threshold (§9). **No randomness, no profile data in v1** (PGO is a
  later milestone — §13). Bottom-up call-graph traversal in a deterministic
  order (SCC condensation; within an SCC, by stable function id) with a recursion
  bound. Recursive cycles get a fixed unroll-then-stop bound.
- **`-Oz`/`-Os`:** inline only when it does not increase code size
  (single-use, tiny, or constant-folding-dominant callees).

### 6.6 `sccp` — sparse conditional constant propagation (FUNC)
- **Purpose:** simultaneously propagate constants and prove branches
  unreachable, finding strictly more constants/dead-code than separate
  constprop + DCE.
- **Requires:** `CM_AN_CFG`. **Preserves:** nothing if it folds branches (it
  usually does). **Assumptions:** same integer/FP gating as `constfold` (§6.2);
  treating a self-referential φ on an UB path as `unreachable` may use
  `CM_UB_*` where the path is UB-only.
- **Algorithm:** Wegman–Zadeck SCCP lattice (`⊤`, constant, `⊥`) over a
  worklist of SSA edges + a worklist of CFG edges; blocks start unreachable and
  are marked executable as branch conditions resolve. φ-nodes meet only over
  executable predecessors. Deterministic: both worklists are FIFO seeded in RPO.
  After fixpoint: replace proven-constant values, rewrite resolved `condbr`/
  `switch`, delete unreachable blocks (then DCE cleans up).

### 6.7 `licm` — loop-invariant code motion (FUNC, loop-driven)
- **Purpose:** hoist loop-invariant computations into the preheader; sink
  invariant stores to the exit when safe.
- **Requires:** `CM_AN_LOOPINFO`, `CM_AN_DOMTREE`, `CM_AN_ALIAS`. **Preserves:**
  `LOOPINFO`/`DOMTREE` (it does not change loop structure; it requires/creates a
  preheader, which it reports). **Assumptions:** **hoisting a faulting op**
  (load/div) that the loop might not execute is gated on the relevant assumption
  — hoisting a load past the guard requires `CM_UB_DELETE_NULL_DEREF` +
  `CM_UB_DEFINED_OOB_NONE` (or proof of dereferenceability); hoisting a
  signed division requires `CM_UB_INT_DIV_NONNEG_OK` for the `INT_MIN/-1`
  case; hoisting FP reassociated invariants needs `CM_UB_ASSOC_MATH`. Pure
  side-effect-free, always-executed invariants hoist unconditionally.
- **Algorithm:** for each loop outer-to-inner, walk blocks in the loop; an
  instruction is invariant if all operands are defined outside the loop or are
  themselves invariant (fixpoint). Hoist to preheader if (a) it dominates all
  loop exits, **or** (b) it is speculatable (assumption-gated as above).

### 6.8 `unroll` — loop unrolling (FUNC, loop-driven)
- **Purpose:** reduce loop overhead and expose ILP/CSE by replicating bodies.
- **Requires:** `CM_AN_LOOPINFO`, `CM_AN_DOMTREE` (and `CM_AN_SCEV` once
  available for trip-count). **Preserves:** nothing (changes CFG + loop
  structure). **Assumptions:** none for *full* unrolling of a statically-known
  small trip count; *partial/runtime* unrolling that assumes the loop terminates
  may use `CM_UB_INFINITE_LOOPS_UB`.
- **Algorithm v1:** **full unroll** only, when trip count is a known small
  constant (`≤` per-`-O` threshold) and body size `×` count `≤` budget. Partial
  and runtime unrolling are deferred (§13). `-Os`/`-Oz` disable unrolling
  (except trip-count-1 "peeling" that strictly shrinks code).

### 6.9 `instcombine` / `peephole` — algebraic simplification (FUNC)
- **Purpose:** local, pattern-driven simplification (`x+0→x`, `x*2→x<<1`,
  `(x<<a)>>a` masks, redundant `zext/sext`, compare/select idioms, bit-twiddling
  canonicalization), and **canonicalization** that later passes rely on (e.g.
  put constants on the RHS, canonical compare predicates).
- **Requires:** none. **Preserves:** `CFG`/`DOMTREE` (does not alter CFG; a few
  patterns turn `condbr(const)` into `br` and then *don't* preserve CFG —
  reported at runtime). **Assumptions:** strength reductions exploiting signed
  no-overflow gated on `CM_UB_STRICT_OVERFLOW`; FP algebraic identities
  (`x+0.0→x`, `x*1.0→x`, `0.0*x→0.0`) gated on `CM_UB_FINITE_MATH` /
  `CM_UB_ASSOC_MATH` / `CM_UB_NO_SIGNALING_NAN` as appropriate (these are
  *not* sound for signed zero / NaN without the flag); null-check elimination
  gated on `CM_UB_DELETE_NULL_DEREF`.
- **Algorithm:** a worklist of instructions; each popped instruction is matched
  against an ordered, deterministic pattern table; on a hit, operands of changed
  instructions are re-queued. Pattern table is **data-driven and ordered** so
  the result is canonical and reproducible. Runs to internal fixpoint with a
  bounded iteration cap (then bails deterministically).

### 6.10 Supporting transforms (scheduled but thin in v1)
- `simplifycfg` (FUNC): merge blocks, remove empty blocks, fold trivial
  branches, straighten control flow. No UB assumptions. Invalidates CFG/DOM/LOOP.
- `globaldce` / `internalize` (MODULE): remove unreferenced internal functions
  and globals (post-inline cleanup; LTO-critical, §12). `internalize` marks
  symbols `local` when LTO proves they are not externally referenced (driven by
  the linker's symbol resolution, `09-as-ld-loader.md`).
- `mergereturn`, `lowerswitch` (utility, used by backend prep — owned jointly
  with `07-backend.md`).

---

## 7. Pass interaction summary (analysis/preserve matrix)

```
 pass         requires(an)              preserves(an)         assumption-gated?
 ───────────  ────────────────────────  ────────────────────  ─────────────────
 mem2reg      CFG,DOMTREE               CFG,DOMTREE,POSTDOM    no
 constfold    —                         CFG*                   int-wrap, fp
 sccp         CFG                       — (folds branches)     int-wrap, fp
 instcombine  —                         CFG,DOMTREE*           signed, fp, nullchk
 dce          —                         DOM/LOOP if no block   inf-loops
 cse          DOMTREE                   CFG,DOMTREE            fp-reassoc
 gvn          DOMTREE,ALIAS             CFG,DOMTREE            strict-aliasing, fp
 inline       CALLGRAPH                 — (rewrites callers)   carries callee set
 licm         LOOPINFO,DOMTREE,ALIAS    LOOPINFO,DOMTREE       null,oob,div,fp
 unroll       LOOPINFO,DOMTREE,SCEV     —                      inf-loops (partial)
 simplifycfg  CFG                       —                      no
 globaldce    CALLGRAPH                 — (module)             no
   (* = "preserves unless it folds a branch this run"; reported at runtime)
```

---

## 8. Verification after every pass (ties to 05 / 03)

This is non-negotiable (`DECISIONS.md` §Lead axis: "a verifier at every stage
boundary … malformed IR … is a hard error").

- **Always:** the CMIR verifier (`cm_ir_verify`, `05-cmir.md`) runs at the
  start of the pipeline and at the end of the pipeline.
- **Debug builds / `--verify-each`:** the verifier runs **after every transform
  pass** that returns `changed == true`. A verification failure aborts
  compilation with an internal-compiler-error diagnostic that names the offending
  pass and dumps the pre- and post-pass CMIR (rendered via `03-diagnostics.md`).
- **`--paranoid-passes`:** additionally, for passes that declare `changed ==
  false`, recompute the textual-CMIR hash before/after and assert equality
  (catches passes that lie about not changing anything).
- **Preservation cross-check (`--verify-analyses`):** for passes that claim to
  preserve an analysis, recompute that analysis from scratch and compare against
  the cached version; mismatch is an ICE. Expensive; off by default, on in CI.

The verifier output, the pass that ran, and the diff are all routed through the
diagnostics/self-debug spine (`03-diagnostics.md`), including
`--dump-ir-before/after=PASS`, `--time-passes`, and the `--explain-opt`
opt-remarks stream (which records assumption-gated rewrites from §5.3).

---

## 9. `-O` level → pipeline + default-assumption mapping

This section (specifically the §9.1 table) is the **single, authoritative source
of truth** for what runs at each level and which assumptions default ON — i.e.
`cmcc`-the-driver's `-O`→assumption-default resolution is specified *here*, not
in any separate driver doc (no such doc exists; see `01-architecture.md` §7).
`05-cmir.md` and `01-architecture.md` reference this table rather than restating
it. It implements `DECISIONS.md` §"UB / optimization policy" precisely.

### 9.1 Default assumption sets per level

Rows are named by the canonical `CM_UB_*` members of `cm_ub_assumption`
(owned/stable-numbered in `05-cmir.md` §12.1); there is no separate display
spelling.

| assumption flag (`cm_ub_assumption`) | O0 | O1 | O2 | O3 | Os | Oz | Ofast |
|--------------------------------------|----|----|----|----|----|----|-------|
| `CM_UB_STRICT_OVERFLOW`              | ·  | ·  | ✓  | ✓  | ✓  | ✓  | ✓     |
| `CM_UB_STRICT_ALIASING`              | ·  | ·  | ✓  | ✓  | ✓  | ✓  | ✓     |
| `CM_UB_DELETE_NULL_DEREF`            | ·  | ·  | ✓  | ✓  | ✓  | ✓  | ✓     |
| `CM_UB_DEFINED_OOB_NONE`             | ·  | ·  | ·  | ✓  | ·  | ·  | ✓     |
| `CM_UB_INFINITE_LOOPS_UB`            | ·  | ·  | ·  | ·  | ·  | ·  | ✓     |
| `CM_UB_FINITE_MATH`                  | ·  | ·  | ·  | ·  | ·  | ·  | ✓     |
| `CM_UB_ASSOC_MATH`                   | ·  | ·  | ·  | ·  | ·  | ·  | ✓     |
| `CM_UB_NO_TRAPPING_MATH`             | ·  | ·  | ·  | ·  | ·  | ·  | ✓     |
| `CM_UB_NO_SIGNALING_NAN`             | ·  | ·  | ·  | ·  | ·  | ·  | ✓     |
| `CM_UB_INT_DIV_NONNEG_OK`            | ·  | ·  | ✓  | ✓  | ✓  | ✓  | ✓     |
| `CM_UB_NO_OBJECT_LIFETIME_UB`        | ·  | ·  | ·  | ✓  | ·  | ·  | ✓     |

Key: `✓` default ON, `·` default OFF. Any cell is overridable by an explicit
`-f…/-fno-…` on the command line (per-TU; baked into the module, §5.4). This
matches `DECISIONS.md`: `-O0` "strict-aliasing/overflow assumptions OFF";
`-O1/-O2` "moderate (gcc-ish); `-fstrict-*` mostly opt-in" (note O1 keeps them
OFF, O2 turns the cheap/safe ones ON — gcc-ish); `-O3` aggressive;
`-Ofast` "exploit UB to the hilt." `-Os/-Oz` mirror `-O2`'s correctness
assumptions but with a size-first pipeline.

> Note on O1 vs O2: `DECISIONS.md` groups O1/O2 as "moderate … `-fstrict-*`
> mostly opt-in." We interpret "mostly opt-in" as: **O1 leaves strict-* OFF**
> (maximally debuggable moderate), **O2 turns on the cheap, low-surprise ones**
> (signed-overflow, strict-aliasing, null, div). If the owner intends O1==O2 on
> assumptions, only the table changes; the mechanism is identical. Flagged in
> §13 Open Q1.

### 9.2 Pipelines per level

```
 -O0 : [minimal-mem2reg(debug-friendly)] only.   (no UB weaponization)
       Goal: predictable, debuggable; near-1:1 IR→codegen.

 -O1 : mem2reg → sccp → instcombine → simplifycfg → dce → cse
       (single linear pass; no inlining of nontrivial fns, no unroll)

 -O2 : mem2reg
       → sccp → instcombine → simplifycfg
       → inline(threshold=O2)
       → repeat(2){ sccp → instcombine → gvn → licm → dce → simplifycfg }
       → globaldce
       (gcc-ish moderate)

 -O3 : O2 pipeline with: inline(threshold=O3, higher),
       + unroll (full, small constant counts),
       + extra repeat round, + adce (aggressive DCE).

 -Os : O2 pipeline, but cost models are SIZE-first:
       inline only if non-growth; no unroll; instcombine prefers
       smaller encodings; globaldce + internalize emphasized.

 -Oz : Os, even more aggressive size: no inlining except trivial,
       merge identical functions (later), prefer libcalls over inlined
       expansions, no peeling.

 -Ofast : O3 pipeline, ALL assumption flags ON (table §9.1),
          enabling FP reassociation, finite-math folds, infinite-loop
          DCE, OOB/null exploitation. ("UB to the hilt.")
```

`-Ofast` differs from `-O3` **only** in the active assumption set (§9.1), not in
the pass list — a clean demonstration that the assumption-flag predicate (§5)
fully decouples "which transforms run" from "how aggressively they exploit UB."

### 9.3 Pipeline description format

Pipelines are specified by a tiny internal DSL string (also usable via
`-fpass-pipeline="…"` for testing/override), parsed into the flat pass list:

```
pipeline := pass ( '→'|',' pass )*
pass     := NAME | 'repeat' '(' N ')' '{' pipeline '}'
```

`repeat(N){…}` expands to N literal copies at build time (§4.7). `--list-passes`
and `--print-pipeline` dump the fully-expanded flat list (sorted/identical across
runs) for reproducibility audits.

---

## 10. Invariants

- **I1 (assumption gate).** No transform applies an assumption-`a`-dependent
  rewrite unless `cm_assume_active(ctx, a)`. Enforced per-site (§5.2) and
  lint-checked (§5.3).
- **I2 (verifier sound).** After every transform with `changed == true`, the
  CMIR verifier passes (debug/`--verify-each`); the final IR always verifies.
- **I3 (semantic preservation).** Every transform preserves observable program
  behavior for all executions that are **defined** under the *active* assumption
  set. (Under the active set, UB executions need not be preserved — that is the
  point of the flags.)
- **I4 (determinism).** Same input module + same flags ⇒ byte-identical output
  module (textual-CMIR hash equality), independent of host, allocator addresses,
  or run. No hash-ordered iteration anywhere (§4.8).
- **I5 (analysis honesty).** A cached analysis is valid iff every transform since
  its computation declared it preserved (runtime-effective set). Cross-checkable
  via `--verify-analyses` (§8).
- **I6 (no-op no-invalidate).** `changed == false` ⇒ IR byte-identical ⇒ no
  analysis invalidation. Paranoid-checkable (§8).
- **I7 (assumption locality under inlining/LTO).** Inlined/LTO-merged code
  retains the assumption set it was compiled under, at region granularity;
  TU-A's assumptions never silently apply to TU-B's code (§5.4).
- **I8 (SSA validity).** Passes maintain SSA dominance (every use dominated by
  its def; φ operands dominated along incoming edges) — checked by the verifier.
- **I9 (no implicit reordering).** The pass schedule is the explicit pipeline;
  the PM never reorders passes for "profitability."

---

## 11. Testing approach (for this component)

Testing leans entirely on the **IR golden-test** machinery from `05-cmir.md`
(textual CMIR round-trip) and the determinism harness from
`11-build-and-test.md`.

### 11.1 Per-pass golden tests
Each pass owns a directory of cases:
```
tests/opt/<pass>/<case>.cmir       # input
tests/opt/<pass>/<case>.flags      # e.g. "-fstrict-aliasing"
tests/opt/<pass>/<case>.expected   # cm_ir_print output after running ONLY <pass>
```
The harness runs `cmcc --run-pass=<pass> <case>.cmir` (driving the PM with a
single-pass pipeline), prints the result, and diffs against `.expected`. Because
passes are independently schedulable (§4), each is tested in isolation — this is
the explicit testability requirement.

### 11.2 Assumption-flag matrix tests
For every assumption-gated pass, the *same* input is run with the flag ON and
OFF; the two `.expected` outputs differ exactly at the gated rewrite and are
both checked. This proves I1 (the gate actually gates) and prevents "assumes UB
freely" regressions. A meta-test asserts that running any pass at the
`CM_UB_NONE` set never performs an assumption-gated rewrite (by checking the
`--explain-opt` remark stream is empty of gated entries).

### 11.3 Pipeline / `-O` tests
End-to-end: a C source → `cmcc -O2 -emit-cmir` → golden CMIR. Plus
`--print-pipeline` snapshots per level (catches accidental pipeline drift).

### 11.4 Verifier & invalidation tests
- Mutation-test: deliberately inject an SSA-dominance violation in a test pass
  and assert `--verify-each` catches it (I2/I8).
- Invalidation test: a pass that lies about preserving `DOMTREE` is caught by
  `--verify-analyses` (I5).
- No-op test: a pass that returns `changed=false` but mutates is caught by
  `--paranoid-passes` (I6).

### 11.5 Determinism tests
Run each pipeline twice (and under a shuffled-allocator debug mode) and assert
byte-identical textual CMIR (I4). This feeds the toolchain-wide bit-identical
requirement and the stage2≡stage3 bootstrap gate (`DECISIONS.md` §Determinism,
`11-build-and-test.md`).

### 11.6 Fuzzing
Random valid-CMIR generator (from `05-cmir.md`'s grammar) → run full pipeline →
assert the verifier never fails and the result re-verifies (finds soundness
bugs). Differential: optionally compare against the LLVM emitter path
(`CM_WITH_LLVM`, `DECISIONS.md` §Architecture posture) on semantically equivalent
inputs as a sanity oracle — never required for the native path.

---

## 12. LTO plumbing

LTO is **whole-program (or partial) optimization across translation units at
link time**, using serialized CMIR. It is co-owned with `08-formats-binutils.md`
(serialization format) and `09-as-ld-loader.md` (linker orchestration); this doc
owns the *optimization* half.

### 12.1 What gets emitted at compile time
When `-flto` is set, `cmcc` does **not** run the full backend per-TU. Instead it:
1. Runs a *prelink* pipeline (typically through the per-TU `-O` level, but the
   loop/inlining-heavy and codegen-prep passes may be deferred to link time).
2. Serializes the resulting `cm_module` — including **per-function assumption
   sets** (§5.4 / I7), symbol linkage, and a **module summary** (call graph
   slice, defined/referenced symbols, inline-cost hints) — into the
   **CMIR-in-object container (CMO/`.cmir` section)** via `libcm_object`
   (`08-formats-binutils.md`). The object is otherwise a normal ELF/CMO object
   so it lives in archives (`cmar`) and links normally.

```
 cmcc -flto a.c → a.o  [ELF/CMO]  ┌──────────────┐
                                  │ .text (stub) │
                                  │ .cmir  (CMIR + summary + assume-sets) │
                                  │ symtab       │
                                  └──────────────┘
```

### 12.2 What happens at link time
`cmld -flto` (`09-as-ld-loader.md`) drives the cross-TU optimization. The flow:

```
   a.o ─┐
   b.o ─┼─► cmld: gather .cmir sections ──► combined cm_module(s)
   c.a ─┘        + symbol resolution                │
   sys.a ───────────────────────────────────────────┤ (native objs pass through)
                                                    ▼
                        cm_opt LTO pipeline (THIS doc)
                         - build whole-program call graph
                         - internalize (symbols cmld proved local)  ← §6.10
                         - cross-TU inlining  (§6.5, assumption-aware §I7)
                         - global DCE / dead-symbol removal
                         - per-function O-level pipelines on the merged IR
                                                    │
                                                    ▼
                        backend codegen per function (07-backend.md)
                                                    │
                                                    ▼
                        cmld final link → exe/.so
```

The optimizer-owned LTO entry point is
`cm_status cm_lto_run(const cm_lto_plan *plan, cm_objbuf ***out_objs, size_t *out_n, cm_diag_sink *diags);`
— it returns the canonical `cm_status` (`02` §5.1), not a bare `int`. `09` §6.5
shows the call site; this doc owns the signature.

Key responsibilities of the optimizer at LTO time:
- **Cross-module symbol semantics come from `cmld`.** The linker resolves which
  definition wins, which symbols are externally visible vs. internalizable, and
  passes that resolution in. The optimizer never guesses linkage.
- **Assumption-set fidelity (I7):** the merged module is heterogeneous — each
  function keeps its own `cm_ub_set`. Cross-TU inlining tags spliced regions
  with the callee's set. `cm_assume_active` resolves at region→function→module
  granularity. **This is the central LTO soundness property** and is tested by a
  matrix where TUs are compiled at different `-O`/`-f…` and the merged result is
  checked not to over-exploit (§11.2 extended cross-TU).
- **Determinism (I4) across LTO:** combined-module construction orders functions
  by a stable key (origin object index, then symbol name sorted, then in-module
  order). No dependence on link command-line *order* beyond what symbol
  resolution semantically requires; the merged IR and final bytes are
  reproducible (`DECISIONS.md` §Determinism). Honor `SOURCE_DATE_EPOCH`.
- **Thin vs. full LTO:** v1 ships **full LTO** (all CMIR merged into one or a few
  modules). A "thin"/parallel summary-based LTO (per-function import on demand,
  using the module summary) is a later milestone (§13). The serialized **module
  summary** is emitted now so thin-LTO can be added without a format change.

### 12.3 Mixed native/CMIR links
Objects without a `.cmir` section (system `.a`/`.so`, gcc/clang objects —
`DECISIONS.md` §Dual-format posture) are treated as **opaque**: their symbols
participate in resolution, but their bodies are not visible to the optimizer
(conservative — calls into them block cross-TU assumptions). This is what lets
`cmld` consume system libraries while still LTO-optimizing our CMIR objects.

---

## 13. Open questions

> **RESOLVED.** Every item below is adjudicated with a binding ruling in [`13-resolutions.md`](13-resolutions.md). The text is retained for rationale/traceability; where an item says "needs a decision / confirm / needs owner," read it as **decided in `13`** — consult that doc for the ruling.

These are genuine tensions or under-specified couplings to resolve with sibling
docs/owner — surfaced rather than silently decided (per the brief's instruction).

- **Q1 — O1 vs O2 assumption defaults.** `DECISIONS.md` groups O1/O2 as
  "moderate … `-fstrict-*` mostly opt-in." §9.1 interprets this as O1=all-off,
  O2=cheap-safe-on. If the owner intends O1 and O2 to share the *same* default
  assumption set (differing only in pipeline length), only the §9.1 table
  changes. **Needs owner confirmation.**

- **Q2 — Forward-progress / infinite-loop semantics.** C (unlike C++17) does not
  guarantee forward progress for all loops, but C11+ §6.8.5p6 lets
  implementations assume *controlling-expression-free* loops terminate. We model
  the *aggressive* form behind `CM_UB_INFINITE_LOOPS_UB` (default only `-Ofast`).
  Whether O2/O3 should adopt the narrower standard-sanctioned assumption by
  default (a separate, always-on-at-O2 flag) is a **conformance call to settle
  with `04-frontend.md`** (which owns the C-standard semantics).

- **Q3 — Per-region assumption metadata representation in CMIR.** §5.4/I7 require
  attaching a `cm_ub_set` at function *and* sub-function (inlined-region)
  granularity that survives serialization. `05-cmir.md` must provide either
  (a) per-instruction metadata slots, or (b) an explicit "assumption-region"
  marker/scope construct. **This is a dependency on `05-cmir.md`** and must be
  reconciled there; if CMIR cannot carry region-level metadata, the fallback is
  conservative: inlining across differing assumption sets *downgrades* the
  spliced region to the *intersection* of caller+callee sets (sound but
  pessimistic). Recommend (a) or (b); fallback documented.

- **Q4 — Alias analysis depth in v1.** GVN load elimination and LICM rely on
  `CM_AN_ALIAS`. v1 likely ships only a coarse alias oracle (type-based +
  distinct-alloca + no-capture). The precision ceiling caps GVN/LICM benefit.
  Scope of the v1 alias analysis should be agreed with `05-cmir.md`/`07-backend.md`
  (it also informs scheduling). Not a contradiction — a sequencing note.

- **Q5 — PGO / profile-guided inlining + unrolling.** `DECISIONS.md` does not
  mention profiles; v1 cost models are static and deterministic (§6.5/§6.8). PGO
  would introduce a profile-data input that must itself be made reproducible.
  Deferred; flagged so the inliner/unroll interfaces leave room.

- **Q6 — Deferred vs. prelink split for LTO.** Exactly which passes run at
  compile time vs. link time under `-flto` (§12.1 step 1) trades compile
  parallelism against optimization quality. Coordinate the precise split with
  `09-as-ld-loader.md` once link-time scheduling is specified. Not blocking.
