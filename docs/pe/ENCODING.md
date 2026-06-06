# CMsub-as-data: the AST encoding for self-application

This documents the **flat integer encoding** of a CMsub program used by the
self-interpreter (`tests/pe/sint.cm`) and the CMsub-written specializer
(`tests/pe/mix.cm`). It is the prerequisite for self-application: `mix` and the
self-interpreter must operate on CMsub programs *represented as CMsub data*, and
the only structured data CMsub has is the **flat int array**.

## The hard constraint that shapes everything

CMsub arrays are **scoped locals that cannot cross a `call`** (a call argument is
a scalar int; passing an array name raises "array used as scalar" — verified).
Consequently:

* An encoded program cannot be a function *argument*; it must be a **local array
  materialized inside** the CMsub program. The C harness bakes the encoding in as
  an `(anew prog N 0) (aset prog i v)...` prelude — exactly the idiom `vm.cm`
  uses for its bytecode. The generic interpreter/specializer body then reads that
  local `prog` array.
* Because the encoded program / environment / value stack are all arrays and
  arrays cannot be passed to helper functions, the tree-walk **cannot recurse via
  `call`** (it would need to pass the arrays). So `sint` and `mix` are written as
  **single-function, explicit-stack** evaluators: one big `main` with local
  arrays `prog`, `env`, and an explicit work/value stack, driven by a `while`
  loop. This is the standard "interpreter as a flat automaton over a heap"
  shape, and it is what keeps everything inside CMsub's first-order core.

## Node encoding: a node = a contiguous record in one flat `prog` array

The whole program is a single int array `prog`. A node lives at an integer
**offset** `o` into `prog`; the offset *is* the node's identity (its "pointer").
Slot 0 of every node is its **tag**; later slots are operands or child offsets.
Children are referenced by their offset, so the AST is a tree flattened into one
array with intra-array offset links.

```
prog[o + 0] = TAG
prog[o + 1..] = operands / child-offsets, per the tag (fixed arity below)
```

### Tags (must match cmpe_encode.c and the `T_*` constants in sint.cm/mix.cm)

```
 0  T_INT     [TAG, value]                      ; integer literal
 1  T_VAR     [TAG, nameid]                      ; variable reference
 2  T_BINOP   [TAG, op, aoff, boff]              ; op in 0..12 (BinOp order)
 3  T_IF      [TAG, coff, toff, eoff]
 4  T_LET     [TAG, nameid, initoff, bodyoff]
 5  T_DO      [TAG, nkids, k0off, k1off, ...]    ; variadic
 6  T_WHILE   [TAG, condoff, bodyoff]
 7  T_SET     [TAG, nameid, valoff]
 8  T_ANEW    [TAG, nameid, lenoff, initoff]
 9  T_AREF    [TAG, nameid, idxoff]
10  T_ASET    [TAG, nameid, idxoff, valoff]
11  T_PRINT   [TAG, valoff]
12  T_CALL    [TAG, fnid, nkids, k0off, ...]     ; variadic
```

`op` values are the `BinOp` enum order from `cmpe.h`:
`+ - * / % < <= > >= == != & |` = `0..12`.

### Names and functions are interned to small integer ids

CMsub has no strings, so every variable name and function name is replaced by a
small integer **id** during encoding (a symbol table maintained by the C
encoder). `nameid` and `fnid` slots hold these ids. The interpreter's environment
is then keyed by name-id (an array indexed by id), and `call` dispatch is by
function-id.

### The function table

A program is a list of functions. The encoding prepends a **function table** so
the interpreter/specializer can find a function's parameter ids and body offset
by function-id:

```
prog[0] = NFUNCS
prog[1] = ENTRY_FUNC_ID            ; the id of `main`
then, for fid in 0..NFUNCS-1, a fixed-width function record:
prog[FUNC_BASE + fid*FW + 0] = nparams
prog[FUNC_BASE + fid*FW + 1] = bodyoff
prog[FUNC_BASE + fid*FW + 2..2+MAXP-1] = param name-ids (MAXP slots)
```

with `FUNC_BASE = 2`, `FW = 2 + MAXP`, and `MAXP` a fixed small cap on the number
of parameters (8). Node records are laid out *after* the function table. The C
encoder (`cmpe_encode.c`) produces this layout and also emits the matching
`(anew prog N 0)(aset prog i v)...` CMsub prelude text.

## Why this encoding (design rationale)

* **One flat array, offset links.** CMsub cannot allocate per-node; a single
  array with offsets is the only representation that needs no pointers and is
  trivially baked in as `aset` initializers. Walking it is `aref prog (+ o k)`.
* **Tag in slot 0, fixed arity.** Lets the evaluator `aref prog o`, switch on the
  tag with a chain of `(if (== tag K) ...)`, and read operands at known offsets —
  a direct transliteration of the C interpreter's `switch (e->kind)`.
* **Name/function interning to ids.** Removes strings (CMsub has none) and turns
  variable lookup and call dispatch into array indexing by a small int.
* **Self-describing sizes** (`prog[0]=N`, `nkids` slots for variadic `do`/`call`)
  so the walker never runs off the end.

## How sint.cm runs an encoded program (explicit-stack tree walk)

`sint.cm` is a recursive-descent evaluator made iterative with an **explicit
control stack** of (node-offset, phase) frames plus a **value stack**. The
environment is two arrays indexed by name-id: `sval[id]` (scalar value) and a
per-id heap region for arrays (`abase[id]`, `alen[id]` into one shared `heap`).
Function calls push a new env frame (save/restore `sval` of the callee params).
Because everything is one function, recursion in the *interpreted* program is
realised by the explicit stack, not by CMsub `call`.

The evaluator is structured as a **continuation/phase machine**: each control
frame records which node it is evaluating and how many of its children have been
processed, so a single `while` loop advances the walk. This is verbose but a
faithful, total transliteration of `eval()` in `cmpe_interp.c`.

## Scope of the encoded subset

The encoding covers **all 13 node kinds and all 13 binops** — the full CMsub
grammar. What the *consumers* handle is documented per file:

* `sint.cm` interprets the full encoded grammar (gate: `[[sint_P]](args) ==
  [[p]](args)`), within the caps below.
* `mix.cm` implements a **correct subset** of the C specializer (see its header
  for exactly what folds vs. residualizes); soundness is preserved by
  residualizing anything outside that subset.

### Practical caps (fixed-size arrays; the encoder/loader enforces them)

Because CMsub arrays have a fixed length chosen at `anew`, the evaluators size
their work arrays generously and assume the corpus stays within:

* `MAXP   = 8`     parameters per function
* name-ids and function-ids are dense small integers (`< NIDS`)
* control + value stacks sized `STK`; the interpreter heap sized `HEAP`
* the C harness refuses to encode a program that exceeds the id/param caps, so an
  out-of-range program is rejected at encode time, never silently miscompiled.
