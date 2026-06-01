# 01 — Toolchain Architecture Overview

> Scope: this is **the map** of the `cm` toolchain — the component inventory,
> the end-to-end pipeline, the intermediate artifacts, the driver/process model,
> and the two big structural postures (dual asm path, dual format path). It does
> **not** specify any single component in depth; those live in `03`–`10` and are
> cross-referenced throughout. It assumes the locked decisions in `DECISIONS.md`.
>
> No implementation exists yet. All C below is **illustrative C23 API sketch**,
> not shipping code. All names obey the locked namespace: binaries `cm*`,
> libraries `libcm_*`, macros `CM_*`, public symbols `cm_*`.

---

## 1. Purpose and reading guide

`cm` is a complete, self-hosting C toolchain written in pure C23: preprocessor,
compiler, assembler, linker, dynamic loader, archiver, a full binutils suite, a
runtime, and a complete libc — plus three shared libraries that the binaries are
built on. This document explains how those pieces fit together so a reader can
trace a single `.c` file all the way to a running process and know which
component owns each step, which artifact crosses each boundary, and which deeper
doc to open for detail.

The toolchain has **eleven first-class binaries/libs from the brief** plus the
binutils sub-binaries, organized into three layers:

```
              ┌──────────────────────── DRIVERS / BINARIES ─────────────────────────┐
   cmcpp  cmcc  cmas  cmld  cmld.so  cmar  cmnm cmobjdump cmobjcopy cmreadelf
                                              cmstrip cmsize cmstrings cmaddr2line
              │                                                                     │
   cmrt (runtime objects/builtins)         cmlibc (the C library)
              └─────────────────────────────────────────────────────────────────────┘
                                          │ all built on ↓
              ┌──────────────────────── SHARED LIBRARIES ──────────────────────────┐
        libcm_support      libcm_object        libcm_ir
        (arenas, diag,     (ELF/Mach-O/COFF/   (CMIR SSA IR,
         containers,        CMO read+write,     verifier, text
         srcmgr, det. I/O)  bimodal)            round-trip)
              └─────────────────────────────────────────────────────────────────────┘
```

The lead axis (per `DECISIONS.md` §"Lead axis") is **diagnostics + self-debugging**.
Architecturally this means three cross-cutting requirements that touch *every*
box above and are therefore stated here once:

1. **A verifier at every stage boundary.** Tokens, AST, types, CMIR (before/after
   each pass), the relocatable object, the linked image — each has a checker that
   turns malformed intermediate state into a hard, located error rather than a
   silent miscompile. See `02` and `05`.
2. **Introspection at every boundary.** Every component accepts `--debug-X` /
   `--dump-X` flags emitting the artifact crossing that boundary in a stable,
   human- and machine-readable form. See `03`.
3. **Total bit-identical determinism.** Every artifact below is a pure function of
   its inputs (plus `SOURCE_DATE_EPOCH`); no timestamps, no addresses, no
   hash-ordered iteration. See `02`.

---

## 2. Component map

### 2.1 Driver binaries

| Binary | Role | Deeper doc |
|--------|------|-----------|
| `cmcpp` | Preprocessor: C translation phases 1–6 (charset, line splice, tokenize, macro expand, directives, string concat). Standalone `gcc -E` analogue, and a library that `cmcc` calls in-process. | `04` |
| `cmcc` | Compiler **driver + frontend + middle-end + backend**: orchestrates all phases, parses C23 → AST → sema → CMIR → opt → native (or LLVM) backend → integrated object emit (or `-S` text). Also the top-level *toolchain driver* that shells out to `cmas`/`cmld`. | `04`–`07` |
| `cmas` | Assembler: assembly text → relocatable object (CMO or ELF). Consumes `cmcc -S` output and hand-written `.s`. | `09` |
| `cmld` | Linker: relocatable objects + archives → executable or shared object; static and dynamic linking; LTO over CMIR-in-object. | `09` (LTO opt half: `06`) |
| `cmld.so` | Dynamic loader / runtime linker: maps the image, resolves `DT_NEEDED`, performs relocations + lazy binding, runs init/fini. | `09` |
| `cmar` | Archiver: static + thin `.a` archives, symbol-index (ranlib) role. | `08` |
| `cmnm`, `cmobjdump`, `cmobjcopy`, `cmreadelf`, `cmstrip`, `cmsize`, `cmstrings`, `cmaddr2line` | Binutils suite: inspect/transform objects, archives, and images. Thin CLIs over `libcm_object` + `libcm_support`. | `08` |

