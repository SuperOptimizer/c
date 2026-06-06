# Pointers in the self-applicable PE — the concrete plan (the wall)

Status: CLIMBING. The pointer rung of the CMsub→C staircase. Grounded by deep-research
pass wqaiwz642 (Andersen/C-Mix JGS Ch.11, Tempo/Hornof-Consel-Noyé, Glück-Jørgensen
multi-cogen, logen). See the honest verdict below — this was the UNCLIMBED rung; rungs
1–2 are now landed (genuinely-unpublished result), the harder rungs remain.

## PROGRESS (what has actually landed)

- ✅ **Rung 1 (ee917ee): `&local` + single-level `*p` read.** Literal `mix(mix,mix)`
  WITH pointers. Pointer value = static loc-id (pointee name-id) in its own STATIC lane
  (vptr/vlid value-stack, eptr/elid env); pointee contents flow dynamic. `(addr x)`
  static; `(deref p)` static-p folds (pointee static) or residualizes (pointee dynamic).
  M-A 11/11, M-3 11/11 mirage-verified, all pointer lanes STATIC, cnode not poisoned.
- ✅ **Rung 2 (c56539c): `*p = e` store** (strong update, singleton points-to). The
  write path. `(setp p e)`: static value strong-updates spec-time contents (fold);
  dynamic value residualizes `(set <pointee> v)` + marks the cell dynamic. ALIASING TO
  THE VARIABLE is automatic+sound (loc-id == the variable's own env cell, so a dynamic
  store thru `&x` propagates dynamic to `x`). M-A 20/20, M-3 20/20 mirage-verified.
  Bug found+fixed en route: saving vlid into shared vval-scratch poisoned cnode → use a
  dedicated STATIC save lane (spvp/spvl). HONEST: dynamic store to a let-LOCAL was out
  of subset (the mix didn't residualize a dynamic `(let)` decl) — being closed now by
  the let-local-dynamic generalization (mix_ll).
- ⏳ **Next rungs (in difficulty order):** multi-target pointer / weak update (first real
  aliasing ambiguity — O1-driven per-cell BTA) → structs / `p->f` (named-offset arrays)
  → malloc/heap/recursive data (THE C-Mix wall: unbounded static shape, summary nodes) →
  `**p` / function pointers → pointer arithmetic / casts / unions / `void*`.

## The honest verdict (primary-source-backed)

**No published work demonstrates literal `mix(mix,mix)` for a language with real
pointers / a mutable heap.** Verified:
- Glück & Jørgensen's multi-level cogen — the cleanest self-application success — was
  implemented only for a **higher-order subset of Scheme**: pointer-free, heap-free.
- C-Mix (Andersen 1994 DIKU) and Tempo (Consel/IRISA) DO handle full-C pointers, but
  both reached their generating extensions via **hand-written cogen**, NOT literal
  self-application. They retreated from self-application precisely because of the
  partially-static heap + the double-encoding/universal-encoding blowup (JGS §11.7).

So a literal self-applicable PE WITH pointers is an unpublished result. cm's bet is
that the SAME discipline that beat the blowup for arrays — *residualize the decision a
dynamic value would force + arity-raise binding-time-heterogeneous data into a static
shape + a dynamic contents store* — extends to pointers, because a pointer is just a
generalized array index. Arrays were the rehearsal; this is the wall.

## The mechanism (what C-Mix/Tempo actually do — and cm already has)

Binding times are computed **per abstract memory cell, not per syntactic variable**,
driven by a **separate constraint-based points-to analysis** (Andersen's analysis).
cm's **O1 inter-procedural points-to / alias oracle is exactly this substrate** — cm
starts where C-Mix started, not behind it. The rules:
- A **pointer's** binding time is a function of (the pointer variable's own S/D status,
  AND the binding times of every cell it may point to).
- `*p = e` through a possibly-static pointer must **side-effect the binding times of
  ALL possibly-pointed-to cells** (the monotone constraint; a weak update unless the
  points-to set is a singleton — strong update only then).
- A **dynamic pointer forces its whole points-to set dynamic** — this is the failure
  mode that collapses specialization. Tempo's *use-sensitive* BTA (flow + context +
  return sensitive, forward-then-backward two-phase) exists precisely to keep per-cell
  binding times from over-propagating dynamic-ness, because **BTA accuracy directly
  bounds achievable specialization** (Hornof & Noyé, PEPM'97, verbatim).

## The representation (generalize the array ais/acont split)

The working array model: per array-id a STATIC structure (`ais`/`astc`/`alen`/`acb`)
+ a flat DYNAMIC contents store (`acont`). Generalize:

  HEAP = a STATIC points-to shape (abstract-location graph)  +  a DYNAMIC cell-contents store

- A **static pointer** = a **static abstract-location-id** indexing the dynamic
  contents store (exactly like a static array-handle indexes `acont`).
- `&x`  → the static loc-id of x's cell (static — it's a compile-time name).
- `*p`  (p static) → read contents[locid(p)]: locid static, contents value dynamic →
  folds like `aref` on a literal index. (p dynamic) → RESIDUALIZE the deref.
