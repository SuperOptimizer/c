# 12 — Spec-Gated Roadmap (M0…Capstone)

> Status: design document, written before implementation. Authoritative source of
> truth is `DECISIONS.md`; this roadmap sequences the work that the other docs
> (`00`–`11`) specify. Where this doc names a component, the *what* lives in the
> referenced sibling doc; this doc owns only the *when* and the *gate*.

## 1. Purpose and scope

This document defines the **delivery order** of the `cm` toolchain as a sequence of
milestones `M0`…`M9` plus a far-horizon **Capstone**. Its single load-bearing rule:

> **No milestone is "done" until its named test suite passes at its stated threshold.**
> The gate is the definition of done. "It seems to work" is not a state this project
> recognizes.

This is the operational expression of the brief's *honest scope note*: progression is
**vertical-slice + spec-suite-gated** — we always keep an end-to-end working toolchain
for an expanding subset of C, and a named suite gates each widening. "Builds the Linux
kernel" (Capstone) is a far-horizon gate, **not** an early milestone.

### 1.1 What this doc is NOT

- Not a schedule with dates. The brief calls this a multi-year effort comparable to
  {gcc, binutils, glibc} ∪ {clang, lld, compiler-rt, musl}; estimating calendar time is
  out of scope and would be dishonest.
- Not a component spec. Each component's design lives in its own doc (see the table in
  `DECISIONS.md` §"Document set"). This doc references them; it does not restate them.
- Not a re-litigation of decisions. Ordering here follows the brief's lead axis,
  target order, and bootstrap chain. Any tension is logged in §"Open questions".

## 2. The ordering principle (from the brief)

Two orderings from `DECISIONS.md` jointly determine the milestone arc:

1. **Lead axis (what we build FIRST):** *diagnostics + self-debugging, as a development
   aid.* The toolchain's first user is its own authors. Therefore **M0 builds the
   self-debugging spine before any compiler feature**: build tool, `libcm_support`
   (arenas, containers, diag, source manager, deterministic I/O), the diagnostics
   engine, the `libcm_object` skeleton, and the CI + determinism harness.

2. **Quality axis (what we optimize AFTER the spine):**
   `correctness/conformance → codegen performance → compile speed`.
   Milestones are sequenced so that correctness gates precede performance gates, and
   compile-speed work is deferred until both are green.

A third constraint shapes the middle: **x86-64 (SysV) and arm64 (AAPCS) are co-equal
from day one.** Every codegen milestone's gate runs on *both* targets; a milestone is
not done if it passes on only one. This deliberately forces the clean target
abstraction (see `07-backend.md`).

## 3. Two prominently-marked gates

Two gates are special and are flagged everywhere they appear:

```
  ┌──────────────────────────────────────────────────────────────────┐
  │  ★ SCAFFOLDING-REMOVAL GATE  (end of M6)                          │
  │    System `as`/`ld` are deleted from the build graph. From M7 on, │
  │    cmcc → cmas → cmld → cmar is the ONLY object/link path.        │
  └──────────────────────────────────────────────────────────────────┘

  ┌──────────────────────────────────────────────────────────────────┐
  │  ★★ SELF-HOST GATE  (end of M7)                                   │
  │    cmcc compiles cmcc.  stage2 ≡ stage3, byte-identical.          │
  │    This is the determinism contract made executable.             │
  └──────────────────────────────────────────────────────────────────┘
```

Until the scaffolding-removal gate, system `as`/`ld` are *permitted temporary
scaffolding* (brief §Bootstrap). After it, their presence in the build is a CI failure.

## 4. Gate vocabulary

Every milestone gate is a tuple **(named suite, metric, threshold, targets)**. To keep
gates auditable, suites are named and versioned; the harness that runs them is specified
in `11-build-and-test.md`. The named suites referenced below:

| Suite name            | Nature                                                        | Owner doc        |
|-----------------------|--------------------------------------------------------------|------------------|
| `spine-smoke`         | unit tests for support/diag/object skeleton + CI self-check  | `02`,`03`,`08`,`11` |
| `determinism-harness` | hash every emitted artifact; require byte-stability across runs/machines | `02`,`11` |
| `cpp-torture`         | preprocessor conformance (incl. `__VA_OPT__`, `#embed`)      | `04`             |
| `parse-conformance`   | full C23 + GNU lex/parse acceptance + recovery               | `04`             |
| `sema-conformance`    | type/constraint diagnostics, must-reject + must-accept       | `04`             |
| `vertical-42`         | `int main(){return 42;}` compiles, links, runs, exits 42 (at M4 it runs via the scaffold system `as`/`ld`; `09`'s `cmas`/`cmld` ownership applies from M6, when the suite re-passes through them) | `05`,`07`,`09`   |
| `exec-conformance`    | execution-correctness on a curated C program corpus          | `11`             |
| `csmith-diff`         | randomized differential vs reference cc, zero miscompiles    | `06`,`11`        |
| `opt-quality`         | codegen size/perf bands vs reference at -O2                  | `06`,`07`        |
| `binutils-conformance`| `cmas`/`cmld`/`cmar`/readers vs reference on object corpus   | `08`,`09`        |
| `bootstrap-3stage`    | stage0→1→2→3; assert stage2 ≡ stage3 byte-identical          | `11`             |
| `dynlink-suite`       | dynamic linking + `cmld.so` runtime relocation correctness   | `09`             |
| `format-matrix`       | ELF/Mach-O/COFF + x86-64/arm64 read/write/link (RISC-V cells gated to sub-gate M8c) | `08`,`09`        |
| `libc-conformance`    | `cmlibc` API/ABI + behavior vs musl reference                | `10`             |
| `kernel-capstone`     | Linux kernel configures, builds, boots under QEMU            | this doc §Capstone |

A milestone's gate may compose several suites; **all** must pass at threshold.

Threshold conventions:
- "**clean**" = zero failures, zero crashes, zero verifier rejections on well-formed input.
- "**byte-identical**" = the determinism contract (`DECISIONS.md` §Determinism) holds.
- Percentage thresholds are stated explicitly and ratcheted upward in later milestones;
  a suite's threshold is monotonic — once we require 100% of subset *S*, we never drop it.

---

## 5. Milestones

Each milestone below states: **Goal**, **Components touched** (by sibling-doc number),
**Exit gate** (named suite + metric + targets), and **Key risks**.

### M0 — Infrastructure + the self-debugging SPINE

**Goal.** Stand up everything needed to *see what the toolchain is doing* before the
toolchain does anything interesting. This is the lead axis made concrete. No C is
compiled in M0; the deliverable is the development substrate and its proof of
determinism.

**Components touched.**
- Build tool `build.c` (`02`,`11`) — `cc build.c -o build && ./build`, zero external deps.
- `libcm_support` (`02`) — arenas, containers (no hash-ordered iteration anywhere),
  source manager, deterministic I/O layer, `SOURCE_DATE_EPOCH` honoring.
- Diagnostics engine (`03`) — caret rendering, fix-it scaffolding, JSON sink, the
  `--debug-X` flag plumbing and the per-phase dump framework (even though phases don't
  exist yet, the *framework* does).
- `libcm_object` **skeleton** (`08`) — the bimodal interface surface (CMO native path +
  standards path) with no real backends yet; enough to assert the API shape.
- CI + `determinism-harness` (`11`) — QEMU Alpine VM image provisioning (full-system +
  `qemu-user`), output-hashing harness, the stage-comparison machinery (dormant until M7).

**Exit gate.**
`spine-smoke` **clean** AND `determinism-harness` **byte-identical** across two distinct
machines/runs (x86-64 + arm64 Linux, real or QEMU). CI green from a cold checkout via
`cc build.c -o build && ./build`. Diagnostics engine renders a hand-written sample
diagnostic with caret + JSON, byte-stable.

**Key risks.**
- *Determinism debt is cheapest to pay now.* If any container leaks iteration order or
  any artifact embeds an address/timestamp, every later gate inherits the flake. M0's
  harness must be strict from line one.
- macOS/arm64 checkout has no Linux/gcc (brief §Host). The QEMU bring-up (Alpine ISO,
  both modes) is itself nontrivial and is on M0's critical path.
- Over-building `libcm_object` before formats are needed. Keep it a *skeleton*.

---

### M1 — Preprocessor (`cmcpp`)

**Goal.** Translation phases 1–6 as a standalone, conformant preprocessor with
first-class diagnostics (macro-expansion stacks are a lead-axis feature).

**Components touched.** `cmcpp` (`04`), diagnostics (`03`, expansion-stack rendering),
`libcm_support` (source manager, line maps).

**Exit gate.** `cpp-torture` **clean** including `__VA_OPT__`, `#embed`, digit
separators, binary literals at the token level, `_Pragma`, and the full include/macro
machinery; macro-expansion-stack diagnostics render byte-stable under
`determinism-harness`. Must-reject corpus rejected with correct diagnostics; `-pedantic-errors`
flags extensions.

**Key risks.** `#embed` and `__VA_OPT__` corner cases; recursive macro expansion limits;
keeping diagnostics legible through deep expansion. Line-map fidelity feeds every later
caret — bugs here surface everywhere.

---

### M2 — Frontend to AST (full C23 lex + parse)

**Goal.** Lex and parse the *entire* C23 grammar plus the required GNU extensions into a
typed-but-not-yet-sema'd AST, with excellent error recovery (the toolchain's authors
will read these errors constantly).