### 2.2 Runtime and library deliverables

| Component | Role | Deeper doc |
|-----------|------|-----------|
| `cmrt` | Runtime support objects and the compiler-support library: `crt0`/`crtbegin`/`crtend` (and `crti`/`crtn` style glue), compiler builtins (soft-float, `__int128` helpers, `memcpy`/`memset` lowering targets, atomics fallbacks), and the stack unwinder used by `__attribute__((cleanup))` and `setjmp`/`longjmp` EH. Rivals compiler-rt / libgcc. | `10` |
| `cmlibc` | Complete hosted **and** freestanding C library (headers + `libc.a`/`libc.so`). Rivals glibc / musl. | `10` |

`cmrt` and `cmlibc` are *outputs* of the toolchain (compiled by `cmcc`) as well as
*inputs* to every link of a normal program (the driver injects them). They are
not part of the compile pipeline of an arbitrary user `.c`; they are linked in.

### 2.3 Shared libraries (the substrate)

| Library | Owns | Deeper doc |
|---------|------|-----------|
| `libcm_support` | Arena allocators, deterministic containers (no hash-ordered iteration), the diagnostics engine, the source manager (file/line/column/macro-expansion mapping), and deterministic buffered I/O. Every binary links it — **except `cmld.so`**, the dynamic loader, which runs pre-libc and links only a tiny freestanding subset, **not** the arenas/diag spine (see `09-as-ld-loader.md` §8.1). | `02`, `03` |
| `libcm_object` | The single bimodal interface for reading/writing **ELF, Mach-O, COFF, and CMO** objects and archives. All format knowledge lives here; `cmas`, `cmld`, `cmar`, the binutils, and `cmcc`'s integrated emitter all go through it. | `08` |
| `libcm_ir` | The CMIR in-memory model, its verifier, and its textual round-trip (parse + print). Shared by `cmcc` (producer), the optimizer, the backend, and `cmld` (LTO consumer). | `05` |

**Dependency direction (acyclic):**

```
   binaries  ──►  libcm_object ──►┐
      │      ──►  libcm_ir     ──►┼──►  libcm_support   (leaf; depends on nothing in-tree)
      └──────────────────────────►┘
```

`libcm_support` is the leaf and depends on nothing else in-tree. `libcm_object`
and `libcm_ir` depend only on `libcm_support`. No back-edges: the support layer
never depends on IR or object code. This keeps the substrate testable in
isolation and is enforced by the build tool (`build.c`, see `11`).

---

## 3. The pipeline: C source → running process

### 3.1 Canonical end-to-end diagram

This is the default (integrated, native-backend) path for one translation unit
linked into one executable. Boxes are components; `« »` are artifacts that cross
a boundary; the deeper doc owning each step is annotated on the right.

