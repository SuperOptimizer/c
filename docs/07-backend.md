# 07 — Backend: interface, native codegen, ABI, debug info

> Scope: the abstract backend interface; the native code generator
> (instruction selection, register allocation, frame layout, prologue/
> epilogue); the dual asm path (integrated object emitter vs. `-S` text);
> target/ABI descriptors for **x86-64 SysV** and **arm64 AAPCS**, co-equal,
> from day one; inline asm threading; and debug info (DWARF line tables +
> minimal EH). The optional LLVM-IR emitter is described only as *another
> implementation of the same backend interface*, gated by `CM_WITH_LLVM`.
>
> This document consumes CMIR as defined in `05-cmir.md`, runs after the
> optimizer in `06-optimizer.md`, emits objects through `libcm_object`
> (`08-formats-binutils.md`), and produces text assembly consumed by `cmas`
> (`09-as-ld-loader.md`). Object-file **byte layout** is owned by `08`; this
> doc stops at the relocation/section/symbol *requests* the backend makes.
> Builtins and the unwinder runtime live in `10-libc-runtime.md`.

---

## 1. Purpose and position in the pipeline

The backend lowers verified, optimized CMIR for a chosen target into one of:

1. a **relocatable object** (default fast path; ELF/CMO via `libcm_object`); or
2. **text assembly** (`-S`; a `.s` file that `cmas` re-assembles); or
3. **LLVM IR text/bitcode** (`-emit-llvm`, only when built `CM_WITH_LLVM`).

```
            05-cmir            06-optimizer                07-backend (this doc)
  ┌────────────────────┐   ┌──────────────┐   ┌──────────────────────────────────────┐
  │ CMIR (SSA, C-shaped│   │ pass manager │   │  backend interface  cm_backend_vtbl   │
  │  verified module)  │──▶│  -O passes   │──▶│   ├─ native  ──┐                       │
  └────────────────────┘   └──────────────┘   │   └─ llvm (opt)│                       │
                                              │                ▼                       │
                                              │   isel ▶ regalloc ▶ frame ▶ emit       │
                                              └───────┬──────────────────┬─────────────┘
                                                      │ default          │ -S
                                                      ▼                  ▼
                                            libcm_object (08)        text .s ──▶ cmas (09)
```

The backend is the last stage that sees a CMIR module. By the determinism
contract (DECISIONS "Determinism contract"), every choice it makes —
register assignment, spill placement, block ordering, symbol/relocation
ordering — must be a deterministic function of the input plus the target
descriptor. No hash-ordered iteration, no addresses, no timestamps. See §13.

Per the lead axis (DECISIONS "Lead axis"), the backend is introspectable at
every sub-stage: `--debug-isel`, `--debug-regalloc`, `--debug-frame`,
`--debug-mc`, plus a stage-boundary **verifier** on Machine IR (§3.6, §12).

---

## 2. The abstract backend interface

### 2.1 Design goal: x86-64 and arm64 are co-equal

DECISIONS mandates both targets "from day one (co-equal — forces clean target
abstraction)". The interface is therefore designed so that **no target is the
default in the type system**. There is exactly one `cm_backend_vtbl`; x86-64
and arm64 are two registrations of it. A reviewer can grep for any target name
in shared code and should find it only in target subdirectories and in the
registry — never in the pipeline driver.

The backend is selected by a **target descriptor** (§7), not by `#ifdef`.
Cross compilation is the normal case: the host running `cmcc` is independent
of the descriptor chosen.

### 2.2 The vtable (C23 sketch)

```c
// include/cm/backend.h   (illustrative — no implementation exists yet)
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

typedef struct cm_module      cm_module;       // CMIR module (05-cmir.md)
typedef struct cm_target_desc cm_target_desc;  // §7
typedef struct cm_diag_engine cm_diag_engine;  // 03-diagnostics.md
typedef struct cm_arena       cm_arena;        // 02-support
typedef struct cm_obj_writer  cm_obj_writer;   // libcm_object (08)
typedef struct cm_outstream   cm_outstream;    // deterministic I/O (02)

typedef enum cm_emit_kind {
    CM_EMIT_OBJECT,   // integrated emitter -> cm_obj_writer (default)
    CM_EMIT_ASM_TEXT, // -S -> textual .s
    CM_EMIT_LLVM_IR,  // -emit-llvm (CM_WITH_LLVM only)
} cm_emit_kind;

typedef enum cm_regalloc_kind {
    CM_RA_LINEAR_SCAN,   // default at -O0/-O1
    CM_RA_GRAPH_COLOR,   // default at -O2+
} cm_regalloc_kind;

typedef struct cm_codegen_opts {
    int               opt_level;       // 0..3, plus Os/Oz encoded in flags
    bool              size_opt;        // -Os/-Oz
    cm_regalloc_kind  regalloc;        // overridable via -mregalloc=
    bool             debug_info;       // -g : emit DWARF (§11)
    bool             frame_pointer;    // -fno-omit-frame-pointer etc.
    bool             unwind_tables;    // -funwind-tables / cleanup/sjlj need
    uint32_t         debug_mask;       // --debug-isel/regalloc/frame/mc bits
    // UB/codegen assumption flags are read from CMIR attrs + opts (06)
} cm_codegen_opts;

typedef struct cm_codegen_sink {
    cm_emit_kind   kind;
    cm_obj_writer *obj;   // when kind==CM_EMIT_OBJECT
    cm_outstream  *text;  // when kind==CM_EMIT_ASM_TEXT or CM_EMIT_LLVM_IR
} cm_codegen_sink;

// Status is the canonical `cm_status` owned by `02-support-and-determinism.md`
// §5.1 (`CM_OK = 0`, `CM_ERR_*`); the backend does not define its own result enum.

typedef struct cm_backend_vtbl {
    const char *name;                 // "x86_64", "aarch64", "llvm"
    bool (*accepts)(const cm_target_desc *t);   // can this backend target t?

    // Lower one verified, optimized CMIR module to the sink.
    cm_status (*emit_module)(
        const struct cm_backend_vtbl *self,
        cm_module                    *m,        // consumed read-only
        const cm_target_desc         *target,
        const cm_codegen_opts        *opts,
        cm_codegen_sink              *sink,
        cm_diag_engine               *diag,
        cm_arena                     *arena);   // per-module scratch
} cm_backend_vtbl;

// Registry (deterministic, array-backed; no hashing).
const cm_backend_vtbl *cm_backend_select(const cm_target_desc *t,
                                         cm_emit_kind kind,
                                         cm_diag_engine *diag);
```

