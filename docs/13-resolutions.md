# 13 — Open-Question Resolutions (binding addendum to DECISIONS.md)

> **Status: normative.** This document closes every "Open question" raised across
> `00`–`12`. Each ruling below is **binding** and inherits the authority of
> `DECISIONS.md`; where a ruling tightens or extends the brief, the relevant
> owning doc must be read *through* this addendum. New decisions made here that
> belong in the brief are mirrored into `DECISIONS.md` §"Resolved addenda".
>
> Format per item: **[doc-OQn] Question → Ruling → Owner/where it lands.**
> A ruling of **RATIFY** means the deeper doc already chose correctly and this
> only removes the "open" status. **DECIDE** means a genuine choice is made here.

---

## 0. The three product calls (decided with the owner, 2026-06-01)

| # | Question | Ruling |
|---|----------|--------|
| P1 | Advertised `__GNUC__` level | **Claim GCC 13** (`__GNUC__=13`, `__GNUC_MINOR__=0`, `__GNUC_PATCHLEVEL__=0`). See §1. |
| P2 | Default UB stance at `-O2` | **GCC-compatible**: strict-aliasing, signed-overflow-is-UB, null-deref-delete, int-div-nonneg all ON at `-O2`. This is exactly the existing `06` §9.1 table — RATIFIED. |
| P3 | Earliest bring-up host/target | **Linux/ELF only, via QEMU from day one.** No macOS/Mach-O bring-up path. macOS/arm64 is an *editor + stage0 cross-host* only; the first runnable binary is a Linux ELF run under QEMU. See §3. |

### §1 — The `__GNUC__=13` obligation (P1 consequence)

Claiming GCC 13 means headers (glibc, kernel `uapi`, libstdc++-free C headers)
will take their **modern** code paths and reference a large builtin/attribute
surface. To keep this honest rather than aspirational, the claim is gated:

- **The macro value is fixed at 13 from M1** (so header probing is stable and we
  never re-bless goldens for a version bump). What grows over milestones is the
  **builtin/attribute surface behind it**, not the claimed number.
- The builtin surface is tracked as an explicit, versioned manifest
  `cmcc/builtins/gnu13-manifest.txt` (owner: `04`/`07` jointly). Every
  `__builtin_*`, `__has_builtin`, and attribute a GCC-13 header can reach is
  listed with a status: `impl` (implemented), `stub` (recognized, lowered to a
  conservative/libcall form), or `diag` (recognized, hard error directing the
  user). **No header-reachable builtin may be silently unknown** — unknown
  `__builtin_*` is an ICE-class "missing builtin" diagnostic, never a parse
  error, so gaps surface as actionable TODOs (ties `03` §8 verifier discipline).
- `__has_builtin`/`__has_attribute`/`__has_feature` must answer truthfully from
  the manifest. A header that guards with `__has_builtin` therefore *automatically
  degrades* to a working path when we report `stub`-but-unsupported as absent.
  **Rule:** `__has_builtin(X)` returns true **only** for `impl` entries; `stub`
  and `diag` report false. This makes the modern claim safe: well-written modern
  headers feature-test and fall back; the few that assume-without-testing hit a
  precise `diag`.
- Roadmap hook (`12`): the manifest reaching "every builtin the unmodified
  glibc + kernel `uapi` headers reach is `impl`" is a named sub-gate of **M9**
  (libc completeness) and a prerequisite of the kernel capstone. Until then,
  `stub`/`diag` entries are permitted and tracked.

---

## 1. Charter (`00`) resolutions

- **[00-OQ1] Linux dev-host vs macOS checkout.** → **DECIDE.** Resolved by P3 +
  `11` §10: there is no Linux dev *box* requirement; the Linux *environment* is
  QEMU+Alpine, present from M0. `stage0` is built on macOS/arm64 by clang and
  **cross-emits Linux ELF**; nothing in the build graph assumes a native Linux
  host. Owner: `11` §10 (already specifies QEMU+Alpine); this ratifies that no
  other doc may assume a native-Linux dev host.
- **[00-OQ2] `SOURCE_DATE_EPOCH` vs no-timestamps.** → **DECIDE, per-field.**
  Binding rule: **CMO omits all time/date fields entirely** (the format has no
  such field — `08` §3). **ELF/`ar` externally-compatible output**: any field
  that conventionally carries a timestamp is written from `SOURCE_DATE_EPOCH`
  (default `0`); any field conventionally carrying an address/uid/gid in a
  *metadata* slot is written `0`. `08` must carry the per-field table (§5/§7);
  this addendum fixes the policy it must implement. Owner: `08`.
