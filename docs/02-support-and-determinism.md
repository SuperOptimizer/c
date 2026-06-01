# 02 — `libcm_support` + the Determinism Contract

> Scope of this document: the foundational support library shared by every
> `cm` binary and library — arena/region allocators, the core container set
> (vector, hash map, string interner), deterministic I/O helpers — together
> with the **determinism contract** that the whole toolchain is built to
> satisfy, and the error/result and no-hidden-global-state conventions that
> every component obeys.
>
> This document is a design spec written **before any implementation exists**.
> No file under `src/` is assumed to exist yet. All C23 below is *illustrative*:
> it shows the intended shape of the API, not final committed code.
>
> Authority: everything here must be consistent with `DECISIONS.md`. Where this
> doc touches a sibling component, it references it (`see NN-name.md`) rather
> than restating it.

---

## 0. Why `libcm_support` exists

Every other component — `cmcpp`, `cmcc`, `cmas`, `cmld`, the binutils suite,
`libcm_object`, `libcm_ir` — needs the same handful of primitives:

- a way to allocate scratch memory fast and free it in bulk at phase
  boundaries (arenas);
- growable vectors, hash maps keyed by string/integer, and a string interner;
- a way to write bytes/integers/strings to output **deterministically**;
- one uniform error/result convention;
- exactly **one explicit context object** carrying all cross-cutting state, so
  there is no hidden mutable global anywhere.

`libcm_support` is the single home for these. It is **pure C23**, freestanding-
friendly where possible (the allocator and containers must work in
`-ffreestanding` builds of `cmrt`/`cmlibc` self-tests; the I/O helpers are
hosted-only). It depends on nothing else in the tree. It is the lowest layer of
the dependency graph (see `01-architecture.md`).

The determinism contract (§7) is *not* a separate module; it is a property that
`libcm_support` is specifically shaped to make easy to honor and hard to
violate. The container API in particular is designed so that **the natural,
ergonomic way to iterate is already deterministic**, and the non-deterministic
way is simply not exposed.

```
            +-----------------------------------------------+
            |                 libcm_support                 |
            |  arena | vec | map | interner | det-I/O | err  |
            +-----------------------------------------------+
              ^      ^      ^        ^         ^        ^
              |      |      |        |         |        |
   cmcpp  cmcc  cmas  cmld  binutils  libcm_object  libcm_ir  ...
        (every component links libcm_support; nothing links "up")
```

---

## 1. Conventions used throughout

- Public symbols: `cm_*` (functions, types). Macros: `CM_*`. Library object:
  `libcm_support`. (Per `DECISIONS.md` namespace rules.)
- `size_t` for sizes/counts/indices into in-memory containers. Fixed-width
  types (`uint32_t`, `uint64_t`, `int64_t`) for anything that is *serialized*
  or that crosses a determinism boundary — never `long`, never `size_t`, in
  emitted bytes (host-width leakage is a reproducibility bug; see §7).
- C23 idioms: `nullptr`, `constexpr` for true compile-time constants,
  `static_assert`, `[[nodiscard]]` on functions returning a status or a value
  that must not be dropped, `[[maybe_unused]]`, designated initializers,
  `typeof` only where it earns its keep, `bool`/`true`/`false` from the core
  language. We compile with `-std=c23 -pedantic-errors` (dogfooding our own
  strict mode once `cmcc` can self-host).
- No global mutable state (§8). No `errno`-style thread-local channels in our
  own code. No `static` non-const locals carrying state across calls.

---

## 2. The arena / region allocator

### 2.1 Purpose and model

Compilers allocate enormous numbers of small, short-lived objects (tokens, AST
nodes, IR values, relocations) whose lifetimes are **cleanly nested in phases**.
Per-object `free` is both slow and bug-prone. The arena model:

- allocations are O(1) bump-pointer within a block;
- you never free individual objects;
- you free (or *reset*) an entire arena at a phase boundary in O(blocks).

We provide **per-phase arenas**: each major phase (lex, parse, sema, each IR
pass, codegen, object emit) owns one or more arenas, threaded through the
context (§8). When the phase ends, its arena is reset or destroyed and every
object it produced dies at once — except data explicitly *promoted* into a
longer-lived arena.

Arenas are **deterministic by construction**: a bump allocator returns the same
relative layout for the same allocation sequence, so arena addresses never vary
in a way that could leak into output — *provided* no one serializes a raw
pointer (which §7 forbids regardless).

### 2.2 Block strategy

An arena is a singly linked list of blocks. Each block is a contiguous slab; the
arena bumps a cursor within the current block and chains a new block when the
request does not fit. Default block size is a tunable constant (e.g. 64 KiB);
oversized requests (> block size) get a dedicated block.

```
arena ──► [block0: used|░░free░░] ──► [block1: used|free] ──► [oversized blk] ─► nullptr
            ^cur                        ^cur
```

A **marker** records `(block, offset)`; `cm_arena_reset_to(marker)` rewinds,
making nested scratch regions cheap (e.g. evaluating one constant expression).