Notes:

- `emit_module` is the **only** entry point. Everything below (isel, regalloc,
  frame, MC) is private to a backend. The native and LLVM backends share this
  one signature; the driver in `cmcc` never branches on target.
- The CMIR module is treated as **read-only**. The backend builds its own
  Machine IR (§3) in `arena`; it never mutates CMIR. This keeps `-S`,
  `-emit-llvm`, and object emission re-runnable from the same module and keeps
  the IR verifier's guarantees intact.
- `accepts` lets the registry reject impossible pairings (e.g. the LLVM
  backend on a target LLVM was not built with) with a clean diagnostic rather
  than a crash.

### 2.3 The LLVM-IR emitter as a peer implementation

When built with `CM_WITH_LLVM`, a third `cm_backend_vtbl` named `"llvm"` is
registered. It implements `emit_module` by **translating CMIR to LLVM IR text
or bitcode** and writing it to `sink->text` (`-emit-llvm`), or by feeding it
to the in-process LLVM codegen when an object is requested. Critically:

- The native path **never links against LLVM** and never requires it to build
  or run (DECISIONS "Architecture posture"). `CM_WITH_LLVM` is a pure addition.
- The CMIR→LLVM translation is a *lowering*, not a dependency of CMIR's
  semantics. Because CMIR is "C-shaped" (no invoke/landingpad as core
  concepts), the mapping to LLVM is mostly mechanical; `cleanup`/`sjlj` EH
  lowers to LLVM's `funclet`-free DWARF model. The exact mapping table is an
  appendix to keep this doc's spine target-native.
- The LLVM emitter is primarily a **differential oracle** for the native
  backend (cross-check object output / run results), not a shipping default.

---

## 3. Native pipeline overview and the Machine IR (MIR)

The native backend lowers CMIR through a small, explicit Machine IR rather
than rewriting CMIR in place. MIR is a per-function, per-target lowered form:
a list of **machine basic blocks** holding **machine instructions** whose
operands are **virtual or physical registers**, immediates, frame slots, and
symbol references.

```
CMIR func ─▶ [isel] ─▶ MIR (vregs)
                       ─▶ [regalloc] ─▶ MIR (pregs + spills)
                       ─▶ [frame/PEI] ─▶ MIR (final frame, prologue/epilogue)
                       ─▶ [emit] ─▶ object bytes  OR  text asm
```

### 3.1 MIR data structures (C23 sketch)

```c
typedef uint32_t cm_vreg;     // virtual register id, dense, deterministic
typedef int32_t  cm_preg;     // physical register id (target enum); -1 = none

typedef enum cm_mop_kind {
    CM_MOP_REG,        // virtual or physical register (see is_phys)
    CM_MOP_IMM,        // integer immediate
    CM_MOP_FRAME,      // frame index (stack slot, resolved by PEI)
    CM_MOP_GLOBAL,     // symbol + addend (relocatable)
    CM_MOP_BLOCK,      // branch target (machine block id)
    CM_MOP_REGMASK,    // clobber set for calls
} cm_mop_kind;

typedef struct cm_mop {
    cm_mop_kind kind;
    bool        is_def;      // operand is a definition (write)
    bool        is_phys;     // REG: physical vs virtual
    bool        is_kill;     // last use of this vreg (regalloc liveness)
    uint8_t     subreg;      // sub-register index (e.g. 32-bit view of 64)
    union {
        struct { uint32_t reg; uint8_t rclass; } r;  // vreg or preg + class
        int64_t  imm;
        int32_t  frame_index;
        struct { uint32_t sym; int64_t addend; } g;
        uint32_t block;
        const uint64_t *regmask;   // bitset over physregs
    };
} cm_mop;

typedef struct cm_minst {
    uint16_t opcode;         // target opcode (e.g. X86_ADD64rr / A64_ADDxxx)
    uint16_t flags;          // CM_MIF_* (mayLoad, mayStore, isCall, isTerm…)
    uint16_t n_ops;
    cm_mop  *ops;            // defs first, then uses, by convention
    uint32_t loc;            // source location id for DWARF line table (§11)
} cm_minst;

typedef struct cm_mblock {
    uint32_t      id;        // dense, ordering = final layout key
    cm_minst     *insts; size_t n_insts;
    uint32_t     *succs; size_t n_succs;   // CFG successors
    uint32_t     *preds; size_t n_preds;
    // liveness sets filled by regalloc, sorted for determinism
} cm_mblock;

typedef struct cm_mfunc {
    const char  *name;
    cm_mblock   *blocks; size_t n_blocks;  // index order == layout order
    cm_vreg      next_vreg;
    // frame info filled by PEI (§6)
    struct cm_frame_info *frame;
    const cm_target_desc *target;
} cm_mfunc;
```

Target opcodes live in a per-target table (`InstrDesc`) describing operand
counts, register-class constraints, side-effect flags, and how each lowers to
encoded bytes / asm text. The table is the single source of truth for both the
integrated emitter and the `-S` printer (§5), guaranteeing the two paths
cannot drift.

### 3.2 Why a separate MIR (not in-place CMIR rewriting)

- CMIR stays SSA and verifiable; the backend can re-run from it.
- Two-phase lowering (CMIR→MIR vregs, then regalloc) cleanly separates
  *instruction selection* from *register allocation*, which is required to
  support **both** allocators (§4) behind one isel.
- MIR carries machine-only concepts (subregs, regmasks, frame indices, flag
  registers) that have no clean CMIR encoding.

