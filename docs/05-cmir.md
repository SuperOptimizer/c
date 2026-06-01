# 05 — CMIR: the SSA Intermediate Representation

> Component: `libcm_ir` (CMIR data model, builder, verifier, textual printer/parser).
> Status: design spec, written before implementation. Authoritative for anything
> downstream that consumes or produces CMIR — primarily the frontend (see
> `04-frontend.md`), the optimizer (see `06-optimizer.md`), and the backends
> (see `07-backend.md`).
>
> This document MUST stay consistent with `DECISIONS.md`. Where a genuine tension
> exists it is recorded under **Open questions** at the end, not silently resolved.

---

## 1. Purpose and scope

CMIR is `cm`'s own SSA intermediate representation: the contract between the
frontend (which lowers C23 + GNU/MSVC extensions into it) and the backends (the
native code generator, and the optional LLVM-IR emitter behind `CM_WITH_LLVM`).
The optimizer operates entirely on CMIR.

CMIR exists to be:

1. **C-shaped and minimal.** It models exactly what a C toolchain needs and no
   more. Per `DECISIONS.md` §"Architecture posture", there are **no C++
   exception edges, no `invoke`, no `landingpad`** as core IR concepts. DWARF EH
   support exists only as far as `__attribute__((cleanup))` and
   `setjmp`/`longjmp` demand (§9).
2. **Verifiable at every boundary.** Per the lead axis (`DECISIONS.md`
   §"Lead axis"), malformed IR is a hard error, never a silent miscompile. The
   verifier (§11) runs at every stage boundary by default.
3. **Deterministic and round-trippable.** A textual format (§10) that survives
   `print → parse → print` byte-identically, enabling golden tests and honoring
   the determinism contract (`DECISIONS.md` §"Determinism contract").
4. **Honest about UB.** Every assumption that an optimizer pass may exploit is
   carried explicitly as a flag-gated fact on the IR (§12), so no pass weaponizes
   UB it was not told it may.

This document specifies the *data model, type system, instruction set, memory
model, textual format, verifier, and UB-assumption model*. It does **not**
specify optimizer passes (`06-optimizer.md`), backend lowering/ABI
(`07-backend.md`), or the on-disk CMIR-in-object container used for LTO
(`08-formats-binutils.md` owns the container; this doc owns the logical IR it
carries).

### Non-goals

- CMIR is not a portable distribution format with cross-version stability. It is
  **self-compatible only**, like CMO (`DECISIONS.md` §"Dual-format posture"). A
  version tag (§10.1) lets tools reject mismatches loudly; we do not promise to
  read old textual IR forever.
- CMIR is not target-independent in the strong sense. Pointer size, `long`
  width, endianness, and the C `int`/`long`/etc. mapping are fixed per *module*
  by a target triple and data layout (§4.4). It is *target-parameterized*, not
  target-agnostic.
- CMIR is not a high-level/source-faithful IR. It is post-sema, post-typecheck.
  Source fidelity (for diagnostics) lives in debug-location metadata only.

---

## 2. Design rationale

### 2.1 Why our own IR

The brief mandates an own SSA IR with a pluggable backend, with LLVM optional.
A bespoke IR lets us (a) keep the EH model C-shaped and minimal, (b) bake the
flag-gated UB model into the IR rather than bolting it on, (c) guarantee
determinism end to end without fighting an external IR's iteration order, and
(d) make the verifier the first-class citizen the lead axis demands.

### 2.2 Why SSA

SSA (static single assignment) gives every value exactly one definition, making
def-use chains explicit and most dataflow optimizations near-trivial to express.
Memory is *not* in SSA (loads/stores remain explicit); only register-like
scalar values are. Local variables whose address is never taken are promoted to
SSA values by a mem2reg pass in the optimizer (`06-optimizer.md`); CMIR as
produced by the frontend is allowed to be "leaky" SSA (lots of `alloca`/load/
store) and is tightened later. The verifier enforces SSA dominance regardless
(§11.3).

### 2.3 Why C-shaped, no landingpad

C has no exceptions. The only non-local control flow in standard + GNU C is
`setjmp`/`longjmp`, `__attribute__((cleanup))`, computed `goto`, `asm goto`, and
(MSVC, later) SEH. None of these need LLVM's `invoke`/`landingpad`/`resume`
trinity. Cleanups are modeled as ordinary basic blocks reached on normal and
abnormal exit; the unwinder interaction is pushed to the runtime (`cmrt`, see
`10-libc-runtime.md`) and the backend's DWARF CFI/LSDA emission
(`07-backend.md`). CMIR carries only:

- a per-call **`unwinds to`** edge (optional) naming the cleanup landing block,
  and
- per-function EH-personality and cleanup-region metadata.

This is strictly less machinery than landingpad-based IRs and keeps the common
(no-EH) case zero-cost. See §9 for the full model.

---

## 3. Top-level structure

```
cm_module
 ├── target triple + data layout (fixed for the module)
 ├── module-level UB-assumption defaults (the -f flag set; §12)
 ├── type table (interned; §4)
 ├── global variables / constants            cm_global*
 ├── function declarations (external)        cm_func* (no body)
 ├── function definitions                    cm_func* (with bodies)
 ├── aliases / ifuncs                         cm_alias*
 ├── named metadata (e.g. module flags)
 └── string/byte constant pool
```

```
cm_func (definition)
 ├── signature (cm_type* function type)
 ├── linkage, visibility, section, alignment, attributes
 ├── per-function UB-assumption overrides (§12.3)
 ├── parameters: cm_value* (one SSA value each)
 ├── entry block
 └── basic blocks (cm_block*), in a deterministic order
      └── instructions (cm_inst*), terminated by exactly one terminator
```

Ordering is explicit and stable: blocks are stored in an array in *reverse-post-
order from entry as the canonical print order*, recomputed deterministically;
instructions are an intrusive doubly linked list within a block. Iteration for
emission always uses these stable orders, never pointer/hash order
(`DECISIONS.md` §"Determinism contract").

---

## 4. Value and type model

### 4.1 Typed SSA values

Every `cm_value` has exactly one `cm_type*` and (for instruction/argument
results) exactly one defining occurrence. A value is one of:

- an **instruction result** (defined by a `cm_inst` in some block),
- a **block parameter** (the CMIR spelling of a phi; §6),
- a **function argument**,
- a **constant** (integer, float, `null` pointer, `undef`, `poison`, aggregate
  constant, global address, block address),
- a **global reference** (address of a `cm_global`/`cm_func`).

```c
typedef struct cm_value cm_value;   // opaque handle; never copied by value
typedef struct cm_type  cm_type;    // interned; pointer identity == type identity

typedef enum cm_valkind : uint8_t {
    CM_VAL_INST, CM_VAL_BLOCKPARAM, CM_VAL_ARG,
    CM_VAL_CONST_INT, CM_VAL_CONST_FP, CM_VAL_CONST_NULL,
    CM_VAL_CONST_UNDEF, CM_VAL_CONST_POISON,
    CM_VAL_CONST_AGG, CM_VAL_GLOBAL, CM_VAL_BLOCKADDR,
} cm_valkind;

const cm_type *cm_value_type(const cm_value *v);
cm_valkind     cm_value_kind(const cm_value *v);
```