### 2.3 Alignment

Every allocation is aligned. The default is `alignof(max_align_t)`. An explicit
aligned entry point supports over-alignment (e.g. 16/32/64 for SIMD or
cache-line-isolated structures). Alignment must be a power of two; the bump
cursor is rounded up via `(cur + (align-1)) & ~(align-1)`. Padding bytes are
**not** zeroed unless the zeroing entry point is used (so the contents of arena
memory are never assumed-zero; see invariant I3).

### 2.4 Illustrative API

```c
// cm/support/arena.h  (illustrative — not yet implemented)
#ifndef CM_SUPPORT_ARENA_H
#define CM_SUPPORT_ARENA_H
#include <stddef.h>
#include <stdint.h>

typedef struct cm_arena cm_arena;

typedef struct {
    void  *block;     // opaque; identifies the block
    size_t offset;    // cursor within that block
} cm_arena_marker;

// NOTE: cm_arena_marker is in-memory only — it is never serialized or emitted,
// so its raw void* does not contravene the "no raw pointers reach output"
// thesis of this doc (§7).

// Create/destroy. block_hint == 0 ⇒ default block size.
// Backing memory comes from the OS allocator wrapper (cm_os_alloc); in
// freestanding builds a caller-supplied page allocator is injected instead.
cm_arena *cm_arena_create(size_t block_hint);
void      cm_arena_destroy(cm_arena *a);          // frees all blocks

// Bump allocate. Never returns nullptr on success; on OOM it invokes the
// context's fatal OOM handler (§5) and does not return.
[[nodiscard]] void *cm_arena_alloc(cm_arena *a, size_t size, size_t align);
[[nodiscard]] void *cm_arena_calloc(cm_arena *a, size_t n, size_t size,
                                    size_t align);   // zeroed
[[nodiscard]] char *cm_arena_strdup(cm_arena *a, const char *s);
[[nodiscard]] void *cm_arena_memdup(cm_arena *a, const void *p, size_t n,
                                    size_t align);

// Typed convenience.
#define CM_ARENA_NEW(a, T)        ((T *)cm_arena_alloc((a), sizeof(T), alignof(T)))
#define CM_ARENA_NEW_N(a, T, n)   ((T *)cm_arena_alloc((a), sizeof(T) * (n), alignof(T)))

// Bulk lifetime control.
void            cm_arena_reset(cm_arena *a);                 // keep blocks, rewind to start
cm_arena_marker cm_arena_mark(const cm_arena *a);
void            cm_arena_reset_to(cm_arena *a, cm_arena_marker m);

// Introspection (for --debug-arena and tests): bytes live, blocks, peak.
typedef struct { uint64_t bytes_used, bytes_reserved, blocks, peak_used; } cm_arena_stats;
cm_arena_stats cm_arena_get_stats(const cm_arena *a);

#endif
```

### 2.5 Invariants

- **I1.** A pointer returned by `cm_arena_alloc` is valid until the next
  `reset`/`reset_to` that rewinds past it, or `destroy`. Promotion across phases
  is *explicit*: copy into a longer-lived arena; never alias a soon-to-be-reset
  arena from a long-lived structure.
- **I2.** Returned pointers satisfy the requested alignment; with no explicit
  alignment, `alignof(max_align_t)`.
- **I3.** Arena memory is **uninitialized** unless `calloc`. Code must not read
  before write.
- **I4.** The allocation *sequence* for a given input is itself deterministic
  (the frontend/IR visit orders are deterministic — see §7.4), so arena layout
  is reproducible; this is a defense-in-depth property, not a license to
  serialize addresses.
- **I5.** No arena is a hidden global; each is reachable only through the
  context or a parameter (§8).

### 2.6 Failure modes

- **OOM:** backing allocation fails ⇒ call the context fatal-OOM handler, which
  emits a diagnostic and aborts the process with a defined exit code. Arenas do
  *not* attempt partial recovery (a compiler that is out of memory cannot
  reliably continue). This is the one place we permit "abort" rather than a
  propagated `cm_status`.
- **Use-after-reset:** undefined in production; in debug builds
  (`CM_DEBUG_ARENA`) reset poisons freed blocks with a sentinel byte and,
  optionally, hands them to ASan via `__asan_poison_memory_region` so
  use-after-reset traps in the sanitizer CI lane (see `11-build-and-test.md`).
- **Alignment misuse:** non-power-of-two or zero alignment is a programming
  error caught by `CM_ASSERT` in debug builds.

---

## 3. Core containers

Three containers cover ~all internal needs: a growable **vector**, a **hash
map**, and a **string interner** (built on the map). Each comes in an
arena-backed flavor (allocations come from a supplied arena and die with it) and
a heap-backed flavor (explicit `free`) where independent lifetime is needed
(e.g. a long-lived symbol table outliving the parse arena).

### 3.1 The hard determinism rule (read this first)

> **Iteration order over any container MUST NEVER depend on hash values,
> pointer/address values, or insertion-time memory layout.**

This is the load-bearing rule for §7. Consequences, enforced by the API design:

1. The hash map exposes **no** "iterate over buckets" or "iterate in internal
   order" operation. There is no `cm_map_first`/`cm_map_next` that walks the
   table. Bucket order depends on the hash function and is therefore forbidden
   as an observable order.
2. Ordered iteration is provided **only** through one of two stable disciplines:
   - **insertion order** — the map optionally maintains a parallel
     insertion-ordered index (a vector of entry handles), or
   - **sorted-by-stable-key** — the caller asks for entries sorted by a
     caller-supplied total order on a *stable key* (a key whose value is a
     property of the data, never an address or hash).
3. Anything that is later *emitted* (symbol tables, relocation lists, string
   tables, dynamic-symbol order, etc.) is produced via the sorted path with an
   explicit stable comparator. The map's job is fast lookup; **emission order is
   always an explicit sort**, never "however the map happened to store it."

ASCII contrast:

```
   FORBIDDEN                          ALLOWED
   for b in buckets:                  v = map_entries_insertion_order(m)
       emit(b.key)        --->        // or:
   (order = f(hash))                  v = map_entries_sorted(m, cmp_stable_key)
                                      for e in v: emit(e.key)
```

### 3.2 Growable vector

A classic dynamic array, deterministic and order-preserving by definition.

```c
// cm/support/vec.h  (illustrative)
typedef struct {
    void   *data;        // arena- or heap-backed
    size_t  len;         // elements in use
    size_t  cap;         // capacity in elements
    size_t  elem_size;   // sizeof(T)
    cm_arena *arena;     // nullptr ⇒ heap-backed
} cm_vec;

void  cm_vec_init(cm_vec *v, size_t elem_size, cm_arena *arena /*or nullptr*/);
void  cm_vec_reserve(cm_vec *v, size_t min_cap);
void *cm_vec_push(cm_vec *v);                 // returns slot for placement-init
void  cm_vec_push_value(cm_vec *v, const void *elem);
void *cm_vec_at(const cm_vec *v, size_t i);   // bounds-checked in debug
void  cm_vec_clear(cm_vec *v);                // len=0, keep cap
void  cm_vec_free(cm_vec *v);                 // heap-backed only; no-op if arena
void  cm_vec_sort(cm_vec *v, int (*cmp)(const void *, const void *, void *ctx),
                  void *ctx);                  // STABLE sort (see §3.5)

// Typed wrappers via macros, e.g.:
#define CM_VEC_PUSH(v, T, expr) (*(T *)cm_vec_push(v) = (expr))
#define CM_VEC_AT(v, T, i)      (*(T *)cm_vec_at((v), (i)))
#define CM_VEC_FOREACH(v, T, it) \
    for (T *it = (T *)(v)->data, *cm__end = it + (v)->len; it != cm__end; ++it)
```

Growth: geometric (×2 from a small floor, e.g. 8) to keep amortized O(1) push.
Growth factor is fixed and platform-independent so capacities — and thus any
capacity-dependent behavior — are reproducible (they should never leak anyway).

### 3.3 Hash map

Open-addressing (Robin Hood or backward-shift deletion) hash map keyed by either
an interned string id, a raw byte span, or a 64-bit integer; value is a fixed-
size payload or a `void*`/handle. Open addressing keeps entries in one slab
(arena-friendly, cache-friendly) but its physical order is hash-dependent and
therefore **never observable** (§3.1).

```c
// cm/support/map.h  (illustrative)
typedef struct cm_map cm_map;

typedef struct {
    const void *key;     // bytes
    size_t      key_len;
    void       *value;   // or inline payload, configured at create
} cm_map_entry;

typedef enum { CM_MAP_KEY_BYTES, CM_MAP_KEY_U64, CM_MAP_KEY_INTERNED } cm_map_keykind;

// track_insertion_order: if true, the map keeps a parallel insertion-ordered
// vector of entry handles enabling deterministic insertion-order iteration.
cm_map *cm_map_create(cm_arena *arena /*or nullptr*/, cm_map_keykind kk,
                      size_t value_size, bool track_insertion_order);

// Lookup / insert. cm_map_put returns the slot; *inserted reports novelty.
void *cm_map_get(const cm_map *m, const void *key, size_t key_len);
void *cm_map_put(cm_map *m, const void *key, size_t key_len, bool *inserted);
bool  cm_map_remove(cm_map *m, const void *key, size_t key_len);
size_t cm_map_count(const cm_map *m);

// ---- The ONLY iteration entry points (both deterministic) ----

// Insertion order. Requires track_insertion_order==true at create; otherwise
// returns CM_ERR_UNSUPPORTED and leaves *out empty.
cm_status cm_map_entries_insertion_order(const cm_map *m, cm_arena *out_arena,
                                         cm_vec *out /* of cm_map_entry */);

// Sorted by a caller-supplied STABLE comparator over keys/values. This is the
// canonical path for anything that will be emitted (§7).
cm_status cm_map_entries_sorted(const cm_map *m, cm_arena *out_arena,
                                int (*cmp)(const cm_map_entry *,
                                           const cm_map_entry *, void *ctx),
                                void *ctx, cm_vec *out /* of cm_map_entry */);

// NOTE: there is deliberately NO cm_map_each(callback) and NO bucket walk.
```