### 3.3 Instruction selection (isel)

Strategy: **tree/DAG pattern matching with a deterministic, greedy maximal-
munch tiler**, lowering one CMIR basic block at a time.

1. **Legalization.** Make CMIR operations representable on the target:
   - widen/narrow integer types to legal register widths;
   - expand `_BitInt(N)` and `__int128` per ABI (multi-register or memory; §7);
   - lower CMIR memory ops with the target's addressing modes;
   - expand ops with no native instruction (e.g. 128-bit divide → libcall to
     `__divti3` in `cmrt`, see `10-libc-runtime.md`);
   - lower `unreachable` (C23) to a trap or to nothing per opt level.
2. **Selection.** Walk the legalized block bottom-up; match the largest
   pattern from the target's pattern table at each root, emit MIR with fresh
   vregs. Ties broken by a fixed pattern priority (lower table index wins) —
   deterministic, no cost-model RNG.
3. **Calling-convention lowering** (§7): place arguments in registers/stack,
   insert copies to/from physregs at call boundaries and at function entry/
   exit, attach the call's clobber `REGMASK`.
4. **Pseudo-instructions** for sequences resolved later (e.g. `ADJCALLSTACK`,
   `FRAME_SETUP`, large-immediate materialization on arm64).

Isel is split into **target-independent driver** + **target pattern tables**.
Adding RISC-V (DECISIONS "Targets") means a new table + ABI descriptor, not a
new driver.

### 3.4 Flag/condition handling

x86-64 uses EFLAGS; arm64 uses NZCV. Comparisons select into a target compare
+ a branch/`cset`/`csel` that consumes the condition. The condition is modeled
as an implicit physical flag register def/use so the scheduler and regalloc do
not reorder across it. CMIR `icmp`/`fcmp` + branch fuse where legal.

### 3.5 Scheduling

A light, deterministic list scheduler runs post-isel/pre-regalloc only at
`-O2+`: it orders independent instructions to reduce stalls, using a fixed
priority (critical-path length, then original order) to stay reproducible. At
`-O0`/`-O1` instructions keep program order (better debugging, faster compile).

### 3.6 MIR verifier (stage boundary)

Per the lead axis, a verifier runs after isel and again after regalloc:
- every vreg is defined before use and has a consistent register class;
- physreg defs/uses respect `InstrDesc` constraints and regmasks;
- terminators are well-formed (each block ends in exactly the right
  terminator(s); successor lists match);
- frame indices are in range; subreg indices are legal for the class.
A verifier failure is a hard internal error (`CM_ERR_VERIFY` + diagnostic, routed
as an ICE via `CM_ERR_INTERNAL`; per `02` §5.1 and `03` §8.4), never a
silent miscompile.

---

## 4. Register allocation — both linear-scan and graph-coloring

Both allocators are first-class and selectable (`cm_regalloc_kind`,
`-mregalloc=linear|graph`). Defaults: **linear-scan at -O0/-O1** (fast compile,
debuggable), **graph-coloring at -O2+** (better code). Both consume MIR with
vregs and produce MIR with physregs + spill code, and both share the common
liveness and spill-slot infrastructure below.

### 4.1 Shared infrastructure

- **Liveness:** backward dataflow over the MIR CFG computing live-in/live-out
  per block and live ranges per vreg. Sets are stored sorted (vreg id order)
  for determinism.
- **Register classes:** from the target descriptor — e.g. x86-64 `GR8/16/32/64`,
  `XMM`; arm64 `GPR32/64`, `FPR`. Subreg relationships are explicit.
- **Constraints:** fixed physreg requirements come from calling conventions,
  inline-asm constraints (§10), and instructions that pin operands (e.g. x86
  shift count in `cl`, div in `rdx:rax`).
- **Spill slots:** requested as frame indices; PEI (§6) lays them out.
- **Tie-breaking:** any candidate set is iterated in a deterministic order
  (ascending vreg / ascending physreg id). No priority queue keyed on address.

### 4.2 Linear-scan allocator

- Linearize blocks (the final layout order from §3) and number instructions.
- Compute live **intervals** (possibly with holes) per vreg over that
  numbering.
- Sort intervals by start point; sweep, maintaining an *active* set sorted by
  end point. Assign a free physreg of the right class; if none free, **spill**
  the interval with the farthest end point (the one whose value is needed
  latest), tie-broken by vreg id.
- Honor fixed intervals (precolored physregs from CC/inline-asm) by reserving
  those ranges.
- Insert reload before each use and store after each def of a spilled vreg;
  optionally split intervals at block boundaries to avoid whole-program spills.

Properties: near-linear time, predictable, good for `-O0`/`-O1` and large
machine-generated functions.

### 4.3 Graph-coloring allocator (Chaitin–Briggs)

Classic iterative coalescing graph coloring:

```
build ─▶ ┌──────────────────────────────────────────────┐
         │ simplify  (remove low-degree non-move nodes)  │
         │ coalesce  (conservative: Briggs/George)       │◀─┐
         │ freeze    (give up coalescing a move node)    │  │ until
         │ spill?    (optimistic: push high-degree node) │  │ stable
         └──────────────────────────────────────────────┘──┘
select  ─▶ pop stack, assign colors; actual-spill ⇒ rewrite + restart
```

- **Interference graph:** nodes are vregs (+ precolored physregs); an edge
  joins two live ranges that overlap and could be assigned the same physreg.
- **Coalescing:** remove unnecessary copies (esp. the many copies isel inserts
  at CC boundaries and for PHI/SSA destruction) using **conservative**
  coalescing (Briggs or George test) so coalescing never makes a colorable
  graph uncolorable.
- **Spilling:** optimistic spilling with a spill-cost heuristic
  = (use+def frequency, loop-depth weighted) / degree; lowest benefit spilled
  first, ties by vreg id (deterministic). Spill code inserted, then rebuild and
  iterate to a fixpoint.
- **Move-related freezing** prevents coalescing from blocking simplification.