- **[00-OQ3] AGPL ⨯ LLVM-backend license.** → **DECIDE.** `CM_WITH_LLVM` is an
  **optional, non-default, separately-built** component. The default product
  links no LLVM. When built, LLVM (Apache-2.0-WITH-LLVM-exception) is
  GPL/AGPL-compatible one-directionally (permissive→copyleft), so an AGPL `cm`
  linking LLVM is fine; we ship the combined work under AGPL-3.0 and note LLVM's
  license in `NOTICE`. **We never vendor LLVM into the repo**; it is found at
  build time. Owner: `07` adds a one-paragraph license note; `00` §6 references it.
- **[00-OQ4] Cross-host determinism vs host-libc float/locale.** → **RATIFY +
  tighten.** Determinism is a property of *our emission code only*. Binding:
  `libcm_support` provides **our own** integer/float formatting (`ryu`-class
  shortest-round-trip for float→decimal in diagnostics/IR text), **our own**
  stable sort, and **our own** collation; no `cm` output byte may derive from
  host `printf("%g")`, host `qsort`, `strcoll`, or the C locale. Owner: `02` §4
  (already states own-formatting); this makes it a hard determinism clause.

## 2. Architecture (`01`) resolutions

- **[01-OQ1] Default object format for `cmcc -c`.** → **DECIDE.** The driver
  default is **ELF** for ordinary `-c` (external-compat is the common case and
  matches user expectation of a "normal `.o`"). **CMO is selected automatically
  only for `-flto` objects** (it is the clean CMIR container) and on explicit
  `--format=cmo`. Override surface: `--format={elf,cmo}` (and per-target Mach-O/
  COFF later). A `-flto` object is a **fat object**: ELF wrapper carrying a
  `.cmir` section (see OQ2). Owner: `08` (format), `01` §7 (driver flag).
- **[01-OQ2 / 09-OQ1] LTO transport for ELF links.** → **DECIDE: fat object.**
  `-flto` emits an **ELF object with a `.cmir` section** holding the serialized
  CMIR module (framing owned by `08` §3.6, payload by `06`/`05`). Rationale: a
  fat object links correctly with non-LTO-aware tools (the `.cmir` section is
  ignored, machine code in `.text` is used) *and* `cmld`/`cmar` detect `.cmir`
  to pull the module into LTO. `cmld`'s input classifier keys on section
  presence, not file format. CMO-wrapped CMIR remains valid for all-CMO fast-path
  links. Owner: `08` §3.6 + `06` §12 + `09` §6.5 align to "fat ELF is the
  ELF-link carrier; bare CMO container is the all-CMO carrier."
- **[01-OQ3 / 09-OQ3] Mixed CMO+ELF input links.** → **RATIFY.** `cmld` accepts
  any mix of CMO and ELF inputs in one link; the output format is chosen by
  flag/target, independent of input mix. `libcm_object`'s reader normalizes both
  to one `cm_obj`; `cmld`'s resolver/relocator run above the read layer and are
  format-agnostic. Owner: `08` (uniform reader) confirmed; `09` §5 ratified.
- **[01-OQ4 / 09-OQ4] Structured-diagnostic stream for sub-tools.** → **DECIDE.**
  Sub-tools (`cmas`, `cmld`, binutils) emit structured diagnostics as
  **NDJSON on a dedicated fd** when the driver sets `CM_DIAG_FD=<n>`; otherwise
  human-rendered to stderr. The driver allocates the fd, reads NDJSON, and
  re-maps locations across the process boundary. **`cmld.so` is exempt** (no
  diagnostics engine; minimal syscall messages to fd 2 — documented exception).
  Owner: `03` §6 adds the NDJSON-on-fd sink; `09` §2 references it; `11` notes
  the loader exemption.

## 3. Support & determinism (`02`) resolutions

- **[02-OQ1] One top-level ICE catch via `setjmp`.** → **DECIDE: allowed,
  exactly once.** The driver may install **one** top-level `setjmp` whose sole
  purpose is to convert an internal-compiler-error `longjmp` into a clean
  "compiler bug — please report (with `--emit-repro`)" message instead of
  `abort()`. `longjmp` is forbidden for all other control flow. This is internal
  tooling, affects no output bytes, and improves the lead-axis (self-debugging).
  The ICE path must still produce the repro bundle (`03` §9) before exiting
  non-zero. Owner: `02` §5.1 (carve the single exception); `03` §11 (ICE→repro).
