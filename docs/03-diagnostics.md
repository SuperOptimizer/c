# 03 — Diagnostics + Self-Debugging Spine (LEAD AXIS)

> Status: design (pre-implementation). Authoritative source: `DECISIONS.md`.
> Sibling docs cross-referenced: `01-architecture.md`, `02-support-and-determinism.md`,
> `04-frontend.md`, `05-cmir.md`, `06-optimizer.md`, `07-backend.md`,
> `08-formats-binutils.md`, `09-as-ld-loader.md`, `11-build-and-test.md`.
>
> This is the **lead axis** of the whole `cm` project (`DECISIONS.md` §"Lead axis").
> The toolchain's first user is its own authors; therefore this spine is built
> *before* chasing conformance or codegen. Everything else in `docs/` consumes
> the contracts defined here.

---

## 1. Purpose and thesis

The diagnostics-and-introspection subsystem is not "error messages." It is the
**observability substrate** that every other component is built on. Its job is to
make the toolchain *transparent at every stage boundary*, so that when (not if) a
pass miscompiles, a parser mis-parses, a relocation is wrong, or a byte is off,
the failure is **localized in seconds, not days**, and is **reproducible
bit-for-bit**.

Concretely this subsystem provides five intertwined facilities:

1. **The diagnostic engine** — structured, severity-graded, group-tagged messages
   with full source provenance (file/line/col/byte *and* macro-expansion stacks),
   caret/underline rendering, fix-it hints, gcc/clang-compatible text output, and
   machine-readable JSON. Diagnostics are **data first, rendered second**.
2. **The source manager API surface** — the canonical mapping from a `cm_loc` token
   to human coordinates, through `#line`, includes, and macro expansions. The
   *implementation* lives with the frontend; see `04-frontend.md`. This doc fixes
   the **API contract** the diagnostic engine depends on.
3. **Per-phase introspection (dumpers)** — every IR-bearing stage emits a **stable
   textual form** (tokens, AST, types, CMIR before/after each pass, regalloc
   decisions, relocations, emitted bytes) suitable for golden tests.
4. **The stage-boundary verifier discipline** — every component validates its input
   and its output; malformed data is a **hard error**, never a silent miscompile.
   (`DECISIONS.md` §"Lead axis", §"Determinism contract".)
5. **Debug-flag family + trace/replay** — `--debug-X` / `-fdump-...` everywhere,
   plus a record/replay format that reproduces a failing compile deterministically.

This subsystem ships inside `libcm_support` (`DECISIONS.md` component table:
"arenas, containers, **diag**, source mgr, deterministic I/O"). It links into every
binary (`cmcpp`, `cmcc`, `cmas`, `cmld`, `cmar`, the binutils suite,
`cmrt` tooling) — **except `cmld.so`**, the dynamic loader, which runs pre-libc
with no arenas and no diagnostics engine and is therefore **not** a diag-engine
client (it emits minimal syscall-`write` messages to fd 2 instead; see
`09-as-ld-loader.md` §8.1). It has **no dependency** on the frontend, IR, or backend — those
depend on *it*. The only thing it knows about the IR is how to call a
caller-supplied dumper callback.

### Why this accelerates everything else

- **Golden-test-first development.** Because every stage has a stable textual dump,
  we can write a test as `input → expected dump` *before* the stage works, then
  implement to the golden file. This is the primary unit-test mechanism for
  `04`–`09`. See `11-build-and-test.md`.
- **Bisecting miscompiles.** `-fdump-cmir-before/after=<pass>` lets us diff IR
  around a single pass; the verifier tells us *which* pass first produced
  ill-formed IR. A regression that would be a multi-day debugging session becomes
  "diff two dumps."
- **Determinism is checkable.** Dumps are part of the determinism contract: same
  input → byte-identical dump. CI hashes dumps (`02-support-and-determinism.md`).
- **Reproducibility on demand.** Trace/replay captures the exact inputs + flags +
  environment so a failing compile on one machine replays identically on another.

---

## 2. Scope boundaries (what this doc does and does NOT specify)

| In scope (this doc) | Out of scope (referenced) |
|---|---|
| `cm_loc` token type & the diag engine's view of it | concrete line-map storage, `#line`/macro tracking impl → `04-frontend.md` |
| Diagnostic record shape, severities, groups, fix-its | the actual catalog of diagnostic messages → each producing doc |
| Caret/JSON rendering | terminal capability detection lives here, but color theme is cosmetic |
| Dumper *framework* (registration, sink, stability rules) | each dumper's *grammar* → owning doc (e.g. CMIR text → `05-cmir.md`) |
| Verifier *discipline* + shared verifier harness API | per-stage verification *rules* → owning doc (CMIR verifier → `05`) |
| `--debug-X` / `-fdump-...` flag *family conventions* | full flag list per tool → that tool's doc |
| Trace/replay container & semantics | — |

Mantra: **this doc owns the *mechanisms*; sibling docs own the *content*.**

---

## 3. Data model: locations

### 3.1 `cm_loc` — the universal location token

Every token, AST node, CMIR value, instruction, relocation, and emitted byte that
can be blamed in a diagnostic carries a `cm_loc`. It is an **opaque 32-bit handle**
into the source manager, *not* a (file,line,col) tuple. This is deliberate:

- Tokens are numerous (a TU can have tens of millions); 4 bytes each matters.
- Line/column are *derived on demand* — most locs are never rendered.
- A single handle can encode an *expansion* location whose spelling and expansion
  points differ (macros). A flat tuple cannot.

