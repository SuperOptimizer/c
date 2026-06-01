# 11 — Build System + Test / Fuzz / Sanitizer / CI Strategy

> Status: design (pre-implementation). Authoritative source of truth is
> `DECISIONS.md`. This document specifies *how we build the toolchain* and *how
> we prove it correct, reproducible, and self-hosting*. It does not specify what
> the components do — see `00-charter.md`, `01-architecture.md`, and the
> per-component docs `04`–`10`.

---

## 1. Purpose & scope

This document covers the **meta-layer** of the project: the machinery that turns
source into binaries and that establishes confidence those binaries are correct.
Concretely:

1. **The build tool** (`build.c`) — a tiny, zero-external-dependency, self-hosting
   C build program (nob/redo lineage). `cc build.c -o build && ./build`.
2. **The test harness** — per-module unit tests; golden/snapshot tests built on the
   stable dumpers of `03-diagnostics.md`; differential testing against gcc, clang,
   binutils, and lld; conformance suites; randomized program generation with
   reduction.
3. **Fuzzing** — libFuzzer + AFL++ harnesses, one per pipeline phase.
4. **Sanitizers** — ASan / UBSan / MSan / TSan + Valgrind, clean across the whole
   corpus, CI-enforced.
5. **Coverage + mutation testing** — line+branch coverage gates; mutation testing
   focused on `sema` and the optimizer.
6. **Determinism CI** — hash every output; enforce byte-identical reproducibility;
   honor `SOURCE_DATE_EPOCH`.
7. **The 3-stage bit-identical bootstrap** — stage0 (host-built) → stage1 → stage2
   (with `cmlibc`) → **stage2 ≡ stage3** self-host gate.
8. **The dev/CI environment** — resolving the macOS/arm64-host-vs-Linux-target gap
   per the `DECISIONS.md` QEMU+Alpine resolution.

Everything here is **C-only forever**: `build.c` is C23, every test harness and
fuzz harness is C23, and the only non-C artifact tolerated anywhere in the tree is
**assembly** (as test input/output and as `cmas` fixtures). No make, no cmake, no
shell-script build logic beyond a one-line bootstrap, no Python in the *build*
path (a vendored conformance runner may shell out to third-party reducers like
`cvise`, but those are test *inputs/tools*, not build dependencies — see §4.6).

---

## 2. The build tool (`build.c`)

### 2.1 Design goals & invariants

| # | Invariant |
|---|-----------|
| B1 | **Zero external build deps.** The only requirement to build the toolchain is a C compiler (host gcc/clang for stage0; `cmcc` thereafter) and a POSIX-ish libc. No make/cmake/ninja/python. |
| B2 | **Self-bootstrapping.** `cc build.c -o build` with any conforming C compiler produces a working builder. `build.c` is a single translation unit (plus optionally a few `#include`d `.c` units it owns). |
| B3 | **Self-hosting (eventual).** `build.c` MUST compile and run under `cmcc` once the frontend is sufficient. It uses only the C23 + minimal POSIX surface that `cmlibc` provides (see `10-libc-runtime.md`). This is a tracked conformance target, not an afterthought. |
| B4 | **Self-describing dependency graph.** Build steps and their input/output edges are declared *in C data*, in `build.c` itself — not in an external manifest. The graph is the source of truth for incremental rebuild, parallelism, and `--graph` introspection. |
| B5 | **Deterministic.** Same tree + same toolchain → byte-identical artifacts and a stable build order (topologically sorted by a stable key, never by directory-walk order or hash-map order). Mirrors the global determinism contract (`02-support-and-determinism.md`, `DECISIONS.md`). |
| B6 | **Introspectable.** `--graph`, `--dry-run`, `--explain <target>`, `--why-rebuilt <target>`, `--trace` — the build tool is itself subject to the project's "deep introspection" lead axis. |
| B7 | **Stale-tolerant rebuild of itself.** Like `nob`, `build.c` re-`exec`s a freshly recompiled `./build` if it detects `build.c` (or its includes) is newer than the `build` binary — the "go rebuild yourself" trick. |

### 2.2 Bootstrap mechanic (the nob "rebuild myself" trick)

```
$ cc build.c -o build        # one-time, any C compiler
$ ./build                    # builds everything
        |
        v
   build start
        |
   stat(build.c) newer than stat(./build)?  --yes--> cc build.c -o build.new
        |  no                                          rename build.new -> build
        v                                              exec ./build (same argv)   ---,
   proceed with graph                                                                |
        ^------------------------------------------------------------------------ (loop once)
```

The re-exec guard is bounded (a single re-exec per invocation, tracked via an
env var `CM_BUILD_REEXEC=1`) to avoid infinite loops if the rebuild does not
change mtimes monotonically.

### 2.3 Public API sketch (C23)

`build.c` is mostly internal, but it exposes a small declarative vocabulary used
*within* the file to describe the graph. Illustrative:

```c
// build.h-equivalent declarations, all living inside build.c (single TU).
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

typedef struct cm_build cm_build;          // the whole build context (arena-backed)
typedef struct cm_node  cm_node;           // one node in the dependency DAG

// A build step: a pure description of "to make `outputs`, run `argv`, given `inputs`".
typedef struct {
    const char *name;                      // stable, unique, used as sort key
    const char *const *inputs;             // NUL-terminated array of input paths
    const char *const *outputs;            // NUL-terminated array of output paths
    const char *const *argv;               // command to run (argv[0] = tool)
    const char *const *env;                // optional extra env (e.g. SOURCE_DATE_EPOCH)
    uint64_t            flags;             // CM_STEP_PHONY, CM_STEP_ALWAYS, ...
} cm_step;

enum {
    CM_STEP_PHONY  = 1u << 0,              // no real outputs (e.g. "test", "all")
    CM_STEP_ALWAYS = 1u << 1,              // never considered up-to-date
};

// Graph construction.
cm_build *cm_build_new(void);
cm_node  *cm_add(cm_build *b, cm_step step);          // returns node handle
void      cm_dep(cm_node *consumer, cm_node *producer); // explicit edge (in addition to file edges)

// Convenience constructors for the common cases.
cm_node *cm_compile(cm_build *b, const char *src, const char *obj, const char *const *cflags);
cm_node *cm_link   (cm_build *b, const char *out, const char *const *objs, const char *const *ldflags);
cm_node *cm_archive(cm_build *b, const char *out, const char *const *objs);

// Execution.
typedef struct {
    int  jobs;                             // parallelism; default = online CPUs
    bool dry_run, explain, force;
    const char *target;                    // NULL = default target
} cm_run_opts;

int cm_build_run(cm_build *b, cm_run_opts opts);       // returns 0 on success

// Introspection (drive --graph / --why-rebuilt).
void cm_build_emit_graph(const cm_build *b, FILE *out); // deterministic, stable order
```

The author of `build.c` writes a `main()` that constructs the graph for every
component (`cmcpp`, `cmcc`, `cmas`, …, `libcm_*`, `cmlibc`, `cmrt`, the test and
fuzz harnesses), then calls `cm_build_run`.

### 2.4 Incremental rebuild & up-to-date check

- A node is **out of date** iff any output is missing, OR any input's content hash
  differs from the recorded hash, OR the step's `argv`/`env` hash differs from the
  recorded one, OR a transitive dependency was rebuilt.
- **Content hashing, not mtimes**, for the up-to-date decision (mtimes are used
  only for the build.c self-rebuild guard in §2.2, which is a coarse trigger).
  Rationale: mtimes are non-deterministic across checkouts and defeat reproducible
  CI caching; a content hash (a fast non-cryptographic hash such as a vendored
  xxh3-style function, with the *option* of a stronger hash under `--strict-hash`)
  is stable. The hash database lives at `build/.cmbuild-db` (a flat, sorted,
  append-friendly record; format documented inline; deterministic ordering).
- **Header dependency discovery:** for C compilation, `cmcc` emits a dependency
  side-file (`-MD`-equivalent, see `04-frontend.md` / driver) listing every header
  actually opened. The build tool ingests these to add implicit input edges.
  Before `cmcc` self-hosts, stage0 uses the host compiler's `-MMD`.

### 2.5 Dependency-graph data structure

```
cm_build
 ├── arena            (all node storage; see 02-support-and-determinism.md)
 ├── nodes[]          (dense array, index = node id)
 ├── name -> id       (sorted index for lookup; NOT a hash table iterated for output)
 └── file -> producer (map: output path -> node id, for implicit edges)

cm_node
 ├── step             (the cm_step description)
 ├── in_edges[]       (node ids this node depends on)
 ├── out_edges[]      (node ids depending on this; derived)
 ├── state            (PENDING / READY / RUNNING / DONE / FAILED)
 └── recorded_hash    (from db; compared against live)
```

Scheduling: a standard topological execution with a ready-queue and a worker pool
of `jobs` processes. **Determinism of order:** the ready-queue is a priority queue
keyed by the node's stable `name`, so that for a given graph the *sequence of
launched commands* is identical run-to-run (important for reproducible logs and
for `--dry-run` diffs), even though execution is parallel. Output artifacts are
independent of scheduling order by construction (each step writes only its declared
outputs).

### 2.6 Failure modes (build tool)

| Failure | Detection | Behavior |
|---------|-----------|----------|
| Compiler missing for stage0 | `cm_build` probes `CC`/`cc` at start | hard error, actionable message |
| Cyclic dependency | topo sort detects back-edge | hard error naming the cycle |
| Step command nonzero exit | wait status | abort (default) or `--keep-going`; full reproduction `argv` printed |
| Output not produced by a step that claimed it | post-step stat | hard error (graph lie) — defends B4 |
| Two steps declare the same output | graph validation pass before run | hard error (ambiguous producer) |
| Hash DB corrupt/unreadable | parse check | warn + full rebuild (safe fallback) |
| Self-rebuild loop | `CM_BUILD_REEXEC` guard | bounded to one re-exec, then error |

### 2.7 Targets exposed by the build tool

`./build [target] [flags]`. Standard targets (phony nodes):

- `all` (default) — every component + libs.
- `stage0` / `stage1` / `stage2` / `stage3` — bootstrap stages (§8).
- `bootstrap` — run the full 3-stage gate including the stage2≡stage3 compare.
- `test` — the full test harness (§3).
- `test-unit`, `test-golden`, `test-diff`, `test-conform` — subsets.
- `fuzz-<phase>` — build (and optionally run) a fuzz harness (§5).
- `san-<kind>` — build the corpus under a sanitizer and run it (§6).
- `cov` — coverage build + report (§7).
- `mutate` — mutation testing on sema/opt (§7).
- `repro` — determinism check (§8 / §9? see §8.7? actually §8.x) — see §8 and §6.5.
- `clean`, `distclean`.