```
   foo.c   bar.c   (C23 source + headers)
     │                                                            ┌── owning doc ──┐
     ▼
 ┌───────────────────────────── cmcc (driver) ───────────────────────────────────┐
 │                                                                                │
 │   ╔══════════════ FRONTEND (per translation unit) ═════════════╗               │
 │   ║                                                            ║               │
 │   ║   cmcpp (in-process)                                        ║   04          │
 │   ║      « preprocessed token stream »  ──(--dump-tokens)       ║               │
 │   ║         │                                                   ║               │
 │   ║         ▼  lex + parse                                       ║   04          │
 │   ║      « AST »                        ──(--dump-ast)           ║               │
 │   ║         │                                                   ║               │
 │   ║         ▼  sema + type checking                              ║   04          │
 │   ║      « typed AST »   ── verify ──►  (hard error if bad)      ║   04          │
 │   ╚════════════════════════════│═══════════════════════════════╝               │
 │                                ▼  IR-gen                                        │
 │   ╔══════════════ MIDDLE-END ═══════════════════════════════════╗   05          │
 │   ║      « CMIR (SSA) »    ── verify ──► (hard error if bad)      ║              │
 │   ║         │            ──(--dump-cmir / --emit-cmir text)       ║   05          │
 │   ║         ▼  pass manager (each pass: verify after)             ║   06          │
 │   ║      « optimized CMIR »  ──(--dump-cmir=after-<pass>)         ║   06          │
 │   ╚════════════════════════════│═══════════════════════════════╝               │
 │                                ▼  backend (native default | LLVM if CM_WITH_LLVM)│
 │   ╔══════════════ BACKEND ══════════════════════════════════════╗   07          │
 │   ║   isel → regalloc → schedule → frame layout                  ║              │
 │   ║      « machine IR / MC »  ──(--dump-mir, --debug-regalloc)    ║   07          │
 │   ╚═══════════│══════════════════════════════════════│══════════╝               │
 │              │ (default fast path)            (-S path)│                         │
 │              ▼  integrated object emitter      ▼  text asm printer               │
 │      « relocatable object »            « foo.s (asm text) »          07 / 09     │
 │      (CMO or ELF, via libcm_object)            │                                 │
 │              │                                 ▼                                 │
 │              │                              cmas (or system as scaffold) ──► obj │  09
 │              └──────────────┬──────────────────┘                                 │
 │                             ▼                                                    │
 └─────────────────────────────│───────────────────────────────────────────────────┘
                               ▼
                    « foo.o, bar.o »   ── verify (object) ──► (hard error)          08
                               │
                  ┌────────────┴───────────────┐
                  ▼  (optional: collect into)   │
              cmar ──► « libX.a (archive) »      │                                   08
                  └────────────┬───────────────┘
                               ▼
        crt0.o crtbegin.o crtend.o (cmrt) ─┐                                          10
        libc.a / libc.so (cmlibc) ─────────┤
                               │           │
                               ▼           ▼
                    cmld (or system ld scaffold)                                      09
                       │  resolve symbols, relocate, layout
                       │  LTO over CMIR-in-object if -flto
                       ▼
                  « a.out (ELF exe or .so) »  ── verify (image) ──► (hard error)      09
                               │
                               ▼  exec()
                    cmld.so  (only if dynamically linked)                             09
                       │  map segments, resolve DT_NEEDED, relocate,
                       │  lazy-bind PLT, run init_array
                       ▼
                  running process
```

### 3.2 Phase order and translation-phase mapping

`cmcpp` implements C translation phases 1–6 (`DECISIONS.md` §Standards; detail in
`04`). The compiler proper continues with phase 7 (syntax/semantics) and the
final phase 8 (linking) is `cmld`. The integrated path does not serialize the
token stream or asm text between phases 6 and 7 — it hands in-memory tokens to
the parser. The serialized artifacts (`--dump-tokens`, `-E`) exist for
introspection and the standalone-tool contract, not as a required transport.

---

## 4. Dual asm path (default integrated emitter vs `-S` text)

Per `DECISIONS.md` §"Dual asm path", `cmcc` has two ways to leave the backend:

```
         backend machine-level representation (post-regalloc/frame)
                       │
        ┌──────────────┴───────────────────────────┐
        │ DEFAULT (no -S)                            │ -S requested
        ▼                                            ▼
   integrated object emitter                    text asm printer
   (in-process, libcm_object)                   (in-process)
        │                                            │
        ▼                                            ▼
   « foo.o » directly                           « foo.s »
                                                     │
                                                     ▼
                                                 cmas  ──►  « foo.o »
```

- **Integrated object emitter (default, the fast path — clang-style).** The
  backend's machine representation is encoded straight into a relocatable object
  via `libcm_object`, with **no text round-trip**. This is the normal compile
  path and the one optimized for speed and determinism. It and `cmas` share the
  *same* encoding logic in `libcm_object`, so the two paths must produce
  byte-identical objects for the same input (a CI invariant; see §10).
- **`-S` text path.** The backend prints human-readable assembly. This feeds
  `cmas`, supports hand-auditing, and exercises the assembler. With `-S` the
  driver stops after emitting `.s` unless an output object/exe is also requested
  (in which case it invokes `cmas`).
- `-c` stops after producing the object (integrated path) and does not link.
- Assembling a hand-written `.s` always goes through `cmas` (or the system `as`
  scaffold during bring-up; see §8).

