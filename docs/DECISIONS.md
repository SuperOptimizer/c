# cm Toolchain — Locked Decision Brief (source of truth)

> This file is the authoritative record of decisions made with the project owner.
> Every architecture document under `docs/` MUST be consistent with this brief.
> If a doc needs to contradict something here, flag it instead of diverging.

## Identity

- **Project name:** `cm` ("C minus").
- **Namespace / prefix:** `cm` for all binaries, `libcm_*` for libraries, `CM_*` for macros, `cm_*` for public C symbols. **Exception:** the `cm_*` public-symbol rule governs the toolchain's own API only; `cmlibc`/`cmrt` shipped runtime symbols — ISO C/POSIX names, ABI-fixed helper names (e.g. `__divti3`), and `__cm_*` internals — are exempt, since they are ABI-mandated and cannot be renamed (ratifies `10-libc-runtime.md` §1.3).
- **License:** **AGPL-3.0** (already in repo `LICENSE`). Strong network copyleft. We may read and adapt GPL/AGPL reference code (gcc, binutils, glibc). Downstream proprietary embedding is restricted — accepted.
- **Implementation language:** **pure C23**, and **C only forever** — no C++, no other source frontends, ever. The only other "language" handled is **assembly** (as compiler input via inline asm, and as the standalone assembler's input/output).

## Mission (one sentence)

Build a complete, self-hosting C toolchain from scratch in pure C23 — preprocessor, compiler (own SSA IR + native and optional LLVM backends), assembler, linker, dynamic loader, full binutils, archiver + LTO, runtime, and a complete libc — sufficient to compile essentially any standard C software, to ultimately compile the Linux kernel, and to compile itself with a bit-identical 3-stage bootstrap; rivaling GCC/binutils/glibc and LLVM/lld/compiler-rt/musl in conformance, coverage, and rigor.

## Components (every one is a first-class, from-scratch deliverable)

| Binary / lib        | Role                                                        | Rivals               |
|---------------------|------------------------------------------------------------|----------------------|
| `cmcpp`             | preprocessor (translation phases 1–6)                      | gcc -E               |
| `cmcc`              | compiler: C23 → AST → sema → CMIR → opt → backend          | gcc / clang          |
| `cmas`              | assembler: asm → object                                    | gas                  |
| `cmld`              | linker: objects → exe/.so; static + dynamic; LTO          | ld / lld             |
| `cmld.so`           | dynamic loader/runtime linker                              | ld.so / dyld         |
| `cmar`              | archiver (static + thin archives), ranlib role            | ar / ranlib          |
| `cmnm` `cmobjdump` `cmobjcopy` `cmreadelf` `cmstrip` `cmsize` `cmstrings` `cmaddr2line` | binutils suite | binutils |
| `cmrt`              | runtime: crt0/crtbegin/crtend, compiler builtins, unwinder | compiler-rt / libgcc |
| `cmlibc`            | complete hosted + freestanding C library                   | glibc / musl         |
| `libcm_support`     | arenas, containers, diag, source mgr, deterministic I/O    | —                    |
| `libcm_object`      | read/write ELF / Mach-O / COFF / CMO                       | libbfd / llvm-object |
| `libcm_ir`          | CMIR (SSA IR), verifier, textual round-trip                | —                    |

## Lead axis (what we optimize for FIRST)

**Diagnostics + self-debugging, as a development aid.** The toolchain's first user is its own authors. Before chasing conformance or codegen performance, invest in:
- world-class diagnostics (caret rendering, fix-its, macro-expansion stacks, gcc/clang-compatible message format, machine-readable JSON);
- deep per-phase introspection — dump tokens, AST, types, CMIR before/after each pass, regalloc decisions, relocations, and final bytes;
- a **verifier at every stage boundary** (malformed IR/object/etc. is a hard error, not a silent miscompile);
- `--debug-X` flags everywhere and trace/replay tooling.

After the spine is solid, the ordering is: correctness/conformance → codegen performance → compile speed.

## Architecture posture

- **Own SSA IR ("CMIR")** with a **pluggable backend interface**. Ship a **native backend** (default) and an **optional LLVM-IR emitter** behind `CM_WITH_LLVM` (never required to build or run the native path).
- **CMIR is C-shaped:** no C++ exception edges / invoke / landingpad as core concepts. DWARF EH only as needed for `__attribute__((cleanup))` and `setjmp`/`longjmp`. This keeps the IR minimal.
- **Dual asm path:** integrated object emitter is the **default fast path** (like clang); `-S` emits text assembly that feeds `cmas`.

## Dual-format posture (IMPORTANT)

- **Our own formats** (CMO objects/archives, CMIR-in-object container): **self-compatible only** — our tools agree with each other; no external tool needs to read them. Free to be clean/ideal.
- **Standard formats** (ELF first; Mach-O, COFF later): **externally compatible** — our ELF objects link with gcc/clang objects; `cmld` consumes system `.a`/`.so`; our binaries run under the system loader; our binutils read their files.
- Therefore every format tool is **bimodal**: a simple native CMO path and an exact standards-compliant path, behind one `libcm_object` interface.

## Standards & dialects (all `-std=` / `-f…` / `-m…` gated)

- **Standard lineage:** C89/C90, C99, C11, C17, **C23**. Strict conformance is first-class; `-pedantic-errors` flags every extension.
- **C23 features:** `_BitInt`, `constexpr`, `typeof`/`typeof_unqual`, `nullptr`, `auto` inference, `#embed`, `[[attributes]]`, binary literals, digit separators, `__VA_OPT__`, `unreachable()`, `<stdckdint.h>`.
- **GNU extensions (REQUIRED to build Linux):** statement expressions, computed goto, `__attribute__`, nested functions, `typeof`, VLAs, case ranges, the `__builtin_*` set, full **inline asm** constraint language, **`asm goto`**, `__int128`, section/alias/visibility/aligned/naked attributes.
- **MSVC extensions:** `__declspec`, SEH (`__try`/`__except`/`__finally`), `#pragma pack`, MS calling conventions. (Later milestone; most divergent.)
- **Freestanding/embedded:** `-ffreestanding`, freestanding headers, bare-metal, custom entry, kernel-style no-libc builds.

## UB / optimization policy (flag-gated, varies with -O level)

UB exploitation is **not** a fixed philosophy — it scales with optimization level, and every exploiting assumption is an individually toggleable `-f…`/`-fno-…` flag. The `-O` level only sets defaults:
- `-O0`: conservative — no UB weaponization; predictable, debuggable; strict-aliasing/overflow assumptions OFF.
- `-O1`/`-O2`: moderate (gcc-ish); `-fstrict-*` mostly opt-in.
- `-O3`: aggressive.
- `-Ofast`: exploit UB to the hilt (assume no signed overflow, strict aliasing, finite math, etc.).
The optimizer must **tag each transform to the assumption flag it requires**, rather than assuming UB freely. Also ship `-Os`/`-Oz`.

## Targets, formats, order

- **Targets:** x86-64 (SysV) **and** arm64/AArch64 (AAPCS) **from day one** (co-equal — forces clean target abstraction). RISC-V later.
- **Formats:** **ELF first**, then Mach-O, then COFF/PE. **CMO** (in-house) throughout.
- **First vertical slice:** **Linux / x86-64 / ELF / static** executables — but the backend abstraction must accommodate arm64 in the same slice.

## Determinism contract (load-bearing)

- **Total bit-identical reproducibility.** Same input → byte-identical output on any machine, any run.
- No hash-ordered iteration anywhere; sort symbol tables and any emitted collections by a stable key. No raw addresses, no timestamps in output. Honor `SOURCE_DATE_EPOCH`.
- CI enforces by hashing outputs and by requiring **stage2 ≡ stage3** in the 3-stage bootstrap.

## Bootstrap / dependency floor

- During bring-up we may use the **system `as`/`ld` as temporary scaffolding** so `cmcc` can produce runnable binaries before `cmas`/`cmld` exist. This scaffolding is **removed at a defined milestone gate**.
- Bootstrap chain: stage0 = built by host gcc/clang; stage1 = built by stage0 `cmcc`; stage2 = built by stage1 (+ `cmlibc`); **stage2 ≡ stage3** bit-identical is the self-host gate.

## Build system

- **Our own tiny build tool written in C** (`build.c`, nob/redo-style) — `cc build.c -o build && ./build`. Zero external build deps. It is itself a component we own and test, and must eventually build under `cmcc`.

## Host / dev / CI environment

- Intended **development + CI + first target host is Linux** (arm64 and/or x86-64).
- The current checkout is on **macOS/arm64** (clang available, no gcc, no Linux). The Linux-first slice therefore requires a Linux build+run+test environment.
- **RESOLVED:** use **QEMU + a minimal Linux ISO (Alpine, musl-based)** as the Linux environment. Two modes, both used:
  - `qemu-system` full Alpine VM — authoritative environment for building the toolchain, running the full test suite, the 3-stage bootstrap, and (capstone) the kernel build.
  - `qemu-user` (`qemu-x86_64`) — fast inner loop: run individual ELF binaries our toolchain emits without booting a VM (differential/conformance runs).
  - Alpine being musl-based is a deliberate bonus: `cmlibc` follows the musl/syscall model, so Alpine is a clean reference for syscall behavior and a minimal libc to diff against.
  - CI runs on native Linux (x86-64 and arm64) where available; QEMU covers local dev on the macOS box and any cross-arch target.

## Plan deliverable

- A complete **architecture & design document set** under `docs/`, written BEFORE any implementation code. This brief plus docs `00`–`13` constitute that deliverable.

## Resolved addenda (binding — see `13-resolutions.md` for the full adjudication)

Every "Open question" across `00`–`12` is closed in `13-resolutions.md`. The decisions that rise to brief-level (i.e. a new locked policy, not just a deferral) are:

- **`__GNUC__` = 13.** We advertise GCC 13 to headers. The macro value is fixed from M1; what grows over milestones is the implemented builtin/attribute surface behind it, tracked in a versioned manifest. `__has_builtin`/`__has_attribute` answer **truthfully** from the manifest (true only for fully-implemented entries), so modern headers feature-test and degrade gracefully; header-reachable-but-unimplemented builtins emit a precise diagnostic, never a silent failure or parse error.
- **GCC-compatible UB defaults at `-O2`** (strict-aliasing, signed-overflow-is-UB, null-deref-delete, int-div-nonneg all ON at `-O2`). Ratifies the `06` §9.1 table. Forward-progress is two-tier: a narrow C11-§6.8.5p6-blessed assumption is on at `-O2`; the aggressive "all loops terminate" form is `-Ofast` only.
- **Linux/ELF target only, via QEMU from day one.** No macOS/Mach-O bring-up path. macOS/arm64 is an editor + stage0 cross-host only; the first runnable binary is a Linux ELF run under QEMU. macOS-arm64 is a **first-class member of the cross-host determinism matrix** ({Linux-x86-64, Linux-arm64, macOS-arm64} must all emit byte-identical Linux-ELF artifacts).
- **Default object format = ELF** for ordinary `cmcc -c`; **CMO automatically only for `-flto`** and on explicit `--format=cmo`. LTO transport into an ELF link is a **fat ELF object** carrying a `.cmir` section; `cmld` accepts arbitrary **mixed CMO+ELF** input sets in one link.
- **Per-field timestamp policy:** CMO omits time/date fields entirely; ELF/`ar` metadata fields that conventionally carry a timestamp are written from `SOURCE_DATE_EPOCH` (default 0); address/uid/gid metadata slots are written 0.
- **One top-level ICE `setjmp`** is permitted in the driver (convert an internal-compiler-error into a clean "compiler bug" report + repro bundle instead of `abort`); `longjmp` is forbidden for all other control flow.
- **Sub-tool structured diagnostics:** NDJSON on a dedicated fd (`CM_DIAG_FD`) when the driver requests it, else human stderr. `cmld.so` is exempt (minimal syscall messages to fd 2).
- **DWARF 5** is the debug-info floor (line + CFI from the first `-g`; rich DIEs at M8).

## Honest scope note (must appear in charter + roadmap)

This is a multi-year effort comparable to {gcc, binutils, glibc} or {clang, lld, compiler-rt, musl} combined. "Builds the Linux kernel" is a **far-horizon capstone gate**, not an early milestone — the kernel is among the most extension-dependent C programs in existence (full inline-asm constraints, `asm goto`, exotic attributes, linker scripts, exact per-arch ABI). Progression is **vertical-slice + spec-suite-gated**: always keep an end-to-end working toolchain for an expanding subset; let named test suites gate each widening.

## Document set (reading order)

| File | Title |
|------|-------|
| `DECISIONS.md` | this brief (source of truth) |
| `00-charter.md` | mission, scope, non-goals, principles |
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
| `12-roadmap.md` | spec-gated milestones M0…capstone |
| `13-resolutions.md` | **binding adjudication of every open question** (read after `12`) |