- **[02-OQ2] Fixed hash seed vs flooding.** → **DECIDE.** Fixed seed stands
  (determinism requires it). `cm` tools are batch, not servers; adversarial-input
  flooding is out of scope. **If** any tool ever gains a long-running/server mode,
  it gets a per-run random seed for *internal* tables that is **provably never
  observed in emitted artifacts** (ids are never serialized — `02` §3.4). Logged
  as a future-mode constraint, not current work. Owner: `02` §3.6.
- **[02-OQ3] macOS in the determinism matrix.** → **DECIDE: first-class.** The
  cross-host determinism matrix is **{Linux-x86-64, Linux-arm64, macOS-arm64}**;
  all three must produce byte-identical *Linux-ELF target artifacts* (the host is
  a stage0 cross-host, so macOS-as-host must match Linux-as-host bit-for-bit).
  This directly stresses the "no host-libc leakage" rule (00-OQ4) and is cheap to
  run on the dev box. Owner: `11` §10/§9 CI matrix.
- **[02-OQ4] `cm_strid` width.** → **DECIDE: `uint32_t` now, audited at capstone.**
  4.2 B distinct interned strings dwarfs the kernel's symbol/string count.
  Keep `uint32_t`; add a build-time `static_assert`-guarded counter check in the
  interner that errors if a single TU approaches `UINT32_MAX` (it never will).
  Widening is mechanical and id-only (never emitted), so deferrable risk-free.
  Owner: `02` §3.4.
- **[02-OQ5]** Non-issue (timestamp-field reconciliation) — subsumed by 00-OQ2.

## 4. Diagnostics (`03`) resolutions

- **[03-OQ1] Column units (bytes vs display).** → **DECIDE: bytes default;
  compat shim provided.** Default diagnostic columns are **byte offsets** (UTF-8
  byte column), for determinism and to match the JSON. Provide
  `-fdiagnostics-column-unit={byte,display}` and `-fdiagnostics-column-origin={0,1}`
  (gcc/clang-compatible spellings) for users who need display columns. JSON
  always carries byte offsets regardless. Owner: `03` §3.3/§6.
- **[03-OQ2] `#embed` snapshots in repro bundles.** → **DECIDE.** `--emit-repro`
  snapshots **all** inputs including `#embed` payloads by default (hermetic).
  Provide `--repro-max-embed=<bytes>` (default: unlimited); above the threshold,
  the bundle stores the file by **content hash + path** and records that it was
  elided, so the bundle stays small and the elision is explicit (never silent).
  Owner: `03` §9, coordinate `04` (`#embed`) + `08` (bundle container = a CMO
  archive variant).
- **[03-OQ3] macOS+Linux host backends for signal/tty.** → **RATIFY.**
  `libcm_support` carries two thin OS backends (macOS, Linux) for the
  signal/backtrace handler (`03` §8.4) and `isatty`/`NO_COLOR` detection
  (`03` §6.1). Both are required because the dev box is macOS and CI/target is
  Linux. Small, already anticipated. Owner: `02`/`03` + `11` §10.
- **[03-OQ4] Cross-worker notes in parallel codegen.** → **DECIDE.** Codegen
  diagnostics **never** carry cross-worker notes: each worker's diagnostics
  (parent + its notes) form a self-contained group keyed by a deterministic
  work-item index; the merge step is **group-then-sort by (work-item key, then
  intra-group order)**, never a flat global sort that could separate a note from
  its parent. This is a hard constraint on the parallel-codegen design (`07`).
  Owner: `03` §5.4 + `07` parallel-codegen merge.
- **[03-OQ5] SARIF export.** → **DECIDE: deferred, not forgotten.** The
  data-first diagnostic record makes a SARIF sink a pure add-on. Not built in v1;
  a `cm_diag_sink` SARIF implementation is a post-M9 nicety. Owner: `03` §6 (note).

## 5. Frontend (`04`) resolutions