**Components touched.** Lexer + parser (`04`), AST dump (`03`), `libcm_support`.

**Exit gate.** `parse-conformance` **clean** over the C23 grammar + GNU syntactic
extensions (statement expressions, computed goto, `__attribute__` syntax, nested
functions, case ranges, `typeof`, `_BitInt`/`constexpr`/`nullptr`/`auto`/`[[attrs]]`
*syntax*). AST `--dump-ast` output byte-stable (`determinism-harness`). Recovery: malformed
inputs produce bounded, non-cascading diagnostics.

**Key risks.** C's lexer-hack / typedef-name ambiguity; attribute placement combinatorics;
GNU statement-expression and nested-function grammar interactions. Error recovery quality
is easy to under-invest in and expensive to retrofit.

---

### M3 — Semantic analysis + type system

**Goal.** Full constraint checking, type computation, integer-promotion/usual-arithmetic
rules, C23 type features (`_BitInt`, `typeof_unqual`, `constexpr` evaluation, `auto`
inference), attribute semantics. The frontend now *accepts well-formed and rejects
ill-formed* translation units with correct diagnostics.

**Components touched.** Sema + types (`04`), diagnostics/fix-its (`03`).

**Exit gate.** `sema-conformance` **clean**: a must-accept corpus type-checks, a
must-reject corpus is rejected with the right diagnostic and (where applicable) a fix-it;
`-std=` lineage (C89→C23) gates feature availability; `-pedantic-errors` exact. No CMIR
yet — the frontend produces a verified typed AST.

**Key risks.** `constexpr` evaluation scope; `_BitInt` arithmetic semantics; the long
tail of UB *classification* (we classify here; weaponization is the optimizer's job per
brief §UB policy). Diagnostic wording parity with gcc/clang for compatibility.

---

### M4 — CMIR + native backend (x86-64 AND arm64) at -O0 → first vertical slice runs

**Goal.** Lower typed AST to **CMIR** (SSA), run the IR verifier, and emit a **static
ELF** executable via the **system `as`/`ld` scaffolding** for **both** x86-64 (SysV) and
arm64 (AAPCS). The end-to-end slice is real: `int main(){return 42;}` compiles, links,
and runs, exiting 42, on both targets.

**Components touched.** `libcm_ir` (`05`) — CMIR, verifier, textual round-trip;
`cmcc` lowering + `-O0` backend (`07`); `libcm_object` ELF *emit* path (`08`); minimal
`cmrt` crt0 (`10`); diagnostics dumps of CMIR before/after lowering (`03`). System
`as`/`ld` used as scaffolding (brief §Bootstrap) — `-S` text-asm path exercised so it
later feeds `cmas`.