```c
// libcm_support/include/cm/loc.h  (C23)
#pragma once
#include <stdint.h>

typedef struct { uint32_t raw; } cm_loc;   // opaque; 0 == cm_loc_none
#define CM_LOC_NONE ((cm_loc){0})

static inline bool cm_loc_is_valid(cm_loc l) { return l.raw != 0; }

// A resolved, human-facing position. Produced by the source manager on demand.
typedef struct {
    const char *filename;   // as the user would name it (post-#line)
    uint32_t    line;       // 1-based
    uint32_t    col;        // 1-based, in *bytes* by default; see §3.3
    uint64_t    byte_off;   // 0-based byte offset into the *presumed* file buffer
    bool        in_macro;   // true if this came from a macro expansion
} cm_pos;

// A half-open source range [begin, end). end == begin means a point.
typedef struct { cm_loc begin, end; } cm_range;
```

`cm_loc` values are dense, monotonically increasing in the order the source
manager *creates* them (lex order for spelled tokens, expansion order for macro
tokens). This denseness gives the diag engine a cheap stable sort key (see §5.4).

### 3.2 The source-manager API contract (impl in `04`)

The diag engine treats the source manager as an oracle. The **minimum interface**
the engine requires — and which `04-frontend.md` MUST provide — is:

```c
// libcm_support/include/cm/srcmgr.h  (API surface only; storage in 04)
typedef struct cm_srcmgr cm_srcmgr;

// --- presumed (post-#line) location: what diagnostics print by default ---
cm_pos   cm_srcmgr_presumed(const cm_srcmgr *, cm_loc);

// --- spelling location: where the bytes physically live (pre-#line, pre-macro) ---
cm_pos   cm_srcmgr_spelling(const cm_srcmgr *, cm_loc);

// --- raw line text for caret rendering (the physical line the spelling sits on) ---
//     Returns a non-owning view; valid for srcmgr lifetime. NUL-free, no newline.
cm_strview cm_srcmgr_line_text(const cm_srcmgr *, cm_loc);

// --- macro-expansion provenance ---------------------------------------------
//  If `loc` is inside a macro expansion, this walks one level outward:
//   - `*expansion` = where the macro was *invoked* (the call site)
//   - `*spelling`  = where this token was *written* (in the macro body / arg)
//  Returns false when `loc` is a normal (non-macro) location => top of stack.
bool cm_srcmgr_macro_step(const cm_srcmgr *, cm_loc loc,
                          cm_loc *out_spelling, cm_loc *out_expansion,
                          cm_strview *out_macro_name);

// --- include provenance: walk the #include stack for a given loc ------------
//  Fills caller buffer with the chain of include-site locs, innermost first.
//  Returns the count (may exceed cap; truncated to cap).
size_t   cm_srcmgr_include_stack(const cm_srcmgr *, cm_loc,
                                 cm_loc *out, size_t cap);

// --- file enumeration (stable order) for JSON / replay manifests ------------
size_t   cm_srcmgr_file_count(const cm_srcmgr *);
cm_strview cm_srcmgr_file_name(const cm_srcmgr *, size_t idx);
```

Notes the diag engine relies on:

- **Presumed vs spelling** is the gcc/clang distinction. `#line 100 "x.c"` and the
  `# 1 "y.h"` linemarkers from `cmcpp` change the *presumed* position only;
  spelling always points at the true byte. Diagnostics print presumed; fix-its
  apply at spelling (so they edit the real file). See §6.
- The engine never *parses* source; it asks the srcmgr for line text. This keeps
  the engine usable from `cmas`/`cmld` whose "source" is asm or a CMO, by giving
  those tools a thin srcmgr over their own inputs.

### 3.3 Column semantics

Columns are **byte columns** by default (matches gcc default and is deterministic
regardless of locale). A `-fdiagnostics-column-unit={byte,display}` flag selects
display columns (tab-expanded, wide-char-aware via a fixed east-asian-width table,
*not* locale-dependent — determinism). Tab stop is `-ftabstop=N` (default 8). The
**JSON output always reports byte offsets in addition** to whatever column unit is
active, so machine consumers never depend on rendering flags.

---

## 4. The diagnostic record (data-first)

A diagnostic is a **value**, fully constructed before any rendering decision. This
is the "diagnostics-as-data" requirement (`DECISIONS.md` lead axis): the *same*
record drives the text renderer, the JSON renderer, the SARIF exporter (future),
and golden tests. Rendering is a pure function of the record + a render config.

```c
// libcm_support/include/cm/diag.h  (C23)
typedef enum : uint8_t {
    CM_SEV_IGNORED = 0,  // suppressed (e.g. disabled warning group)
    CM_SEV_NOTE,         // attaches to a prior diagnostic; never standalone-fatal
    CM_SEV_REMARK,       // optimization remarks (-Rpass=...), opt-in
    CM_SEV_WARNING,      // may be promoted to error by -Werror[=group]
    CM_SEV_ERROR,        // compilation fails; may continue to find more
    CM_SEV_FATAL,        // cannot continue this TU at all (e.g. missing header)
    CM_SEV_ICE,          // internal compiler error / failed verifier assertion
} cm_severity;

typedef struct {
    cm_range  range;      // primary span (carets under [begin,end))
    cm_strview label;     // optional inline label ("expected ';'")
} cm_diag_span;

// A fix-it: a textual edit at a *spelling* range. Pure data; not auto-applied
// unless -ffix-it is given. Multiple fix-its on one diag must be non-overlapping.
typedef struct {
    cm_range  remove;     // spelling range to delete (begin==end => pure insert)
    cm_strview insert;     // text to insert at remove.begin
} cm_fixit;

typedef struct cm_diag {
    cm_severity   severity;
    uint32_t      group_id;     // CM_WGROUP_* (0 == always-on / ungrouped)
    uint32_t      diag_id;      // stable enum id of *this* message kind
    cm_loc        primary;      // the "at this point" location
    cm_strview    message;       // rendered message text (already formatted)

    const cm_diag_span *spans;   // primary span is spans[0]; rest are secondary
    size_t              span_count;
    const cm_fixit     *fixits;
    size_t              fixit_count;

    const struct cm_diag *notes; // attached notes (intrusive list head)
    size_t                note_count;
} cm_diag;
```