If `track_insertion_order` is false **and** no sorted call is made, the map can
only be probed by key — which is exactly what most lookup tables need, and which
removes any temptation to iterate in hash order.

### 3.4 String interner

Interning maps each distinct string to a small dense integer id (`cm_strid`,
`uint32_t`) and a canonical pointer. Used pervasively: identifiers, section
names, symbol names, file paths. Comparing ids is O(1); the canonical pointer is
stable for the interner's lifetime.

```c
// cm/support/intern.h  (illustrative)
typedef uint32_t cm_strid;                    // 0 reserved = "no string"
enum { CM_STRID_NONE = 0 };

typedef struct cm_interner cm_interner;

cm_interner *cm_interner_create(cm_arena *arena);
cm_strid     cm_intern(cm_interner *in, const char *s, size_t len);
cm_strid     cm_intern_cstr(cm_interner *in, const char *s);
const char  *cm_intern_str(const cm_interner *in, cm_strid id, size_t *len_out);
size_t       cm_interner_count(const cm_interner *in);
```

**Determinism caveat for ids.** A `cm_strid` is assigned in *first-encounter
order*, which depends on traversal order, not on hashing — so it is stable for a
fixed input. **But raw ids must not be emitted as a sort key for output**,
because two different inputs (or two different visit orders across refactors)
could assign different ids to the same string. Rule: **sort emitted collections
by the interned string's *bytes* (the stable key), not by `cm_strid`.** Ids are
an in-memory acceleration only. `cm_map_entries_sorted` comparators for emission
therefore compare `cm_intern_str` bytes, never ids. This is called out again in
§7.3.

### 3.5 Stable sort requirement

`cm_vec_sort` and the map's sorted iteration **must use a stable sort** (e.g.
merge sort, or a deterministic introsort with a defined tie-break), because:

1. We must not depend on the input order of equal-keyed elements varying the
   output. With a *total* stable key, ties cannot occur in emitted data — but a
   stable sort is required so that **any latent partial-key sort is still
   reproducible**, and so comparators are allowed to be partial during
   development without introducing nondeterminism.
2. Comparators take an explicit `ctx` (a `qsort_s`/`qsort_r`-style 3-arg form)
   so we never smuggle ordering state through a global. We do **not** use libc
   `qsort` (its order among equal elements is unspecified and implementation-
   dependent → nondeterministic across hosts). `libcm_support` ships its own
   stable sort with a fixed algorithm.

### 3.6 Container invariants

- **C1.** No public API returns or accepts "bucket index", "internal slot", or
  any address-derived ordering token.
- **C2.** The only ordered views are insertion-order and explicit-stable-sort.
- **C3.** Hash functions are fixed and seeded with a **fixed constant** (no
  random/ASLR/time seed). Reproducibility forbids per-run hash randomization.
  (Hash-flooding DoS is irrelevant for a compiler on trusted-ish input; we keep
  the seed constant. If we ever need randomization for a server-like tool, it
  must not affect any emitted artifact.)
- **C4.** Sorts are stable and host-independent (our own implementation).

---

## 4. Deterministic I/O helpers

Output is where nondeterminism most often leaks. `libcm_support` provides a
**byte-sink** abstraction and primitives that make every write explicit, width-
defined, and endian-defined.

### 4.1 Byte sink

```c
// cm/support/io.h  (illustrative)
typedef struct cm_bytes {       // growable output buffer (heap- or arena-backed)
    uint8_t *data; size_t len, cap; cm_arena *arena;
} cm_bytes;

void cm_bytes_init(cm_bytes *b, cm_arena *arena /*or nullptr*/);
void cm_bytes_write(cm_bytes *b, const void *p, size_t n);
void cm_bytes_zero(cm_bytes *b, size_t n);                 // n zero bytes (padding)
void cm_bytes_align(cm_bytes *b, size_t align, uint8_t pad); // pad to alignment

// Fixed-width, endian-explicit. NEVER write host-width integers to output.
void cm_put_u8 (cm_bytes *b, uint8_t  v);
void cm_put_u16le(cm_bytes *b, uint16_t v);  void cm_put_u16be(cm_bytes *b, uint16_t v);
void cm_put_u32le(cm_bytes *b, uint32_t v);  void cm_put_u32be(cm_bytes *b, uint32_t v);
void cm_put_u64le(cm_bytes *b, uint64_t v);  void cm_put_u64be(cm_bytes *b, uint64_t v);
// (signed variants delegate via 2's-complement bit pattern.)

// Atomic file commit: write to temp + fsync + rename, so a crashed run never
// leaves a half-written, hashable artifact. Returns cm_status.
cm_status cm_write_file_atomic(cm_compiler *cc, const char *path,
                               const uint8_t *data, size_t len);
```

Rationale:

- **Endianness is a property of the target format, not the host.** Writers pick
  `le`/`be` per the object/format spec, so producing an ELF for a big-endian
  target on a little-endian host yields the same bytes as anywhere. Host
  `memcpy` of a multibyte integer is **banned** in emit paths.
- **No host-width writes.** `long`, `size_t`, pointer values must never reach a
  byte sink. (Lint/grep gate in CI; see §9.)
- **Padding is explicit and deterministic** (`cm_bytes_zero` / `cm_bytes_align`
  fill with a defined byte, default `0x00`), so alignment gaps don't carry stale
  stack/heap bytes.

### 4.2 Text output (diagnostics, `-S` asm, textual CMIR dumps)

Text emitters route through the same sink with deterministic formatting helpers:

- floating-point printed via a **fixed, host-independent** formatter (our own
  shortest-round-trip / fixed-precision routine), never bare `printf("%g")`
  whose rounding/locale can vary;
- **locale is pinned** to "C"/POSIX for all formatting; we never call
  locale-sensitive `printf` conversions for emitted artifacts;
- newline policy is fixed to `\n` regardless of host.

Detailed diagnostic *rendering* (carets, fix-its, JSON) is owned by
`03-diagnostics.md`; this layer only guarantees the *byte-level* determinism of
the sink it writes through. Textual CMIR round-trip format is owned by
`05-cmir.md`; object byte layout by `08-formats-binutils.md`.

### 4.3 Input helpers

`cm_read_file` (whole-file slurp into an arena, returns a `cm_span`) and an
`mmap`-or-read fallback are provided for source/object loading. Input reading is
not a determinism concern per se, but file *enumeration order* is: any directory
scan (e.g. an archive member listing) is **sorted by name** before processing
(§7.3).

---

## 5. Error / result conventions

### 5.1 `cm_status`

A single small enum is the universal status type. Functions that can fail are
`[[nodiscard]]` and return `cm_status`; "out" data goes through pointer params.

```c
// cm/support/status.h  (illustrative)
typedef enum cm_status : int32_t {
    CM_OK = 0,
    CM_ERR_OOM,            // (rare; usually fatal-aborts instead — see arena)
    CM_ERR_IO,             // open/read/write/rename failed
    CM_ERR_PARSE,          // malformed input handled as a diagnostic
    CM_ERR_VERIFY,         // a stage verifier rejected an artifact (hard error)
    CM_ERR_UNSUPPORTED,    // feature/flag/mode not available
    CM_ERR_INVALID_ARG,    // programmer error at an API boundary
    CM_ERR_LIMIT,          // implementation limit exceeded
    CM_ERR_INTERNAL,       // an invariant we believed held did not (ICE)
} cm_status;

static inline bool cm_ok(cm_status s) { return s == CM_OK; }
```

This `cm_status` (owned here in §5.1) is the **single** status enum and the
sole owner of the `CM_OK = 0` token across the whole toolchain; no other doc may
redefine `cm_status` or `CM_OK`. A component that needs its own richer error set
(e.g. `libcm_object` in `08-formats-binutils.md`) must use a **distinct type
name** (e.g. `cm_obj_status`) in a **reserved value range** and map it into
`cm_status` at the public boundary.

Guidelines:

- **Diagnostics carry the human story; `cm_status` carries the control flow.**
  A failed parse emits rich diagnostics through the diag engine
  (`03-diagnostics.md`) *and* returns `CM_ERR_PARSE`. The status is for callers
  deciding whether to continue; the diagnostic is for the user.
- **Verifiers return `CM_ERR_VERIFY` and never "fix and continue."** Per the
  lead axis in `DECISIONS.md`, a malformed IR/object is a *hard error*, not a
  silent miscompile. Stage-boundary verification is mandatory.
- `CM_ERR_INTERNAL` triggers the ICE path: dump context, emit a "this is a
  compiler bug" diagnostic with reproduction hints, exit with the ICE code.
- **No exceptions, no `longjmp` for normal control flow** in our own code.
  (`setjmp`/`longjmp` are *features we compile*, not tools we use internally,
  except possibly a single top-level ICE catch — see Open Questions.)

### 5.2 Result-with-value helper (optional sugar)

For hot paths where a status + value pair is clumsy, a tiny tagged wrapper may
be used, but the enum-return style is the default to keep ABI and debugging
simple:

```c
#define CM_TRY(expr) do { cm_status cm__s = (expr); if (cm__s != CM_OK) return cm__s; } while (0)
```

### 5.3 Exit codes

A fixed mapping from terminal `cm_status` to process exit code is defined once in
`libcm_support` and shared by every binary, so scripts and CI see consistent
codes (e.g. `0` ok, `1` user error/diagnostics-with-errors, `70` internal/ICE,
`71` OOM, ...). Exact table lives with the driver in `01-architecture.md`.

---

## 6. No hidden global state — the single explicit context

### 6.1 Rule

> **There is no mutable global state anywhere in the toolchain.** Every piece of
> cross-cutting state lives in **one explicit context object** that is passed by
> pointer. Functions that need allocators, diagnostics, the interner, options,
> or the clock receive the context (or a sub-object of it) as a parameter.