Properties: better allocation quality (fewer spills, fewer copies) at `-O2+`,
at higher compile cost. Used as the default once code quality matters.

### 4.4 SSA destruction / PHI lowering

CMIR is SSA; MIR is not (post-regalloc). PHIs from CMIR are lowered to copies
on predecessor edges during isel (with **critical-edge splitting** where a
predecessor has multiple successors). The resulting copies are exactly what
coalescing later removes. Determinism: edge-copy insertion order follows block
id order.

### 4.5 Cross-allocator invariants

- Identical *observable* results: same target descriptor + same MIR ⇒ both
  allocators produce correct code (may differ in quality/bytes, never in
  semantics). The differential tester (§12) runs the same program through both.
- Both must color *all* fixed/precolored constraints or fail the verifier;
  neither may invent a physreg outside the class.

---

## 5. Dual asm path: integrated emitter (default) vs. `-S` text

DECISIONS "Architecture posture": **integrated object emitter is the default
fast path**; `-S` emits text assembly that feeds `cmas`. Both are driven by the
same per-target `InstrDesc` + a shared **MC (machine code) layer** so they can
never disagree about what an instruction *is*.

```
                       final MIR (physregs, frame resolved)
                              │
                     ┌────────┴─────────┐
        CM_EMIT_OBJECT│                  │CM_EMIT_ASM_TEXT (-S)
                      ▼                  ▼
            ┌──────────────────┐  ┌──────────────────┐
            │ encoder: bytes + │  │ printer: AT&T or │
            │ fixups/relocs    │  │ target asm syntax│
            └────────┬─────────┘  └────────┬─────────┘
                     ▼                      ▼
             cm_obj_writer (08)        cm_outstream .s ─▶ cmas (09)
```

### 5.1 The MC layer

A small abstraction over the unit of emission:

```c
typedef struct cm_mc_inst {
    uint16_t opcode;          // same target opcode space as MIR
    cm_mop  *ops; uint16_t n_ops;   // physregs/imm/symbol(+addend)
    uint32_t loc;             // DWARF line (§11)
} cm_mc_inst;

typedef struct cm_mc_streamer_vtbl {
    void (*emit_label)(void *self, uint32_t sym);
    void (*switch_section)(void *self, uint32_t sect);
    void (*emit_inst)(void *self, const cm_mc_inst *i);
    void (*emit_bytes)(void *self, const void *p, size_t n);
    void (*emit_reloc)(void *self, uint32_t off, uint32_t sym,
                       uint16_t type, int64_t addend);  // request to 08
    void (*emit_cfi)(void *self, const struct cm_cfi_op *op); // §11
    // ... directives: .align, .zero, .quad, symbol attrs, comdat ...
} cm_mc_streamer_vtbl;
```

- **Object streamer:** an implementation of the vtable that encodes
  instructions to bytes via the target encoder, records **fixups**, and resolves
  them either internally (intra-section) or as **relocation requests** handed to
  `libcm_object` (`08`). The backend names the relocation *type* (it knows the
  ABI); `08` owns the on-disk byte encoding of relocations and sections.
- **Asm-text streamer:** the same vtable, printing directives/mnemonics in the
  target's assembly syntax (x86-64: AT&T by default, Intel under `-masm=intel`;
  arm64: standard GNU `as` syntax). The text it emits must round-trip through
  `cmas` to byte-identical output (CI checks this; §12).

### 5.2 Relocations and symbols

The backend emits symbol references as `(symbol, addend, reloc-type)` triples.
It selects ABI-correct relocation types (e.g. x86-64 `R_X86_64_PC32`/`PLT32`/
`GOTPCREL`; arm64 `R_AARCH64_CALL26`/`ADR_PREL_PG_HI21`/`ADD_ABS_LO12_NC`)
based on visibility, PIC mode (`-fPIC`/`-fno-pic`), TLS model, and whether the
target is local. **Symbol table and relocation ordering is sorted by stable key**
(symbol name, then offset) before handoff — load-bearing for determinism. The
exact ELF/CMO bytes are `08`'s job.

---

## 6. Stack frame layout, prologue/epilogue (PEI)

Prologue/Epilogue Insertion runs after regalloc, once all spill slots and
callee-saved registers are known.

### 6.1 Frame info

```c
typedef struct cm_frame_info {
    int32_t  *spill_slots;  size_t n_spill;   // sizes/aligns per index
    uint64_t  callee_saved_mask;              // physregs to save/restore
    int64_t   local_size;                     // CMIR allocas + spills
    int64_t   max_call_arg_size;              // outgoing stack args
    int64_t   frame_size;                     // total, after alignment
    bool      has_vla;                        // dynamic alloca present
    bool      uses_fp;                        // frame pointer required
    int32_t   fp_to_cfa;                      // CFI: FP vs CFA offset
} cm_frame_info;
```

### 6.2 Layout (target-parameterized)

General frame, growing down (both targets grow the stack downward):

```
  higher addr   ┌────────────────────────┐
                │ incoming stack args     │  (caller-allocated)
                │ return address          │  (x86-64: pushed by call)
   CFA ───────▶ ├────────────────────────┤  (canonical frame address)
                │ saved frame pointer     │  (if uses_fp)
   FP ────────▶ ├────────────────────────┤  x86-64: rbp ; arm64: x29
                │ callee-saved registers  │
                │ local variables / VLAs  │
                │ spill slots             │
                │ outgoing stack args     │
   SP ────────▶ └────────────────────────┘  16-byte aligned at call sites
  lower addr
```

- **Alignment:** both SysV x86-64 and AAPCS arm64 require **16-byte SP
  alignment at call sites**; the entry sequence accounts for the return-address
  push (x86-64) so SP is realigned.
- **Frame pointer:** omitted by default at `-O1+` unless `has_vla`,
  `-fno-omit-frame-pointer`, `-g` policy, or unwinding needs it; on arm64 the
  FP/LR pair (`x29/x30`) is conventionally maintained for unwinding.