- **[04-OQ1] `__GNUC__` level.** → **DECIDE = P1 (GCC 13).** See §0/§1.
- **[04-OQ2] Decimal floating-point (`_Decimal32/64/128`).** → **DECIDE: parse +
  typecheck now, arithmetic deferred.** The keywords/types are recognized and
  type-checked; we define `__STDC_DEC_FP__` as **absent** initially and any
  *evaluation* of decimal arithmetic emits a precise "decimal FP not yet
  supported" diagnostic (not a parse error). Full IEEE-754 decimal lands as a
  scoped post-M9 item with its own `cmrt` softdecimal library. Owner: `04` §7,
  `10` (future softdecimal), `12` (post-M9 backlog).
- **[04-OQ3] Source charset.** → **DECIDE: UTF-8 only for the Linux slice.**
  Source is UTF-8 (with optional BOM stripped). `-finput-charset=` accepts
  `utf-8`/`UTF-8` (no-op) and **errors** on anything else with a clear message;
  EBCDIC/exotic charsets are out of scope. Owner: `04` §4/§5.
- **[04-OQ4] `#assert`/`#unassert` & obscure GNU cpp.** → **DECIDE: recognize +
  warn-ignore, unless a needed header breaks.** `#assert`/`#unassert` and similar
  near-dead GNU preprocessor features are parsed and **ignored with a
  `-Wcm-obsolete-cpp` warning**. If a kernel/glibc header is found to *depend* on
  one, it is promoted to `impl` with a tracked manifest entry (same mechanism as
  §1 builtins). Owner: `04` §4.
- **[04-OQ5] Multichar constants & plain-`char` signedness.** → **DECIDE: 07
  owns it.** Both are target-implementation-defined and live **only** in `07`'s
  `cm_target_desc` (plain `char` is **signed** on x86-64 and arm64-Linux per the
  Linux psABIs; multichar value = big-endian byte packing, the gcc convention).
  `04` reads them via the `cm_target_layout` sub-view; no second source of truth.
  Owner: `07` §7.1.
- **[04-OQ6] K&R (non-prototype) functions.** → **DECIDE.** Supported **only**
  under `-std=` ≤ gnu17 (pre-C23 modes), with a `-Wcm-knr` warning. Under
  `gnu23`/`c23` they are a hard error (C23 removed them). No requirement to
  support K&R under any C23 mode. Owner: `04` §6.
- **[04-OQ7] `cleanup`/`setjmp` EH hook.** → **RATIFY.** The frontend marks
  `__attribute__((cleanup))` scopes and `setjmp`-calling functions in the AST so
  `05`/`07` emit the limited DWARF-cleanup EH. `05` exposes the AST→IR hook
  (`cm_func` cleanup-region attribute + `setjmp`-call flag). Confirmed
  cross-dependency, not a contradiction. Owner: `04` §8 → `05` §9.

## 6. CMIR (`05`) resolutions

- **[05-OQ1] `-O2` strict-aliasing default.** → **DECIDE = P2 (on at `-O2`).**
  GCC-compatible. RATIFIES `06` §9.1. Owner: `06` §9.1.
- **[05-OQ2]** Already RESOLVED in-doc (table owned by `06` §9.1). No action.
- **[05-OQ3] Internal block-params, printed phis.** → **RATIFY.** CMIR uses
  block parameters internally; the textual/golden form prints equivalent phi
  nodes for familiarity and golden stability. `06`/`07` consume block params
  internally and are confirmed happy. The text↔internal mapping is total and
  tested by round-trip (`05` §10). Owner: `05` §6.
- **[05-OQ4]** Already RESOLVED (f80 target-conditional, `05` §11.1). No action.
- **[05-OQ5] Text vs binary container parity.** → **DECIDE.** Both the text form
  and the binary `.cmir`-section form round-trip the **same logical module**;
  byte-identity is defined **per-format** (text→text stable; binary→binary
  stable), not across the two. The binary container carries an explicit
  **format-version tag** (`CMIR_BINFMT_VERSION`) and the text carries a
  `; cmir-version: N` header; a reader rejects a newer major version. Owner:
  `08` §3.6 adopts the same logical model + version tag.