**Exit gate.** `vertical-42` **passes on x86-64 AND arm64** under QEMU
(`qemu-user` + full VM). CMIR verifier rejects malformed IR as a hard error (no silent
miscompile, per brief §lead axis). `--dump-cmir` textual round-trip is byte-stable
(`determinism-harness`). A small `exec-conformance` subset (arithmetic, control flow,
function calls under the target ABI) runs clean on both targets.

**Key risks.** The co-equal dual-target requirement bites first here: ABI lowering,
register classes, and calling conventions must be abstract from the start or M4 forks
into two backends. CMIR design churn (it is C-shaped — no invoke/landingpad per brief).
Scaffolding seams (text-asm vs integrated emitter) must stay parallel.

---

### M5 — Optimizer to -O2 (csmith-clean)

**Goal.** A real pass manager and the standard mid-level pipeline up to `-O2`,
correctness-first. Each transform is **tagged to the UB assumption flag it requires**
(brief §UB policy); `-O` levels only set defaults. LTO scaffolding may begin but is not
gated here.

**Components touched.** Optimizer + pass manager (`06`), CMIR verifier between passes
(`05`/`03` — verify at every stage boundary), `cmcc` driver `-O`/`-f…` plumbing,
backend `-O2` codegen (`07`).

**Exit gate.** `csmith-diff` **clean** (zero miscompiles) on a large randomized corpus,
differentially against a reference cc, on **both** targets; `exec-conformance` ratcheted
upward; `opt-quality` shows `-O2` codegen within stated size/perf bands (bands defined in
`06`/`07`, *not* required to beat the reference — only to be in-band). Per-pass CMIR dumps
byte-stable. Verifier runs (at least in CI mode) **between every pass**.

**Key risks.** Differential testing surfaces miscompiles that unit tests miss — triage
load is high. UB-flag tagging discipline is easy to violate under optimization pressure;
an untagged UB assumption is a `csmith-diff` time bomb. Keeping `-O2` deterministic
(no hash-ordered worklists) under aggressive transforms.

---

### M6 — Own `cmas` + `cmld` + `cmar` + binutils → ★ REMOVE system as/ld scaffolding ★

**Goal.** Replace the scaffolding. Ship the integrated object emitter as the default
fast path, plus the standalone `cmas`; ship `cmld` (static link first), `cmar`, and the
binutils readers. At the end of M6, **system `as`/`ld` are removed from the build graph.**

**Components touched.** `cmas`, `cmld` (static), `cmar` (`09`); `libcm_object` full ELF
read/write + CMO (`08`); binutils suite `cmnm`/`cmobjdump`/`cmreadelf`/`cmstrip`/
`cmsize`/`cmstrings`/`cmobjcopy`/`cmaddr2line` (`08`); `cmrt` crt objects (`10`);
`cmcc` integrated emitter default path (`07`).

**Exit gate (★ SCAFFOLDING-REMOVAL GATE ★).**
`binutils-conformance` **clean**: our ELF objects link with gcc/clang objects and vice
versa (external compatibility, brief §Dual-format); `cmld` consumes a system `.a`;
binutils readers agree with reference tools on an object corpus. `vertical-42` and the
M5 `exec-conformance`/`csmith-diff` levels **re-pass using cmas+cmld+cmar only**, on both
targets. **CI fails if `as`/`ld` appear in the build.** All emitted objects/exes
byte-identical (`determinism-harness`, sorted symbol tables, no timestamps).

**Key risks.** Exact ELF compliance for *external* interop (the standards path must be
byte-exact, not merely "loads"). Relocation handling breadth. The integrated-emitter vs
`-S`/`cmas` paths must produce equivalent objects or determinism/self-host breaks. This
milestone removes the safety net — regressions here block everything downstream.

---

### M7 — ★★ SELF-HOST: cmcc compiles cmcc, stage2 ≡ stage3 ★★

**Goal.** The bootstrap closes. `cmcc` (and the whole toolchain, incl. `build.c`)
compiles itself. The 3-stage chain runs and the determinism contract is proven
executable: **stage2 ≡ stage3, byte-identical**.