- **Red zone:** x86-64 SysV permits a 128-byte red zone below SP for leaf
  functions; used unless `-mno-red-zone` (kernel builds disable it). arm64 has
  no red zone.

### 6.3 Prologue / epilogue

- **x86-64:** `push rbp; mov rbp,rsp` (if `uses_fp`); `sub rsp, frame_size`;
  push/`mov` callee-saved (`rbx,r12–r15`). Epilogue restores and `ret`. Large
  frames may need a stack probe (`-fstack-clash-protection`).
- **arm64:** `stp x29,x30,[sp,#-N]!` (FP/LR), establish FP, save callee-saved
  (`x19–x28`, `d8–d15`) with `stp`; symmetric `ldp`/`ret` (to `x30`) in the
  epilogue. Optional PAC (`paciasp`/`autiasp`) and BTI landing pads under the
  relevant `-m` flags.
- Each save/restore emits a **CFI** instruction (§11) so unwinding and `-g`
  stack traces work even with FP omitted.

### 6.4 VLAs and dynamic alloca

CMIR `alloca`/VLA lowers to a runtime SP adjustment (rounded to alignment),
requiring a frame pointer (or saved SP) to restore on exit and on cleanup
edges. CFI is updated to track the dynamic frame.

---

## 7. Target / ABI descriptors — x86-64 SysV and arm64 AAPCS

The descriptor is the heart of the co-equality requirement. It is data, queried
by the otherwise target-independent pipeline.

### 7.1 Descriptor sketch

```c
// `cm_arch` is owned by 08-formats-binutils.md §2.2 (single owner; shared by the
// object layer and the backend). This doc references it; it does NOT redefine it:
//   #include "cm/object.h"   // provides cm_arch { CM_ARCH_X86_64, CM_ARCH_AARCH64, ... }
typedef enum cm_os   { CM_OS_LINUX, CM_OS_MACOS, CM_OS_FREESTANDING /*…*/ } cm_os;
typedef enum cm_objfmt { CM_OBJ_ELF, CM_OBJ_MACHO, CM_OBJ_COFF, CM_OBJ_CMO } cm_objfmt;

typedef struct cm_data_model {  // LP64 for both Linux targets here
    uint8_t  size_short, size_int, size_long, size_longlong, size_ptr;
    uint8_t  align_max;          // max fundamental alignment
    bool     char_is_signed;     // x86-64: yes; aarch64 Linux: NO (unsigned)
    uint8_t  size_long_double;   // x86-64: 16 (80-bit ext); aarch64: 16 (binary128)
    bool     wchar_is_signed; uint8_t size_wchar;  // both 4
} cm_data_model;

typedef struct cm_cc_desc {     // calling convention
    const uint8_t *int_arg_regs;  size_t n_int_arg;   // x86-64: rdi,rsi,rdx,rcx,r8,r9
    const uint8_t *sse_arg_regs;  size_t n_sse_arg;   // x86-64: xmm0..7
    const uint8_t *int_ret_regs;  size_t n_int_ret;   // rax,rdx | x0,x1
    const uint8_t *fp_arg_regs;   size_t n_fp_arg;    // aarch64: v0..7
    uint64_t       callee_saved;  uint64_t caller_saved;
    bool           stack_args_right_to_left;
    uint8_t        stack_align;   // 16
    bool           sret_in_reg;   // hidden sret ptr: x86-64 rdi / arm64 x8
    uint8_t        sret_reg;
} cm_cc_desc;

typedef struct cm_target_desc {
    cm_arch       arch;
    cm_os         os;
    cm_objfmt     objfmt;
    cm_data_model dm;
    cm_cc_desc    cc;          // default C calling convention
    // register file, classes, encodings via function pointers / tables:
    const struct cm_reginfo  *regs;
    const struct cm_instrdesc *instrs;  size_t n_instrs;
    // ABI struct-classification hook (§7.4):
    void (*classify_aggregate)(const struct cm_target_desc*, const cm_type*,
                               struct cm_arg_class *out);
    // varargs ABI (§7.5), TLS model, PIC defaults …
} cm_target_desc;
```

### 7.2 x86-64 System V (Linux, primary slice)

- **Data model:** LP64. `int`=4, `long`=`ptr`=8, `long double`=80-bit x87
  (16-byte stored) → CMIR `f80` (legal here because the triple is x86-family;
  see the normative rule in `05-cmir.md` §11.1), `char` **signed**.
- **Integer args:** `rdi, rsi, rdx, rcx, r8, r9`, then stack (right-to-left
  pushed; on stack left-to-right at increasing addresses). SSE args: `xmm0–7`.
- **Returns:** `rax`(:`rdx`) for integers/up-to-128-bit; `xmm0`(:`xmm1`) for
  SSE; `st0`/`st1` for `long double`/`__float128`-x87; large aggregates via
  hidden pointer (sret in `rdi`, returned in `rax`).
- **Callee-saved:** `rbx, rbp, r12–r15`. `al` carries # of vector regs used for
  varargs.
- **Aggregate passing (§7.4):** the SysV eightbyte **classification** algorithm
  (INTEGER/SSE/MEMORY per 8-byte chunk, up to 16 bytes in regs).

### 7.3 arm64 AAPCS (Linux, co-equal)

- **Data model:** LP64. `char` **unsigned**, `long double` = IEEE binary128
  (16-byte) → CMIR `f128`. Per the normative CMIR rule (`05-cmir.md` §11.1),
  `f80` is **illegal** under a non-x86 triple and the verifier rejects it; arm64
  `long double` therefore lowers to `f128`, never `f80`.
- **Integer/pointer args:** `x0–x7` (NGRN), then stack (NSAA). FP/SIMD args:
  `v0–v7` (NSRN). Indirect result location register `x8` for sret.
- **Returns:** `x0`(:`x1`) integer; `v0–v3` for HFA/HVA; large aggregates via
  `x8` indirect.