> **Ownership note (normative).** Diagnostic types are owned by this doc (`03`);
> `cm_diag` is the **record** type defined above — do **not** reuse `cm_diag` for a
> sink. The sink/engine handles are `cm_diag_sink` (§5.3) and `cm_diag_engine`
> (§5.1). Sibling docs (`05`, `08`, …) must reference these names rather than
> redefine them.

### 4.1 Message construction

Messages are produced from a **catalog**: every diagnostic has a stable `diag_id`
and a `printf`-style format string with **typed, escapable placeholders**. We do
*not* use raw `printf` at call sites — that loses the structured args needed for
JSON and for translation. Sketch:

```c
// Each producing component declares its diagnostics in a .def consumed twice:
//   CM_DIAG(id, default_severity, group, "format with %0 %1 ...")
// e.g.  CM_DIAG(parse_expected_token, ERROR, /*group*/0,
//               "expected %0 before %1")
// Arguments are positional (%0,%1) so translations may reorder.

cm_diag_builder b = cm_diag_begin(diags, CM_DIAG_parse_expected_token, loc);
cm_diag_arg_tok(&b, expected);          // %0
cm_diag_arg_tok(&b, got);               // %1
cm_diag_span_primary(&b, range, CM_SV("expected here"));
cm_diag_note(&b, note_loc, CM_DIAG_note_to_match_this, /*args...*/);
cm_diag_fixit_insert(&b, at, CM_SV(";"));
cm_diag_emit(&b);                        // finalize: applies group/-Werror policy
```

`cm_diag_begin` reads the catalog's default severity and group; the engine's
policy layer (§5.2) may downgrade to `IGNORED` or upgrade to `ERROR` *before* any
arg formatting work is wasted (cheap early-out when a warning is disabled).

### 4.2 Argument kinds and rendering

Typed args keep JSON faithful and text pretty:

| Arg kind | Text render | JSON field |
|---|---|---|
| `tok` | `'<spelling>'` (quoted) | `{"kind":"token","spelling":...}` |
| `type` | pretty C type (`int *`), via type-printer cb | `{"kind":"type","text":...}` |
| `decl` | declared name + kind | `{"kind":"decl","name":...,"loc":...}` |
| `str`  | as-is, quoted | `{"kind":"text","text":...}` |
| `int`/`uint` | decimal | numeric |
| `qual` | qualifier word(s) | text |

The `type`/`decl` renderers are **callbacks** the frontend installs, because the
diag engine must not depend on the type system. Default stubs render `<type>` so
the engine is usable standalone (e.g. in `cmas`).

---

## 5. The diagnostic engine

### 5.1 Object and lifecycle

```c
typedef struct cm_diag_engine cm_diag_engine;

typedef struct {
    cm_arena       *arena;        // all diag storage is arena-owned (02)
    cm_srcmgr      *srcmgr;       // may be NULL for non-source tools
    cm_diag_sink    sink;         // where finished diags go (§5.3)
    cm_diag_policy  policy;       // group enable/-Werror/-w map (§5.2)
    cm_render_cfg   render;       // text/JSON/caret config (§6)
    unsigned        error_limit;  // stop after N errors (default 20; 0 = unlimited)
} cm_diag_engine_cfg;

cm_diag_engine *cm_diag_engine_new(const cm_diag_engine_cfg *);
void            cm_diag_engine_free(cm_diag_engine *);

// Aggregate state, queried at end of each phase:
unsigned cm_diag_error_count(const cm_diag_engine *);
unsigned cm_diag_warning_count(const cm_diag_engine *);
bool     cm_diag_has_fatal(const cm_diag_engine *);
```

Diagnostics flow: `builder → emit → policy → sink`. The engine is **not**
thread-shared by default; for parallel codegen each worker holds its own engine
and merges sorted batches at a barrier (see §5.4 / `06`/`07` parallel passes).

### 5.2 Severity policy & groups (the `-W.../-Werror` machinery)

Groups are a **static hierarchy** generated from a `.def` table. Each group has a
stable string name (`-Wunused-variable`), a numeric `group_id`, and parent links
(`-Wunused` ⊇ `-Wunused-variable`). `-Wall` and `-Wextra` are *meta-groups* listing
member groups, not parents (so a diagnostic isn't "in" `-Wall`; rather `-Wall`
*enables* a set of groups).

```c
typedef struct cm_diag_policy cm_diag_policy;

cm_diag_policy *cm_diag_policy_new(cm_arena *);

// Applied left-to-right exactly as flags appear on the command line, so later
// flags win (gcc/clang semantics). Each returns false on unknown group name.
bool cm_diag_policy_enable (cm_diag_policy *, cm_strview group); // -W<group>
bool cm_diag_policy_disable(cm_diag_policy *, cm_strview group); // -Wno-<group>
bool cm_diag_policy_werror (cm_diag_policy *, cm_strview group); // -Werror[=group]
bool cm_diag_policy_wno_error(cm_diag_policy *, cm_strview group);
void cm_diag_policy_w_off   (cm_diag_policy *);                  // -w (all off)
void cm_diag_policy_pedantic(cm_diag_policy *, bool errors);     // -pedantic[-errors]

// Resolve effective severity for a (default_sev, group) pair under current policy.
cm_severity cm_diag_policy_resolve(const cm_diag_policy *,
                                   cm_severity default_sev, uint32_t group_id);
```

Resolution rules (must match gcc/clang for compatibility, `DECISIONS.md`
"gcc/clang-compatible"):

