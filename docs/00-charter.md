# 00 — Project Charter

> **Status:** design (pre-implementation). No code exists yet; this document and its
> siblings `01`–`12` are the deliverable.
> **Authority:** This charter is subordinate to `DECISIONS.md` (the locked decision
> brief). Where this document elaborates, it does so without contradicting the brief.
> Any genuine tension is flagged in [Open questions](#open-questions), never silently
> resolved.

This is the lead document of the `cm` design set. It fixes the **mission**, the **full
scope**, the **non-goals**, the **guiding principles**, and the **honest scope note**
that every other document inherits. It is deliberately pedantic: downstream docs cite
this charter as the constitutional layer, and the consistency critic checks all docs
against it.

---

## 1. Identity

- **Project name:** `cm` — "C minus".
- **Namespace / prefix discipline** (binding on every other doc):
  - binaries: `cm…` (e.g. `cmcc`, `cmas`, `cmld`, `cmld.so`, `cmar`, `cmnm`, …);
  - libraries: `libcm_*` (e.g. `libcm_support`, `libcm_object`, `libcm_ir`);
  - macros: `CM_*`;
  - public C symbols: `cm_*`.
  - **Exception (`cmlibc`/`cmrt` shipped runtime symbols):** the `cm_*`
    public-symbol rule governs the toolchain's *own* API; the symbols `cmlibc`
    and `cmrt` ship as the C runtime — ISO C/POSIX names (`malloc`, `printf`,
    …), ABI-fixed helper names (e.g. `__divti3`), and `__cm_*` internals — are
    **exempt** from `cm_*` (they cannot be renamed without breaking the ABI).
    See `10-libc-runtime.md` §1.3.
- **License:** **AGPL-3.0** (already present as repo `LICENSE`). Strong network
  copyleft. We may read and adapt GPL/AGPL reference code (gcc, binutils, glibc).
  Downstream proprietary embedding is restricted — this is an accepted, deliberate
  consequence.
- **Implementation language:** **pure C23, and C only — forever.** See
  [§4 Non-goals](#4-non-goals).

---

## 2. Mission

> **Build a complete, self-hosting C toolchain from scratch in pure C23** —
> preprocessor, compiler (own SSA IR + native and optional LLVM backends), assembler,
> linker, dynamic loader, full binutils, archiver + LTO, runtime, and a complete libc —
> sufficient to compile essentially any standard C software, to ultimately compile the
> Linux kernel, and to compile itself with a bit-identical 3-stage bootstrap; rivaling
> GCC/binutils/glibc and LLVM/lld/compiler-rt/musl in conformance, coverage, and rigor.

Expanded into commitments:

1. **Complete.** Every link in the chain from C source text to a running, dynamically
   linked process is an in-tree deliverable: preprocessing, compilation, assembly,
   linking, loading, archiving, the binutils inspection/manipulation suite, the runtime
   support objects, and a hosted + freestanding C library. No "borrow a system tool and
   call it done" at the final milestone (see the scaffolding exception in §6).
2. **Self-hosting.** `cm` compiles `cm`. The acceptance gate is a **bit-identical
   3-stage bootstrap** (`stage2 ≡ stage3`), enforced in CI. See `11-build-and-test.md`
   and `12-roadmap.md`.
3. **Broad source coverage.** "Essentially any standard C software" — strict C89→C23
   plus the GNU extension set required by real-world code (and ultimately the Linux
   kernel). Dialect/extension policy lives in `04-frontend.md`; the standards lineage is
   summarized in §5.
4. **Rivalrous quality.** Conformance, coverage, and rigor are measured against
   {gcc, binutils, glibc} and {clang, lld, compiler-rt, musl}. Quality is gated by named
   test suites, not by assertion (see `11-build-and-test.md`).
5. **Far-horizon capstone.** "Compile the Linux kernel" is the capstone gate, not an
   early milestone — see [§7 Honest scope note](#7-honest-scope-note).

---

## 3. Scope — the full component set

Every row below is a **first-class, from-scratch deliverable**. None is optional; none
is wrapped around a third-party tool in the final product. The detailed architecture and
data flow connecting them is `01-architecture.md`; each component's spec lives in the doc
cited in the right-hand column.

### 3.1 Binaries and libraries

| Component | Role | Rivals | Spec'd in |
|-----------|------|--------|-----------|
| `cmcpp` | preprocessor (translation phases 1–6) | `gcc -E` | `04-frontend.md` |
| `cmcc` | compiler driver + C23 → AST → sema → CMIR → opt → backend | gcc / clang | `04`,`05`,`06`,`07` |
| `cmas` | assembler: asm text → object | gas | `09-as-ld-loader.md` |
| `cmld` | linker: objects → exe/.so; static + dynamic; LTO | ld / lld | `09-as-ld-loader.md` |
| `cmld.so` | dynamic loader / runtime linker | ld.so / dyld | `09-as-ld-loader.md` |
| `cmar` | archiver (static + thin archives), ranlib role | ar / ranlib | `08-formats-binutils.md` |
| `cmnm`, `cmobjdump`, `cmobjcopy`, `cmreadelf`, `cmstrip`, `cmsize`, `cmstrings`, `cmaddr2line` | binutils inspection/manipulation suite | binutils | `08-formats-binutils.md` |
| `cmrt` | runtime: crt0/crtbegin/crtend, compiler builtins, unwinder | compiler-rt / libgcc | `10-libc-runtime.md` |
| `cmlibc` | complete hosted + freestanding C library | glibc / musl | `10-libc-runtime.md` |
| `libcm_support` | arenas, containers, diagnostics, source manager, deterministic I/O | — | `02`,`03` |
| `libcm_object` | read/write ELF / Mach-O / COFF / CMO | libbfd / llvm-object | `08-formats-binutils.md` |
| `libcm_ir` | CMIR (SSA IR), verifier, textual round-trip | — | `05-cmir.md` |

Plus one piece of project infrastructure that is *also* an owned, tested component:

| Component | Role | Spec'd in |
|-----------|------|-----------|
| `build` (from `build.c`) | our own tiny nob/redo-style build tool, zero external deps | `11-build-and-test.md` |

### 3.2 Targets, formats, and ordering (scope boundaries)

These constrain *what is in scope when*; the rationale and detail are in
`01-architecture.md`, `07-backend.md`, `08-formats-binutils.md`, and `12-roadmap.md`.

- **Targets:** x86-64 (SysV) **and** arm64/AArch64 (AAPCS) are **co-equal from day one**
  — this is a deliberate forcing function for a clean target abstraction, not a
  late-bound port. RISC-V is later.
- **Formats:** **ELF first**, then Mach-O, then COFF/PE. **CMO** (in-house format)
  throughout. Every format tool is **bimodal** — a clean native CMO path and an exact
  standards-compliant path behind one `libcm_object` interface (see §5 and
  `08-formats-binutils.md`).
- **First vertical slice:** Linux / x86-64 / ELF / **static** executables — while the
  backend abstraction must already accommodate arm64 in that same slice.

### 3.3 Architecture posture (scope-shaping decisions)

Stated here because they bound scope; elaborated in the cited docs.

- **Own SSA IR ("CMIR")** behind a **pluggable backend interface**. A **native backend
  is the default**; an **optional LLVM-IR emitter** sits behind `CM_WITH_LLVM` and is
  **never required** to build or run the native path. (`05-cmir.md`, `07-backend.md`.)
- **CMIR is C-shaped:** no C++ exception edges / `invoke` / `landingpad` as core
  concepts. DWARF EH appears only as needed for `__attribute__((cleanup))` and
  `setjmp`/`longjmp`. This keeps the IR minimal. (`05-cmir.md`.)
- **Dual asm path:** the integrated object emitter is the **default fast path** (clang
  style); `-S` emits text assembly that feeds `cmas`. (`07-backend.md`,
  `09-as-ld-loader.md`.)

---

## 4. Non-goals

These are **hard, permanent constraints**, not deferrals. Violating any of them is a
charter breach, not a feature request.

- **C-only, forever.** The entire toolchain is implemented in **pure C23**. There will
  **never** be C++, Rust, or any other implementation language in the source tree.
- **No non-C source frontends, ever.** `cm` compiles **C**. There is no C++ frontend, no
  Objective-C, no Fortran, no Go, no "language family." The single exception is
  **assembly**, which is not a general frontend but appears in exactly two well-bounded
  roles:
  1. as **compiler input** via inline asm (`asm`, `asm goto`, the full constraint
     language) within C translation units; and
  2. as the **standalone assembler's** (`cmas`) input and as `-S` output.
- **Assembly is the only other "language" handled.** No additional surface languages are
  in scope under any milestone.
- **Not a general IDE.** `cm` is a command-line toolchain. It is **not** an editor, a
  language server, a build orchestrator for arbitrary projects, a package manager, or a
  GUI. (Our `build` tool exists solely to build `cm` itself with zero external deps; it
  is not a general-purpose build system product.) Machine-readable diagnostics (JSON) are
  provided as a *diagnostic output format* — see `03-diagnostics.md` — not as an LSP/IDE
  integration promise.
- **No mandatory external dependencies.** See §5 (zero runtime deps). LLVM is optional
  and gated; the native path must stand alone.

---

## 5. Guiding principles

These principles are the lens through which every design decision in `01`–`12` is judged.

### 5.1 Pure C23, zero runtime dependencies

- Implementation is **C23 throughout**, using C23 idioms deliberately: `_BitInt`,
  `constexpr`, `typeof`/`typeof_unqual`, `nullptr`, `[[attributes]]`, `static_assert`,
  `<stdckdint.h>` checked arithmetic, designated initializers, compound literals. (The
  *compiler* must also *accept* these — feature acceptance is `04-frontend.md`'s scope;
  here they are an *implementation style* mandate.)
- **Zero external runtime dependencies.** No third-party libraries linked into shipped
  binaries. The native path depends only on the OS syscall surface and our own
  `libcm_support` / `cmlibc`. The optional LLVM backend (`CM_WITH_LLVM`) is the **only**
  permitted external dependency and is **never on the default build or run path**.
- **Zero external build dependencies.** Bootstrapping is `cc build.c -o build && ./build`
  (see `11-build-and-test.md`).

### 5.2 Total bit-identical determinism + `SOURCE_DATE_EPOCH`

Determinism is **load-bearing**, not a nicety — it is the substrate that makes the
3-stage bootstrap gate (`stage2 ≡ stage3`) meaningful and makes diagnostics reproducible.

- **Same input → byte-identical output** on any machine, any run, any year.
- **No hash-ordered iteration anywhere** in code that affects output. Any emitted
  collection (symbol tables, relocation lists, string tables, debug records) is sorted by
  a **stable, explicit key** before emission.
- **No raw addresses, no timestamps, no hostnames/usernames** baked into output. Where a
  timestamp is semantically required (e.g. archive member mtime, `__DATE__`/`__TIME__`),
  it is derived from **`SOURCE_DATE_EPOCH`** when set, and from a fixed sentinel
  otherwise.
- CI enforces determinism by **hashing outputs** and by requiring **`stage2 ≡ stage3`**.
- The full contract — including the arena/container rules that make non-determinism hard
  to write by accident — is `02-support-and-determinism.md`. Every other doc must
  conform to it.

### 5.3 Diagnostics + self-debugging as the lead axis

This is the **first thing we optimize for**, ahead of conformance and codegen
performance. Rationale: the toolchain's first and most demanding user is its own authors;
a transparent, introspectable toolchain is how a multi-year effort stays debuggable.
Detailed spec is `03-diagnostics.md`; the binding commitments are:

- **World-class diagnostics:** caret rendering, fix-its, macro-expansion stacks,
  gcc/clang-compatible message format, and a machine-readable **JSON** form.
- **Deep per-phase introspection:** dump tokens, AST, types, CMIR before/after each pass,
  regalloc decisions, relocations, and final emitted bytes.
- **A verifier at every stage boundary:** malformed IR / object / archive / etc. is a
  **hard error, never a silent miscompile**. (Verifiers: `05-cmir.md` for CMIR,
  `08-formats-binutils.md` for object/archive formats.)
- **`--debug-X` flags everywhere**, plus trace/replay tooling.

Only **after this spine is solid** does the ordering proceed:
**correctness / conformance → codegen performance → compile speed.** No document may
invert this ordering without flagging it here.

### 5.4 Standards, dialects, and UB policy — all flag-gated

(Full detail in `04-frontend.md` and `06-optimizer.md`; named here as principle so the
charter's scope is unambiguous.)

- **Standard lineage:** C89/C90, C99, C11, C17, **C23**, each `-std=`-gated. Strict
  conformance is first-class; `-pedantic-errors` flags every extension.
- **GNU extensions** required to build Linux (statement expressions, computed goto,
  `__attribute__`, nested functions, `typeof`, VLAs, case ranges, `__builtin_*`, full
  inline-asm constraints, **`asm goto`**, `__int128`, section/alias/visibility/aligned/
  naked attributes) are in scope.
- **MSVC extensions** (`__declspec`, SEH, `#pragma pack`, MS calling conventions) are a
  **later** milestone — the most divergent, lowest-priority surface.
- **Freestanding/embedded** (`-ffreestanding`, freestanding headers, custom entry,
  no-libc kernel-style builds) is in scope.
- **UB / optimization is a flag-gated spectrum, not a fixed philosophy.** UB exploitation
  **scales with `-O` level**, and **every exploiting assumption is an individually
  toggleable `-f…`/`-fno-…` flag**. `-O0` does **no** UB weaponization; `-Ofast` exploits
  it to the hilt. The optimizer **tags each transform with the assumption flag it
  requires** rather than assuming UB freely. `-Os`/`-Oz` ship too. (`06-optimizer.md`.)

### 5.5 Dual-format posture

(Detail in `08-formats-binutils.md`; principle here so scope is bounded.)

- **Our own formats** (CMO objects/archives, CMIR-in-object container) are
  **self-compatible only** — our tools agree with each other; no external tool must read
  them; they may be clean/ideal.
- **Standard formats** (ELF first; Mach-O, COFF later) are **externally compatible** —
  our ELF objects link with gcc/clang objects; `cmld` consumes system `.a`/`.so`; our
  binaries run under the system loader; our binutils read others' files.
- Hence every format tool is **bimodal** behind one `libcm_object` interface.

### 5.6 AGPL-3.0 as a deliberate posture

AGPL-3.0 is chosen for strong network copyleft. We may study and adapt GPL/AGPL
reference implementations. The cost — restricted downstream proprietary embedding — is
**accepted**, not a problem to engineer around.

### 5.7 Vertical-slice + spec-gated progression

We **always keep an end-to-end working toolchain** for an expanding subset of inputs,
and we **widen that subset only when a named test suite gates the widening**. We do not
build whole layers horizontally and integrate at the end. The concrete milestone ladder
(M0 … capstone) is `12-roadmap.md`. This principle, combined with co-equal x86-64/arm64
from day one, is the central risk-management strategy for a multi-year build.

---

## 6. Bootstrap and dependency floor (scope caveat)

A bounded, **temporary** exception to "no system tools in the final product":

- During bring-up we **may** use the **system `as` / `ld` as scaffolding** so `cmcc` can
  produce runnable binaries **before** `cmas` / `cmld` exist.
- This scaffolding is **removed at a defined milestone gate** in `12-roadmap.md`. It is
  never part of the shipped, self-hosted toolchain.
- Bootstrap chain: **stage0** built by host gcc/clang → **stage1** built by stage0
  `cmcc` → **stage2** built by stage1 (with `cmlibc`) → **stage2 ≡ stage3** bit-identical
  is the **self-host gate**. (`11-build-and-test.md`.)

> **Environment note (open item carried from the brief):** development, CI, and the first
> target host are intended to be **Linux** (arm64 and/or x86-64). The current checkout
> appears to be **macOS/arm64** (clang available; no gcc, no Linux). The Linux-first
> slice therefore requires a Linux dev box, VM, or container for build+run+test. This
> does **not** affect the architecture; `11-build-and-test.md` must call it out
> explicitly. Tracked in [Open questions](#open-questions).

---

## 7. Honest scope note

> This is a **multi-year effort**, comparable in total surface to {gcc, binutils, glibc}
> or {clang, lld, compiler-rt, musl} **combined**. "Builds the Linux kernel" is a
> **far-horizon capstone gate, not an early milestone** — the kernel is among the most
> extension-dependent C programs in existence (full inline-asm constraints, `asm goto`,
> exotic attributes, linker scripts, exact per-arch ABI). Progression is
> **vertical-slice + spec-suite-gated**: always keep an end-to-end working toolchain for
> an expanding subset, and let named test suites gate each widening.

Reader's takeaway: judge progress by *which vertical slice currently works end-to-end and
which suite gated it* — never by raw component count or lines written. Early milestones
deliberately handle a *tiny* C subset on *one* target, fully, rather than a large subset
partially.

---

## 8. How the pieces relate (orientation)

A one-screen mental model; the authoritative pipeline and data-flow diagram is
`01-architecture.md`.

```
  .c ──cmcpp──▶ tokens ──cmcc{lex,parse,sema}──▶ AST+types ──▶ CMIR ──opt──▶ CMIR
                                                                   │
                                          (verifier at every boundary; --debug-X dumps)
                                                                   ▼
                                                          backend (native default
                                                          | LLVM emitter, gated)
                                                                   │
                              default fast path ◀──────────────────┤────────▶ -S text asm ──cmas──▶
                                       │                                                            │
                                       ▼                                                            ▼
                                  CMO / ELF object ◀───────────── libcm_object (bimodal) ──────────┘
                                       │
                          cmar (archives) ─┐
                                           ▼
                                         cmld ──▶ exe / .so ──(run-time)── cmld.so + cmrt + cmlibc
                                           ▲
                  binutils (cmnm, cmobjdump, cmreadelf, cmobjcopy, cmstrip, cmsize,
                            cmstrings, cmaddr2line) inspect/transform objects & images
```

Foundational libraries (`libcm_support`, `libcm_object`, `libcm_ir`) underlie everything;
`libcm_support` (arenas/containers/diagnostics/source-manager/deterministic-I/O) is the
literal substrate that enforces §5.1–§5.3.

---

## 9. Document reading order

Read in this order. `DECISIONS.md` overrides everything; this charter (`00`) sets tone
and constraints for `01`–`12`.

| File | Title |
|------|-------|
| `DECISIONS.md` | locked decision brief (**source of truth**) |
| `00-charter.md` | **this document** — mission, scope, non-goals, principles |
| `01-architecture.md` | component map, pipeline, data flow |
| `02-support-and-determinism.md` | arenas, containers, determinism contract |
| `03-diagnostics.md` | diagnostics + self-debugging spine (lead axis) |
| `04-frontend.md` | cpp, lex, parse, types, sema |
| `05-cmir.md` | CMIR SSA IR spec |
| `06-optimizer.md` | pass manager + passes + LTO |
| `07-backend.md` | backend interface, native codegen, ABI, debug info |
| `08-formats-binutils.md` | libcm_object, CMO, ELF, binutils |
| `09-as-ld-loader.md` | assembler, linker, dynamic loader |
| `10-libc-runtime.md` | cmrt + cmlibc |
| `11-build-and-test.md` | build tool, test/fuzz/sanitizer/CI strategy |
| `12-roadmap.md` | spec-gated milestones M0 … capstone |

---

## Open questions

> **RESOLVED.** Every item below is adjudicated with a binding ruling in [`13-resolutions.md`](13-resolutions.md). The text is retained for rationale/traceability; where an item says "needs a decision / confirm / needs owner," read it as **decided in `13`** — consult that doc for the ruling.

These are tensions or unresolved items the consistency critic should track. None
silently diverges from `DECISIONS.md`; each is surfaced rather than resolved here.

1. **Dev/CI host vs. Linux-first slice (carried from the brief).** The brief states
   development/CI/first-host is Linux, but notes the current checkout is macOS/arm64 with
   only clang. The architecture is unaffected, but the *operational* bootstrap requires a
   Linux box/VM/container. `11-build-and-test.md` must make this explicit; this charter
   only flags it. Question for the critic: ensure no doc assumes a Linux dev environment
   is already present, and ensure `stage0` build instructions account for clang-only
   macOS scaffolding if early work happens there.

2. **`SOURCE_DATE_EPOCH` vs. the no-timestamps rule for our own formats.** §5.2 forbids
   timestamps in output and also mandates honoring `SOURCE_DATE_EPOCH`. For CMO (our
   self-compatible format) the cleanest stance is to **omit** mtime fields entirely; for
   ELF/archive externally-compatible output, fields that conventionally hold a timestamp
   should be driven by `SOURCE_DATE_EPOCH` (or a fixed sentinel). `08-formats-binutils.md`
   should pin down, per field, whether it is omitted, zeroed, or epoch-driven. Flagged so
   the two rules are reconciled consistently across format docs.

3. **AGPL boundary for the optional LLVM backend.** `CM_WITH_LLVM` links a permissively
   (Apache-2.0-with-LLVM-exception) licensed dependency into an AGPL-3.0 work. This is an
   optional, non-default path and almost certainly fine, but `07-backend.md` should note
   the license-compatibility stance explicitly so downstream packagers are not surprised.

4. **"Bit-identical across any machine" vs. host C library float/locale behavior in
   stage0.** Total reproducibility (§5.2) must hold for `cm`'s *output*, but stage0 is
   built by an arbitrary host gcc/clang against an arbitrary host libc. Determinism of the
   *toolchain's emitted artifacts* must not depend on host float formatting, locale, or
   `qsort` tie-breaking. `02-support-and-determinism.md` should state that determinism is
   a property of our own emission code (own formatting, own stable sort), independent of
   host-libc behavior, so the guarantee survives the stage0 host variance.