- **Callee-saved:** `x19–x28`, `x29(FP)`, `x30(LR)`, `d8–d15` (low 64 bits).
- **Aggregate passing (§7.4):** **HFA/HVA** (homogeneous float/vector aggregate,
  ≤4 members) passed in consecutive `v` regs; other aggregates ≤16 bytes in
  `x` regs, else by reference via a caller-made copy. Register pairs must not be
  split between regs and stack (unlike some other ABIs) — once a value doesn't
  fit, NGRN is exhausted for subsequent integer args per AAPCS rules.

### 7.4 Struct/aggregate classification — the ABI hook

`classify_aggregate` is the single function each target implements to answer:
"given this C type, how is it **passed/returned**?" (call ABI). It is distinct
from the frontend's **record-layout** hook `layout_record` (04-frontend.md §7.9),
which answers "what are this aggregate's **size/alignment and member offsets**?"
(object layout, driving `sizeof`/`offsetof`/member access). Both consult the same
target ABI but serve different stages: `layout_record` runs in the frontend on
the C type system; `classify_aggregate` runs here during call lowering. They must
agree on the underlying layout. It returns a small descriptor:

```c
typedef enum cm_arg_loc { CM_ARG_INTEGER, CM_ARG_SSE, CM_ARG_MEMORY,
                          CM_ARG_INDIRECT /* hidden ptr / x8 */ } cm_arg_loc;
typedef struct cm_arg_class {
    cm_arg_loc loc[4];     // per eightbyte / per HFA member
    uint8_t    n_parts;
    bool       by_ref;     // caller copies to stack, passes pointer
} cm_arg_class;
```

This isolates the two ABIs' divergent and famously fiddly rules (SysV
eightbyte merge rules vs. AAPCS HFA/HVA) to one function per target, keeping
isel's CC lowering (§3.3) target-independent. Bitfields, unions, packed
structs, empty structs (C vs. GNU semantics), and `_BitInt`/`__int128` get
explicit cases here, with the frontend's layout (`04-frontend.md`,
`05-cmir.md`) as input.

### 7.5 Varargs

- **x86-64 SysV:** `va_list` is the array-of-struct register-save-area form;
  the prologue of a variadic function spills incoming GP regs and (if `al`>0)
  XMM regs into a register save area. `__builtin_va_start/va_arg/va_copy`
  lower against this layout.
- **arm64 AAPCS:** `va_list` is the `__va_list` struct (`__stack`, `__gr_top`,
  `__gr_offs`, `__vr_top`, `__vr_offs`); the prologue spills `x0–x7`/`v0–v7`.
- The backend emits the spill area and the `va_*` builtins; `cmlibc` provides
  the `<stdarg.h>` type shapes consistent with this (`10-libc-runtime.md`).

### 7.6 Data-model / dialect interaction

`-std=` and `-m` flags can shift the descriptor (e.g. `-m32` is **out of
scope** for now; `-mcmodel=small/large` affects relocation/addressing choice;
`-mno-red-zone`, `-fPIC` defaults). The descriptor is the place all such flags
land so codegen stays declarative.

---

## 8. Optimization-level and UB-assumption coupling

Per DECISIONS "UB / optimization policy", UB exploitation is flag-gated and
scales with `-O`. Most UB weaponization happens in the optimizer (`06`); the
backend's responsibilities are narrower but real:

- Honor assumption flags that reach codegen (e.g. `-fno-strict-overflow`
  affects whether the backend may use flag-setting forms / fold addressing).
- `-O0`: linear-scan, no scheduling, frame pointer kept, minimal folding —
  predictable and debuggable.
- `-O2+`: graph coloring, scheduling, aggressive addressing-mode folding.
- `-Os`/`-Oz`: prefer shorter encodings, avoid alignment padding, prefer
  `mul`/`shift` tradeoffs that reduce size; may disable scheduling.
- `-Ofast`: enables fast-math instruction selection (FMA contraction, no
  signed-zero handling) **only** where the corresponding `-f` flag is set.

The backend records, per emitted transform, the assumption flag it relied on,
queryable via `--debug-mc` annotations (lead axis).

---

## 9. Builtins and libcalls

- Many `__builtin_*` lower in the frontend/optimizer to CMIR ops; the backend
  selects machine instructions for those that map directly
  (`__builtin_popcount`→`popcnt`/`cnt`, `__builtin_clz`, atomics, prefetch,
  memcpy/memset intrinsics, overflow-checked arithmetic `__builtin_*_overflow`,
  `<stdckdint.h>`).
- Operations with no instruction lower to **libcalls** into `cmrt`
  (`10-libc-runtime.md`): soft-float on FP-less targets, 128-bit div/mod
  (`__divti3`, `__udivti3`), wide shifts, `__bswap*`, etc. The backend uses the
  ABI descriptor to set up these calls correctly.
- Atomics lower to target sequences (x86 `lock`-prefixed ops / `cmpxchg`; arm64
  `ldxr/stxr` loops or `LSE` `ldadd`/`cas` under `-march` flags), with memory
  ordering from CMIR atomic attributes.

---

## 10. Inline assembly — full GNU constraint language and `asm goto`

DECISIONS requires "full inline asm constraint language" and `asm goto`
(needed for the Linux kernel). This threads frontend → CMIR → backend.

### 10.1 CMIR representation

The frontend (`04-frontend.md`) parses the GNU `asm` statement into a CMIR
**`inline_asm` instruction** that carries (see `05-cmir.md` for the canonical
shape):
- the **template string** (with `%0`, `%[name]`, `%%`, `%=`, modifiers);
- **output operands** with constraints + tied-input info;
- **input operands** with constraints;
- **clobbers** (registers, `"cc"`, `"memory"`);
- for `asm goto`: a list of **label outputs** (CFG successor blocks);
- volatility / `inline`/`unwind` qualifiers and an **alignment** of side
  effects (it acts as a scheduling/optimization barrier when volatile or has
  memory clobber).

`asm goto` makes the CMIR `inline_asm` a **terminator** with multiple
successors (fallthrough + each label), so the CFG, liveness, and regalloc all
see the control flow — this is why it must be modeled at CMIR level, not faked
late.