Each target is itself a node in the self-describing graph, so `--graph test`
explains exactly what `test` entails.

---

## 3. Test harness

### 3.1 Layout & philosophy

```
tests/
 ├── unit/            per-module C23 unit tests (one binary per module or grouped)
 ├── golden/          snapshot inputs + expected dumps (tokens/AST/CMIR/asm/obj)
 ├── diff/            differential cases (run under cm + gcc + clang, compare)
 ├── conform/         vendored conformance suites + runners
 ├── e2e/             end-to-end vertical-slice programs (compile, link, run)
 └── corpus/          fuzz seeds + reduced regressions (one file per fixed bug)
```

All test *drivers* are C23. No external unit-test framework — we ship a ~200-line
header-only assertion + test-registration micro-harness (C23, owned, self-hosting),
because adopting an external framework would violate the zero-dependency posture
and could not run under `cmcc`. Illustrative:

```c
// tests/cm_test.h  (owned, single header, C23)
typedef void (*cm_test_fn)(struct cm_t *);
void cm_test_register(const char *suite, const char *name, cm_test_fn fn);

#define CM_TEST(suite, name)                                                  \
    static void cm_test_##suite##_##name(struct cm_t *T);                     \
    [[gnu::constructor]] static void cm_reg_##suite##_##name(void) {          \
        cm_test_register(#suite, #name, cm_test_##suite##_##name);            \
    }                                                                         \
    static void cm_test_##suite##_##name(struct cm_t *T)

#define CM_EXPECT(T, cond)   cm_test_check((T), (cond), #cond, __FILE__, __LINE__)
#define CM_EXPECT_EQ(T,a,b)  cm_test_check_eq_i64((T),(a),(b),#a,#b,__FILE__,__LINE__)
```

(`[[gnu::constructor]]` is a GNU attribute we must support anyway — `DECISIONS.md`
GNU-extensions list — so using it here also dogfoods that feature.)

### 3.2 Unit tests (per module)

Every module in `libcm_support`, `libcm_object`, `libcm_ir`, the frontend phases,
the optimizer passes, and the backend gets direct unit tests of its *internal*
contracts: arena lifetimes, container invariants, the IR verifier, ELF
encode/decode round-trips, relocation math, ABI classification tables, etc. Unit
tests link the component's static archive directly and call its C API.

### 3.3 Golden / snapshot tests (built on `03`'s stable dumpers)

The lead axis (`03-diagnostics.md`) mandates **stable, deterministic dumpers** at
every phase boundary. Golden tests exploit exactly those:

| Snapshot kind | Produced by | Flag (illustrative) |
|---------------|-------------|---------------------|
| Token stream | `cmcpp` / lexer | `--dump-tokens` |
| AST | parser | `--dump-ast` |
| Types / sema facts | sema | `--dump-types`, `--dump-sema` |
| **CMIR per pass** | optimizer pass manager | `--dump-cmir=before:<pass>` / `after:<pass>` |
| Textual asm | backend `-S` | `-S` |
| Object dump | `cmobjdump`/`cmreadelf` | `--dump-obj` |
| Diagnostics | diag engine | `--diagnostics=json` |

Each golden case is `tests/golden/<area>/<case>.c` plus an expected `*.expected`
file per requested dump. The runner invokes the tool, captures the dump, and
compares. On mismatch it prints a unified diff. **Updating goldens** is an explicit
`./build test-golden --bless` (writes new expected output) — never automatic.

Because all dumps are deterministic and address-free (`02`/`DECISIONS.md`), golden
output is portable across machines; CI on Linux-x86-64, Linux-arm64, and the
macOS-hosted QEMU all expect identical text (modulo target-specific cases, which
live under `golden/<target>/`).

**CMIR-per-pass** golden tests are especially load-bearing: they pin the optimizer's
observable behavior pass-by-pass, so any pass that changes IR shape forces a
reviewed golden update — see `06-optimizer.md` for the pass list and naming.

### 3.4 Differential testing

The strongest correctness signal. We treat gcc and clang (for behavior) and
binutils/lld (for object tooling) as differential oracles.

#### 3.4.1 Behavioral differential (vs gcc AND clang)

```
        program.c
            |
   +--------+---------+-------------------+
   |        |         |                   |
 cmcc     gcc       clang             (csmith/yarpgen-generated
   |        |         |                or curated)
 a.cm   a.gcc     a.clang
   |        |         |
  run     run       run     (under qemu-user for x86-64 ELF; native on arm64 CI)
   |        |         |
 (exit, stdout, captured globals via instrumented harness)
   |        |         |
   +--------+----+----+
                |
         compare triples
```

- Programs are compiled by all three at matched `-O` levels and **matched UB
  policy**: because `cm`'s UB exploitation is flag-gated (`DECISIONS.md`), the
  differential harness selects a *defined-behavior-only* mode (e.g. `-O1` with
  strict-aliasing/overflow assumptions OFF) so that divergence indicates a real
  bug, not a legitimate UB-exploitation difference. A second pass at aggressive
  `-Ofast`-equivalent settings is compared **only among configurations that share
  the same assumption flags** (cm-aggressive vs gcc `-O3 -ffast-math` etc.) and is
  treated as advisory, not gating, because UB-exploitation choices legitimately
  differ.