**Invariant (asm-path equivalence):** for any TU, `cmcc -c foo.c` (integrated)
and `cmcc -S foo.c && cmas foo.s` must yield byte-identical objects on a given
target/format. Divergence is a bug, caught by the determinism CI.

---

## 5. Dual-format posture at the architecture level

Per `DECISIONS.md` §"Dual-format posture", `cm` deals in two classes of format,
and **`libcm_object` is the single seam** between them:

```
                          libcm_object  (one public interface)
                          ┌───────────────────────────────────┐
   self-compatible  ◄─────┤  CMO backend     (clean, ideal)    │
   (our tools only)       │                                    │
                          │  ELF backend     (exact, standard) ├─────► externally
   external-compat  ◄─────┤  Mach-O backend  (later)           │       compatible
   (gcc/clang/system)     │  COFF/PE backend (later)           │       (link with
                          └───────────────────────────────────┘        gcc/clang,
                                                                        run under
                                                                        system loader)
```

- **Our own formats — CMO objects/archives and the CMIR-in-object container —
  are self-compatible only.** No external tool needs to read them, so they are
  free to be clean and ideal. **The default `.o` for ordinary `cmcc -c` is ELF**
  (external-compat is the common case); **CMO is selected automatically only for
  `-flto`** and on explicit `--format=cmo`, and is the natural carrier for
  CMIR-in-object LTO (fast all-CMO links use it directly; ELF-destined LTO uses a
  fat ELF object with a `.cmir` section). See `13-resolutions.md` §1–2.
- **Standard formats are externally compatible.** Our ELF objects link with
  gcc/clang objects; `cmld` consumes system `.a`/`.so`; our executables run under
  the system loader; our binutils read others' files. ELF is first; Mach-O and
  COFF later (`DECISIONS.md` §Targets).
- **Every format tool is bimodal.** One `libcm_object` interface, two (eventually
  four) backends behind it. The pipeline boxes above (`cmas`, `cmld`, `cmar`,
  binutils, the integrated emitter) are format-agnostic; the format is chosen by
  flag/target and dispatched inside `libcm_object`. Full layout and the
  ELF/CMO mode switch live in `08`.

The first vertical slice (`DECISIONS.md` §Targets) is **Linux / x86-64 / ELF /
static**, but the backend and `libcm_object` abstractions must already
accommodate arm64 and CMO in that same slice (co-equal target abstraction).

---

## 6. Data flow and intermediate artifacts

Every boundary-crossing artifact, who produces it, who consumes it, its carrier,
and how to introspect it:

| Artifact | Producer → Consumer | Carrier / format | Introspect via | Verifier? |
|----------|---------------------|------------------|----------------|-----------|
| Preprocessed token stream | `cmcpp` → parser | in-memory tokens (serializable to text) | `-E`, `--dump-tokens` | lexical well-formedness |
| AST | parser → sema | in-memory tree (arena) | `--dump-ast` | structural |
| Typed AST | sema → IR-gen | in-memory tree (arena) | `--dump-ast=typed` | type/sema verifier |
| CMIR (SSA) | IR-gen → optimizer | in-memory (`libcm_ir`); text round-trip; CMIR-in-object container | `--dump-cmir`, `--emit-cmir` | CMIR verifier (`05`) |
| Optimized CMIR | optimizer → backend | same | `--dump-cmir=after-<pass>` | CMIR verifier after each pass |
| Machine IR / MC | backend isel/regalloc → emitter | in-memory | `--dump-mir`, `--debug-regalloc` | machine verifier |
| Relocatable object `.o` | integrated emitter **or** `cmas` → `cmld`/`cmar` | CMO or ELF (`libcm_object`) | `cmobjdump`, `cmreadelf`, `cmnm` | object verifier |
| Asm text `.s` | `-S` printer → `cmas` | text | the file itself | `cmas` re-parse |
| Archive `.a` | `cmar` → `cmld` | CMO/ELF archive + symbol index | `cmnm`, `cmobjdump` | archive verifier |
| Linked image (exe/.so) | `cmld` → `cmld.so`/OS | ELF (Mach-O/COFF later) | `cmreadelf`, `cmobjdump`, `cmsize` | image verifier |
| CMIR-in-object (LTO) | `cmcc -flto` → `cmld` LTO | CMO container holding CMIR | `--emit-cmir`, `cmobjdump` | CMIR verifier at link time |