### 10.2 Constraint solving in the backend

Codegen owns the **constraint matcher**, which maps each GNU constraint to a
register class / memory / immediate decision:

- Register constraints: general (`r`), specific (x86 `a,b,c,d,S,D`,
  `q`,`Q`,`x`(SSE),`Yz`; arm64 `r`,`w`(SIMD/FP),`x`(64),`k`); fixed-register
  constraints pin a vreg to a precolored physreg before regalloc.
- Memory (`m`,`o`,`V`,`Q`) and address (`p`) constraints select an addressing
  mode operand.
- Immediate constraints (`i`,`n`, x86 `e`,`Z`; arm64 `I`,`J`,`K`,`L`,`M`,…)
  require a constant and may restrict its range; failure is a diagnostic.
- Matching constraints (`"0"`) tie an input to an output → coalesce/copy.
- Multiple alternatives (comma-separated) are tried in order; the first
  satisfiable alternative wins (deterministic).
- `&` early-clobber outputs must not share a register with any input → an
  interference edge in regalloc.
- `cc`/`memory` clobbers add to the instruction's regmask / act as a memory
  barrier; named register clobbers reserve those physregs across the asm.

The matcher emits a single MIR pseudo `INLINEASM` carrying the resolved operand
register/memory assignments, the clobber regmask, and (for `asm goto`) the
successor block ids. The MC layer (§5) substitutes operands into the template
and emits it verbatim into the stream — `cmas` (for `-S`) and the integrated
encoder both treat the body as opaque text to be assembled, **not** re-parsed
into MIR. (The integrated path hands the rendered text to the internal cmas MC
assembler so a single assembler implements both; see `09-as-ld-loader.md`.)

### 10.3 `naked` and module-level asm

- `__attribute__((naked))` functions: the backend emits **no prologue/
  epilogue**; the body must be entirely inline asm. PEI is skipped; the
  verifier permits the missing frame setup for naked functions only.
- File-scope `asm("…")` (top-level/module asm) is passed through to the MC
  stream as raw assembler text.

---

## 11. Debug info and minimal exception handling

### 11.1 DWARF line tables for `-g`

The backend emits **DWARF** (default version 5, `-gdwarf-N` selectable) line
number information so debuggers map PC↔source:

- Each `cm_minst`/`cm_mc_inst` carries a source `loc` (from CMIR, ultimately
  from the source manager in `02`/`03`). The MC layer accumulates these into a
  **line-number program** (`.debug_line`) with the standard opcodes
  (advance-pc, advance-line, set-column, is_stmt, end_sequence).
- `-g` also requests `.debug_info`/`.debug_abbrev` describing functions,
  parameters, locals, and types. The *full* DWARF DIE tree (type info, location
  expressions for variables, scopes) is substantial; this doc fixes the
  **line-table + CFI** spine as mandatory and treats rich variable/type DWARF
  as an expanding deliverable. The byte encoding of these sections is produced
  through `libcm_object` (`08`).
- **Determinism:** line programs are generated in instruction order; any
  string/line tables are sorted/deduplicated by stable key; no absolute paths
  unless requested; honor `SOURCE_DATE_EPOCH`. (DECISIONS determinism contract.)

### 11.2 Call Frame Information (CFI) / unwinding