- **[05-OQ6] Forward-progress / infinite-loop UB.** → **DECIDE (conformance
  call, settled with `04`).** Two-tier: (a) the **standard-sanctioned narrow
  assumption** — C11+ §6.8.5p6 lets us assume a loop with **no controlling
  expression side effects and a non-constant control** terminates — is modeled by
  an *always-on-at-`-O2`* internal flag `CM_UB_C11_FORWARD_PROGRESS` (new, narrow,
  standards-blessed); (b) the **aggressive C++-style "all loops make progress"**
  remains `CM_UB_INFINITE_LOOPS_UB`, default **only `-Ofast`**. `-O0/-O1` keep
  both off for debuggability. This both matches the C standard at `-O2` and keeps
  `-Ofast` as the only place where an idle `while(1){}` may be deleted. Owner:
  `06` §9.1 (add the narrow flag row), `04` §8 (conformance note), `05` §12.3.
- **[05-OQ7] SEH funclets.** → **DECIDE: deferred, acknowledged in roadmap.**
  MSVC SEH/funclet opcodes are a **post-M8** CMIR extension (Windows/COFF target).
  Adding opcodes later is allowed under "CMO self-compatible only" (we bump
  `CMIR_BINFMT_VERSION`). Logged in `12` as an M8+ extension. Owner: `12`.

## 7. Optimizer (`06`) resolutions

- **[06-Q1] O1 vs O2 default assumption set.** → **DECIDE: differ.** O1 leaves
  strict-* OFF (maximally debuggable moderate); O2 turns on the cheap/safe ones
  (strict-overflow, strict-aliasing, null-deref-delete, int-div-nonneg). This is
  the existing §9.1 table — RATIFIED, GCC-ish, matches P2. Owner: `06` §9.1.
- **[06-Q2] Forward-progress at O2/O3.** → **DECIDE = 05-OQ6** (narrow
  `CM_UB_C11_FORWARD_PROGRESS` on at `-O2`; aggressive form `-Ofast` only).
- **[06-Q3] Per-region assumption metadata in CMIR.** → **DECIDE: option (b),
  with the intersection fallback as a verified safety net.** `05` provides an
  explicit **assumption-region scope construct** (a region marker carrying a
  `cm_ub_set`) so inlining across differing assumption sets preserves each
  region's flags precisely. **Until** region scopes are implemented (they are an
  M5 item), the inliner uses the **sound intersection** rule: a spliced
  caller+callee region runs under `caller_set ∩ callee_set`. The verifier checks
  that no transform applies an assumption outside an active region's set. Owner:
  `05` (region construct §5/§12), `06` §5.4.
- **[06-Q4] v1 alias-analysis depth.** → **DECIDE.** v1 alias oracle =
  **type-based (TBAA, gated by `CM_UB_STRICT_ALIASING`) + distinct-alloca +
  no-capture/no-escape**. This caps GVN/LICM precision deliberately; a flow- or
  field-sensitive oracle is a post-M5 enhancement. The oracle interface
  (`CM_AN_ALIAS`) is designed to allow swapping in a more precise impl without
  touching consumers. Owner: `06` §6 + `05` (alias-relevant type metadata).
- **[06-Q5] PGO.** → **DECIDE: deferred; interfaces leave room.** No profiles in
  v1; cost models are static and deterministic. The inliner/unroller cost-model
  interface takes an optional `cm_profile *` (always `NULL` in v1) so adding PGO
  later needs no signature churn. PGO data, when added, must itself be made
  reproducible. Owner: `06` §6.5/§6.8.
- **[06-Q6] LTO compile-vs-link pass split.** → **DECIDE.** Under `-flto`:
  **compile time** runs the per-function clean-up subset (mem2reg, sccp,
  instcombine-lite, dce) to shrink the serialized module; **link time** runs the
  whole-program passes (internalize, cross-module inline, global DCE, then the
  full O2/O3 function pipeline) after CMIR is merged. The split is fixed (not
  profitability-driven) for determinism. Owner: `06` §12 + `09` §6.5.

## 8. Backend (`07`) resolutions

- **[07-OQ1] `long double` divergence across targets.** → **RATIFY.**
  x86-64 = 80-bit x87 `f80`; arm64 = IEEE binary128 `f128`. Non-portable
  semantics across targets is accepted (matches gcc/clang and the psABIs). The
  soft-binary128 libcalls live in `cmrt` (`10`). Owner: `07` §7 + `10`.
- **[07-OQ2]** Already RESOLVED in-doc (one bidirectional MC assembler library).
  No action.