Notes:

- **No on-disk artifact between frontend phases** in the integrated path. The
  serializable forms exist for the dump flags and the standalone-tool contract.
- The **CMIR-in-object container** is how LTO works: with `-flto`, the object a
  TU produces carries serialized CMIR (in a CMO container) instead of (or beside)
  machine code; `cmld` deserializes, re-runs the optimizer/backend across the
  whole program, and emits the final image. Owned by `libcm_ir` + `libcm_object`;
  pass detail in `06`.
- Each artifact is a deterministic function of its inputs; collections within
  (symbol tables, relocation lists) are sorted by stable key (`02`).

---

## 7. Process / driver model

`cmcc` is the **toolchain driver** (gcc/clang `cc1`+driver fused, but with the
phases mostly in-process). It owns argument parsing, phase sequencing, temp-file
management, and sub-process orchestration.

### 7.1 In-process vs out-of-process

```
   cmcc (one process)
   ├── cmcpp           : in-process library call (not a fork)        [04]
   ├── lex/parse/sema  : in-process                                   [04]
   ├── IR-gen/opt      : in-process (libcm_ir, optimizer)             [05][06]
   ├── backend         : in-process (native, or LLVM if CM_WITH_LLVM) [07]
   ├── integrated emit : in-process (libcm_object)              ← default object out
   │
   ├── cmas            : OUT-of-process (only on -S, or .s inputs)     [09]
   └── cmld            : OUT-of-process (the final link step)          [09]
```

The frontend/middle-end/backend run **in one process** for the default compile;
this is the fast path and the source of the integrated-emitter speed/determinism
win. The driver only forks for **assembling text** (`cmas`) and **linking**
(`cmld`) — the two steps that are independent programs and that may, during
bring-up, be the *system* `as`/`ld` instead (§8).

### 7.2 Driver responsibilities

1. **Classify inputs** by extension/flag: `.c`/`.i` (compile), `.s`/`.S`
   (assemble), `.o` (link), `.a`/`.so` (link inputs).
2. **Compute the phase chain** per input and honor stop flags: `-E` (stop after
   preprocess), `-S` (stop after asm text), `-c` (stop after object), default
   (link to executable). `-flto` redirects object emission to CMIR-in-object and
   shifts opt/backend into `cmld`.
3. **Select format and target**: `-target`, `-m…`, `--format=cmo|elf`. Defaults
   to the host/first-slice (Linux/x86-64/ELF). Co-equal arm64.
4. **Sequence sub-processes deterministically**: stable temp-file naming (no PIDs
   in reproducible mode), explicit argv construction, captured diagnostics. The
   driver must be reproducible — same args ⇒ same calls ⇒ same bytes.
5. **Inject runtime + libc** at link: `cmrt` startup objects and `cmlibc`
   (`-nostdlib`/`-ffreestanding`/`-nostartfiles` suppress as appropriate) and the
   correct dynamic linker path (`cmld.so` or system ld.so) for dynamic links.
6. **Aggregate diagnostics** from in-process phases and from sub-tools into one
   diagnostic stream (`03`), preserving source/macro mapping across the boundary.
7. **Resolve `-O`/`-f…` to the UB-assumption set.** `cmcc`-the-driver maps the
   `-O` level (plus explicit `-f…/-fno-…` overrides) to a `cm_ub_set` and bakes
   it into the module. This driver-side `-O`→assumption resolution is **specified
   by the authoritative table in `06-optimizer.md` §9.1** (the assumption enum
   itself is owned by `05-cmir.md` §12.1); `01` does not maintain its own table.

### 7.3 Sub-tool invocation contract

`cmas` and `cmld` are invoked with an explicit, stable argv and communicate
results only via files + exit status + structured diagnostics on a known stream —
never via shared in-process state. This keeps them independently testable and
fuzzable (`11`) and lets the driver substitute the system tool transparently
(§8). The same contract applies whether the callee is `cmas`/`cmld` or the
system `as`/`ld` scaffold.

---

## 8. Bootstrap scaffolding: system `as`/`ld`

Per `DECISIONS.md` §"Bootstrap / dependency floor", during bring-up `cmcc` may
emit `-S` text and shell out to the **system `as`** and **system `ld`** so it can
produce runnable binaries before `cmas`/`cmld` are finished. Architecturally:

```
   bring-up:   cmcc -S ──► foo.s ──► [ system as ] ──► foo.o ──► [ system ld ] ──► exe
   target:     cmcc      ──► (integrated emit) ──► foo.o ──► [ cmld ] ──► exe
```

- The scaffold sits **behind the same §7.3 sub-tool contract**, so the driver
  swaps `cmas → as` / `cmld → ld` by config without other code knowing.
- The scaffold is a **temporary milestone-gated dependency**, removed at a defined
  gate (`12`). It does **not** influence the architecture: the integrated emitter
  and `cmas`/`cmld` are the real targets, and the self-host bootstrap
  (stage0→stage1→stage2≡stage3, `DECISIONS.md` §Bootstrap) is gated on our own
  tools, not the scaffold.
- The host caveat (`DECISIONS.md` §Host/dev/CI: checkout appears to be
  macOS/arm64 with clang and no gcc/Linux) means the Linux-first slice needs a
  Linux box/VM/container; that is a build/test concern (`11`), not an
  architectural one — but it does mean the *initial* scaffold `as`/`ld` may be
  clang/LLVM's on macOS during very early bring-up if a Linux box is unavailable.
  Called out here so the seam is designed format-agnostic from day one.

---

## 9. Where the optional LLVM backend plugs in

Per `DECISIONS.md` §"Architecture posture", the native backend is default and an
LLVM-IR emitter is **optional, behind `CM_WITH_LLVM`, never required** to build or
run the native path. The seam is the **backend interface** (spec in `07`):

```
   « optimized CMIR »  (libcm_ir)
          │
          ▼
   ┌──────────────────── backend interface (libcm_ir → target) ───────────────────┐
   │                                                                               │
   │   NATIVE backend (default)             LLVM-IR emitter (#if CM_WITH_LLVM)      │
   │   isel/regalloc/sched/frame            CMIR → LLVM IR → libLLVM codegen        │
   │        │                                    │                                  │
   │        ▼                                     ▼                                 │
   │   machine IR ──► integrated emit / -S   LLVM object / asm                      │
   └───────────────────────────────────────────────────────────────────────────────┘
```

- The LLVM path is selected at **build time** (`CM_WITH_LLVM` compile flag, which
  links libLLVM) and at **run time** (e.g. `-fuse-backend=llvm`). Absent the build
  flag, the flag is rejected and no LLVM symbol is referenced — the native path
  has zero LLVM dependency.
- Because **CMIR is C-shaped** (no C++ invoke/landingpad; DWARF EH only for
  `cleanup`/`setjmp`-`longjmp` — `DECISIONS.md` §Architecture posture), the
  CMIR→LLVM translation maps a deliberately minimal IR and need not model C++ EH.
- The LLVM emitter is an alternative *backend*, downstream of the optimizer; it
  does not replace the frontend, the optimizer, `libcm_object`, or the linker.
  Diagnostics/determinism contracts still apply to whatever object it produces.

### 9.1 Illustrative backend interface (C23 sketch, see `07` for the real spec)

```c
// libcm_ir / backend.h — ILLUSTRATIVE ONLY, not implementation.

typedef struct cm_module    cm_module;     // a verified CMIR module (libcm_ir)
typedef struct cm_target    cm_target;     // x86-64/SysV, arm64/AAPCS, ...
typedef struct cm_objbuf    cm_objbuf;     // owned by libcm_object

typedef enum cm_backend_kind {
    CM_BACKEND_NATIVE = 0,                 // default; always available
    CM_BACKEND_LLVM   = 1,                 // only if compiled with CM_WITH_LLVM
} cm_backend_kind;

typedef enum cm_emit_form {
    CM_EMIT_OBJECT = 0,                    // integrated emitter (fast path)
    CM_EMIT_ASM_TEXT,                      // -S
} cm_emit_form;

typedef struct cm_backend {
    cm_backend_kind kind;
    // Lower a verified CMIR module to either a relocatable object (via
    // libcm_object, format chosen on `tgt`) or assembly text.
    // Returns 0 on success; on failure emits located diagnostics and returns < 0.
    int (*emit)(const cm_module *m, const cm_target *tgt,
                cm_emit_form form, cm_objbuf *out_obj /*nullable*/,
                cm_diag_sink *diags);
} cm_backend;

// Selection: native always resolves; llvm resolves only under CM_WITH_LLVM.
const cm_backend *cm_backend_select(cm_backend_kind kind);
```