This is what makes the toolchain re-entrant, testable, parallelizable in-process,
and — crucially — **deterministic**: with no ambient globals there is no hidden
channel through which run-to-run variation can enter.

### 6.2 Shape

Each tool has a top context; `cm_compiler` is the compiler's. It owns the
support objects and the option set; phases receive it or a narrower view.

```c
// cm/support/context.h  (illustrative — the per-tool context is similar)
typedef struct cm_compiler {
    cm_options    *opts;        // parsed command line / flags (immutable after setup)
    cm_diag_engine *diags;      // owned by 03-diagnostics.md
    cm_interner   *strings;     // global string interner for this invocation
    cm_arena      *perm;        // invocation-lifetime arena (survives all phases)
    cm_clock       clock;       // deterministic clock (§7.2)
    cm_host_io    *io;          // file ops, injectable for tests
    uint64_t       source_date_epoch;   // resolved once at startup (§7.2)
    // per-phase arenas are created/owned by the phase drivers, not here.
} cm_compiler;
```

Notes:

- `opts` is **immutable after setup**: parsed once, then read-only. Flags never
  mutate mid-run, removing a class of order-dependent behavior.
- `io` and `clock` are **injectable seams**: tests substitute an in-memory
  filesystem and a fixed clock, which both isolates tests and proves the code
  takes no ambient I/O/time path.
- There is exactly one interner per invocation, so `cm_strid`s are comparable
  across phases.
- **Banned:** file-scope non-const `static` variables that carry state; lazy
  singletons; `getenv` scattered through the code (env is read **once** at
  startup into `opts`/`source_date_epoch`); ambient locale state (pinned once).

### 6.3 Threading note

If a phase parallelizes (e.g. per-function codegen across threads), each worker
gets its **own arena** and **own local diag buffer**, merged back in a
**deterministic (sorted/insertion) order** by the coordinator. No shared mutable
container is iterated for emission. Parallelism must not perturb output bytes —
this is a hard test (§9).

---

## 7. The determinism contract (full statement)

This restates and operationalizes the contract from `DECISIONS.md §Determinism`.
It is binding on **every** component.

### 7.1 The guarantee

> **Total bit-identical reproducibility.** For a fixed set of inputs (source
> files, flags, and environment that we explicitly honor), every `cm` tool
> produces **byte-identical output on any machine, any OS, any run, at any
> time** — same bytes in every emitted artifact (objects, archives, executables,
> shared objects, `-S` assembly, textual IR dumps, listing files), and the same
> diagnostics text/JSON modulo paths the user chose.

### 7.2 Time

- **No timestamps in output.** Object/archive/debug headers that conventionally
  carry mtime are set to a fixed, reproducible value.
- **Honor `SOURCE_DATE_EPOCH`.** Read once at startup into
  `cm_compiler.source_date_epoch`. Any field that must carry a "build time"
  (e.g. an archive member timestamp written in standards-compatible mode) uses
  this epoch. If unset, use `0` (epoch), **never** wall-clock `time(nullptr)`.
- The `cm_clock` in the context returns only `source_date_epoch`-derived values
  to code that asks for "now." There is no path to the real wall clock in emit
  code. (`__DATE__`/`__TIME__` macro expansion in `cmcpp` likewise derives from
  `SOURCE_DATE_EPOCH`; owned by `04-frontend.md`, constrained here.)

### 7.3 Ordering — sort all emitted collections by a stable key

- Every emitted collection — symbol tables, dynamic symbols, relocations, string
  tables/merging, section ordering decisions, archive member order, hash/GNU-
  hash table construction, export lists, line tables — is produced by an
  **explicit stable sort over a stable key** (§3.1, §3.5).
- **Stable key** = a value intrinsic to the data: a name's *bytes*, a numeric
  address/offset that is itself deterministic, a (file,line,col) tuple, a
  section index assigned in a deterministic pass. **Never** a `cm_strid`
  (§3.4), a pointer, a hash, or a bucket index.
- Directory/archive **enumeration** results are sorted by name before use
  (§4.3). Set/union operations that feed output produce sorted results.
- Where a standard format mandates an order (e.g. ELF symbol table: locals
  before globals; relocation order), we follow the standard **and** make our
  tie-break deterministic so the bytes are fixed.

### 7.4 Addresses and host width

- **No raw addresses in output.** Pointer values, ASLR-affected addresses, arena
  layout, capacities — none may be serialized or used as a sort key. Where an
  address *is* legitimately part of output (a relocated final address in an
  executable), it is computed deterministically by the linker's layout
  algorithm, not taken from a runtime pointer.
- **No host-width leakage.** Emit only fixed-width, endian-explicit values
  (§4.1). `sizeof`/`alignof` of *host* types must not reach output; *target*
  type sizes come from the target description (`07-backend.md`), not the host.

### 7.5 Environment and locale