**Components touched.** Whole toolchain. `cmcc`, `cmas`, `cmld`, `cmar`, `libcm_*`,
`cmrt`, and the subset of `cmlibc` needed to build the toolchain itself (`10`); the
`bootstrap-3stage` harness (`11`); `build.c` must build under `cmcc`.

**Exit gate (★★ SELF-HOST GATE ★★).**
`bootstrap-3stage` passes:
```
  stage0 = toolchain built by host gcc/clang
  stage1 = built by stage0 cmcc
  stage2 = built by stage1 cmcc (+ cmlibc subset)
  stage3 = built by stage2 cmcc
  ASSERT  stage2  ≡  stage3   (byte-identical)   ← the gate
```
All prior gates (`exec-conformance`, `csmith-diff`, `binutils-conformance`) re-pass when
run *by the self-hosted toolchain*, on x86-64 AND arm64, no system `as`/`ld` anywhere.

**Key risks.** Any nondeterminism anywhere in the toolchain breaks stage2≡stage3 — this
gate is unforgiving and will surface latent order-dependence, uninitialized-memory
formatting, or path leakage missed since M0. The `cmlibc` subset boundary (what's needed
to self-host vs M9 completeness) must be drawn carefully. `cmcc` must compile its own
(C23 + whatever extensions it uses) source — dogfooding gaps appear here.

---

### M8 — Breadth: dynamic linking, more formats, more targets, more dialects

**Goal.** Widen from the static-ELF/x86-64+arm64 core to the broader matrix the brief
enumerates. Correctness-gated, one axis at a time, never regressing the self-host gate.

**Components touched.**
- Dynamic linking + `cmld.so` runtime linker (`09`).
- Mach-O and COFF/PE in `libcm_object` + readers (`08`).
- RISC-V backend + ABI (`07`).
- MSVC dialect: `__declspec`, SEH (`__try`/`__except`/`__finally`), `#pragma pack`,
  MS calling conventions (`04`,`07`) — the most divergent dialect per brief.
- DWARF debug info `-g` (`07`,`08`), DWARF EH for `cleanup`/`setjmp`/`longjmp` (`05`,`10`).
- LTO end-to-end (CMIR-in-object container, `cmld` LTO) (`06`,`08`,`09`).

**Exit gate.** `dynlink-suite` **clean** (correct runtime relocations, `cmld.so` loads
and runs our and external `.so`s); `format-matrix` **clean** across {ELF, Mach-O, COFF} ×
**{x86-64, arm64}** for read/write/link at the stated per-cell scope — i.e. only the
targets that exist at M8. The **RISC-V cells of `format-matrix` are out-of-scope for the
M8 exit gate** and are gated to sub-gate **M8c** (RISC-V backend + ABI), which carries its
own ratcheted threshold; this keeps the gate consistent with "RISC-V later"
(`07-backend.md` §7.1, `08-formats-binutils.md` §1.2, `DECISIONS.md` §Targets). DWARF `-g`
output consumable by reference debuggers; LTO produces correct, deterministic output.
`bootstrap-3stage` still byte-identical. Each sub-axis has its own ratcheted threshold;
the milestone is done only when all sub-gates are green.

**Key risks.** This is the largest, longest milestone — effectively several milestones in
a trench coat; it may be split (M8a dynamic linking, M8b formats, M8c RISC-V, M8d MSVC,
M8e DWARF, M8f LTO) during execution. SEH/MSVC is the highest-divergence work. Dynamic
loader correctness is subtle (relocation ordering, lazy binding, TLS). DWARF EH must stay
C-shaped (no C++ exception model, per brief §Architecture posture).

---

### M9 — `cmlibc` completeness

**Goal.** Promote the self-host `cmlibc` subset to a *complete* hosted + freestanding C
library rivaling glibc/musl, following the musl/syscall model (Alpine as reference, per
brief §Host).

**Components touched.** `cmlibc` (`10`), `cmrt` (`10`), freestanding headers,
`-ffreestanding` path.

**Exit gate.** `libc-conformance` **clean**: API/ABI surface complete to the targeted
standard set (C89→C23 library), behavior diffed against musl on a large corpus under
QEMU Alpine; freestanding subset builds with `-ffreestanding`; `bootstrap-3stage` re-passes
using the complete `cmlibc`. Threshold stated as % of the conformance corpus, ratcheted to
the level required by the Capstone.