- `*p = e` (p static, singleton points-to) → strong update of contents[locid]. (p
  static, multi points-to OR p dynamic) → residualize + weak-update ALL possibly-
  pointed-to cells' binding times to dynamic.
- `p = q` → copy the static loc-id (or the residual ref).
- `p->f` → loc-id + static field offset (static) into contents (dynamic) — a struct is
  the array case with named offsets.

Same invariant as arrays: the **loc-id / shape stays static (never reaches cnode); only
cell CONTENTS flow dynamically**. A dynamic pointer is the analogue of a dynamic array
index: it RESIDUALIZES rather than folding. The cnode-stays-static discipline holds iff
the points-to SHAPE is a static (compile-time) property — which is what the O1 analysis
delivers and what the encoding must preserve.

## Order of operations (which features first)

ADD FIRST (each re-passing self-application, gate = `[[mix(p,s)]](d)==[[p]](s,d)` + the
mirage check that runs cogen + its output vs the oracle):
1. `&local` to a SCALAR + single-level `*p` read (p static) — the minimal pointer; the
   "static loc-id into dynamic contents" rep with a singleton points-to set. Strong
   updates only. This is the array-of-one case; should fall out of the array machinery.
2. `*p = e` store (p static, singleton) — strong update.
3. Multi-target static pointer (points-to set > 1) — weak update; the first place
   precision matters; residualize on any dynamic-pointer deref.
4. `p->f` structs (named-offset arrays).

DEFER (each is a known blowup/precision cliff):
- multi-level pointers (`**p`) — the points-to lattice deepens;
- function pointers — dynamic dispatch target = the control-decision trap (residualize);
- pointer arithmetic with a DYNAMIC offset — the analogue of a dynamic array index that
  also moves the loc-id → forces dynamic, residualize;
- escaping pointers / recursive heap data structures (lists, trees) — unbounded static
  shape; needs summary nodes / k-limiting, the hardest precision question.

## Why self-application survives (the principle, applied to pointers)

PROVEN across scalars/IF/WHILE/CALL/recursion/arrays: **self-application forbids
static-VALUE-based CONTROL decisions; the cure is (1) make the decision an OUTPUT
decision (residualize), (2) arity-raise binding-time-heterogeneous data (static shape /
dynamic contents).** A pointer is binding-time-heterogeneous data par excellence (static
address structure + dynamic pointee value). So:
- keep the points-to SHAPE static (loc-ids, offsets, field names) — never branch mix's
  control on a pointee VALUE;
- residualize every deref/store whose pointer is dynamic or whose points-to set is not a
  static singleton, instead of folding;
- a `*p=e` that would force a cell dynamic emits a residual store + marks the cell
  dynamic — an OUTPUT decision, decoupled from the AST-walk (exactly the memo-miss and
  array-lift fixes from mix_m2/mix_a).

If the shape stays static, `cnode` stays static, `mix(mix,mix)` lands. That is the
unpublished result cm is going for — and the only reason it's plausibly reachable is the
O1 analysis (the per-cell precision C-Mix had but never paired with literal self-app)
+ the X2/X3 residual minimizers (Jones-optimality lever C-Mix lacked).

## Open questions to resolve before building (from the research)

- Can O1's may-alias result seed the per-cell binding-time lattice DIRECTLY, or does
  offline BTA need a distinct flow/use-sensitive re-analysis (O1 precision ≠ per-program-
  point binding-time separation)? — likely a thin adapter over O1, verify on case 1.
- Exact `*p=e` rule for non-singleton points-to: weak-update-all vs strong-update-if-
  singleton (Andersen thesis §; needs the primary text). Default sound = weak-update-all.
- The precise double-encoding blowup (JGS §11.7) for a partially-static heap, and the
  cnode-stays-static bound — the thing literally never published. This is the research
  contribution if it lands.