- The environment is read once; only an explicit allow-list affects output
  (`SOURCE_DATE_EPOCH`, and target/flag-relevant vars the driver documents).
  Stray vars (`PWD`, `TMPDIR`, user, hostname) **must not** influence emitted
  bytes. Absolute build paths are normalized/remapped per a `-ffile-prefix-map`-
  style option before appearing in debug info (mechanism owned by
  `07-backend.md`; requirement asserted here).
- Locale pinned to C/POSIX for all formatting (§4.2).

### 7.6 Floating point

- Constant folding and any compile-time FP must be **bit-reproducible**: use a
  correctly-rounded software path (or strictly-specified host FP with rounding
  mode pinned and no `-ffast-math` contraction) so the *same constant folds to
  the same bits* on every host. FMA contraction in the *compiler's own*
  evaluation is off by default. (Target-program FP semantics are a separate,
  flag-gated concern in `06-optimizer.md`/`07-backend.md`; here we only require
  that *our* compile-time arithmetic is reproducible.)

### 7.7 What is explicitly *not* promised

- Determinism is over a **fixed input + fixed honored environment**. Changing a
  source byte, a flag, the target, or `SOURCE_DATE_EPOCH` legitimately changes
  output.
- Performance counters, `--debug-*` timing/statistics dumps, and `--verbose`
  human chatter are **diagnostic, not artifacts**; they may contain timings and
  are excluded from the reproducibility hash set. They must be clearly separated
  (written to stderr / a side file), never mixed into a hashed artifact.

---

## 8. How CI enforces determinism

(Strategy summary; full CI mechanics live in `11-build-and-test.md`. This
section states what *this* contract demands of CI.)

### 8.1 Output hashing

- A canonical **artifact hash set** is defined: the list of files whose bytes
  must be reproducible (objects, archives, exes, `.so`, `-S` output, textual IR
  round-trips). For each, CI records a content hash.
- **Same-host repeat:** build twice on the same machine; every artifact hash
  must match. Catches in-run nondeterminism (hash-order leaks, uninitialized
  padding, timestamps).
- **Cross-host / cross-OS:** build the same inputs on x86-64 and arm64 Linux
  (and, where feasible, the macOS/arm64 dev box noted in `DECISIONS.md §Host`);
  artifact hashes must match across hosts. Catches host-width and endianness
  leaks.
- **Time/locale perturbation:** run with `TZ`, `LANG`, and wall-clock varied,
  and with/without `SOURCE_DATE_EPOCH`; honored-env outputs must be stable, and
  changing `SOURCE_DATE_EPOCH` must change *only* the fields documented to
  depend on it.

### 8.2 stage2 ≡ stage3 (the self-host gate)

- Per `DECISIONS.md §Bootstrap`: stage0 (host gcc/clang) builds stage1 `cmcc`;
  stage1 builds stage2; stage2 builds stage3. **stage2 and stage3 binaries must
  be byte-identical.** This is the strongest determinism test we have: a
  compiler whose output depends on anything nondeterministic cannot reproduce
  itself.
- CI compares stage2/stage3 artifact hashes; any mismatch fails the build and is
  triaged with the per-phase introspection dumps (lead axis) plus an artifact
  `diff` down to the differing bytes/section.

### 8.3 Determinism unit/property tests in `libcm_support`

- Map iteration: insert keys in many orders (including adversarial orders chosen
  to maximize hash-bucket scatter); assert `cm_map_entries_sorted` yields an
  identical sequence regardless of insertion order, and that
  `entries_insertion_order` exactly tracks insertion.
- Interner: assert emission comparators never compare `cm_strid` (a compile-time
  lint plus a runtime "id-independence" test: build the same table with a
  permuted intern order and require identical *sorted* output).
- I/O: golden-byte tests for `cm_put_*` across both endiannesses; a fuzz test
  that emits random structures and re-emits after shuffling source container
  order, requiring identical bytes.
- A grep/lint gate (run in CI) flags in emit paths: host-width writes,
  `time(`/`gettimeofday`, bare `qsort(`, `getenv(` outside the startup module,
  pointer-to-integer casts feeding a sink, and file-scope non-const `static`s.

---

## 9. Testing approach for `libcm_support` itself

- **Arena:** allocation/alignment correctness; marker rewind; stats; OOM path
  (inject a failing backing allocator and assert the fatal handler fires);
  ASan/UBSan lane with poisoning on reset to catch use-after-reset.
- **Vector:** growth, bounds checks (debug), stable-sort correctness and
  stability (equal-key elements retain input order), arena vs heap flavors.
- **Map:** correctness under churn (insert/remove/reinsert), Robin-Hood/backward-
  shift invariants, the determinism properties in §8.3, load-factor behavior.
- **Interner:** id assignment, byte round-trip, dedup, `CM_STRID_NONE` handling.
- **I/O:** golden bytes, atomic-write crash-safety (kill between temp-write and
  rename → no partial artifact), locale/endianness independence.
- **Status/context:** `CM_TRY` propagation; injected `io`/`clock` seams behave;
  a "no globals" structural test (the lint gate above).