**Key risks.** libc is a vast surface (locale, stdio buffering, math correctness,
threads, signals). Behavioral compatibility with real programs is harder than API
presence. Freestanding vs hosted partitioning must be clean for the kernel build.

---

### CAPSTONE — Builds the Linux kernel

**Goal.** The far-horizon gate (brief §Honest scope note): the complete toolchain
configures, builds, and boots a Linux kernel. The kernel is among the most
extension-dependent C programs in existence — full inline-asm constraint language,
`asm goto`, exotic attributes (`section`/`alias`/`visibility`/`naked`/`aligned`),
`__int128`, computed goto, linker scripts, and exact per-arch ABI.

**Components touched.** Everything. Particularly: complete GNU extension support
(`04`,`07`), inline-asm + `asm goto` (`04`,`07`,`09`), linker-script support in `cmld`
(`09`), freestanding `cmrt`/`cmlibc` (`10`), exact x86-64 and arm64 kernel ABI (`07`).

**Exit gate.** `kernel-capstone`: a pinned kernel version's `defconfig` (then a broader
config) **configures, compiles, links, and boots** under QEMU full-system for x86-64
and/or arm64, all toolchain stages self-hosted, all artifacts deterministic. This is the
project's ultimate gate, not an early milestone.

**Key risks.** The long tail of kernel-only extension corners; linker-script
completeness; per-arch ABI exactness; `asm goto` and inline-asm constraint coverage. Each
failure is a targeted widening with its own mini-gate added to `kernel-capstone`.

---

## 6. Milestone-to-gate summary

```
  M0  spine            : spine-smoke + determinism-harness          (x86-64+arm64)
  M1  cmcpp            : cpp-torture                                 (host)
  M2  lex+parse        : parse-conformance                          (host)
  M3  sema+types       : sema-conformance                           (host)
  M4  CMIR+backend -O0 : vertical-42 + exec-conformance(subset)     (x86-64 AND arm64)  ← slice runs
  M5  optimizer -O2    : csmith-diff(clean) + opt-quality           (x86-64 AND arm64)
  M6  cmas/cmld/cmar   : binutils-conformance + re-pass M4/M5       (both)  ★ SCAFFOLD REMOVED
  M7  self-host        : bootstrap-3stage  (stage2 ≡ stage3)        (both)  ★★ SELF-HOST
  M8  breadth          : dynlink + format-matrix + DWARF + LTO      (matrix)
  M9  cmlibc           : libc-conformance                           (matrix)
  CAP kernel           : kernel-capstone (configures+builds+boots)  (x86-64/arm64)
```

## 7. Invariants that hold across ALL milestones

These never relax once established; CI enforces them at every milestone, not just at the
one that introduces them:

- **I1 — Determinism is permanent.** From M0 onward, every emitted artifact is
  byte-identical across runs/machines (`determinism-harness`). No hash-ordered iteration,
  no addresses/timestamps, `SOURCE_DATE_EPOCH` honored. (brief §Determinism)
- **I2 — Verify at every stage boundary.** Malformed CMIR/object/etc. is a *hard error*,
  never a silent miscompile, at every milestone that produces that artifact. (brief §lead axis)
- **I3 — Monotonic thresholds.** A passing subset never regresses; later milestones ratchet
  thresholds up, never down.
- **I4 — End-to-end always works.** There is always a runnable toolchain for the current
  subset (vertical-slice discipline). A milestone that breaks the slice is not done.
- **I5 — Co-equal targets through M7.** Every codegen-affecting gate runs on x86-64 AND
  arm64; passing one is not passing. (brief §Targets)
- **I6 — No system `as`/`ld` after M6.** Their presence in the build graph is a CI failure.
- **I7 — Pure C23, C-only.** No milestone introduces a non-C source language; the only
  other "language" is assembly. (brief §Identity)

## 8. Interfaces to other documents

This roadmap is a sequencing overlay; the substance lives elsewhere:

- Suite *definitions and the harness*: `11-build-and-test.md`.
- The determinism contract this roadmap enforces: `02-support-and-determinism.md`.
- The lead-axis spine M0 builds: `03-diagnostics.md`.
- Component specs gated by each milestone: `04`-`10` per the table in §4.
- The component map / pipeline the milestones populate: `01-architecture.md`.
- Mission/scope/non-goals the gates serve: `00-charter.md`.

The brief mandates this honest-scope note appear in **both** charter and roadmap; it is
restated here: *this rivals {gcc,binutils,glibc} ∪ {clang,lld,compiler-rt,musl} combined;
the kernel Capstone is far-horizon, not early.*

## 9. Open questions — RESOLVED (see `13-resolutions.md`)

All roadmap open questions are now decided. Rulings:

1. **`cmlibc` subset boundary (M7 vs M9).** → **DECIDED.** M7's gate includes a
   named **`cmlibc-bootstrap`** subset (exactly what self-hosting `cmcc`/`cmld`
   requires: stdio, string, memory, malloc, ctype, errno, basic `unistd`/syscall
   wrappers, `__libc_start_main`, startup objects). Full completeness is M9.
   Partitioning aligns with `10-libc-runtime.md` §7's scope ordering.

2. **LLVM emitter placement.** → **DECIDED.** A **non-gating** `CM_WITH_LLVM`
   smoke check (build the LLVM emitter, lower one TU, assert it produces a valid
   `.ll`) is attached to **M5** as advisory CI. No milestone gates on it; it can
   never become required.

3. **M8 decomposition.** → **DECIDED: keep one milestone with internal sub-gates**
   (M8.1 dynamic linking → M8.2 rich `-g`/DWARF-5 DIEs → M8.3 Mach-O → M8.4 COFF →
   M8.5 RISC-V → M8.6 MSVC/SEH). No formal renumber; brief order preserved.

4. **Compile-speed gating.** → **DECIDED.** A named **`compile-speed`** band is
   attached **post-M9** (advisory bands first, promoted to a gate only after
   correctness + codegen-quality are green). Not on the critical path.

5. **Capstone kernel/arch pinning.** → **DECIDED.** First `kernel-capstone`
   sub-gate pins a **specific LTS kernel tag + `x86-64 defconfig`, boots under
   QEMU**; arm64 `defconfig` boot is the second sub-gate; config breadth widens
   after. (Exact tag chosen at capstone-time against then-current LTS.)

6. **macOS-host dev loop vs Linux-first slice.** → **DECIDED = P3
   (`13-resolutions.md` §0).** **No Darwin codegen target**, not even non-gating.
   macOS/arm64 is editor + stage0 cross-host only; the dev loop targets Linux ELF
   under QEMU from day one. Mach-O codegen remains a pure M8.3 concern.

## 9a. New obligations absorbed from `13-resolutions.md`

`13-resolutions.md` §13 adds these gated items to the milestones above:

| Item | Milestone |
|------|-----------|
| `__has_builtin`-truthful builtin manifest infra (grows to M9) | M1 |
| Single top-level ICE `setjmp` + repro-on-ICE in the driver | M0 |
| 3-host determinism matrix incl. **macOS-arm64** | M0 |
| Decimal-FP keywords parse+typecheck (eval deferred) | M3 |
| Fat-ELF `.cmir` LTO carrier + `cmld` `.cmir` section classifier | M5–M6 |
| `CM_UB_C11_FORWARD_PROGRESS` narrow flag (on at `-O2`) | M5 |
| CMIR assumption-region scope construct | M5 |
| Defined-behavior-only **gating** differential config | M5 |
| `CM_WITH_LLVM` non-gating smoke check | M5 |
| NDJSON-on-fd diagnostic sink + cross-process loc re-map | M6 |
| DWARF-5 line+CFI spine (M4 minimal) → rich DIEs (M8.2) | M4 / M8.2 |
| `CM_OBJECT_FREESTANDING` `libcm_object` build mode (shared structs) | M8.1 |
| `cmlibc-bootstrap` named subset gate | M7 |
| MSan-over-self-hosted gate | M9 |
| `compile-speed` advisory bands | post-M9 |
