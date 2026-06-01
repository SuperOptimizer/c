# cm — a complete C toolchain in pure C23

> **Status:** design phase. The architecture is fully specified; no implementation
> code exists yet. See [`docs/`](docs/).

`cm` ("C minus") is a from-scratch, self-hosting **C toolchain** written in pure
C23 — not just a compiler, but the whole chain: preprocessor, compiler (own SSA
IR + native and optional LLVM backends), assembler, linker, dynamic loader, full
binutils, archiver + LTO, runtime, and a complete libc. The goal is to compile
essentially any standard C software, to ultimately build the Linux kernel, and to
**compile itself** with a bit-identical 3-stage bootstrap — rivaling
GCC/binutils/glibc and LLVM/lld/compiler-rt/musl in conformance, coverage, and rigor.

**C only, forever.** No C++ or other source frontends. The only other language
handled is assembly (inline asm, and the standalone assembler).

## Components

| Binary / lib    | Role                                                 | Rivals               |
|-----------------|------------------------------------------------------|----------------------|
| `cmcpp`         | preprocessor (translation phases 1–6)               | `gcc -E`             |
| `cmcc`          | compiler: C23 → AST → sema → CMIR → opt → backend    | gcc / clang          |
| `cmas`          | assembler                                            | gas                  |
| `cmld`          | linker (static + dynamic, LTO)                       | ld / lld             |
| `cmld.so`       | dynamic loader / runtime linker                      | ld.so / dyld         |
| `cmar`          | archiver (+ ranlib)                                  | ar / ranlib          |
| `cm{nm,objdump,objcopy,readelf,strip,size,strings,addr2line}` | binutils suite | binutils |
| `cmrt`          | runtime (crt*, builtins, unwinder)                  | compiler-rt / libgcc |
| `cmlibc`        | complete hosted + freestanding C library            | glibc / musl         |
| `libcm_support` · `libcm_object` · `libcm_ir` | shared libraries      | —                    |

## Principles

- **Pure C23, zero runtime dependencies.** Builds with any C23 compiler + libc;
  LLVM backend is optional (`CM_WITH_LLVM`), never required.
- **Total bit-identical determinism** (honoring `SOURCE_DATE_EPOCH`); enforced in
  CI by output hashing and a `stage2 ≡ stage3` bootstrap.
- **Diagnostics + self-debugging first.** The toolchain's first user is its own
  authors: world-class diagnostics, per-phase introspection dumps, and a verifier
  at every stage boundary precede any chase for codegen performance.
- **Spec-gated, vertical-slice progression.** Each milestone is gated by a named
  test suite; we always keep an end-to-end working toolchain for an expanding subset.
- **AGPL-3.0.**

## Documentation

Read in order. [`docs/DECISIONS.md`](docs/DECISIONS.md) is the authoritative
decision brief; every other doc is consistent with it.

| Doc | Topic |
|-----|-------|
| [`DECISIONS.md`](docs/DECISIONS.md) | locked decision brief (source of truth) |
| [`00-charter.md`](docs/00-charter.md) | mission, scope, non-goals, principles |
| [`01-architecture.md`](docs/01-architecture.md) | component map, pipeline, data flow |
| [`02-support-and-determinism.md`](docs/02-support-and-determinism.md) | arenas, containers, determinism contract |
| [`03-diagnostics.md`](docs/03-diagnostics.md) | diagnostics + self-debugging spine |
| [`04-frontend.md`](docs/04-frontend.md) | preprocessor, lexer, parser, types, sema |
| [`05-cmir.md`](docs/05-cmir.md) | CMIR (SSA IR) spec |
| [`06-optimizer.md`](docs/06-optimizer.md) | pass manager, passes, LTO |
| [`07-backend.md`](docs/07-backend.md) | backend interface, native codegen, ABI |
| [`08-formats-binutils.md`](docs/08-formats-binutils.md) | object formats, binutils |
| [`09-as-ld-loader.md`](docs/09-as-ld-loader.md) | assembler, linker, dynamic loader |
| [`10-libc-runtime.md`](docs/10-libc-runtime.md) | `cmrt` runtime + `cmlibc` |
| [`11-build-and-test.md`](docs/11-build-and-test.md) | build tool, test/fuzz/sanitizer/CI |
| [`12-roadmap.md`](docs/12-roadmap.md) | spec-gated milestones |
| [`13-resolutions.md`](docs/13-resolutions.md) | binding adjudication of every open question |
| [`CONSISTENCY-REVIEW.md`](docs/CONSISTENCY-REVIEW.md) | cross-doc consistency audit |

## Scope honesty

This is a multi-year effort comparable to {gcc, binutils, glibc} or {clang, lld,
compiler-rt, musl} combined. "Builds the Linux kernel" is a far-horizon **capstone**
gate, not an early milestone.

## License

[AGPL-3.0](LICENSE).