`undef` and `poison` are distinct (as in modern LLVM): `undef` is an arbitrary
fixed-but-unknown bit pattern; `poison` is a deferred-UB value that taints
dependent computations and is the result of e.g. a `nsw` add that overflowed.
The verifier and optimizer treat them differently (§12.5).

### 4.2 IR type system

CMIR types are interned in a per-module table; pointer identity is type identity,
which makes type comparison O(1) and printing canonical.

| Category        | Spelling examples                    | Notes |
|-----------------|--------------------------------------|-------|
| void            | `void`                               | only as function result / no-value |
| integer         | `i1 i8 i16 i32 i64 i128`             | bit width N in `1..=8388608`; `i1` is boolean |
| arbitrary int   | `i23`, `i257`                        | for C23 `_BitInt(N)`; any width |
| floating        | `f16 bf16 f32 f64 f80 f128`          | `f80` = x87 80-bit; `bf16` for builtins |
| pointer         | `ptr`                                | **opaque** (no pointee type); see §4.3 |
| pointer (AS)    | `ptr addrspace(N)`                   | address space N (default 0) |
| array           | `[N x T]`                            | fixed length N ≥ 0 |
| vector          | `<N x T>`                            | SIMD; T is int/float/ptr; N ≥ 1 |
| struct          | `{ T1, T2, ... }` / `<{ ... }>`      | named or literal; `<{}>` = packed |
| function        | `R (P1, P2, ...)` / `(P1, ..., ...)` | trailing `...` = variadic |

Notes:

- **Opaque pointers** (§4.3). There is no `i32*`; just `ptr`. Pointee type
  information lives on the *operations* (load/store/GEP carry an explicit type),
  not on the pointer type.
- **Integers are bit-width-typed and sign-agnostic.** `i32` is neither signed
  nor unsigned; signedness lives on operations (`sdiv` vs `udiv`,
  `sext` vs `zext`). This mirrors LLVM and matches how C semantics get lowered:
  the frontend (`04-frontend.md`) resolves C signedness during lowering.
- `_BitInt(N)` from C23 maps to `iN` directly. The verifier permits any
  `1..=CM_MAX_INT_BITS` width; the backend (`07-backend.md`) legalizes
  non-power-of-two widths.
- No first-class `bool` separate from `i1`. C `_Bool` lowers to `i1` at value
  boundaries and `i8` in memory (per ABI); the frontend inserts the
  `trunc`/`zext`.

```c
typedef enum cm_typekind : uint8_t {
    CM_TY_VOID, CM_TY_INT, CM_TY_FLOAT, CM_TY_PTR,
    CM_TY_ARRAY, CM_TY_VECTOR, CM_TY_STRUCT, CM_TY_FUNC,
} cm_typekind;

const cm_type *cm_ty_void (cm_module *m);
const cm_type *cm_ty_int  (cm_module *m, uint32_t bits);          // iN
const cm_type *cm_ty_float(cm_module *m, cm_fpkind k);            // f16..f128
const cm_type *cm_ty_ptr  (cm_module *m, uint32_t addrspace);     // ptr / ptr addrspace(N)
const cm_type *cm_ty_array(cm_module *m, const cm_type *elt, uint64_t n);
const cm_type *cm_ty_vec  (cm_module *m, const cm_type *elt, uint32_t n);
const cm_type *cm_ty_struct(cm_module *m, const cm_type *const *fields,
                            uint32_t nfields, bool packed, const char *name /*nullable*/);
const cm_type *cm_ty_func (cm_module *m, const cm_type *ret,
                           const cm_type *const *params, uint32_t nparams, bool variadic);
```

### 4.3 Why opaque pointers

Opaque `ptr` removes a whole class of "pointer-type-mismatch" bitcasts, makes IR
smaller and printing more stable, and stops the IR from asserting facts about
pointee types that C's loose typing does not justify. Type-based alias analysis
(TBAA / C strict aliasing) is therefore **not** derived from pointer types; it
is carried as explicit metadata on loads/stores (§8.3), gated by
`-fstrict-aliasing` (§12). This is the only correct way to model C's effective-
type rules without re-introducing fragile pointer types.

### 4.4 Relationship to the frontend type system (04)

The frontend (`04-frontend.md`) has the *full* C type system: qualifiers
(`const`/`volatile`/`restrict`/`_Atomic`), signedness, typedef/tag identity,
function prototypes vs K&R, enums, bit-fields, VLAs, etc. The lowering to CMIR is
a deliberate, lossy projection:

| Frontend (C) concept                  | CMIR representation |
|---------------------------------------|---------------------|
| `int`, `long`, `unsigned`, `char`…    | `iN` per data layout; signedness moves to ops |
| `_BitInt(N)`                          | `iN` |
| `_Bool`                               | `i1` (value) / `i8` (memory) |
| `float`/`double`/`long double`        | `f32`/`f64`/`f80` on x86-family, `f128` otherwise (NORMATIVE, §11.1) |
| pointers (any pointee)                | `ptr` (+ addrspace) |
| `const`                               | dropped (info → `readonly`/metadata where useful) |
| `volatile`                            | per-access `volatile` flag on load/store (§8) |
| `restrict`                            | `noalias` on params / `restrict`-scope metadata (§8.3) |
| `_Atomic`                             | atomic ordering on load/store/atomicrmw (§8.4) |
| arrays                                | `[N x T]`; VLAs → `alloca` with dynamic size |
| structs/unions                        | `struct`; unions → struct of max-size byte array + typed GEP/casts |
| bit-fields                            | load/shift/mask sequences over an integer storage unit |
| enums                                 | underlying `iN` |
| function prototypes                   | `cm_type` function type; ABI lowering in backend |