- **[07-OQ3] Default DWARF version & rich-`-g` milestone.** → **DECIDE: DWARF 5
  floor.** Mandatory spine = DWARF 5 line table + CFI from the first `-g`. Rich
  variable/type DIEs are an **M8** deliverable (`-g` completeness gate). `08`'s
  section set targets DWARF 5 (`.debug_line`, `.debug_info`, `.debug_abbrev`,
  `.debug_str`, `.debug_line_str`, `.debug_rnglists`, `.debug_str_offsets`,
  `.eh_frame`/`.debug_frame`). Owner: `07` §11, `08` §5, `12` M8.
- **[07-OQ4 / 07-OQ5] Single canonical asm syntax / GNU-as-compatible `-S`.** →
  **DECIDE.** Per target there is **one** canonical textual syntax that the `-S`
  emitter and `cmas` parser agree on byte-for-byte: **AT&T** for x86-64,
  standard **ARM UAL/`gas`** for arm64. During the bootstrap window the `-S` text
  is **GNU-`as`-compatible** (so system `as` can consume it before `cmas` exists);
  after the scaffolding-removal gate (M6) the canonical syntax may add cm-only
  conveniences but must remain a **strict superset** of what M6's `cmas` accepted,
  preserving golden stability. `cmas` accepts the canonical syntax (and the GNU
  dialect it shipped with at M6); it does **not** accept arbitrary alternate
  spellings that would break round-trip goldens. Owner: `07` §5 + `09` §3.

## 9. Formats & binutils (`08`) — covered above

`08`'s open-question block restates 00-OQ2 (timestamps, §1 above), 01-OQ1/OQ2
(default format + fat-object LTO carrier, §2 above), and 09-OQ5 (freestanding
`libcm_object` subset, §10 below). All resolved there. No `08`-unique residue.

## 10. As/ld/loader (`09`) resolutions

- **[09-OQ1]** = 01-OQ2 (fat-ELF LTO carrier). Resolved §2.
- **[09-OQ2] Linker-script completeness vs kernel.** → **DECIDE.** The documented
  linker-script subset (`09` §5.6) is the **contract** through M8. The full
  orphan-section placement algorithm and the complete builtin-function set are
  **co-developed against the real `vmlinux.lds`** at the kernel-capstone
  milestone. Binding interim rule: any script construct outside the documented
  subset is a **clean "unsupported linker-script feature: X" diagnostic**, never a
  silent mis-link. Owner: `09` §5.6 + `12` capstone.
- **[09-OQ3]** = 01-OQ3 (mixed CMO+ELF inputs). Resolved §2.
- **[09-OQ4]** = 01-OQ4 (NDJSON-on-fd; loader exempt). Resolved §2.
- **[09-OQ5] Freestanding `libcm_object` slice for `cmld.so`.** → **DECIDE.**
  A **`CM_OBJECT_FREESTANDING` build mode** of `libcm_object` exposes **only** the
  read-only dynamic-metadata path (program headers, `.dynamic`, symbol/reloc
  tables) with **no malloc and no diagnostics engine**, sharing the **same struct
  definitions** as the full library (one header, compiled twice) to prevent drift.
  It is *not* a separate hand-written parser. `cmld.so` links only this slice.
  Owner: `08` (provide the build mode + shared structs), `09` §8.1.

## 11. Build & test (`11`) resolutions

- **[11-OQ1] Self-hosting fuzz/coverage/mutation tooling.** → **DECIDE: host
  carve-out, analogous to `CM_WITH_LLVM`.** libFuzzer/AFL++/gcov are host
  clang/gcc facilities; they are **never required to build or run the native
  path** and are skipped when absent. Growing `cm`-native instrumentation
  (`-fsanitize=fuzzer`, `-fprofile`) is a **post-self-host (post-M7) stretch
  goal**, not a gate. The toolchain self-hosts its *product*; self-hosting its
  *test instrumentation* is explicitly out of the v1 north-star. Owner: `11` §5–7.
- **[11-OQ2] Third-party generators/reducers (csmith/YARPGen/cvise).** →
  **DECIDE: allowed as external test tooling.** "C only forever" governs **our
  source**, not the oracles/generators we differentially test against (same
  principle as using gcc/clang as oracles). They are optional, CI-skippable, and
  never in the build path. Owner: `11` §3/§5.