1. `-w` forces every warning to `IGNORED` (errors/fatals unaffected).
2. A group disabled (`-Wno-foo`) ⇒ its warnings become `IGNORED`. Disable wins
   over a broad enable if it appears later.
3. `-Werror` promotes all *active* warnings to errors; `-Werror=foo` only that
   group; `-Wno-error=foo` exempts a group from a blanket `-Werror`.
4. `-pedantic-errors` (`DECISIONS.md` §Standards: "flags every extension"):
   diagnostics tagged as *extension* diagnostics escalate from note/ignored to
   warning (`-pedantic`) or error (`-pedantic-errors`). Extension-ness is a flag
   on the catalog entry, independent of group.
5. `NOTE`/`REMARK`/`FATAL`/`ICE` are never re-graded by `-W*` (notes inherit the
   visibility of their parent diagnostic).

`-fdiagnostics-show-option` (default on) appends ` [-Wgroup]` to each warning so
the user learns the controlling flag — essential during self-development.

### 5.3 Sinks

A sink is a pull-free push interface; the engine hands it finalized, fully-graded
diagnostics. We ship:

- `cm_text_sink` — gcc/clang-compatible terminal/file renderer (§6.1).
- `cm_json_sink` — newline-delimited JSON objects, or a single JSON array under
  `-fdiagnostics-format=json` (§6.2).
- `cm_collect_sink` — buffers into an array (for golden tests & trace/replay).
- `cm_null_sink` — counts only (for `-fsyntax-only` throughput, fuzzing).
- `cm_tee_sink` — fan-out to N sinks (e.g. human stderr + JSON file).

```c
typedef struct {
    void (*emit)(void *ctx, const cm_diag *);
    void (*flush)(void *ctx);
    void  *ctx;
} cm_diag_sink;
```

### 5.4 Ordering and determinism

`DECISIONS.md` §"Determinism contract" forbids hash-ordered output. Diagnostics
MUST be presentable in a **stable order** independent of how/when they were
produced (e.g. parallel codegen, or sema visiting a hash map). Rule:

- The **collect/json** sinks sort by key `(presumed file index, line, col,
  cm_loc.raw, diag_id)`. `cm_loc.raw` is the dense lex/expansion order (§3.1),
  breaking ties deterministically; `diag_id` is the final tiebreaker.