---

## 10. Architectural invariants (cross-cutting)

These hold across the whole map; individual docs refine them.

1. **Acyclic dependency layering.** `libcm_support` is a leaf; nothing in-tree
   depends back onto it incorrectly; binaries depend on the three libs, never the
   reverse. (Enforced by `build.c`, `11`.)
2. **Single format seam.** All object/archive/image byte layout lives in
   `libcm_object`; no other component encodes ELF/CMO/etc. bytes directly. (`08`)
3. **Single IR model.** All CMIR knowledge lives in `libcm_ir`; producer,
   optimizer, backend, and LTO share one verifier and one textual form. (`05`)
4. **Asm-path equivalence.** Integrated emit ≡ `-S` then `cmas`, byte-for-byte,
   per target/format. (§4)
5. **Verifier at every boundary.** Malformed intermediate state is a hard,
   located error, never a silent miscompile. (`DECISIONS.md` Lead axis; `02`,`05`)
6. **Total determinism.** Every artifact is a pure function of inputs +
   `SOURCE_DATE_EPOCH`; sorted collections; no addresses/timestamps; the
   stage2 ≡ stage3 bootstrap gate is the global check. (`02`, `11`, `12`)
7. **Scaffold transparency.** The §7.3 sub-tool contract is identical whether the
   callee is `cmas`/`cmld` or the system `as`/`ld`. (§8)
8. **Native path is LLVM-free.** Without `CM_WITH_LLVM`, no LLVM symbol is
   referenced or required. (§9)

---

## 11. Failure modes (at the architecture level)

Component-internal failure handling lives in each doc; here are the *boundary*
failures and the global posture toward them.

| Failure | Where caught | Response |
|---------|--------------|----------|
| Malformed token stream / AST / typed AST | frontend verifiers (`04`) | hard located diagnostic; abort TU, continue other TUs if `-fsyntax-only`-style recovery permits |
| Malformed CMIR (any pass output) | CMIR verifier (`05`,`06`) | **internal compiler error** — this is *our* bug, not the user's; emit ICE with phase/pass + dump, non-zero exit. Never proceed. |
| Backend cannot lower a construct | backend (`07`) | located "unsupported on target" diagnostic, not a silent skip |
| `cmas` rejects `-S` output | sub-tool contract (§7.3) | ICE-class: integrated emitter and asm printer disagree, or printer bug |
| Object/archive/image fails verifier | `libcm_object` verifiers (`08`) | hard error; tool exits non-zero; never write a half-valid file (write to temp, atomic rename) |
| System `as`/`ld` scaffold missing/failing | driver (§7,§8) | clear "scaffold unavailable / failed" error naming the system tool and argv |
| Unsupported format/target requested | driver / `libcm_object` | rejected up front with the supported matrix |
| `-fuse-backend=llvm` without `CM_WITH_LLVM` | driver (§9) | rejected: "built without LLVM backend" |
| Non-reproducible output detected | CI (`11`) | bootstrap/hash gate fails the build; treated as a correctness bug |

Global posture: **fail loud and located, never silently miscompile.** A verifier
trip on *our* intermediate state is an ICE (our fault); a malformed *user* program
is a normal diagnostic. The two are never confused.

---

## 12. Testing approach for the architecture (this doc's own scope)

Detailed strategy is in `11`; what *this* document is responsible for asserting is
that the **seams** are testable. Concretely:

- **Layering test.** A build-graph assertion (in `build.c`) that the dependency
  DAG of §2.3 has no back-edges; CI fails on any cycle.
- **Pipeline smoke test.** One trivial TU driven end-to-end through every stop
  point (`-E`, `-S`, `-c`, full link) and run, on the first slice
  (Linux/x86-64/ELF/static), exercising every boundary box once.
- **Asm-path equivalence test.** For a corpus of TUs, assert
  `cmcc -c` object ≡ `cmcc -S` + `cmas` object, byte-for-byte (invariant §10.4).