- **[11-OQ3] Differential oracle UB matching.** → **DECIDE.** The **gating**
  differential runs in a **defined-behavior-only configuration**: inputs are
  csmith-with-no-UB (or UB-sanitizer-filtered), and `cm` runs with a flag set
  whose active `CM_UB_*` assumptions match the oracle's. Aggressive-mode
  (`-Ofast`, `-O3` with full UB) comparisons are **advisory only** (divergence is
  legitimate, logged not failed). The per-transform assumption-flag tagging
  (`05`/`06`) is queryable by the harness to construct flag-matched configs.
  Owner: `11` §3 + `06` (tag queryability).
- **[11-OQ4] MSan over fully self-hosted binaries.** → **DECIDE.** Until
  `cmlibc` is MSan-instrumentable, MSan runs only over `cm` code linked against an
  **instrumented host libc**. MSan-over-fully-self-hosted becomes a gate at **M9**
  (when `cmlibc` is mature enough to instrument). Owner: `11` §6 + `12` M9.
- **[11-OQ5] stage1≡stage2 vs stage2≡stage3.** → **DECIDE.** The **binding
  self-host gate stays stage2≡stage3** (`DECISIONS.md`). Additionally,
  **stage1≡stage2 is adopted as a stronger early signal once scaffolding is
  removed (post-M6)** and is a **warning-not-failure** until M7, then promoted to
  a gate at M7 if achievable (provenance/host-libc differences may legitimately
  prevent it — if so it stays advisory and only stage2≡stage3 gates). Owner:
  `12` M6/M7 + `11` §8.
- **[11-OQ6] Content-hash vs mtime in `build.c`.** → **DECIDE.** **Content
  hashing** is authoritative for the up-to-date decision (reproducible CI
  caching); **mtime** is used only as a cheap coarse pre-filter (skip hashing
  files whose mtime is unchanged) and for the self-rebuild trigger. This is
  strictly stronger than `nob`'s mtime-only semantics and never less correct.
  Owner: `11` §2.

## 12. Roadmap (`12`) resolutions

`12`'s open-question pointers are absorbed above: SEH (05-OQ7, M8+), rich-`-g`
(07-OQ3, M8), kernel-driven linker scripts (09-OQ2, capstone), MSan gate
(11-OQ4, M9), stage1≡stage2 (11-OQ5, M6/M7), `__GNUC__=13` builtin manifest gate
(§1, M9). No `12`-unique residue.

---

## 13. New roadmap obligations created by these rulings

These rulings add concrete, gated work items. They are mirrored into `12`:

| Item | Milestone | Source ruling |
|------|-----------|---------------|
| `__has_builtin`-truthful builtin manifest infrastructure | M1 (infra), grows through M9 | §1 |
| NDJSON-on-fd diagnostic sink + cross-process loc re-map | M6 (when `cmas`/`cmld` land) | 01-OQ4 |
| Single top-level ICE `setjmp` + repro on ICE | M0 (driver spine) | 02-OQ1 |
| 3-host determinism matrix incl. macOS-arm64 | M0 (CI) | 02-OQ3 |
| `CM_UB_C11_FORWARD_PROGRESS` narrow flag (on at `-O2`) | M5 (optimizer) | 05-OQ6 |
| CMIR assumption-region scope construct | M5 | 06-Q3 |
| Fat-ELF `.cmir` LTO carrier + `cmld` section classifier | M5–M6 | 01-OQ2 |
| `CM_OBJECT_FREESTANDING` build mode (shared structs) | M8 (dynamic loader) | 09-OQ5 |
| DWARF 5 line+CFI spine (M4 minimal) → rich DIEs (M8) | M4 / M8 | 07-OQ3 |
| Decimal-FP keywords parse+typecheck (eval deferred) | M3 | 04-OQ2 |
| Defined-behavior-only gating differential config | M5 | 11-OQ3 |
| MSan-over-self-hosted gate | M9 | 11-OQ4 |

## 14. Cross-references

This addendum is binding over: `00` §6, `01` §7, `02` §3.4/§3.6/§5.1,
`03` §3.3/§5.4/§6/§9, `04` §4/§6/§7/§8, `05` §5/§6/§9/§12, `06` §5.4/§6/§9.1/§12,
`07` §5/§7/§11, `08` §3.6/§5, `09` §3/§5.6/§6.5/§8.1, `10` (softdecimal future),
`11` §2/§3/§5–8/§10, `12` (all milestone tables). Owning docs retain their
section authority; where a section is now decided here, the owning doc carries a
one-line "Resolved in `13-resolutions.md` §X" pointer instead of an open question.