- The **streaming text** sink prints in *emission order* during a single-threaded
  phase (matches gcc's streaming behavior and keeps notes adjacent to parents),
  but parallel phases buffer per-worker and the engine merges with the sort key at
  the barrier. So even text output is deterministic across runs.

Notes always render immediately after their parent regardless of sort (they are a
sub-list of the parent record, §4).

### 5.5 Error recovery contract

- After an `ERROR`, the producing component should **recover and continue** to
  surface more diagnostics, up to `error_limit`. The frontend's recovery strategy
  is in `04-frontend.md`; the engine only enforces the limit and emits a final
  `note: N errors generated (further errors suppressed)` when truncating.
- A `FATAL` aborts the current TU cleanly (unwind via return codes, never
  `longjmp` across component boundaries — keeps CMIR C-shaped per `DECISIONS.md`).
- An `ICE`/verifier failure is special: see §8.4.

---

## 6. Rendering

### 6.1 Text format (gcc/clang compatible)

Target format (must be diff-stable vs. clang closely enough that existing tooling
and human muscle memory work):

```
path/to/file.c:12:7: error: expected ';' before '}' token [-Wsomething]
   11 |     int x = compute(a,
      |             ~~~~~~~~~~~
   12 |     return x
      |             ^
      |             ;
path/to/file.c:9:5: note: to match this '{'
    9 |     {
      |     ^
```

Rendering pieces (each individually toggleable for golden-test minimization):

- **Location prefix** `file:line:col:` (presumed). `-fno-diagnostics-show-column`
  drops `:col`.
- **Severity word** colorized when `-fdiagnostics-color=always|auto|never`
  (auto = isatty *and* `$TERM`≠`dumb` *and* `$NO_COLOR` unset). Color is purely
  cosmetic and **never** affects golden tests (tests run with `never`).
- **Source line(s)** with a gutter showing the line number right-aligned in a
  `max(4, width)` field, then ` | `. Multi-line primary ranges show first and last
  line with ` ... ` elision beyond `-fcaret-max-lines` (default 0 = no elision for
  ranges ≤ some cap; large ranges summarize).
- **Caret line**: `^` under `primary` column; `~` under the rest of each span;
  spans beyond the primary use `~` only. Carets are placed by *byte→display
  column* mapping using the same tabstop/width logic as §3.3 so they line up under
  tabs and wide chars.
- **Fix-it line(s)**: insertions shown as the inserted text under the caret;
  deletions shown by `~` over the removed range with the replacement (if any)
  beneath. `-fdiagnostics-parseable-fixits` additionally emits the machine line
  `fix-it:"file":{L:C-L:C}:"text"` (clang-compatible) for editor integration.

Wrapping: messages are **not** auto-wrapped by default (determinism + diff
stability); `-fmessage-length=N` enables wrapping for human use only.

### 6.2 JSON format (machine-readable)

`-fdiagnostics-format=json` selects `cm_json_sink`. Schema (versioned; `04`–`09`
producers all emit the *same* schema since it's engine-owned):

```json
{
  "schema": "cm-diag/1",
  "severity": "error",
  "diag_id": "parse_expected_token",
  "group": "something",
  "message": "expected ';' before '}' token",
  "args": [ {"kind":"token","spelling":";"},
            {"kind":"token","spelling":"}"} ],
  "location": {"file":"file.c","line":12,"col":7,"byte":231,"in_macro":false},
  "ranges": [ {"label":null,
               "start":{"file":"file.c","line":12,"col":13,"byte":237},
               "end":  {"file":"file.c","line":12,"col":14,"byte":238}} ],
  "fixits": [ {"start":{"byte":238,"line":12,"col":14},
               "end":  {"byte":238,"line":12,"col":14}, "insert":";"} ],
  "macro_stack": [],
  "include_stack": [ {"file":"file.c","line":3,"col":10} ],
  "children": [ {"severity":"note", "...": "..."} ]
}
```

Guarantees: byte offsets always present; numbers are integers; key order is fixed
(determinism); strings are UTF-8 with `\u`-escaping of control chars only. The JSON
is **exactly the `cm_diag` record serialized** — no information is text-only. This
is the literal realization of "diagnostics-as-data rendered separately."

### 6.3 Macro-expansion stack rendering

When `primary` (or any span) is inside a macro expansion, the engine walks
`cm_srcmgr_macro_step` (§3.2) to build the expansion stack and renders it
clang-style:

```
m.c:8:5: error: invalid operands to binary '+' ('int *' and 'char *')
    8 |     R = ADD(p, q);
      |         ^~~~~~~~~~
m.c:2:21: note: expanded from macro 'ADD'
    2 | #define ADD(a, b) ((a) + (b))
      |                    ~~~~^~~~~~
```

Both the *expansion* site (where `ADD(p,q)` is written) and the *spelling* site
(the macro body) are shown, each with carets. `-fmacro-backtrace-limit=N` (default
6) elides the middle of deep nests with `... (N levels elided) ...`. The stack is
also emitted in JSON `macro_stack` so machine consumers see provenance.

---

## 7. Per-phase introspection (the dumpers)

Every stage that holds a typed intermediate emits a **stable textual form**. These
dumps are (a) the primary debugging window and (b) the substrate of golden tests
(`11-build-and-test.md`). Stability is a hard contract: same input ⇒ byte-identical
dump, and a dump's grammar changes only with an intentional, reviewed bump.

### 7.1 Dumper framework

The framework is engine-owned and content-agnostic. Each producer registers a
dumper for a named "view":

```c
// libcm_support/include/cm/dump.h
typedef struct cm_dump_sink {     // a deterministic, buffered writer (02 I/O)
    void (*write)(void *ctx, cm_strview);
    void  *ctx;
} cm_dump_sink;

typedef struct {
    cm_strview name;              // "tokens","ast","types","cmir","regalloc",
                                  // "reloc","bytes", "cmir:after:mem2reg", ...
    cm_strview help;              // shown in --help-dumps
    void (*dump)(void *producer, cm_dump_sink *, const cm_dump_opts *);
} cm_dumper;

void cm_dump_register(cm_dump_registry *, cm_dumper);

typedef struct {
    bool show_locs;     // annotate nodes with cm_loc (off by default: stability)
    bool numbered;      // stable numbering of values/blocks
    unsigned verbosity; // 0..3
} cm_dump_opts;
```

Stability rules every dumper MUST obey (enforced by review + golden tests):

1. **No raw pointers, no addresses, no timestamps** in output
   (`DECISIONS.md` determinism). Identity is shown via **stable small integers**
   assigned in structural traversal order (e.g. `%1`, `%2` for CMIR values;
   `bb0`, `bb1` for blocks; `t#3` for types).
2. **Deterministic ordering** of any set/map iteration: sort by a stable key
   before printing, never by hash order.
3. **Self-describing header line**: ``;; cm-dump <view> v<N> std=<...>
   target=<triple>`` so a golden file records exactly what produced it.
4. Locations off by default (they shift constantly during development and would
   make goldens brittle); `-fdump-...-with-locs` turns them on for deep debugging.

### 7.2 The standard views (owned-by → defined-where)

| View name | Stage / owner | Grammar defined in | Round-trips? |
|---|---|---|---|
| `tokens` | lexer (`cmcpp`/`cmcc`) | `04-frontend.md` | no (informational) |
| `pp` / `-E` | preprocessor | `04-frontend.md` | n/a (is real output) |
| `ast` | parser | `04-frontend.md` | no |
| `types` | sema | `04-frontend.md` | no |
| `cmir` | IR builder | **`05-cmir.md`** | **yes** (textual round-trip) |
| `cmir:before:<pass>` / `cmir:after:<pass>` | opt pass mgr | `05`+`06-optimizer.md` | yes |
| `passlog` | pass manager | `06-optimizer.md` | no |
| `regalloc` | backend RA | `07-backend.md` | no |
| `mir`/`mc` (machine instrs) | backend | `07-backend.md` | no |
| `reloc` | object emitter | `08-formats-binutils.md` | no |
| `bytes` | object/exe emitter | `08`, `09` | n/a (is the output) |
| `debuginfo` | backend DWARF | `07-backend.md` | no |

The **CMIR textual form** is special: it is a *real serialization* with a parser
(`libcm_ir`, `DECISIONS.md`: "CMIR (SSA IR), verifier, **textual round-trip**").
That means `dump(parse(dump(x))) == dump(x)`, enabling `.cmir` test fixtures and
"compile from textual IR" workflows. This doc only mandates the *property*; the
grammar is `05-cmir.md`.

### 7.3 The `regalloc`, `reloc`, and `bytes` dumps (self-debugging the backend)

These three are called out in `DECISIONS.md` explicitly and are the hardest part
of the backend to debug, so the dumps are designed to be diff-friendly:

- **`regalloc`**: for each virtual register, its assigned physical reg or stack
  slot, live range (in stable instruction-index numbering), and spill/reload
  decisions, plus a per-block "in/out" set. The point is to make
  "why did `%17` spill?" answerable from a text diff.
- **`reloc`**: every relocation as `(section, offset, type, symbol, addend)` sorted
  by `(section, offset)`. Symbol names are post-mangling stable strings.
- **`bytes`**: a hexdump of each emitted section with **symbolic annotations** —
  each relocation site and each label is annotated in a side column, e.g.

  ```
  .text  0000: 55                      push %rbp           <main>
  .text  0001: 48 89 e5                mov  %rsp,%rbp
  .text  0004: e8 00 00 00 00          call <reloc:PLT32 puts-4>
  ```

  This is the final, byte-level introspection demanded by the lead axis: when a
  byte is wrong, you see *which instruction and which relocation* owns it.

### 7.4 Where dumps go

- `-fdump-<view>` writes to `*.<view>.dump` next to the output (gcc-ish
  `-fdump-tree-*` family feel), or to stderr with `-fdump-<view>=-`.
- `--debug-<view>` is the interactive alias: dump to stderr, human-tuned
  verbosity, locations on. (`DECISIONS.md`: "`--debug-X` flags everywhere".)
- A `-fdump-all` / `--debug-all` emits every registered view (used in CI repro
  bundles and trace capture, §9).
- `--help-dumps` lists all registered views (from the registry) so the set is
  discoverable and self-documenting.

---

## 8. The stage-boundary verifier discipline

`DECISIONS.md` (lead axis, determinism): *"a verifier at every stage boundary
(malformed IR/object/etc. is a hard error, not a silent miscompile)."* This is a
**discipline**, enforced by a shared harness, applied at every hand-off.

### 8.1 The contract

> Every component **validates its input on entry** and **validates its output on
> exit**. If either is ill-formed, it is a **hard error** (`CM_SEV_ICE`), the
> process prints an actionable report (including the offending dump, §8.3), and
> exits non-zero. Never proceed on malformed data.

Boundaries (non-exhaustive; each owner doc names its rules):

```
 source ──▶[cmcpp]──▶ pp-tokens ──▶[lex/parse]──▶ AST ──▶[sema]──▶ typed-AST
   │           │                       │                    │
   └ verify    └ verify tokens         └ verify AST          └ verify typed-AST
                                                                       │
   ┌───────────────────────────────────────────────────────────────────┘
   ▼
 CMIR ─▶[verify]─▶[pass]─▶[verify]─▶ ... ─▶[lower]─▶ MIR ─▶[verify]─▶ object
   │                                                                     │
   └ (05-cmir.md verifier)                          (08 object verifier)─┘
                                                                         ▼
                                          exe/.so ─▶[09 verify]─▶ runnable image
```

Crucially, in the optimizer the verifier runs **after every pass** by default at
`-O0`/in CI (`05`/`06`): this is what makes "which pass first broke the IR"
answerable in one run.

### 8.2 Shared verifier harness API

The harness gives every verifier a uniform way to *accumulate* structural
violations (so one run reports *all* problems, not just the first) and to render
them through the same diag engine:

```c
// libcm_support/include/cm/verify.h
typedef struct cm_verifier cm_verifier;

cm_verifier *cm_verify_begin(cm_diag_engine *, cm_strview stage_name);

// Record a structural violation. `loc` may be CM_LOC_NONE for non-source IR;
// `entity` is a stable textual reference into the relevant dump (e.g. "%17",
// "bb3", ".text+0x40") so the report points into the dump the user can produce.
void cm_verify_fail(cm_verifier *, cm_loc loc, cm_strview entity,
                    uint32_t diag_id, /* args... */);

// Convenience macro: assert a structural invariant; on failure records and
// returns false. Verifiers gather all failures, then:
bool cm_verify_end(cm_verifier *);   // true == well-formed; false => ICE emitted
```

The harness, on any failure, automatically attaches the **smallest relevant dump**
(e.g. the offending CMIR function) as a note, so the ICE report is
self-contained — you don't have to re-run with a dump flag to see what was wrong.

### 8.3 What a verifier failure looks like

```
cmcc: internal error: CMIR verification failed after pass 'mem2reg' [ICE]
  in function @parse_decl  (m.c)
  - %17: use does not dominate def
        defined in bb5, used in bb3 (bb5 does not dominate bb3)
  - bb7: block has no terminator
note: malformed CMIR follows (also available via -fdump-cmir:after:mem2reg):
  ;; cm-dump cmir v1 std=c23 target=x86_64-linux
  func @parse_decl(...) { ... }
note: this is a bug in cm; please report with the replay bundle (see --emit-repro)
```

ICEs are *loud and specific* and always point at (a) the failing stage, (b) the
specific entity, (c) how to reproduce. This is the payoff of the lead axis.

### 8.4 ICE policy & hardening

- ICEs are routed through the diag engine as `CM_SEV_ICE`, then the process flushes
  all sinks and exits with code `70` (EX_SOFTWARE), distinct from `1` (user error)
  so CI can classify.
- On ICE, the toolchain auto-writes a **replay bundle** (§9) unless
  `-fno-crash-repro` is set, and prints the path. This is the single most
  important developer-velocity feature: a CI ICE produces a one-command repro.
- Signal-based crashes (`SIGSEGV`, `SIGABRT`) install a handler that prints the
  current stage, the active `cm_loc` being processed (a thread-local "current
  location" breadcrumb, set cheaply at phase boundaries), and a backtrace, then
  re-raises. (`libcm_support` owns this; freestanding builds compile it out.)
- The verifier discipline is **always on at `-O0` and in CI**; at higher `-O` it
  can be sampled (`-fverify-each` / `-fno-verify-each`) for compile speed, but CI
  always runs `-fverify-each`. This honors `DECISIONS.md` ordering
  (correctness ≫ compile speed) while not taxing release builds.

---

## 9. Debug-flag family + trace/replay

### 9.1 Flag families (conventions; per-tool lists live in each doc)

| Family | Form | Meaning |
|---|---|---|
| Warning control | `-W<g>` `-Wno-<g>` `-Werror[=<g>]` `-w` `-pedantic[-errors]` | §5.2 |
| Diagnostic format | `-fdiagnostics-format={text,json}`, `-fdiagnostics-color=…`, `-fdiagnostics-show-option`, `-fno-diagnostics-show-caret`, `-fmacro-backtrace-limit=N` | §6 |
| Fix-its | `-fdiagnostics-parseable-fixits`, `-ffix-it[=path]` (apply) | §6 |
| Dumps (file) | `-fdump-<view>[=path|-]`, `-fdump-all`, `-fdump-…-with-locs` | §7 |
| Dumps (interactive) | `--debug-<view>`, `--debug-all`, `--help-dumps` | §7 |
| Verifier | `-fverify-each`/`-fno-verify-each`, `-fno-crash-repro` | §8 |
| Trace/replay | `--emit-repro[=path]`, `--replay=<bundle>`, `-ftime-report`, `-fpass-log` | §9.2 |

Conventions: `--debug-*` and `--help-*` use long-only `--` (developer-facing,
verbose); `-f*`/`-W*` are the user-facing, gcc-compatible surface. The flag parser
itself is shared in `libcm_support` so every binary exposes a consistent subset and
`--help-dumps` reflects exactly what's registered (no drift).

### 9.2 Trace / replay

A **replay bundle** captures everything needed to reproduce a single tool
invocation **bit-identically** on another machine — the practical embodiment of
the determinism contract (`DECISIONS.md` §"Determinism contract") turned into a
debugging tool.

Bundle = a deterministic archive (a CMO-style container, `08`) containing:

```
repro/
  manifest.json     ; tool, version+git-hash, argv, cwd-relative paths,
                    ; SOURCE_DATE_EPOCH, relevant env (sorted), target triple
  inputs/           ; every file actually read (from srcmgr file enumeration §3.2
                    ; + any -include, response files), content-addressed
  search.json       ; resolved include/library search paths as actually used
  expected/         ; (optional) the diagnostics-as-JSON + selected dumps produced
                    ; on the capturing machine, for cross-machine equivalence check
```

- `--emit-repro[=path]` writes the bundle for the current invocation (and is what
  the ICE handler calls automatically, §8.4). Inputs are snapshotted by content so
  the repro is hermetic (does not depend on the original filesystem).
- `--replay=<bundle>` re-runs the tool against the snapshotted inputs with the
  captured argv/env, in a sandboxed view of `inputs/`. If `expected/` is present,
  it **diffs** the freshly produced diagnostics/dumps/bytes against the captured
  ones and reports the first divergence — turning "works on my machine" into a
  precise, located difference. This is also how `11-build-and-test.md`'s CI
  enforces `stage2 ≡ stage3` reproducibility at the diagnostic/dump level, not
  just the final binary.
- Determinism prerequisites the bundle relies on (all owned elsewhere but listed
  for the implementer): no hash-ordered iteration, sorted collections, honored
  `SOURCE_DATE_EPOCH`, no embedded absolute paths or timestamps
  (`02-support-and-determinism.md`).

### 9.3 `passlog` / `time-report`

`-fpass-log` writes the ordered list of passes actually run with their
verifier results and a content hash of the IR after each pass. Two benefits:
(1) bisecting which pass changed the IR by hash; (2) a deterministic record of the
pipeline for golden testing the *pass manager itself* (`06-optimizer.md`).
`-ftime-report` is a *non-deterministic* (timing) view, therefore **excluded from
golden tests and replay equivalence** by construction (it's informational only).

---

## 10. Invariants (normative checklist)

1. **I-LOC**: every blamable entity carries a `cm_loc`; `CM_LOC_NONE` is allowed
   only for synthesized IR with no source origin, and renders as `<built-in>` /
   `<synth>` rather than a bogus position.
2. **I-DATA**: a `cm_diag` is fully constructed before rendering; text and JSON are
   pure functions of `(cm_diag, render_cfg)` with no hidden state.
3. **I-ORDER**: any output containing a *set* of items (diags, relocs, symbols,
   map iterations in dumps) is emitted in a stable sorted order — never hash order.
4. **I-NOADDR**: no raw pointer, address, or wall-clock timestamp ever appears in
   any diagnostic, dump, or bundle.
5. **I-VERIFY**: no component proceeds on input or output it has not validated;
   malformed ⇒ `ICE` ⇒ non-zero exit. (At `-O0`/CI, verify after every pass.)
6. **I-REPRO**: `--emit-repro` then `--replay` reproduces the *exact* diagnostics,
   dumps, and emitted bytes on any conforming machine.
7. **I-COMPAT**: text diagnostics are gcc/clang-format-compatible; JSON conforms to
   the versioned `cm-diag/<N>` schema; parseable fix-its match clang's grammar.
8. **I-STABLE**: a dump's grammar changes only via an explicit version bump in its
   header; the golden corpus is regenerated and reviewed on bump.
9. **I-STANDALONE**: the diag engine builds and runs with no frontend/IR/backend
   present (type/decl renderers default to stubs), so `cmas`/`cmld`/binutils reuse
   it unchanged.

---

## 11. Failure modes & how this subsystem handles them

| Failure | Detection | Response |
|---|---|---|
| User syntax/semantic error | frontend (`04`) | `ERROR`, recover, continue to `error_limit`, fix-its where possible |
| Disabled warning still computed | policy early-out in `cm_diag_begin` | skip arg formatting; no cost |
| Macro-expansion blame | srcmgr `macro_step` walk | render expansion stack (§6.3) |
| Ill-formed CMIR after a pass | per-pass verifier (`05`) | `ICE`, attach offending function dump, write repro |
| Bad relocation / wrong bytes | object verifier (`08`) + `bytes`/`reloc` dumps | `ICE` or, in tests, golden diff localizes it |
| Non-deterministic output | CI hash mismatch / replay diff | `--replay` pinpoints first divergence |
| Compiler crash (signal) | signal handler in support lib | print stage + current `cm_loc` + backtrace, write repro, re-raise |
| Unknown `-W` group | policy `enable/disable` returns false | `warning: unknown warning group '-Wxyz'` (itself a diag) |
| Output stream write error | deterministic-I/O layer (`02`) | `FATAL`, non-zero exit, no partial silent success |

---

## 12. Testing approach for this component

The diagnostics spine is the thing the rest of the project tests *with*, so it must
itself be tested rigorously and early (`11-build-and-test.md` owns CI wiring):

1. **Golden diagnostic tests.** A corpus of small inputs each paired with the
   expected text render (color off) *and* expected JSON. Run under
   `cm_collect_sink`; compare byte-for-byte. Because rendering is a pure function
   of the record, these are fast and hermetic.
2. **Record-vs-render equivalence.** Property test: for every emitted `cm_diag`,
   the JSON deserialized back and re-rendered to text equals the original text
   render — proving "diagnostics-as-data" has no text-only information leak.
3. **Policy resolution table tests.** A matrix of `(default_sev, group, flag
   sequence) → expected effective severity`, checked against gcc/clang behavior
   for the overlapping flags (compatibility evidence captured as fixtures).
4. **Caret-placement tests.** Inputs with tabs, wide chars, CRLF, and multi-line
   ranges; assert carets land on the right display columns under each
   `column-unit`/`tabstop`.
5. **Determinism tests.** Emit diagnostics from a deliberately shuffled order (and,
   later, from parallel workers); assert the sorted sink output is identical.
6. **Dumper stability tests.** Each registered view has at least one golden; a
   meta-test asserts no dump contains a hex address pattern or a timestamp
   (regex guard for I-NOADDR).
7. **Verifier tests.** Hand-crafted *malformed* IR/object fixtures (these can be
   authored once the textual CMIR parser exists, `05`) that must each produce a
   specific `ICE` `diag_id` and a self-contained report. Negative tests are as
   important as positive ones here.
8. **Replay round-trip tests.** Capture a bundle, replay it in a clean temp dir,
   assert identical diagnostics+dumps+bytes; mutate `SOURCE_DATE_EPOCH`/cwd/env to
   confirm hermeticity.
9. **Fuzzing.** Feed random bytes/locs to the renderers and the JSON serializer
   under ASan/UBSan (`11`): the engine must never crash or produce invalid UTF-8 /
   malformed JSON regardless of input record.

Because this subsystem has *no* upstream dependencies, it can be implemented and
fully green **before** the frontend exists — which is exactly why it's the lead
axis: it unblocks golden-test-driven development of everything downstream.

---

## 13. Implementation phasing (within this component)

1. `cm_loc`/`cm_pos` + a *trivial* srcmgr over a single in-memory buffer (enough to
   render); full line-map/macro tracking deferred to `04`.
2. `cm_diag` record + catalog mechanism + `cm_collect_sink` + text renderer
   (no carets) → unblocks golden tests.
3. Caret/underline + fix-it rendering; JSON sink; policy/groups.
4. Dumper framework + `cm_dump_sink` + first views shared by tests.
5. Verifier harness + ICE/signal handling.
6. Trace/replay bundle + `--replay` diffing.

Each step is independently testable and immediately useful to downstream docs.

---

## 14. Open questions

> **RESOLVED.** Every item below is adjudicated with a binding ruling in [`13-resolutions.md`](13-resolutions.md). The text is retained for rationale/traceability; where an item says "needs a decision / confirm / needs owner," read it as **decided in `13`** — consult that doc for the ruling.

1. **Column-unit default vs. clang.** clang defaults to *display* columns in some
   modes while gcc uses bytes; we default to **bytes** for determinism (§3.3).
   This is a deliberate, minor divergence from clang's *rendering* (not its
   format). Flagging per the brief's "note tensions" instruction — confirm this is
   acceptable, or add a `-fdiagnostics-clang-columns` compat shim. Does not affect
   JSON (which always carries bytes).
2. **`#embed` and very large inputs in replay bundles.** `DECISIONS.md` lists
   `#embed`; a TU may pull in large binary blobs. Should `--emit-repro` snapshot
   embedded files in full (hermetic but huge) or content-address + allow a
   `--repro-no-large=<bytes>` threshold? Proposed: snapshot all by default, with a
   threshold flag. Needs sign-off; coordinate with `04` (`#embed`) and `08`
   (bundle container).
3. **macOS dev-host caveat.** `DECISIONS.md` §"Host/dev/CI" notes the current
   checkout is macOS/arm64 while the target is Linux-first. The signal/backtrace
   handler (§8.4) and isatty/`NO_COLOR` detection (§6.1) are OS-specific; the
   abstraction is small but must be implemented for *both* macOS (dev) and Linux
   (target/CI). This is consistent with the brief (it explicitly anticipates this);
   noted so `11-build-and-test.md` accounts for two host backends of
   `libcm_support`.
4. **Parallel-phase note adjacency.** For diagnostics with notes produced across
   parallel workers (later, in codegen), keeping notes adjacent to parents *and*
   globally sorted (§5.4) requires notes to sort with their parent's key. Confirm
   that codegen diagnostics never need cross-worker notes; if they do, the merge
   step must group-then-sort. Coordinate with `07-backend.md` parallel codegen.
5. **SARIF export.** Not required by `DECISIONS.md`; the data-first design makes a
   SARIF sink cheap later. Listed only so reviewers know it is intentionally
   deferred, not forgotten.
