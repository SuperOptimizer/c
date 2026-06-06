# Structs in the self-applicable PE — design note (the next rung after let-locals)

Status: DESIGN (queued). The struct rung of the CMsub→C staircase. Structs are the
PARTIALLY-STATIC-DATA testbed at its purest — the projection-theoretic core that C-Mix
built its whole "partially static structures" machinery around (JGS §10.6, §15.4-15.5).

## Why structs are TRACTABLE (easier than general arrays)

A struct field access is an array access where the **index is ALWAYS a static literal**
(the field offset, known at compile time — it's a name, never a computed/dynamic value).
So structs are the array model with the *dynamic-index case removed*:
- `(snew s T)`  — allocate a struct of static type T (a fixed set of named fields).
- `(sget s f)`  — read field f: the offset is STATIC (field name → offset), so the
  ADDRESS always folds; only the field VALUE flows dynamic. Always folds the access,
  like `aref` on a literal index — never the dynamic-index residualization.
- `(sset s f e)` — write field f: static offset, strong update (singleton, like rung-2
  pointer store but the "pointer" is (struct, static-field)).

Because the index is always static, the cnode-poisoning hazard that arrays had (a
dynamic index forcing a lift) does NOT arise for plain field access. Structs should land
more easily than arrays did.

## The REAL value: PARTIALLY-STATIC structs

The point isn't homogeneous structs — it's a struct where SOME fields are static and
others dynamic (C-Mix's "partially static structure"). The array contents-store model
already gives PER-CELL binding times, so PER-FIELD binding times fall out directly:
- field f1 static (folds into the residual as a constant), field f2 dynamic
  (residualizes) — within the SAME struct value.
- This is arity-raising at the field granularity: the struct's STATIC shape (which
  fields exist, their offsets, which are currently static) is a compile-time property
  (STATIC lane, never cnode); the DYNAMIC field contents flow through the contents store.
- A struct passed where some fields are static "splits" — the static parts specialize
  away, the dynamic parts become residual fields/params. This is THE mechanism that made
  C-Mix valuable, and the projection-based BTA formalizes it.

## Representation (generalize array ais/acont + reuse the pointer loc-id machinery)

Per struct-id: a STATIC shape (field count, per-field offset, per-field is-static flag —
id-indexed STATIC arrays like ais/astc/alen) + the flat DYNAMIC contents store (acont,
shared with arrays). `(sget s f)`: contents[base(s)+offset(f)] with base+offset STATIC →
fold if that field's is-static flag set, else residualize a field read. `(sset s f e)`:
static e → strong-update the field's static value; dynamic e → residualize + mark that
FIELD (not the whole struct) dynamic. The key precision win over a coarse model:
marking ONE field dynamic must NOT force the others dynamic (per-field, not per-struct,
binding times — the partially-static property). This mirrors how arrays mark per-element.

## The cnode-static discipline (same as every prior rung)

The struct SHAPE (field offsets, which-fields-static) is static — it must never enter
cnode. The fold-vs-residualize decision per field is on STATIC quantities (the field's
is-static flag, a compile-time property) only. A field VALUE never reaches cnode. Exactly
the array/pointer discipline; structs add per-field granularity but no new hazard for
plain `.f` access.

## Order / scope for the struct rung

ADD FIRST: fixed-shape struct, `(sget s f)` read + `(sset s f e)` write, with per-field
binding times (partially-static). Then a pointer to a struct + `p->f` (= deref + field,
combining rung-1 pointer loc-id with the field offset — both static).
DEFER: nested structs (struct-in-struct = recursive shape), arrays of structs / structs
of arrays (compose the two contents models), struct ASSIGNMENT/copy (s2 = s1 copies all
fields' binding times), unions (overlapping fields — binding-time hazard), flexible
array members. The recursive/heap-allocated struct (linked list node) is NOT here — that
is the heap/recursive-data wall, a separate much-harder rung.

## Base file

Build on whatever the latest self-applicable mix is when this rung starts (currently
mix_ps.cm; will be mix_ll.cm once let-locals land). Copy → mix_st.cm; gate cmpe_cogen_st.c
mirroring cmpe_cogen_ps.c (M-A grid + M-3 mirage; the `can` gate asserts the struct shape
lanes STATIC + cnode static). Same rigor: a partially-static struct subject (one static
field, one dynamic field, verify the static field folds and the dynamic residualizes in
the SAME residual) is the headline test.