- The oracle for "what the program does" is the **majority/agreement** of gcc and
  clang. If gcc and clang agree and `cm` differs → `cm` bug (file + auto-reduce).
  If gcc and clang disagree → the program is presumed UB; it is quarantined and
  excluded (and reported, since csmith/yarpgen are supposed to avoid UB).
- Generated programs that exercise UB slip through; csmith and yarpgen are designed
  to avoid it but are imperfect. The gcc-vs-clang disagreement filter catches most.

#### 3.4.2 Object-tool differential (vs binutils / lld)

For each emitted object/executable, compare *semantic* content (not raw bytes,
since byte layout legitimately differs) against binutils/lld readers, and compare
our readers against binutils on *their* files:

- `cmreadelf <obj>` vs `readelf -a <obj>`: section/segment/symbol/reloc tables must
  agree on the normalized, sorted projection.
- `cmnm` vs `nm`; `cmobjdump -d` vs `objdump -d` (disassembly equality modulo
  formatting); `cmstrip`/`cmobjcopy` output re-read and compared structurally.
- **Cross-link interop** (the externally-compatible posture of `DECISIONS.md`):
  link `cm`-emitted objects with gcc/clang-emitted objects using *both* `cmld` and
  system `ld`/`lld`; run the result; require identical behavior. And the reverse:
  feed system-produced `.a`/`.so` to `cmld`.

See `08-formats-binutils.md` and `09-as-ld-loader.md` for the structural
normalization those comparisons rely on.

### 3.5 Conformance suites

Vendored under `tests/conform/` (license-compatible; AGPL project may consume
GPL test corpora):

| Suite | What it gates |
|-------|---------------|
| **c-testsuite** (the "single-file C tests") | broad frontend + codegen behavior |
| **gcc.c-torture** (`compile/` + `execute/`) | hard codegen + extension corners |
| **Standard Constraints corpus** | every `Constraint` in the C standard must produce a diagnostic; built by us, one TU per constraint, mapped to the clause number — feeds the `-pedantic-errors` and diagnostics work of `03`/`04` |
| (later) gcc dg / clang test deltas as inspiration | not vendored wholesale |

The Constraints corpus is **authored by us** (the standard's test files are not
freely redistributable), one minimal TU per constraint citation, each annotated
with the ISO clause it exercises and the expected diagnostic id. It doubles as the
acceptance gate for `-std=` lineage and `-pedantic-errors`.

Each conformance run records pass/xfail/skip with a stable manifest so the
roadmap (`12-roadmap.md`) can gate milestones on named suite thresholds (the
"spec-suite-gated" progression of `DECISIONS.md`).

### 3.6 Randomized program generation + reduction

```
 csmith ─┐
         ├─> random C program ─> differential triple (§3.4.1) ─> divergence?
 yarpgen ┘                                                          │ yes
                                                                    v
                                              creduce / cvise reduce against the
                                              divergence predicate ──> minimal repro
                                                                    │
                                                                    v
                                          committed to tests/corpus/ as a regression
```

- **csmith** — large random whole programs; finds frontend/codegen/optimizer bugs.
- **YARPGen** — undefined-behavior-free random programs targeting loop/optimizer
  correctness specifically.
- **creduce / cvise** — when a generated program diverges, reduce it to a minimal
  failing case against a predicate script that re-runs the differential and returns
  "still diverges." The reduced case is committed as a permanent regression test.
- These generators and reducers are **test tooling**, invoked by the conformance
  runner; they are NOT build dependencies and are not required to build the
  toolchain (B1). CI jobs that lack them simply skip generation and run the
  committed corpus.

### 3.7 End-to-end (vertical slice) tests

The `e2e/` programs are real, runnable C programs sized to the current vertical
slice (`DECISIONS.md`: Linux/x86-64/ELF/static first, with arm64 in the same
slice). Each is compiled → assembled → linked → run, end to end through the
*native* `cm` path (no system `as`/`ld` once that scaffolding is removed at its
milestone gate). These are the programs the roadmap widens over time, up to the
capstone kernel build.

---

## 4. Cross-cutting test execution notes

- **Runner is a C program.** `tests/run.c` (built by `build.c`) discovers cases,
  shells out to tools, captures output, compares, and prints a deterministic
  summary. It supports `--filter`, `--jobs`, `--bless`, `--junit` (machine output),
  and `--seed` (for stable shuffling, off by default for reproducibility).
- **Hermetic.** Tests run in a temp dir with a fixed `SOURCE_DATE_EPOCH`, a scrubbed
  env, and `TZ=UTC`, so output is reproducible.
- **Target matrix.** Every applicable case runs for x86-64 and arm64. Execution of
  emitted binaries uses native CI runners where available and `qemu-user` otherwise
  (§10).

---

## 5. Fuzzing

### 5.1 Principle

One fuzz harness **per pipeline phase**, each a thin C23 entry point feeding raw
bytes into that phase's parser/processor with all *downstream* phases stubbed or
running in a verify-only mode. Both **libFuzzer** and **AFL++** front-ends are
supported behind a common harness shape, selected at build time.

### 5.2 Harness shape (C23)

```c
// Common fuzz entry: same source feeds libFuzzer and AFL++ (via afl-clang/qemu).
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

// AFL++ persistent-mode shim (compiled when CM_FUZZ_AFL is defined):
#ifdef CM_FUZZ_AFL
int main(void) {
    uint8_t buf[CM_FUZZ_MAX];
    while (__AFL_LOOP(10000)) {                 // persistent mode
        ssize_t n = read(0, buf, sizeof buf);
        if (n < 0) break;
        LLVMFuzzerTestOneInput(buf, (size_t)n);
    }
    return 0;
}
#endif
```