- **Fuzzing:** the container and I/O surfaces are fuzz targets (libFuzzer-style
  harnesses; see `11-build-and-test.md`), since every other component depends on
  them.
- All tests must themselves be deterministic and run under the sanitizer matrix.

---

## 10. Interfaces to other components

- **`03-diagnostics.md`:** owns `cm_diag_engine`; `libcm_support` provides the
  arenas, interner, vector, and byte sink it builds on, and the requirement that
  emitted diagnostic *bytes* (JSON especially) are deterministic.
- **`04-frontend.md`:** consumes arenas (per-phase: lex/parse/sema), the
  interner (identifiers, literals), maps (scopes/symbol lookup). Must obey §3.1
  for anything it emits.
- **`05-cmir.md` / `06-optimizer.md`:** per-pass arenas; vectors/maps for IR;
  textual round-trip emitted via the deterministic sink with sorted collections.
- **`07-backend.md`:** target type sizes (not host), `-ffile-prefix-map`,
  deterministic register-allocation/layout decisions; final addresses computed,
  never sampled.
- **`08-formats-binutils.md` / `09-as-ld-loader.md`:** the heaviest users of
  §4 (endian-explicit emit) and §7.3 (sorted symbol/reloc/string tables, archive
  member order, hash-table construction). `libcm_object`'s bimodal CMO/standard
  writers both route through `cm_bytes`.
- **`10-libc-runtime.md`:** freestanding builds need the arena/containers without
  the hosted I/O layer; the freestanding subset is the allocator + containers
  with an injected page allocator (§2.4).
- **`11-build-and-test.md`:** owns the CI mechanics that §8 demands.

---

## 11. Summary of binding rules (checklist)

1. One explicit context; **zero** mutable globals; env/locale read once. (§6)
2. Arenas for phase-scoped memory; bulk free at phase boundaries; explicit
   promotion. (§2)
3. Containers expose **no** hash/address-ordered iteration. Ordered views are
   insertion-order or explicit-stable-sort only. (§3)
4. Sort key for emission is a **stable key** (name bytes, deterministic
   offsets) — never `cm_strid`, pointer, hash, or bucket. (§3.4, §7.3)
5. Emit only fixed-width, endian-explicit bytes; explicit deterministic padding;
   no host-width/locale/FP-format leakage. (§4, §7.4, §7.6)
6. No timestamps/addresses in output; honor `SOURCE_DATE_EPOCH`; clock yields
   only the epoch. (§7.2, §7.4)
7. Verifiers and OOM are hard failures, not silent recovery. (§5)
8. CI enforces via same-host repeat, cross-host, env-perturbation hashing, and
   **stage2 ≡ stage3**. (§8)

---

## 12. Open questions

> **RESOLVED.** Every item below is adjudicated with a binding ruling in [`13-resolutions.md`](13-resolutions.md). The text is retained for rationale/traceability; where an item says "needs a decision / confirm / needs owner," read it as **decided in `13`** — consult that doc for the ruling.

1. **ICE control flow vs. "no `longjmp`."** §5.1 bans `longjmp` for normal
   control flow, but a single top-level `setjmp` to catch an ICE and emit a
   clean "compiler bug" report (instead of `abort`) is tempting and is
   *internal* tooling, not a feature we compile. `DECISIONS.md` doesn't forbid
   it. Proposal: allow exactly one top-level ICE catch in the driver; forbid
   `longjmp` everywhere else. Needs sign-off; does not affect output bytes.

2. **Hash seed constant vs. flooding.** §3.6/C3 fixes the hash seed for
   reproducibility, which the determinism contract requires. This trades away
   hash-flooding resistance. For a compiler this is acceptable, but if any `cm`
   tool ever ingests adversarial input in a long-running/server mode, we'd want
   per-run randomization that is *provably* invisible to emitted artifacts.
   Flagged as a future consideration, not a current divergence.

3. **macOS/arm64 in the cross-host determinism matrix.** `DECISIONS.md` notes
   the dev checkout is macOS/arm64 while the product is Linux-first. Whether
   macOS participates as a *first-class* cross-host determinism target (not just
   Linux x86-64 vs arm64) is a CI-policy call owned by `11-build-and-test.md`;
   the contract here is host-agnostic by design, so either choice is consistent.

4. **`cm_strid` width.** `uint32_t` (~4.2B distinct strings) is almost certainly
   ample even for the Linux kernel, but the capstone scale should be
   sanity-checked; widening to `uint64_t` is a mechanical change if ever needed.
   No determinism impact (ids are never emitted, §3.4).

5. **No genuine contradiction with `DECISIONS.md` was found.** This doc
   operationalizes the brief's determinism clause; if the consistency critic
   finds a field that conventionally carries a timestamp/address in a *standards-
   compatible* output mode (e.g. an `ar` member header) and questions whether
   "no timestamps" conflicts with format compatibility, the resolution is §7.2:
   such fields are written from `SOURCE_DATE_EPOCH` (defaulting to 0), satisfying
   both the standard format and bit-identical reproducibility.