- **Format-seam test.** Same TU emitted as CMO and as ELF; both round-trip
  through `cmobjdump`/`cmreadelf` and through `cmld`; ELF object additionally
  links against a gcc/clang-produced object (external-compat).
- **Scaffold-swap test.** The full pipeline run twice — once with `cmas`/`cmld`,
  once with the system `as`/`ld` scaffold — both yielding a working binary
  (invariant §10.7), so the §7.3 contract is exercised both ways.
- **LLVM-off build test.** A build with `CM_WITH_LLVM` undefined must compile,
  link, and pass the pipeline smoke test with zero LLVM symbols (invariant §10.8).
- **Determinism test.** Every artifact hashed across two runs / two machines must
  match; the stage2 ≡ stage3 bootstrap is the capstone of this (`11`, `12`).

Per-component unit, conformance, fuzz, and sanitizer testing belongs to each
component's doc and to `11`; this document only owns the *inter-component seam*
tests above.

---

## 13. Cross-references

- `00-charter.md` — mission, scope, non-goals (this doc realizes its component map).
- `02-support-and-determinism.md` — `libcm_support`, arenas, containers, determinism contract (invariants §10.1, §10.6).
- `03-diagnostics.md` — the diagnostics + self-debugging spine; all `--dump-*`/`--debug-*` flags referenced here.
- `04-frontend.md` — `cmcpp`, lex, parse, types, sema; frontend boxes of §3.
- `05-cmir.md` — CMIR model, verifier, textual round-trip; `libcm_ir`.
- `06-optimizer.md` — pass manager, passes, LTO over CMIR-in-object.
- `07-backend.md` — backend interface (the §9 seam), native codegen, ABI, debug info, `-S` printer + integrated emitter.
- `08-formats-binutils.md` — `libcm_object`, CMO, ELF, the dual-format mechanics of §5, binutils suite.
- `09-as-ld-loader.md` — `cmas`, `cmld`, `cmld.so`; sub-tool contract realizations.
- `10-libc-runtime.md` — `cmrt`, `cmlibc`; link-time injection of §7.2.5.
- `11-build-and-test.md` — `build.c`, the seam tests of §12, CI determinism gates, the Linux-host caveat (§8).
- `12-roadmap.md` — milestones, the scaffold-removal gate (§8), the bootstrap gate.

---

## Open questions

> **RESOLVED.** Every item below is adjudicated with a binding ruling in [`13-resolutions.md`](13-resolutions.md). The text is retained for rationale/traceability; where an item says "needs a decision / confirm / needs owner," read it as **decided in `13`** — consult that doc for the ruling.

These are tensions or under-specified points to resolve in the deeper docs; none
contradicts `DECISIONS.md`, but each needs an owner.

1. **CMO vs ELF default for intermediate `.o`.** The brief makes CMO
   self-compatible and ELF external-compatible but does not state which is the
   *default* object format for ordinary `cmcc -c` on the first slice. This doc
   assumes the driver defaults to the target/host-appropriate **standard format
   (ELF) for normal compiles** and uses CMO where it buys cleanliness (notably the
   CMIR-in-object LTO container). `08`/`09` must pin the exact default and the
   `--format=` override semantics.
2. **LTO transport when the final format is ELF.** The CMIR-in-object container is
   described as a CMO container; whether `-flto` objects destined for an ELF link
   carry CMIR in a CMO wrapper, in an ELF section, or in a fat object with both is
   left to `06`/`08`. Architecturally the seam (`libcm_ir` ↔ `libcm_object`) is the
   same either way.
3. **Early-bring-up scaffold on macOS.** The brief's host caveat means the first
   scaffold `as`/`ld` might be clang/LLVM's Mach-O tools on macOS before a Linux
   box exists, even though the first *target slice* is Linux/x86-64/ELF. `11` must
   state whether very-early bring-up targets macOS/Mach-O transiently or mandates a
   Linux environment from the first runnable binary. This doc keeps the seam
   format-agnostic so either choice is accommodated.
4. **Diagnostic stream of sub-tools.** §7.3 requires sub-tools to report
   structured diagnostics "on a known stream." Whether that is JSON on a dedicated
   fd, a temp file, or stderr framing is a `03`/`09` decision; it affects how the
   driver aggregates and re-maps locations across the process boundary.