Each phase provides its own `LLVMFuzzerTestOneInput`:

| Harness | Input | Invariant under fuzz |
|---------|-------|----------------------|
| `fuzz-cpp` | preprocessor source text | no crash/UB/hang; bounded memory; macro expansion terminates (recursion/expansion guards) |
| `fuzz-lex` | source bytes | tokenizer never reads OOB; UTF-8/UCN handling safe |
| `fuzz-parse` | token stream / source | parser recovers or errors cleanly; no unbounded recursion (depth guard) |
| `fuzz-sema` | parsed AST (or source) | type checker terminates; verifier holds; no UB |
| `fuzz-irparser` | **CMIR textual** | IR parser + verifier reject malformed IR as a *hard error*, never miscompile (mirrors `DECISIONS.md` "verifier at every stage boundary") |
| `fuzz-obj` | ELF / Mach-O / COFF / CMO bytes | `libcm_object` readers (`cmreadelf`/`cmobjdump`/loader) never crash on hostile object files; bounds-checked |

### 5.3 Success criteria

A fuzz target is "clean" when, under a defined CPU-budget per CI cycle, it produces
**no crashes, no sanitizer findings (UB/ASan/MSan), and no unbounded memory/time**
(RSS and wall-clock ceilings enforced by the harness via `setrlimit` and an
alarm/timeout). Any finding is auto-minimized and committed to `tests/corpus/` as a
regression seed.

### 5.4 Corpus management

- Seed corpora are committed (small, representative valid inputs per phase).
- Found-and-fixed crashers become permanent regression seeds (one file per bug).
- Corpora are deduplicated/minimized (`-merge`) deterministically; the committed
  set is sorted by content hash for stable diffs.
- The object fuzzers are seeded with real ELF/Mach-O/COFF files emitted by gcc,
  clang, and `cm` itself, to start near the valid manifold.

### 5.5 Build integration

`./build fuzz-<phase>` builds the harness with the fuzzing instrumentation
(libFuzzer via `-fsanitize=fuzzer` on the *host* clang; AFL++ via its compiler
wrappers). Because fuzzing instrumentation is a host-tooling concern, it is allowed
to depend on the host clang/AFL++ being present and is **skipped gracefully** when
absent (it is not part of `all` or `bootstrap`). Fuzzers are not built by `cmcc`
(no requirement to self-host the fuzz instrumentation).

---

## 6. Sanitizers

### 6.1 Coverage

The **entire test corpus** (unit + golden + diff + conform + e2e) runs under each
sanitizer, in separate build configurations:

| Config | Sanitizer | Catches |
|--------|-----------|---------|
| `san-asan` | AddressSanitizer | heap/stack/global OOB, UAF, leaks (`detect_leaks=1`) |
| `san-ubsan` | UndefinedBehaviorSanitizer | signed overflow, bad shifts, misaligned access, bad enum/bool, UB in *our own* C23 code |
| `san-msan` | MemorySanitizer | use of uninitialized memory (requires instrumented deps; see §6.3) |
| `san-tsan` | ThreadSanitizer | data races (the build tool's worker pool, any threaded passes) |
| `valgrind` | Valgrind memcheck | a second, instrumentation-independent memory oracle over the same corpus |

### 6.2 CI gate

**CI fails on any sanitizer finding, anywhere in the corpus.** There is no
suppression file for our own code. Third-party-tool interactions (e.g. running gcc
under Valgrind in a differential step) are excluded by only sanitizing the `cm`
processes, not the oracle processes.

### 6.3 Constraints

- ASan and TSan are mutually exclusive builds; MSan requires *all* linked code
  (including `cmlibc` in self-built configs) to be instrumented, so MSan runs in a
  configuration where the corpus links the instrumented `cmlibc` or, during early
  bring-up, links an instrumented host libc with `cm` code only. MSan over fully
  self-hosted binaries is a later milestone.
- UBSan runs with `-fno-sanitize-recover=all` so the first UB is fatal (matches the
  fuzzing "no UB" bar).
- These sanitizers instrument **our toolchain's own execution** (is `cmcc` itself
  memory-safe?). The *correctness of emitted code* is the differential/conformance
  job (§3), not the sanitizer job — though we additionally run sanitizer-built
  *test programs* compiled by `cm` where `cm` supports the relevant `-fsanitize=`
  (a separate, later capability).

### 6.4 Determinism interaction

Sanitizers must not perturb *output* artifacts — they change runtime behavior, not
emitted bytes — so determinism checks (§8/§9) run on **non-sanitized** builds, and
sanitizer builds are validated for *crash-freedom*, not byte-identity.

---

## 7. Coverage + mutation testing

### 7.1 Coverage (line + branch)

- `./build cov` builds the toolchain + tests with coverage instrumentation
  (host-compiler `-fprofile-instr-generate -fcoverage-mapping`, or gcov-style),
  runs the full corpus, and emits a line+branch report.
- **Gates:** a per-component minimum (tunable; starts modest, ratchets upward per
  the roadmap). Coverage *regressions* on changed files are flagged in CI. Coverage
  is a guidance signal, not a hard merge blocker on day one, but the *direction* is
  enforced (no decreases without justification).
- Reports are deterministic (sorted by file/function) so diffs are reviewable.