Because CMIR is "C-shaped" (DECISIONS: "no C++ exception edges; DWARF EH only
as needed for `__attribute__((cleanup))` and `setjmp`/`longjmp`"), the backend
emits the **minimal** EH machinery:

- **`.eh_frame`/`.debug_frame` CFI** describing how to restore CFA and
  callee-saved registers at every PC — emitted from the prologue/epilogue/VLA
  CFI ops (§6.3). This is required for:
  - backtraces under `-g`;
  - `-funwind-tables` builds;
  - the `cleanup` attribute's destructor-on-scope-exit, which the frontend
    lowers to explicit cleanup calls on normal and abnormal exit edges; the
    unwinder in `cmrt` (`10-libc-runtime.md`) walks CFI to run them.
- **`setjmp`/`longjmp`:** no special EH tables; `setjmp` is a call that may
  return twice, modeled in CMIR with the appropriate clobber/returns-twice
  semantics so regalloc keeps live values in memory across it. `longjmp` is an
  ordinary (noreturn) call.
- **No `landingpad`/`invoke`/personality-driven C++ tables** are emitted by the
  native backend. MSVC SEH (`__try/__except`) is a later, separate milestone
  (DECISIONS) and not specified here.

```
CFI op stream (per function)
  .cfi_startproc
  .cfi_def_cfa_offset / .cfi_offset <reg>, <off>   (from prologue)
  .cfi_def_cfa_register <fp>                        (if FP established)
  ...                                               (adjust over body/VLA)
  .cfi_restore <reg> / .cfi_endproc                 (epilogue)
```

The CFI op is the `emit_cfi` entry of the MC streamer (§5.1); the object
streamer turns it into `.eh_frame` FDE/CIE bytes (encoding owned by `08`), the
text streamer prints `.cfi_*` directives consumed by `cmas` (`09`).

---

## 12. Testing approach for the backend

Aligned with `11-build-and-test.md`; backend-specific concerns:

1. **MIR verifier** (always on in debug builds; §3.6) — a stage-boundary gate
   per the lead axis.
2. **Golden assembly tests:** small C/CMIR inputs → expected `-S` output, per
   target. Stable because codegen is deterministic.
3. **Encoder round-trip:** integrated-emitter bytes must equal
   `cmas`-assembled `-S` output, byte-for-byte (proves §5 single-source-of-
   truth). CI gate.
4. **Differential allocator test:** every codegen test runs through **both**
   linear-scan and graph-coloring; both must produce programs with identical
   observable behavior (run + compare), per §4.5.
5. **Differential vs. LLVM** (when `CM_WITH_LLVM`): native object vs.
   `-emit-llvm`→LLVM object, compared by execution results — an oracle.
6. **ABI conformance:** struct-passing/return and varargs tested against the
   system ABI by linking `cmcc`-compiled callers/callees with
   gcc/clang-compiled counterparts (DECISIONS dual-format: our ELF interops),
   plus published ABI test suites (e.g. the SysV/AAPCS struct-passing matrices).
7. **Inline-asm suite:** constraint coverage, `asm goto` CFG correctness,
   early-clobber, tied operands, `naked` functions; the kernel's inline-asm
   idioms as a far-horizon gate (DECISIONS scope note).
8. **DWARF/CFI tests:** `cmreadelf`/`cmobjdump` (`08`) dump line tables and CFI;
   compare to golden; unwind a synthetic stack to validate `cleanup`.
9. **Determinism:** hash object/asm output across runs and machines (incl.
   cross-compiling the same module for both targets) — must be byte-identical;
   feeds the stage2≡stage3 bootstrap gate (DECISIONS).
10. **Fuzzing:** random valid CMIR modules through both allocators and both emit
    paths, checked by the verifier and by execution where runnable.

---

## 13. Determinism obligations (summary)

The backend must keep total bit-identical reproducibility (DECISIONS):

- isel pattern ties → fixed table priority; scheduler ties → original order.
- regalloc candidate/spill ties → ascending vreg/physreg id; no
  address/pointer-keyed ordering, no hash-set iteration.
- block layout order is the dense `cm_mblock.id` order; PHI edge-copy and CFI
  ordering follow it.
- symbol tables and relocation lists sorted by stable key before handoff to
  `08`.
- no timestamps/absolute paths/raw addresses in DWARF; honor
  `SOURCE_DATE_EPOCH`.

---

## 14. Interfaces to other components (cross-references)

- **`05-cmir.md`** — input IR; the `inline_asm` and atomic op shapes; the
  C-shaped EH posture this doc relies on.
- **`06-optimizer.md`** — runs before the backend; owns most UB weaponization;
  passes the assumption-flag tagging that §8 honors.
- **`08-formats-binutils.md`** — `libcm_object` `cm_obj_writer`; owns on-disk
  byte layout of sections, symbols, relocations, `.debug_*`/`.eh_frame`. The
  backend only *requests* via the MC streamer.
- **`09-as-ld-loader.md`** — `cmas` consumes `-S` text and renders inline-asm
  bodies; `cmld` consumes the objects; relocation types chosen here must match
  what `cmld` resolves.
- **`10-libc-runtime.md`** — `cmrt` provides libcall targets, the unwinder for
  `cleanup`, and `<stdarg.h>`/`setjmp` shapes consistent with §7.5/§11.2.
- **`02`/`03`** — arenas, deterministic I/O, source locations, and the
  `--debug-*` introspection plumbing the backend hangs sub-stage dumps on.

---

## 15. Failure modes

- **Unsupported (target, emit_kind) pair** → `accepts` returns false; registry
  emits a clean diagnostic (e.g. LLVM emit requested in non-`CM_WITH_LLVM`
  build).
- **Unselectable instruction** (no legal pattern after legalization) → internal
  error with the offending CMIR op dumped (`--debug-isel`), never a silent
  drop.
- **Uncolorable graph / impossible fixed constraint** (e.g. over-constrained
  inline asm) → diagnostic pointing at the asm operand, not a crash.
- **Constraint not satisfiable** (immediate out of range, no matching
  alternative) → frontend-style caret diagnostic at the asm operand.
- **Frame too large / stack clash** → either emit probes or diagnose under the
  relevant flag.
- **MIR verifier failure** → hard internal error; build fails loudly (lead
  axis: malformed is an error, not a miscompile).
- **Non-deterministic output detected by CI** → treated as a defect, not a
  warning (DECISIONS determinism contract).

---

## Open questions

> **RESOLVED.** Every item below is adjudicated with a binding ruling in [`13-resolutions.md`](13-resolutions.md). The text is retained for rationale/traceability; where an item says "needs a decision / confirm / needs owner," read it as **decided in `13`** — consult that doc for the ruling.

1. **Native backend long double on arm64 vs. x86-64.** x86-64 SysV uses 80-bit
   x87 `long double`; arm64 AAPCS uses IEEE binary128. This is a genuine ABI
   divergence (correctly captured in `cm_data_model`), but it means
   `long double` is *not* portable in semantics across the two co-equal targets.
   Confirm this is acceptable (it matches gcc/clang) and that the soft-binary128
   libcalls live in `cmrt` (`10`).
2. **Where exactly inline-asm bodies are assembled on the integrated path —
   RESOLVED (this doc commits).** The MC assembler and its instruction tables are
   a single `libcm_*` library, **bidirectional (encode + decode)**, shared by
   `cmcc` (integrated emitter + inline/module-asm), `cmas`, `cmobjdump`
   (disassembly), and the `cmrt` unwinder. There is one assembler implementation
   and one encoder/decoder table pair per target; the integrated object path
   assembles inline-asm/module-asm text in-process through it. `08` (Q4/Q5) and
   `09` §3.1 cite this commitment rather than re-pose it as an open question.
3. **Default DWARF version and `-g` richness milestone.** This doc fixes
   line-table + CFI as the mandatory spine and defers full variable/type DIEs.
   The roadmap (`12`) should pin which milestone delivers rich `-g` and whether
   DWARF 5 is the floor (it affects `08`'s section set).
4. **`-S` assembly syntax canonicalization.** For byte-identical round-trip
   (test §12.3) the text emitter and `cmas` parser must agree on a single
   canonical spelling per instruction. Confirm `09` commits to one canonical
   syntax per target (AT&T-default for x86-64) rather than accepting variants
   that would break the golden tests.
5. **Scaffolding interaction.** During bring-up (DECISIONS bootstrap) the system
   `as`/`ld` may consume our `-S` output before `cmas`/`cmld` exist. Our `-S`
   text must therefore be GNU-`as`-compatible during that window. Confirm the
   text emitter targets a GNU-as-compatible dialect (not a cm-only dialect)
   until the scaffolding-removal gate.
