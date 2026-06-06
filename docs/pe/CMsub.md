# CMsub — the partial-evaluator subset (PE0)

CMsub is the small, clean, total-leaning language that cm's partial evaluator
(`mix`) operates on. It is the **object language** for the specializer: the
programs `p` we specialize, the reference interpreters we write as the
first-projection target, and — crucially for self-application later (PE2–PE4) —
`mix` itself must be expressible in it.

## Why a self-contained s-expression surface (not cm's full C frontend)

The partial evaluator does *structural* work over an AST: walk a node, decide
whether each subexpression is static (evaluate now) or dynamic (residualize),
emit residual nodes. cm's full C23 frontend carries a great deal of machinery
(types, the preprocessor, UB corners, pointer/aliasing semantics, varargs) that
is **noise** for the PE and a liability for correctness. The cardinal sin of a
specializer is producing a residual program that computes a *different*
function; the smaller and more total the subset, the smaller the surface for
that sin.

So CMsub uses a **fully-parenthesized s-expression surface syntax**. This buys:

* a ~120-line parser with no ambiguity, no precedence table, no dangling-else;
* an AST that is trivial to pattern-match in the specializer *and* trivial to
  re-emit as a residual CMsub program (the specializer's output is itself a
  CMsub program — self-application requires the PE's output language ⊆ its input
  language);
* total, well-defined semantics (see "Semantics / totality" below), so the
  differential gate `[[mix(p,s)]](d) == [[p]](s,d)` is meaningful — both sides
  are defined.

This is exactly the latitude the PE0 task grants ("a small s-expression or
simple-C surface syntax is acceptable; pick what makes the PE tractable").

## Grammar (BNF)

```
program  ::= func+
func     ::= "(" "def" name "(" param* ")" expr ")"
param    ::= name
name     ::= [A-Za-z_][A-Za-z0-9_]*
int      ::= "-"? [0-9]+

expr     ::= int                                   ; integer literal
           | name                                  ; variable reference
           | "(" binop expr expr ")"               ; arithmetic / comparison
           | "(" "if" expr expr expr ")"           ; conditional (ternary)
           | "(" "let" "(" name expr ")" expr ")"  ; bind name = e1 in e2
           | "(" "do" expr+ ")"                     ; sequence; value = last
           | "(" "while" expr expr ")"             ; loop: while(c) body; → 0
           | "(" "set" name expr ")"                ; assign existing variable
           | "(" "aset" name expr expr ")"         ; array[idx] = val ; → val
           | "(" "aref" name expr ")"              ; array[idx]
           | "(" "anew" name expr expr ")"         ; name = new array[len] init v
           | "(" "print" expr ")"                  ; observable side effect; → e
           | "(" "call" name expr* ")"             ; first-order function call

binop    ::= "+" | "-" | "*" | "/" | "%"
           | "<" | "<=" | ">" | ">=" | "==" | "!=" | "&" | "|"
```

Notes:

* Everything is an **int** (machine `int64`). Booleans are ints: `0` false,
  non-0 true; comparisons yield `0`/`1`. Arrays are int arrays.
* `let`/`anew` introduce a name in a lexical scope (the body of the `let`/the
  rest of the enclosing block); `set`/`aset` mutate an existing binding.
* A function is `(def f (a b) body)`. Calls are first-order only: `name` in
  `(call name …)` must be a defined function, never a variable. No function
  pointers, no closures, no recursion through data — this is what keeps BTA and
  termination tractable for self-application later.
* Entry point: the function named `main`. `[[p]](args…)` = call `main` with the
  argument vector; the result is `main`'s return value. `print` accumulates an
  observable output trace so the differential harness compares *both* the return
  value and the side-effect trace.

## Semantics / totality

The reference semantics is the interpreter in `tests/pe/cmpe.c`
(`interp_*`). Key totality choices that remove UB corners:

* **Division / modulo by zero** is *defined*: `x/0 == 0`, `x%0 == 0`. (We pick a
  total rule rather than inheriting C's UB, so both sides of the gate agree.)
* **Array out-of-bounds** read returns `0`; out-of-bounds write is a no-op.
  Arrays carry their length. (Again: defined, not UB.)
* **Unbound variable / unknown function / arity mismatch** is a *static error*
  caught at parse/elaborate time, not a runtime corner.
* Integer arithmetic is two's-complement wraparound on `int64` (`+ - *` wrap;
  this is deterministic and matches the host with `-fwrapv`-style semantics in
  the interpreter, which uses `uint64` math internally to avoid C UB).
* Evaluation order is strict left-to-right; `do`/`let`/`while` give a precise
  small-step order so the `print` trace is deterministic.

Because every construct is total, *every* CMsub program either terminates with a
value or loops forever (no stuck states, no UB) — the precondition for the
differential gate to be a clean equality.

## The subset is expressive enough for `mix` itself

Self-application (PE2+) requires `mix ∈ CMsub`. The constructs above are
sufficient to write a tree-walking specializer: arrays-of-ints encode ASTs
(tagged nodes), `while`+`aref`/`aset` give the worklist/memo table, first-order
`call` gives the recursive walk. We are **not** building that yet (PE1 keeps
`mix` in C for tractability), but the subset was chosen so the later port is
mechanical rather than blocked by a missing primitive. Documented here so the
PE2 author inherits the constraint.