### 7.2 Mutation testing (focused on `sema` and the optimizer)

Coverage proves code *ran*; mutation testing proves tests *would catch a bug*. We
focus mutation effort where silent miscompiles are most dangerous and least visible:
**`sema`** (`04-frontend.md`) and the **optimizer** (`06-optimizer.md`).

- A small, owned C23 mutation engine applies source-level mutations to targeted
  files: flip relational/logical operators, swap `+`/`-`, replace constants,
  delete statements, invert conditions, weaken a `verify` check, etc. (operating on
  the AST via `cmcc`'s own parser once available — dogfooding — or a minimal
  textual mutator during bring-up).
- For each mutant, rebuild the component and run the relevant test subset. A mutant
  **killed** by a failing test is good; a **surviving** mutant means the tests
  don't constrain that behavior → file a test gap.
- **Mutation score** (killed / total non-equivalent) is tracked for `sema` and opt;
  the roadmap ratchets a minimum. Equivalent mutants are triaged and annotated.
- Mutation runs are expensive; CI runs them on a schedule (nightly) over changed
  files, not on every PR.

---

## 8. The 3-stage bit-identical bootstrap

### 8.1 The chain (per `DECISIONS.md`)

```
 host cc (gcc/clang on Linux, or clang via QEMU/Alpine on the mac box)
      │  builds
      ▼
 ┌─────────┐   builds    ┌─────────┐   builds    ┌─────────┐   builds   ┌─────────┐
 │ stage0  │ ──────────▶ │ stage1  │ ──────────▶ │ stage2  │ ─────────▶ │ stage3  │
 │ cmcc &  │   the cm    │ cmcc &  │   the cm    │ cmcc &  │  the cm    │ cmcc &  │
 │  tools  │   sources   │  tools  │   sources   │  tools  │  sources   │  tools  │
 └─────────┘             └─────────┘             └─────────┘            └─────────┘
   built by                built by                built by               built by
   host cc                 stage0                  stage1                 stage2
                                              (+ cmlibc, cmrt:           (self-built
                                               fully self-built)          everything)

                          GATE:  stage2 ≡ stage3   (byte-identical)  ──► self-host proven
```

- **stage0**: `cm` tools compiled by the **host** compiler. May still use system
  `as`/`ld` scaffolding (allowed by `DECISIONS.md` during bring-up; removed at its
  own milestone gate). stage0 is not expected to be bit-reproducible against later
  stages — it has a different compiler provenance.
- **stage1**: the `cm` sources rebuilt by **stage0's `cmcc`** + `cm` tools. First
  time the toolchain compiles itself.
- **stage2**: the `cm` sources rebuilt by **stage1**, now linking the
  self-built `cmlibc` + `cmrt` (`10-libc-runtime.md`). This is the first *fully
  self-produced* toolchain.
- **stage3**: the `cm` sources rebuilt by **stage2**.

### 8.2 The gate

Because `cmcc` is deterministic (`DECISIONS.md` determinism contract), a correct
self-hosting compiler is a fixed point: stage1 and stage2 are produced by
functionally-identical-but-differently-built compilers, and **stage2 ≡ stage3**
must be **byte-identical** because both stage2 and stage3 are produced by
compilers (`stage1`→stage2, `stage2`→stage3) that, if `cm` is correct and
deterministic, emit identical bytes. The CI gate is:

```
sha256(every artifact of stage2) == sha256(corresponding artifact of stage3)
```

Mismatch ⇒ either a non-determinism bug (hash-ordered iteration, embedded
timestamp/path, address leak) or a miscompile that depends on compiler provenance.
Both are release blockers.

