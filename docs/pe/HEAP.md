# The heap / recursive-data rung — design note (THE WALL)

Status: DESIGN (the crux). This is the rung that defeated C-Mix and Tempo and pushed
them to abandon literal self-application. docs/pe/POINTERS.md's honest verdict: NO
published work self-applies (`mix(mix,mix)`) across a malloc'd recursive heap. We have a
representation hypothesis battle-tested across arrays + 3 pointer rungs + structs; the
NEW hazard here is **unbounded recursive shape**. This rung may LAND, may need a genuinely
new idea, or may be where the climb stops — all three are acceptable honest outcomes.

## Why the heap is qualitatively harder than everything so far

Every cell so far (array elements, struct fields, &locals, multi-target sets) lived in a
STATICALLY-BOUNDED, NAMED set: NIDS-indexed lanes (ais/acont/eptr/…), a finite compile-
time name per cell. The static shape was a finite name-set.

A malloc'd linked list / tree has an **UNBOUNDED, runtime-determined number of cells**.
`(while ... (set p (cons v p)) ...)` allocates an a-priori-unknown number of nodes. There
is no finite static name-set. So the "static loc-id per cell" model — which carried every
prior rung — does NOT directly apply. This is the precise wall.

## The literature's answer: allocation-site SUMMARY NODES (k-limiting)

C-Mix / shape analysis / Andersen's points-to all converge on the same device:
- **Every cell malloc'd at the same allocation SITE shares ONE abstract location** — a
  static name = the allocation-site id. So `cons` at program point 7 → abstract cell
  `heap@7`, no matter how many concrete nodes it makes at runtime. The set of abstract
  locations is FINITE (one per allocation site) → static shape recovered.
- An abstract location that represents ≥1 concrete cells is a **SUMMARY node**. The
  crucial consequence: **all updates to a summary node are WEAK** (you never know which
  concrete cell you hold), and reads through it RESIDUALIZE (you don't know the value).
  This is exactly rung-3's multi-target weak update, generalized — a summary node IS a
  may-point-to-everything-at-this-site set.
- **k-limiting**: to keep recursive shape finite, distinguish the first k nodes of a
  structure precisely (e.g. `heap@7.0`, `heap@7.1`) and SUMMARIZE the tail into one node
  (`heap@7.tail`). k=0 = pure summary (every node at a site is one abstract cell); k=1
  distinguishes the head. Start with **k=0** (the simplest sound model).

## The hypothesis for self-application (does cnode stay static?)

The bet, by analogy to rung 3 (which HELD): the SHAPE — the allocation-site graph (which
sites point to which sites) — is a STATIC compile-time property (derivable from program
structure, exactly what cm's O1 points-to computes). The CONTENTS of summary cells are
DYNAMIC. So:
- `(cons v p)` / `(malloc@site)` → a pointer whose loc-id is the static allocation-site id
  (`heap@site`) — STATIC, like an array handle. Lives in the existing pointer loc-id lane.
- `(car p)` / `*p.field` where p is a summary node → RESIDUALIZE (summary = don't know the
  value), like rung-3 multi-target deref. The site-id stays static.
- `(set-car! p v)` / `*p.f = v` → WEAK update the summary cell (its contents go dynamic),
  like rung-3 weak update.
- Following a pointer (`p->next`) where next points to the same site (recursive!) → stays
  at the same static abstract location `heap@site` (the recursion collapses to a self-loop
  in the static shape graph — THIS is what keeps it finite and the dispatch static).

IF the allocation-site shape graph stays static (finite, compile-time) and every
summary-cell access residualizes, then cnode never sees a heap VALUE → the dispatch stays
static → `mix(mix,mix)` lands. The recursion in the DATA becomes a self-loop in the
static SHAPE — bounded — so it does not blow up the specializer's control. That is the
whole bet.

## Where it might break (the honest risks)

1. **The static shape graph might not stay static under self-application.** If deciding
   "which allocation site does this pointer point to" requires a runtime value (not just
   program structure), the site-id goes dynamic → poisons cnode. Rung 3 avoided this
   because the target set came from the static `(if c &x &y)` structure; a heap pointer's
   target site must likewise be structurally determinable. If a program computes which
   structure to traverse from dynamic data, this may fail.
2. **Everything residualizes → no specialization (the trivial-but-useless mix).** If every
   heap access is a summary → dynamic, the residual just reproduces the heap code with no
   benefit. That is SOUND but defeats the point. The interesting case is a PARTIALLY-STATIC
   heap (a static-shape list with dynamic contents, traversed a statically-known number of
   times) where the traversal unrolls but the values residualize. Test whether that lands.
3. **k-limiting interacts with the memo/termination machinery.** A statically-unbounded
   traversal must residualize (not unroll) or the specializer diverges — the same
   "unrolling incompatible with self-application" lesson from mix_w, now for heap walks.

## Scope for the FIRST heap rung (tightly bounded)

Do NOT attempt full malloc + arbitrary linked structures at once. First rung:
- A single CONS cell type: `(cons a b)` allocates a 2-field heap node at a static site;
  `(car p)`/`(cdr p)` read; `(setcar p v)`/`(setcdr p v)` write. One allocation site to
  start (one `cons` in the subject), so one summary node.
- k=0 summary: all cells from the site = one abstract cell, weak updates, reads
  residualize. The HEADLINE test: a subject that builds a small static-shape list with
  DYNAMIC contents and sums it — does the sum residualize correctly (== [[S]]) while the
  shape/traversal stays static? And does cnode stay static (M-3 lands)?
- DEFER: multiple allocation sites, k≥1 precision, trees/general graphs, free(), cyclic
  structures, a fully-static list that should unroll.

Build on the latest mix (mix_mt.cm). Copy → mix_hp.cm; gate cmpe_cogen_hp.c mirroring
cmpe_cogen_mt.c (M-A grid + M-3 mirage; the `can` gate asserts the allocation-site shape
lane STATIC + cnode static). Oracle cmpe_hp_oracle.c: concrete cons/car/cdr/setcar with a
real heap (the interp is concrete — cons makes a real cell; summary-ness is a spec-time
property, exactly as multi-target-ness was in rung 3).

## The honest framing

This is the genuine research frontier. A clean "first heap rung lands (static-shape list,
dynamic contents, summary node, cnode static, mirage-verified)" would be a real result
beyond the published state of the art. A precisely-measured "hits the wall at X: the
site-id goes dynamic because Y" is equally valuable — it would be the concrete obstruction
the literature only describes abstractly. Either is a win; a false green is the only
failure.