The **frontend remains the source of truth for diagnostics and conformance**;
CMIR is what survives after the frontend has decided the program is well-typed.
Sign/overflow facts the frontend knows (e.g. "this is signed arithmetic, so
`-fno-strict-overflow` may or may not assume no wrap") are transmitted to CMIR as
instruction flags (`nsw`/`nuw`, §5.1) plus module/function UB-assumption settings
(§12), never re-derived in the IR.

---

## 5. Instruction set

An instruction (`cm_inst`) has an opcode, an ordered operand list (`cm_value*`),
a result type (possibly `void`), optional flags, and optional metadata. Every
instruction belongs to exactly one block. Result-producing instructions are
themselves `cm_value`s (kind `CM_VAL_INST`).

```c
typedef struct cm_inst cm_inst;
typedef enum cm_opcode : uint16_t { /* see tables below */ } cm_opcode;

cm_opcode      cm_inst_op(const cm_inst *i);
uint32_t       cm_inst_num_operands(const cm_inst *i);
cm_value      *cm_inst_operand(const cm_inst *i, uint32_t n);
const cm_value*cm_inst_as_value(const cm_inst *i);   // null if void result
```

### 5.1 Integer / bitwise arithmetic

| Opcode | Form | Result | Flags |
|--------|------|--------|-------|
| `add sub mul` | `add iN a, b` | `iN` | `nsw`, `nuw` |
| `udiv sdiv`   | `sdiv iN a, b` | `iN` | `exact` |
| `urem srem`   | `srem iN a, b` | `iN` | — |
| `shl`         | `shl iN a, b` | `iN` | `nsw`, `nuw` |
| `lshr ashr`   | `ashr iN a, b` | `iN` | `exact` |
| `and or xor`  | `and iN a, b` | `iN` | — |

`nsw`/`nuw` ("no signed/unsigned wrap") mark that overflow produces `poison`.
They are emitted **only** when the governing UB assumption is enabled (§12.4):
signed C arithmetic under `-fstrict-overflow` gets `nsw`; without it the frontend
emits plain `add` (defined two's-complement wraparound). This is the crux of the
flag-gated UB model — the *flag decides whether the flag is present*.

`exact` on `sdiv`/`udiv`/`ashr`/`lshr` asserts the result is exact (no remainder
/ no bits shifted out); violation → `poison`. Used for strength reduction.

Shift count ≥ bit width → `poison` (matches C UB for shift by ≥ width); when the
relevant assumption is off the frontend masks the count and emits a plain shift.

### 5.2 Floating-point arithmetic

| Opcode | Form | Flags |
|--------|------|-------|
| `fadd fsub fmul fdiv frem` | `fadd f64 a, b` | fast-math flags |
| `fneg` | `fneg f64 a` | fast-math flags |

Fast-math flags are a bitset: `nnan ninf nsz arcp contract afn reassoc`
(collectively `fast`). They are gated by `-ffinite-math-only`,
`-fassociative-math`, `-freciprocal-math`, `-fno-signed-zeros`, etc., and are set
en masse only at `-Ofast` (§12.6). Default (`-O0..-O3` without explicit
`-ffast-math`) emits none — strict IEEE-754.

### 5.3 Comparisons

| Opcode | Form | Result |
|--------|------|--------|
| `icmp` | `icmp PRED iN a, b` | `i1` (or `<N x i1>` for vectors) |
| `fcmp` | `fcmp PRED f64 a, b` | `i1` |

`icmp` predicates: `eq ne ugt uge ult ule sgt sge slt sle`. Signedness lives in
the predicate, not the type. `fcmp` predicates: ordered `oeq ogt oge olt ole one
ord`, unordered `ueq ugt uge ult ule une uno`, and `true`/`false`.

### 5.4 Casts / conversions

| Opcode | Meaning |
|--------|---------|
| `trunc`  | narrow integer |
| `zext sext` | widen integer (zero / sign) |
| `fptrunc fpext` | narrow / widen float |
| `fptoui fptosi` | float → int |
| `uitofp sitofp` | int → float |
| `ptrtoint inttoptr` | pointer ↔ integer |
| `bitcast` | reinterpret bits, same size, no ptr↔non-ptr |
| `addrspacecast` | between address spaces |

Out-of-range `fptosi`/`fptoui` (value not representable) → `poison` (C UB);
without `-fstrict-float-cast-overflow` the frontend lowers via a saturating/guarded
sequence instead. `bitcast` may not change size and may not convert to/from
`ptr` (use `ptrtoint`/`inttoptr`); the verifier enforces this (§11).

### 5.5 Aggregate / vector ops

| Opcode | Meaning |
|--------|---------|
| `extractvalue` / `insertvalue` | by constant index into struct/array (register-level) |
| `extractelement` / `insertelement` | vector by dynamic index |
| `shufflevector` | vector shuffle with constant mask |
| `getelementptr` (`gep`) | pointer arithmetic over a *named* type (§5.7) |

### 5.6 Memory ops

See §8 for full memory-model semantics. Opcodes:

| Opcode | Form |
|--------|------|
| `alloca` | `alloca T [, iN count] [, align A]` → `ptr` (stack slot) |
| `load`   | `load T, ptr p [, align A] [volatile] [atomic ORD] [, !tbaa …]` |
| `store`  | `store T v, ptr p [, align A] [volatile] [atomic ORD] [, !tbaa …]` |
| `cmpxchg`| `cmpxchg ptr p, T cmp, T new [weak] succORD failORD` → `{T, i1}` |
| `atomicrmw` | `atomicrmw OP ptr p, T v ORD` → `T` |
| `fence`  | `fence ORD [syncscope("…")]` |
| `memcpy memmove memset` | intrinsic-style bulk ops (also expressible as `call @llvm-style intrinsic`; see §5.8) |

`alloca` with non-constant `count` models VLAs. Allocas are conceptually in the
entry block for lifetime but may appear elsewhere (dynamic allocas); the verifier
distinguishes static vs dynamic allocas (§11).

### 5.7 GEP — `getelementptr`

`gep` computes a pointer offset without loading. Because pointers are opaque, the
*source element type* is an explicit operand of the instruction:

```
%p2 = gep i32, ptr %base, i64 %idx                 ; &((i32*)base)[idx]
%f  = gep {i32, [4 x i8]}, ptr %s, i32 0, i32 1, i64 %k   ; &s->field1[k]
```

Flags: `inbounds` (out-of-bounds intermediate → `poison`; gated by the
pointer-provenance/`-fstrict-aliasing`-adjacent assumption), `nuw` on the offset.
The first index strides over the named type; subsequent indices descend into
aggregates and must be constant when indexing structs.

### 5.8 Calls and intrinsics

| Opcode | Form |
|--------|------|
| `call`   | `call R @f(args…)` / `call R %fp(args…)` — direct or indirect |
| `call ... unwinds to %bb` | call with an unwind/cleanup edge (§9) |
| `tail`/`musttail` prefix | tail-call hints / requirement |
| `va_arg` | `va_arg ptr %ap, T` → `T` |
| `intrinsic` | `call` to a reserved `@cm.*` symbol with backend/builtin semantics |

There is **no separate `invoke` opcode.** A call that can transfer to a cleanup
carries an optional `unwinds to %bb` clause; an ordinary call has none. This is
the C-shaped EH model (§9, `DECISIONS.md` §"Architecture posture").

**Intrinsics** model `__builtin_*` and target builtins. They are ordinary calls
to reserved names in the `cm.` namespace, e.g. `@cm.memcpy.p0.p0.i64`,
`@cm.ctz.i64`, `@cm.sadd.with.overflow.i32` (returns `{i32, i1}` for C23
`<stdckdint.h>` and `__builtin_*_overflow`), `@cm.expect.i64`,
`@cm.frameaddress`, `@cm.va_start`/`@cm.va_end`/`@cm.va_copy`,
`@cm.setjmp`/`@cm.longjmp` markers, `@cm.eh.cleanup` region markers. Calling
convention, side-effect, and memory-effect attributes (§8.5) are attached at the
declaration. The full builtin catalog and lowering live in `07-backend.md` and
the runtime doc (`10-libc-runtime.md`); CMIR only fixes the *naming and typing
convention*: `@cm.<family>.<over-loaded-type-suffixes>`, deterministically
ordered suffixes.

### 5.9 Terminators

Every block ends with exactly one terminator and contains no terminator before
its end (§11.2).

| Opcode | Form |
|--------|------|
| `ret`    | `ret void` / `ret T %v` |
| `br`     | `br label %bb` (unconditional) |
| `condbr` | `br i1 %c, label %t, label %f` |
| `switch` | `switch iN %v, label %default [ iN C, label %bb ; … ]` |
| `indirectbr` | `indirectbr ptr %addr, [label %a, label %b, …]` — computed `goto` |
| `unreachable` | `unreachable` — C23 `unreachable()` / proven-dead (§12.5) |
| `cleanupret` | return from a cleanup region to its caller/unwind dest (§9) |

`callbr` (the `asm goto` terminator) is modeled as a terminator variant of `call`
with a default fallthrough label and a list of indirect destination labels:

```
callbr void asm "…", "constraints"(args) to label %fallthrough [label %l1, label %l2]
```

This is required to build Linux (`DECISIONS.md` §"GNU extensions").

---

## 6. Phi nodes / block parameters and SSA invariants

CMIR represents SSA merges using **block parameters** rather than `phi`
instructions in the LLVM textual style — but the two are isomorphic and we
provide a `phi`-spelling in the textual format for readability. Internally,
predecessor terminators pass arguments to successor block parameters:

```
bb_then:
    br label %merge(i32 %a)
bb_else:
    br label %merge(i32 %b)
merge(i32 %x):                 ; %x is the merge of %a / %b
    ret i32 %x
```

Equivalent classic spelling (also accepted by the parser, and printer-selectable):

```
merge:
    %x = phi i32 [ %a, %bb_then ], [ %b, %bb_else ]
```

We choose **block parameters as the canonical internal model** (they make
critical-edge handling and parallel-copy semantics cleaner and avoid the "phi
must be at block top, all phis are simultaneous" foot-guns), but **print phis by
default** for familiarity and golden-test stability. The chosen print form is
fixed and deterministic; only one form is emitted by the printer (§10).

### 6.1 SSA invariants (verifier-enforced, §11.3)

- **Single definition.** Each non-constant value has exactly one defining
  occurrence (instruction, block param, or argument).
- **Dominance.** Every use of a value `v` is dominated by `v`'s definition. For a
  use in a phi/block-parameter argument, the relevant program point is the *end
  of the corresponding predecessor block*, not the phi block.
- **Phi placement / arity.** In phi spelling: all phis at block top, before any
  non-phi; one incoming entry per predecessor, exactly. In block-param spelling:
  each predecessor terminator targeting a block supplies exactly the block's
  parameter count, type-matched.
- **No undef-by-omission.** A value used on some path with no definition on that
  path is malformed (it is *not* implicitly `undef`).
- **Entry block has no predecessors** and (canonically) no block parameters
  except the function arguments, which are modeled as entry inputs.

---

## 7. Constants and globals

```c
const cm_value *cm_const_int (cm_module *m, const cm_type *iN, uint64_t lo, uint64_t hi /*for i>64*/);
const cm_value *cm_const_fp  (cm_module *m, const cm_type *fT, /*bits*/ ...);
const cm_value *cm_const_null(cm_module *m, const cm_type *ptr);
const cm_value *cm_undef     (cm_module *m, const cm_type *t);
const cm_value *cm_poison    (cm_module *m, const cm_type *t);
```

Globals (`cm_global`) carry: type, linkage (`external internal weak common
linkonce private appending`), visibility (`default hidden protected`),
thread-locality (`thread_local(model)`), constancy (`global` vs `constant`),
section, alignment, and an optional initializer (a constant expression). The
textual form:

```
@msg = private constant [6 x i8] c"hello\00", align 1
@ctr = internal global i32 0, align 4
@vt  = constant [2 x ptr] [ ptr @f, ptr @g ]
```

Constant *expressions* (e.g. `gep`-of-global, `ptrtoint` of a global) are
permitted in initializers and are themselves constant values; the verifier
ensures they are link-time-computable.

Floating constants print in a **lossless, round-trip-stable hex form**
(`0xH…`/`0xK…` for `f128`/`f80`) so print→parse→print is bit-identical for all
NaN/denormal/`f80` cases — decimal printing is never used in the canonical form
(§10.4).

---

## 8. Memory model

CMIR's memory model is the C/C++ abstract-machine model projected onto explicit
loads/stores, plus an LLVM-style atomic ordering lattice. The brief requires
strict-aliasing to be a *gated* assumption (`DECISIONS.md` §"UB / optimization
policy"); §8.3 is where that lives.

### 8.1 Memory is not in SSA

Loads and stores operate on `ptr`s and are ordered by control flow, not by SSA
def-use. Two memory operations may alias unless analysis (or metadata, §8.3)
proves otherwise. `mem2reg` (`06-optimizer.md`) converts non-address-taken
allocas into SSA values, eliminating their loads/stores.

### 8.2 Access attributes on load/store

Each `load`/`store` carries:

- **`align A`** — required; the access is UB (→ `poison`/trap) if `p` is
  underaligned. Frontend supplies it from the C type's alignment.
- **`volatile`** — the access may not be elided, duplicated, reordered with other
  volatile accesses, or synthesized. Maps C `volatile`. Always honored at every
  `-O` level (volatile is not a UB-gated assumption — it is a hard guarantee).
- **`atomic ORD [syncscope]`** — see §8.4.
- **alias metadata** — see §8.3.

### 8.3 Aliasing assumptions (the strict-aliasing gate)

Because pointers are opaque (§4.3), CMIR does **not** infer no-alias from
pointer types. Aliasing facts are explicit metadata, each tied to a `-f` flag so
optimizer passes predicate on it (§12):

| Metadata | C source | Gated by |
|----------|----------|----------|
| `!tbaa !N`        | effective-type / strict-aliasing type tags | `-fstrict-aliasing` |
| `!noalias !N` / `!alias.scope !N` | `restrict` qualifiers | `-frestrict` (on at `-O2+` for restrict-qualified params) |
| `!nonnull` | `_Nonnull`/known-nonnull returns/params | always valid (not UB-gated) |
| `!dereferenceable(K)` | provably K bytes dereferenceable | `-fstrict-aliasing`-independent; provenance-based |
| `!invariant.load` | load from `const`/immutable storage | `-fmerge-all-constants`-ish |

`!tbaa` carries a type-hierarchy node (a tree of access-type descriptors built
by the frontend from C's effective-type rules, with `char`/`unsigned char` as the
universal-alias root). **A pass may only use a `!tbaa` no-alias conclusion if the
module/function's `strict-aliasing` assumption bit is set** (§12.4). When
`-fno-strict-aliasing` is in effect the frontend may still *emit* `!tbaa` (it is
descriptive), but the optimizer's alias-analysis layer must ignore it; the
cleanest rule, and the one we adopt, is: **emit `!tbaa` only when
`-fstrict-aliasing` is enabled**, so its mere presence licenses use. This keeps
the IR honest: metadata present ⇒ assumption active.

### 8.4 Atomics

Orderings (a total-ish lattice): `unordered monotonic acquire release acq_rel
seq_cst`. `_Atomic` C operations lower to atomic `load`/`store`/`cmpxchg`/
`atomicrmw`/`fence` with the C11 memory-order mapping
(`memory_order_relaxed`→`monotonic`, etc.). `atomicrmw` ops: `xchg add sub and
nand or xor max min umax umin fadd fsub`. `syncscope("…")` distinguishes
single-thread vs system scope for the backend. Atomic semantics are **not**
UB-gated — they are a hard contract.

### 8.5 Function/argument memory effects

Functions and call sites carry memory-effect and argument attributes used by
alias analysis and DCE:

- function: `readnone` (no mem access), `readonly`, `writeonly`, `inaccessiblememonly`,
  `argmemonly`, `nounwind`, `noreturn`, `willreturn`, `nosync`.
- parameter: `noalias` (restrict), `nocapture`, `readonly`, `writeonly`,
  `byval(T)`, `sret(T)`, `nonnull`, `align A`, `dereferenceable(K)`, `noundef`,
  `signext`/`zeroext` (ABI; `07-backend.md`).

`noundef` interacts with the UB model: a `noundef` parameter receiving `poison`
is immediate UB and licenses `unreachable`-based reasoning only when the relevant
assumption is on (§12.5).

---

## 9. The C-shaped EH / cleanup model

Per the brief, **no `invoke`/`landingpad`/`resume`.** CMIR models only what C
needs:

### 9.1 What must be supported

1. `__attribute__((cleanup(fn)))` — run a cleanup when a scope exits, normally
   *or* via `longjmp`/forced unwind.
2. `setjmp`/`longjmp` — non-local jump; values live across `setjmp` must be
   handled conservatively.
3. (Later, MSVC) SEH `__try`/`__except`/`__finally` — modeled with a small
   funclet/cleanup extension, not generic landingpads. Deferred; out of scope
   for the first slice (`DECISIONS.md` §"MSVC extensions").

### 9.2 Representation

- A function that has cleanups declares a **personality** and one or more
  **cleanup blocks**. A cleanup block begins with a `cleanup` marker pseudo-inst
  and ends with `cleanupret`.
- A `call` that, if it unwinds, must run cleanups carries `unwinds to %cleanupbb`.
  A `call` with no such clause is asserted `nounwind` at that site (verifier
  cross-checks against callee/`-fexceptions`).
- `setjmp` is an intrinsic call returning twice; the frontend marks values that
  are live across it and the backend treats the `setjmp` call as a control-flow
  join with conservative clobbering (details in `07-backend.md`). CMIR just needs
  the `@cm.setjmp`/`@cm.longjmp` intrinsics plus the `returns_twice` attribute.
- DWARF EH tables (CFI, LSDA) are **emitted by the backend** from this minimal
  structure; CMIR carries the *region/cleanup* structure, not the tables.

```
define i32 @f() personality ptr @cm.personality.c {
entry:
  %x = call ptr @open()
  call void @use(ptr %x) unwinds to %cleanup
  call void @close(ptr %x)
  ret i32 0
cleanup:
  %c = cleanup
  call void @close(ptr %x)
  cleanupret from %c unwind to caller
}
```

For the common no-cleanup case the function has no personality, no cleanup
blocks, and every call is plain — **zero EH machinery**, matching the "minimal,
C-shaped" mandate.

---

## 10. Textual format and round-trip parser

CMIR has a canonical textual form. The hard contract:

> **Round-trip identity.** For any well-formed module `M`,
> `parse(print(M))` is structurally equal to `M`, and
> `print(parse(print(M))) == print(M)` **byte-for-byte**.

This is what makes golden tests and `--debug-cmir` dumps trustworthy, and it
directly serves the determinism contract (`DECISIONS.md` §"Determinism
contract"). The textual form is the *human-facing and golden-test* form; the LTO
on-disk form is a separate binary container owned by `08-formats-binutils.md`
that must satisfy the same logical round-trip.

### 10.1 Header

```
; cmir 1                      ; version line; parser rejects unknown major
target triple = "x86_64-unknown-linux-gnu"
target datalayout = "e-m:e-p:64:64-i64:64-f80:128-n8:16:32:64-S128"
module assumptions = { strict-aliasing=off, strict-overflow=off, finite-math=off,
                       signed-zeros=on, trapping-math=on }   ; the -f flag snapshot (§12)
```

### 10.2 Lexical and structural rules (for determinism)

- Local value names: `%name` or `%N` (unnamed → numbered). **Unnamed values are
  printed with densely renumbered indices in definition order**, so renaming
  never perturbs the golden file beyond the local change.
- Global names: `@name`. Block labels: `name:` / referenced as `label %name`.
- Comments: `;` to end of line. The printer emits a fixed, minimal set of
  comments (or none in `--cmir-canonical` mode) so comments never break
  round-trip.
- One instruction per line. Fixed single-space token separation. No trailing
  whitespace. `\n` line endings only.
- Collections that have no inherent order (e.g. attribute groups, metadata
  nodes, struct field lists are *ordered*; but attribute *sets*) are printed in a
  **fixed canonical order** (attributes alphabetized by a fixed key; metadata
  numbered in first-use order). No hash iteration ever (`DECISIONS.md`).
- Metadata is printed as numbered nodes `!N = !{…}` in first-reference order;
  references inline as `!N`.

### 10.3 Parser

The parser is a hand-written recursive-descent + table parser producing the same
`cm_module` the builder API produces, with **full diagnostics** (caret, location,
fix-it hints) consistent with `03-diagnostics.md` — a malformed `.cmir` file is
diagnosed, not crashed on. After parsing, the verifier (§11) always runs. The
parser is total: every byte sequence either parses to a module or yields a
diagnostic.

```c
typedef struct cm_ir_parse_result {
    cm_module *module;          // null on failure
    // Diagnostics are owned by 03-diagnostics.md: `cm_diag` is the record type
    // (03 §4); collection uses 03's `cm_collect_sink` (03 §5.3). This is that
    // sink's buffered array of records.
    const cm_diag *diags;       // collected records (03 §4)
    size_t         diag_count;
} cm_ir_parse_result;

cm_ir_parse_result cm_ir_parse(cm_arena *a, cm_source_buffer src);
void cm_ir_print(cm_module *m, cm_writer *w, cm_ir_print_opts opts);
```

`cm_ir_print_opts` selects phi-vs-blockparam spelling (default: phi), comment
verbosity (default: canonical/minimal), and is otherwise fixed. The printer uses
the deterministic writer from `02-support-and-determinism.md` (no locale-
dependent float formatting; hex floats per §10.4).

### 10.4 Float printing

All FP constants print as exact hex bit patterns:
`f32`/`f64` → `0x` + 64-bit hex of the value (f32 zero-extended per a fixed
rule), `f80` → `0xK` + 80-bit, `f128`/`f16`/`bf16` → `0xH`/`0xL`/`0xM`-tagged
forms. This guarantees bit-identical round trips for NaNs, signed zeros, and
denormals. (A decimal *annotation* may be emitted as a trailing comment in
verbose mode only, never in canonical mode.)

### 10.5 Worked example (round-trips identically)

```
; cmir 1
target triple = "aarch64-unknown-linux-gnu"
target datalayout = "e-m:e-i64:64-i128:128-n32:64-S128"
module assumptions = { strict-aliasing=on, strict-overflow=on }

@.str = private constant [4 x i8] c"hi\0a\00", align 1

define i32 @sum(ptr noalias nocapture readonly %a, i64 %n) {
entry:
  %is0 = icmp eq i64 %n, 0
  br i1 %is0, label %done, label %loop

loop:
  %i   = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %acc = phi i32 [ 0, %entry ], [ %acc.next, %loop ]
  %p   = getelementptr i32, ptr %a, i64 %i
  %v   = load i32, ptr %p, align 4, !tbaa !0
  %acc.next = add nsw i32 %acc, %v
  %i.next   = add nuw nsw i64 %i, 1
  %cont     = icmp ult i64 %i.next, %n
  br i1 %cont, label %loop, label %done

done:
  %r = phi i32 [ 0, %entry ], [ %acc.next, %loop ]
  ret i32 %r
}

!0 = !{ !1, !1, i64 0 }        ; tbaa: access type "int"
!1 = !{ !"int", !2, i64 0 }
!2 = !{ !"omnipotent char", !3, i64 0 }
!3 = !{ !"cm tbaa root" }
```

Note the `nsw` on the accumulator add and the `!tbaa` on the load appear
*because* `strict-overflow=on` and `strict-aliasing=on` in this module's
assumption set. Compile the same source at `-O0` and those flags/metadata are
absent (§12).

---

## 11. The verifier

The verifier is first-class (lead axis). It runs: after frontend lowering, after
each optimizer pass (at least in `--verify-each`/debug builds, always at pass-
pipeline boundaries), after textual parse, and before backend handoff. A
malformed module is a **hard error with a precise diagnostic**, never a warning.

```c
typedef struct cm_verify_result {
    bool ok;
    // `cm_diag` record type owned by 03-diagnostics.md (03 §4); collected via
    // 03's `cm_collect_sink` (03 §5.3). Each malformedness is a record w/ location.
    const cm_diag *diags;       // collected records (03 §4)
    size_t         diag_count;
} cm_verify_result;

cm_verify_result cm_ir_verify(cm_module *m, cm_verify_level lvl);
```

`cm_verify_level`: `CM_VERIFY_FAST` (structural, cheap; default per-pass) and
`CM_VERIFY_FULL` (adds dominance recomputation, type-table consistency, metadata
schema checks; default at boundaries).

### 11.1 Type/structural rules

- Every value's type is well-formed and interned in *this* module's table.
- Operand arities and types match the opcode's signature (e.g. `add` operands and
  result share one integer/vector type; `icmp` result is `i1`/`<N x i1>`;
  `gep` indices into structs are constant; `bitcast` preserves size and ptr-ness;
  `trunc`/`ext` respect width ordering).
- `ret` type matches the function result type. `call` arg/return types match the
  callee function type (arity exact unless variadic; variadic extra args allowed).
- **`f80` is target-conditional (NORMATIVE).** The `f80` type is legal **only when
  the module triple is x86-family**. The verifier **rejects any use of `f80` under
  a non-x86 triple** as a hard error (ill-formed module). On x86-family targets
  `long double` maps to `f80`; on all other targets (e.g. arm64/AArch64, where
  `long double` is IEEE binary128) `long double` maps to `f128` and `f80` must not
  appear. This is the single owner of this rule; `07-backend.md` (§7.2/§7.3) and
  `10-libc-runtime.md` cite it.

### 11.2 Block / terminator rules

- Each block has exactly one terminator, as its last instruction, and no
  terminator elsewhere.
- All branch/switch/`indirectbr`/`callbr` targets are blocks of *this* function.
- `switch` case constants are unique and typed `iN` matching the condition.
- The entry block is not a branch target (no predecessors).
- Every block is reachable from entry (unreachable blocks are an error in
  `FULL`; the frontend/optimizer must delete them — keeps determinism and avoids
  dead phi inputs). *Alternatively* unreachable blocks may be tolerated but must
  carry consistent phi inputs; we choose **error in FULL** for cleanliness.

### 11.3 SSA / dominance rules

As enumerated in §6.1: single definition; every use dominated by its def (phi
uses checked at predecessor block ends); phi arity == predecessor count with
unique predecessors; no use-without-def-on-path.

### 11.4 Memory / atomics rules

- `load`/`store` alignment is a power of two ≥ 1.
- Atomic load/store type is an integer/pointer/float of a legal atomic width;
  ordering is valid for the op (e.g. atomic `store` may not be `acquire`;
  `cmpxchg` fail-ordering not stronger than success).
- `alloca` count, if present, is integer-typed.

### 11.5 EH rules

- `unwinds to` targets a cleanup block; a function with any `unwinds to` declares
  a personality.
- `cleanupret` only in cleanup blocks; cleanup blocks begin with a `cleanup`
  marker.
- No `invoke`/`landingpad`/`resume` opcodes exist to check — their *absence* is a
  structural property, not a verifier rule.

### 11.6 UB-assumption consistency rules (§12 cross-check)

- An instruction may not carry a UB-exploiting flag whose governing assumption is
  *off* in the effective (function-overridden, §12.3) assumption set — e.g. `nsw`
  with `strict-overflow=off` is **malformed**. This makes the IR self-describing:
  you cannot smuggle in a UB assumption the flags didn't authorize.
- `!tbaa` present implies `strict-aliasing` on (§8.3). Verifier checks the
  implication.
- Fast-math flags present imply the corresponding finite-math/assoc/etc.
  assumption on.

This rule (11.6) is the linchpin that makes §12's model enforceable rather than
advisory.

---

## 12. The flag-gated UB-assumption model

This section operationalizes `DECISIONS.md` §"UB / optimization policy": UB
exploitation is not a fixed philosophy; each exploiting fact is an individually
toggleable `-f…` flag; `-O` only sets defaults; every transform is tagged to the
assumption it needs.

### 12.1 The assumption set

A fixed enumeration of *assumption bits*, each corresponding to a `-f…`/`-fno-…`
flag pair:

```c
typedef enum cm_ub_assumption : uint32_t {
    CM_UB_STRICT_OVERFLOW   = 1u << 0,  // -fstrict-overflow:   signed overflow is UB → nsw allowed
    CM_UB_STRICT_ALIASING   = 1u << 1,  // -fstrict-aliasing:   type-based no-alias → !tbaa usable
    CM_UB_FINITE_MATH       = 1u << 2,  // -ffinite-math-only:  no NaN/Inf → fast-math nnan/ninf
    CM_UB_ASSOC_MATH        = 1u << 3,  // -fassociative-math
    CM_UB_RECIP_MATH        = 1u << 4,  // -freciprocal-math
    CM_UB_NO_SIGNED_ZEROS   = 1u << 5,  // -fno-signed-zeros
    CM_UB_NO_TRAPPING_MATH  = 1u << 6,  // -fno-trapping-math
    CM_UB_STRICT_RESTRICT   = 1u << 7,  // -frestrict / restrict honored as no-alias
    CM_UB_STRICT_ENUMS      = 1u << 8,  // values outside enum range are UB
    CM_UB_STRICT_BOOL       = 1u << 9,  // _Bool other than 0/1 is UB
    CM_UB_NULL_UB           = 1u << 10, // dereferencing/arith on null is UB (delete null checks after deref)
    CM_UB_PTR_OVERFLOW      = 1u << 11, // -fstrict-pointer-overflow: gep inbounds exploitable
    CM_UB_FLOAT_CAST_OVF    = 1u << 12, // -fstrict-float-cast-overflow
    CM_UB_INFINITE_LOOPS_UB = 1u << 13, // forward-progress: side-effect-free infinite loops are UB
    CM_UB_DELETE_NULL_DEREF = 1u << 14, // -fdelete-null-pointer-checks
    CM_UB_NO_STRICT_ALIGN_VIOL = 1u << 15, // -fno-misaligned-access: no under-aligned accesses
    CM_UB_DEFINED_OOB_NONE  = 1u << 16, // no out-of-bounds accesses (enables some hoists)
    CM_UB_INT_DIV_NONNEG_OK = 1u << 17, // INT_MIN/-1 etc. not exploited unless set
    CM_UB_NO_SIGNALING_NAN  = 1u << 18, // -fno-signaling-nans
    CM_UB_NO_OBJECT_LIFETIME_UB = 1u << 19, // pointer-provenance / lifetime rules hold
    // … extended as needed; stable numbering, never renumbered (determinism).
} cm_ub_assumption;

// `cm_ub_assumption` is the SINGLE, canonical assumption enum for the whole
// toolchain. Because the set is serialized into the module (§10.1) and round-
// tripped, this doc owns it and the numbering is stable forever. The optimizer
// (`06-optimizer.md` §5.1) and the driver consume this enum by include; no other
// doc defines a parallel assumption enum. (The earlier `cm_assume_id` naming in
// `06` is retired in favor of these `CM_UB_*` members.)

typedef struct cm_ub_set { uint32_t bits; } cm_ub_set;   // (widen to bitset if >32 grow)
```

The numbering is **stable forever** (new bits append) so the textual snapshot is
reproducible across versions.

### 12.2 Where the set lives

- **Module level:** the `module assumptions = { … }` line (§10.1) records the
  baseline, derived from the driver's resolved `-f` flags at the chosen `-O`.
- **Function level:** a function may *narrow or override* the module set via a
  per-function attribute (e.g. `#pragma GCC optimize`, `__attribute__((optimize))`,
  or per-TU LTO merges where functions came from differently-flagged TUs). Stored
  on `cm_func`. The **effective set** for an instruction is the function's set.
- **Instruction level:** the exploiting *fact* is the flag on the instruction
  (`nsw`, `inbounds`, fast-math, `!tbaa`, …). Its presence is only legal if the
  effective set authorizes it (verifier rule 11.6).

```c
cm_ub_set  cm_module_assumptions(const cm_module *m);
cm_ub_set  cm_func_assumptions(const cm_func *f);   // effective, after override
bool       cm_ub_has(cm_ub_set s, cm_ub_assumption a);
```

### 12.3 How `-O` levels set defaults

Per the brief, `-O` sets defaults only (the user's explicit `-f…` always wins).
The **authoritative `-O`→assumption-default table is owned by `06-optimizer.md`
§9.1**; `cmcc`-the-driver resolves `-O` to a `cm_ub_set` per that table. This doc
does **not** maintain a parallel table (the previous duplicate has been removed
to avoid divergence). The IR-side contract is only that the resolved set is baked
into the module (§12.2) and that **`-O0` weaponizes nothing** — predictable and
debuggable, exactly as the brief mandates.

### 12.4 How the frontend emits gated facts

For each potentially-UB construct, the frontend consults the effective set:

```
signed a + b:
    if STRICT_OVERFLOW:  %r = add nsw iN %a, %b      ; overflow → poison, exploitable
    else:                %r = add iN %a, %b          ; defined wraparound (two's complement)

load through int* (effective type int):
    if STRICT_ALIASING:  %v = load i32, ptr %p, !tbaa !int
    else:                %v = load i32, ptr %p       ; no tbaa ⇒ may-alias everything

a/b in -Ofast float:
    if FINITE_MATH|ASSOC: %r = fadd fast f64 %a, %b
    else:                 %r = fadd f64 %a, %b        ; strict IEEE
```

So **the same source produces different IR at different `-O`/`-f`**, and the IR
*itself* records which assumptions are live. There is no separate side channel.

### 12.5 How the optimizer consumes them (contract for 06)

`06-optimizer.md` passes MUST predicate UB-exploiting transforms on the relevant
bit and/or the instruction flag, never on raw UB:

- A pass that turns `i*4/4` → `i` (assuming no signed overflow) requires either an
  `nsw` on the operations *or* `cm_ub_has(set, CM_UB_STRICT_OVERFLOW)`.
- A pass that removes a redundant load across a store requires the alias analysis
  to prove no-alias, and alias analysis may only consult `!tbaa` if
  `STRICT_ALIASING` is set (guaranteed by the "tbaa present ⇒ flag on" invariant,
  §8.3/§11.6).
- A pass that deletes a null check after a dereference requires
  `CM_UB_DELETE_NULL_DEREF`.
- `poison` propagation: an instruction with a `poison` operand yields `poison`
  (per opcode rules); a side-effecting use of `poison` (e.g. `store` of `poison`,
  branch on `poison`, `noundef` arg = `poison`) is immediate UB and may be folded
  to `unreachable` **only** where the responsible assumption authorizes it.

This makes every aggressive transform auditable: `--debug-cmir-ub` can print,
per transform, the assumption bit/flag it relied on.

### 12.6 `-Ofast` and friends

`-Ofast` = `-O3` + the full math relaxation set + value-changing assumptions.
**By default it turns ON the complete assumption set — every bit in the
authoritative `-O`→default table (`06-optimizer.md` §9.1), with none left OFF at
`-Ofast`** — including `FINITE_MATH/ASSOC/RECIP/NO_SIGNED_ZEROS/
NO_TRAPPING_MATH`; this is "exploit UB to the hilt" (`DECISIONS.md`). Even so,
each is an individual `-fno-…`-overridable bit, so a user can dial any single
relaxation back off without leaving `-Ofast`, preserving the brief's
"individually toggleable" mandate. (The `-O`→default table is owned by `06` §9.1;
this section states the `-Ofast` contract precisely and defers the table to it.)

---

## 13. Public API surface (summary sketch)

```c
// ----- module / target -----
cm_module *cm_module_new(cm_arena *a, const char *triple, const char *datalayout,
                         cm_ub_set assumptions);
void       cm_module_free(cm_module *m);

// ----- builders (IRBuilder-style, insertion-point based) -----
typedef struct cm_builder cm_builder;
cm_builder *cm_builder_new(cm_func *f);
void        cm_builder_set_insert(cm_builder *b, cm_block *bb /*at end*/);

cm_value *cm_build_add (cm_builder *b, cm_value *x, cm_value *y, uint32_t flags); // CM_FLAG_NSW|NUW
cm_value *cm_build_load(cm_builder *b, const cm_type *t, cm_value *p,
                        uint32_t align, uint32_t flags, cm_md *tbaa /*nullable*/);
void      cm_build_store(cm_builder *b, cm_value *v, cm_value *p,
                         uint32_t align, uint32_t flags, cm_md *tbaa);
cm_value *cm_build_gep (cm_builder *b, const cm_type *elt, cm_value *base,
                        const cm_value *const *idx, uint32_t nidx, uint32_t flags);
cm_value *cm_build_call(cm_builder *b, const cm_type *fnty, cm_value *callee,
                        const cm_value *const *args, uint32_t nargs,
                        cm_block *unwind_to /*nullable*/);
void      cm_build_condbr(cm_builder *b, cm_value *cond, cm_block *t, cm_block *f);
// … one per opcode; all assert verifier-relevant preconditions in debug builds.

// ----- I/O -----
cm_ir_parse_result cm_ir_parse(cm_arena *a, cm_source_buffer src);
void               cm_ir_print(cm_module *m, cm_writer *w, cm_ir_print_opts opts);
cm_verify_result   cm_ir_verify(cm_module *m, cm_verify_level lvl);
```

All allocation is arena-based (see `02-support-and-determinism.md`); CMIR objects
do not own heap memory individually and are freed by arena reset. Containers used
internally are the deterministic, non-hash-ordered ones from libcm_support.

---

## 14. Interfaces to other components

| Peer | Direction | Contract |
|------|-----------|----------|
| `04-frontend.md` | produces CMIR | lowers typed AST → CMIR; sets per-module/func assumptions; emits gated flags/metadata; supplies debug locations |
| `06-optimizer.md` | mutates CMIR | runs passes; must predicate on §12 bits; re-verify each pass; preserves SSA |
| `07-backend.md` | consumes CMIR | native + LLVM emitters; legalizes `iN`, lowers calls/ABI, GEP→addressing, EH structure→DWARF CFI/LSDA, intrinsics→insns/libcalls |
| `08-formats-binutils.md` | serializes CMIR | binary CMIR-in-CMO container for LTO; must satisfy the same logical round-trip as the text form |
| `03-diagnostics.md` | reports | verifier + parser diagnostics use the shared diag/source-manager spine |
| `02-support-and-determinism.md` | underpins | arenas, deterministic writers/containers, `SOURCE_DATE_EPOCH` |
| `10-libc-runtime.md` | runtime | EH personality, unwinder, builtin lowering targets referenced by intrinsics |

The **LLVM-IR emitter** (behind `CM_WITH_LLVM`) is a *translation out of* CMIR
into LLVM IR; CMIR never depends on LLVM types. Because CMIR is intentionally
LLVM-shaped (opaque ptr, poison/undef, nsw/nuw, fast-math, tbaa), this mapping is
close to mechanical, but is owned by `07-backend.md`, not this doc.

---

## 15. Failure modes

| Failure | Detection | Response |
|---------|-----------|----------|
| Malformed IR from frontend bug | verifier at lowering boundary | hard error w/ diagnostic; abort compile (no codegen) |
| Pass produces invalid IR | `--verify-each` / boundary verify | hard error naming the pass; deterministic |
| Textual IR with syntax error | parser | diagnostic (caret/loc); no module produced |
| Textual IR well-formed-syntax but invalid | parser → verifier | verifier diagnostic |
| UB flag without authorizing assumption | verifier rule 11.6 | malformed → error |
| Version-mismatched `.cmir` | header check (§10.1) | rejected with clear "produced by cmir vN, this tool speaks vM" |
| Non-round-tripping print | golden test in CI | CI failure; treated as a printer/parser bug |
| Type-table corruption / cross-module type | verifier FULL | error |
| Determinism regression (output varies) | hash-compare in CI; stage2≡stage3 gate | CI failure |

CMIR has **no "best effort" path**: an invalid module never reaches the backend.

---

## 16. Testing approach (this component)

Per the lead axis and determinism contract:

1. **Round-trip golden tests.** A corpus of `.cmir` files; assert
   `print(parse(f)) == f` byte-for-byte. Crucial for f80/NaN/denormal floats,
   metadata numbering, unnamed-value renumbering, attribute ordering.
2. **Builder→print golden tests.** Construct modules via the C API; compare
   printed output to checked-in goldens (regenerated by an explicit `--update`
   step, never silently).
3. **Verifier positive/negative suite.** A catalogue of *deliberately malformed*
   modules (each violating exactly one rule from §11), asserting the precise
   diagnostic. And a corpus of valid modules that must pass.
4. **Fuzzing.** (a) Structured fuzz of the parser (must never crash; total
   function). (b) A random *valid-IR generator* feeding verify→print→parse→
   verify→print and asserting fixpoint + verifier-clean. (c) Mutation fuzzing
   that flips bits in valid IR and asserts the verifier rejects or accepts
   consistently. Integrated with the sanitizer/fuzz strategy in
   `11-build-and-test.md`.
5. **UB-model tests.** For representative C snippets, assert that lowering at
   `-O0` vs `-O2` vs `-Ofast` produces IR with/without the expected
   `nsw`/`!tbaa`/fast-math, and that the verifier rejects mismatched
   flag/assumption combinations (rule 11.6).
6. **Determinism tests.** Same module printed on x86-64 and arm64 dev hosts →
   identical bytes; honor `SOURCE_DATE_EPOCH`; no address/timestamp leakage.
7. **Cross-checks with the optimizer** (`06`): after each pass on the corpus,
   `cm_ir_verify(FULL)` must pass; differential print before/after aids golden
   review.

Coverage target: every opcode, every flag, every verifier rule, every assumption
bit exercised by at least one positive and one negative test.

---

## 17. Open questions

> **RESOLVED.** Every item below is adjudicated with a binding ruling in [`13-resolutions.md`](13-resolutions.md). The text is retained for rationale/traceability; where an item says "needs a decision / confirm / needs owner," read it as **decided in `13`** — consult that doc for the ruling.

These are points where this spec touches a boundary the brief does not fully
pin down, or where a tension should be reviewed by the consistency critic — not
silent divergences:

1. **Default `-O2` strict-aliasing.** The brief says "`-fstrict-*` mostly opt-in"
   at `-O1/-O2`, but gcc enables `-fstrict-aliasing` at `-O2`. The authoritative
   default table (`06-optimizer.md` §9.1) picks the gcc-compatible "on at `-O2`"
   reading; the IR is agnostic either way.
2. **Ownership of the default `-O→-f` table.** RESOLVED: the authoritative
   `-O`→assumption-default table is owned by `06-optimizer.md` §9.1 (driver
   resolution is specified there); this doc references it and keeps no parallel
   table.
3. **Canonical phi vs block-param print form.** §6 chooses *internal* block
   params but *printed* phis for familiarity/golden stability. This is a defensible
   call but is a divergence from "one representation"; confirm `06`/`07` are happy
   consuming block params internally while goldens show phis.
4. **`f80` on arm64. — RESOLVED (now normative, §11.1).** `f80` is a
   target-conditional type, legal only under an x86-family triple; the verifier
   **rejects** `f80` under a non-x86 triple, and `long double` maps to `f80` on
   x86-family and `f128` elsewhere (arm64 = IEEE binary128). This is no longer an
   open question — see the normative rule in §11.1 (cited by `07` §7.2/§7.3 and
   `10`).
5. **CMIR text vs binary container parity.** §10 promises text round-trip; the
   binary LTO container is owned by `08-formats-binutils.md`. We assert both must
   round-trip the same *logical* module, but the byte-identity contract is only
   defined per-format. Confirm `08` adopts the same logical model and version
   tagging.
6. **Forward-progress / infinite-loop UB default.** §12.3 turns
   `INFINITE_LOOPS_UB` on at `-O2+` (C11/C++-style forward progress). C11 §6.8.5p6
   makes side-effect-free loops with non-constant controls potentially
   non-terminating-assumable; confirm this matches the conformance posture in
   `00-charter.md`/`04-frontend.md` and that `-O0` keeping it off is sufficient
   for debuggability.
7. **SEH funclet extension.** §9 defers MSVC SEH to a later milestone but notes a
   funclet/cleanup extension will be needed. Flag that this *will* add opcodes/
   structure to CMIR later, which is acceptable under "self-compatible only" but
   should be acknowledged in the roadmap (`12-roadmap.md`).
```