> Why stage2≡stage3 and not stage1≡stage2: stage1 is built by stage0, which may
> have residual scaffolding/provenance differences (and possibly different libc).
> By stage2 the toolchain is fully self-produced, so stage2 and stage3 share
> provenance and must coincide. (This mirrors GCC's 3-stage comparison.)

### 8.3 Build-tool support

`./build bootstrap` orchestrates all stages and the compare, writing a manifest of
artifact hashes per stage to `build/bootstrap-hashes.txt` (sorted, deterministic).
It honors `SOURCE_DATE_EPOCH`, scrubs `__DATE__`/`__TIME__` paths, and forbids
absolute build paths from leaking into outputs (debug info uses relative or
remapped paths — see `07-backend.md` debug-info section).

### 8.4 Failure triage aids

When stage2 ≠ stage3, the determinism introspection (§9) kicks in: per-artifact
diff, structural object diff via `cmobjdump`/`cmreadelf`, and a bisection over
passes/flags. The diagnostics lead axis (`03`) makes these diffs legible.

---

## 9. Determinism CI

### 9.1 Contract restated

From `DECISIONS.md`: **total bit-identical reproducibility** — same input → byte
identical output on any machine, any run. No hash-ordered iteration; sort all
emitted collections by a stable key; no raw addresses/timestamps; honor
`SOURCE_DATE_EPOCH`.

### 9.2 CI checks

1. **Double-build equality.** Build a representative set of artifacts twice in
   clean trees and assert byte-identity (`repro` target).
2. **Cross-machine equality.** The same artifacts built on Linux-x86-64,
   Linux-arm64, and the macOS-hosted QEMU/Alpine env must hash-match for any
   *target-pinned* artifact (cross-compiling to a fixed target from different hosts
   yields identical bytes).
3. **Bootstrap equality.** stage2 ≡ stage3 (§8).
4. **Env-perturbation.** Re-build with randomized `$PWD`, `$TMPDIR`, `$USER`,
   filesystem ordering (where controllable), and a shuffled link order where the
   spec permits — output must not change.
5. **Output hashing.** Every golden/e2e artifact's hash is recorded; CI flags any
   drift not explained by a reviewed change.

### 9.3 Determinism guard rails in code (enforced by tests, not just review)

- A lint/test that scans for forbidden patterns in emitted output: timestamps,
  absolute paths, raw pointer values, `getpid`, unsorted symbol/relocation emission.
- The IR/object verifiers (`05`, `08`) reject nondeterministic constructs at stage
  boundaries.
- Container/iteration utilities in `libcm_support` (`02`) provide only stably-ordered
  iteration for anything that feeds output; any hash map used internally is proven
  (by unit test) to never drive emission order.

---

## 10. Dev / CI environment (the macOS↔Linux gap)

### 10.1 The problem (called out explicitly)

The development checkout is **macOS / arm64**, with **clang available but no gcc
and no Linux**. The first vertical slice and the entire mission target
**Linux / x86-64 / ELF** (with arm64 co-equal). We therefore cannot build, run, or
test the Linux-first slice natively on the dev box, and we need gcc *and* clang as
differential oracles (§3.4), neither of which targets Linux from stock macOS.
`DECISIONS.md` has **RESOLVED** this to QEMU + Alpine; this section makes the setup
concrete.

### 10.2 Resolved setup: QEMU + Alpine (musl)

Two modes, both used (verbatim intent of `DECISIONS.md`):

```
 ┌──────────────────────────── macOS / arm64 dev box ────────────────────────────┐
 │                                                                                │
 │  host clang ──(stage0 cross / native-arm64 sanity builds)                      │
 │                                                                                │
 │  ┌──────────────────────── qemu-system (full VM) ────────────────────────┐    │
 │  │  Alpine Linux (musl), x86-64 and arm64 images                          │    │
 │  │   - AUTHORITATIVE build of the toolchain                               │    │
 │  │   - full test suite, conformance, fuzz, sanitizers                     │    │
 │  │   - the 3-stage bit-identical bootstrap                                │    │
 │  │   - (capstone) the Linux kernel build                                  │    │
 │  │   - has gcc AND clang installed as differential oracles                │    │
 │  └────────────────────────────────────────────────────────────────────────┘   │
 │                                                                                │
 │  qemu-user (qemu-x86_64 / qemu-aarch64):                                        │
 │   - FAST inner loop: run a single cm-emitted ELF without booting a VM          │
 │   - used by differential (§3.4.1) and conformance (§3.5) execution             │
 └────────────────────────────────────────────────────────────────────────────────┘
```

- **`qemu-system` full Alpine VM** is the authoritative environment: the toolchain
  is *built and fully tested* there. Alpine is **musl-based**, which is a deliberate
  bonus — `cmlibc` follows the musl/syscall model (`10-libc-runtime.md`), so Alpine
  is a clean syscall-behavior reference and a minimal libc to diff against.
- **`qemu-user`** (`qemu-x86_64`, `qemu-aarch64`) is the fast inner loop: run
  individual `cm`-emitted ELF binaries directly (no VM boot) for differential and
  conformance runs. The test runner (§4) auto-selects native execution when the CI
  runner's arch matches, else `qemu-user` for the target arch.

### 10.3 Concrete provisioning

1. A committed `tools/alpine/` directory (data + a C provisioning helper, *not* a
   build dep) describing: the Alpine version pin, the package set
   (`gcc`, `clang`, `lld`, `binutils`, `valgrind`, `musl-dev`, `qemu`, plus
   `csmith`/`cvise` where packaged, else skipped), and a reproducible image build
   recipe. Image is content-pinned so the oracle compilers are version-stable
   (differential results are reproducible only against pinned oracles).
2. The dev box uses Apple-Hypervisor-accelerated `qemu-system-aarch64` for the
   arm64 VM (fast) and emulated `qemu-system-x86_64` for the x86-64 VM (slower but
   authoritative for the first slice).
3. A thin C launcher (`tools/qemu/run.c`, built by `build.c`) wraps both
   `qemu-system` (boot/ssh-in/run) and `qemu-user` (direct binary exec), so the
   test runner has a uniform "execute this target binary" primitive.

### 10.4 CI topology

- **Native Linux runners** (x86-64 and arm64) where available — these are the
  primary CI: full build, test, sanitizer, coverage, determinism, bootstrap.
- **QEMU** covers (a) local dev on the macOS box and (b) any cross-arch target on a
  runner that lacks that arch natively.
- The cross-machine determinism check (§9.2) deliberately spans native-Linux and
  QEMU-on-macOS to prove host-independence of *target-pinned* outputs.
- Oracle pinning: gcc/clang/binutils/lld/Valgrind versions are pinned in the Alpine
  image and recorded in test manifests so differential xfails are stable.

### 10.5 macOS-native role

The macOS host is **not** a build target for the first slice, but it is useful for:
fast arm64 *frontend* sanity checks under host clang (no execution of Linux ELF),
editor/iteration, and driving QEMU. Mach-O is a *later* format milestone
(`DECISIONS.md`), at which point macOS/arm64 becomes a genuine native test target
too.

---

## 11. Interfaces to other components

| Depends on / consumes | From |
|-----------------------|------|
| Stable, deterministic dumpers (tokens/AST/types/CMIR/asm/obj) for golden tests | `03-diagnostics.md` |
| Deterministic containers, arenas, stable iteration, `SOURCE_DATE_EPOCH` plumbing | `02-support-and-determinism.md` |
| CMIR textual round-trip + verifier (fuzz target `fuzz-irparser`, CMIR goldens) | `05-cmir.md` |
| Pass names + ordering (CMIR-per-pass goldens, mutation focus) | `06-optimizer.md` |
| `-S` / object emission / debug-info path remapping (determinism) | `07-backend.md` |
| Object reader/writer structural projections (object differential, fuzz `fuzz-obj`) | `08-formats-binutils.md` |
| `cmas`/`cmld`/loader behavior + scaffolding-removal gate (e2e, interop diff) | `09-as-ld-loader.md` |
| `cmlibc`/`cmrt` for self-host (stage2+), musl/syscall reference | `10-libc-runtime.md` |
| `-pedantic-errors`, `-std=` lineage, sema (Constraints corpus, mutation) | `04-frontend.md` |
| Milestone gates keyed to named suite thresholds | `12-roadmap.md` |

This document **produces** for others: the build entry point everyone uses, the
test/fuzz/san/cov/bootstrap targets the roadmap gates on, and the determinism CI
that enforces the contract every component must honor.

---

## 12. Testing approach for *this* component (the build/test machinery itself)

The build tool and test harness are themselves code and get tested:

- **Unit tests for `build.c`'s graph engine:** topo sort correctness, cycle
  detection, up-to-date logic (content-hash hits/misses), stable launch ordering,
  the self-rebuild guard, the "claimed output not produced" check.
- **Golden tests for `--graph`/`--explain`/`--dry-run`** output (deterministic).
- **A meta-determinism test:** building a trivial fixture project twice yields
  identical artifacts and identical `--dry-run` command sequences.
- **The test runner tests itself** on synthetic pass/fail/xfail fixtures (does a
  mismatch actually fail? does `--bless` only touch the intended file?).
- **Self-host check:** `build.c` and the harness headers are on the list of TUs that
  must compile and run under `cmcc` (tracked in the roadmap); a CI job attempts to
  build `build.c` with the current `cmcc` once the frontend is sufficient.

---

## 13. Open questions

> **RESOLVED.** Every item below is adjudicated with a binding ruling in [`13-resolutions.md`](13-resolutions.md). The text is retained for rationale/traceability; where an item says "needs a decision / confirm / needs owner," read it as **decided in `13`** — consult that doc for the ruling.

These are points where this document either needs a decision not fixed by
`DECISIONS.md`, or where a tension should be checked by the consistency critic:

1. **Self-hosting the *fuzz/coverage/mutation* tooling.** `DECISIONS.md` mandates
   C-only and eventual self-hosting of `build.c`. libFuzzer/AFL++/gcov are host
   *clang/gcc* facilities, not ours. This doc treats fuzz/coverage instrumentation
   as host-tooling that is allowed to require the host compiler and is skipped when
   absent — i.e. it is **never required to build or run the native path** (analogous
   to `CM_WITH_LLVM`). Confirm this carve-out is acceptable, or whether we must
   eventually grow `cm`-native coverage/fuzz instrumentation (`-fsanitize=fuzzer`,
   `-fprofile`) to fully self-host the *testing* of the toolchain.

2. **Third-party generators/reducers (csmith, YARPGen, creduce/cvise) vs the
   zero-dependency posture.** These are written in C++/other languages and are test
   *inputs/tools*, not build deps. This doc declares them optional and CI-skippable.
   Confirm that consuming them as external test tooling (never in the build path)
   does not conflict with "C only forever" (which governs *our source*, not the
   third-party oracles/generators we diff against — same as using gcc/clang as
   oracles).

3. **Differential oracle UB matching.** `cm`'s UB exploitation is flag-gated and
   scales with `-O` (`DECISIONS.md`), so naive `-O2`-vs-`-O2` differential against
   gcc/clang can diverge *legitimately*. This doc resolves it by running the gating
   differential in a defined-behavior-only configuration and treating aggressive-mode
   comparisons as advisory. Confirm this is the intended interpretation, and that the
   per-transform assumption-flag tagging (`DECISIONS.md`) is queryable enough for the
   harness to construct flag-matched configurations.

4. **MSan over fully self-hosted binaries.** MSan needs every byte of linked code
   instrumented, including `cmlibc`. Until `cmlibc` is MSan-instrumentable, MSan
   runs only over `cm` code linked against an instrumented host libc. Confirm the
   milestone at which MSan-over-self-hosted becomes a gate (likely tied to
   `10-libc-runtime.md` maturity).

5. **Stage1≡stage2 vs stage2≡stage3.** `DECISIONS.md` names the gate as
   "stage2 ≡ stage3". This doc explains *why* stage1 may differ (provenance/libc).
   If the project also wants stage1≡stage2 as a stronger early signal once
   scaffolding is removed, that should be stated in `12-roadmap.md`; flagged here so
   the two docs stay consistent.

6. **Content-hash vs mtime in the build tool.** This doc chooses content hashing for
   the up-to-date decision (for reproducible CI caching) and reserves mtime only for
   the coarse self-rebuild trigger. This is an implementation choice not fixed by the
   brief; confirm it does not conflict with any intended `nob`-style mtime semantics.
