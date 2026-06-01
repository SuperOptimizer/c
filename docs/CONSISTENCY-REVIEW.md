# Cross-Document Consistency Review — `cm` Toolchain Design Set (RE-VERIFICATION PASS)

> Second critic pass, RE-VERIFYING after the reconciliation edits. For each prior
> finding (B1, B2, M1–M9, m1–m9) this records **RESOLVED / PARTIAL / UNRESOLVED**
> with a one-line reason, then does a fresh scan for **new** contradictions
> introduced by the single-sourcing edits (status enum, UB-assumption enum,
> `cm_target_desc`, `cm_loc`). Verdict at the end.

Legend (severity, unchanged): **BLOCKER** = interface-incompatible contradiction;
**MAJOR** = real inconsistency / broken cross-ref; **MINOR** = drift/polish.

---

## 1. Per-finding resolution table

| ID | Status | Reason (one line) |
|----|--------|-------------------|
| **B1** — triplicated `cm_status`/`cm_result`/`CM_OK` | **RESOLVED** | `02` §5.1 now declares itself the *single* owner of `cm_status`/`CM_OK`; `07` §2.2 drops `cm_result` and cites canonical `cm_status`; `08` §2.3 renames its set to a distinct `cm_obj_status` (`CM_OBJ_OK`/`CM_E_*`) in a reserved range, mapped to `cm_status` at the boundary. No symbol collides. (Residue → new finding N1.) |
| **B2** — M6/M7 gate numbering disagreement (`09` vs `12`) | **RESOLVED** | `09` §9.3 now defers numbers to `12`, splits gate (2) "scaffold-removal (static)" from the "self-host gate," and states the self-host gate is "one milestone *later* than scaffold removal." `12` §3/§5 keeps M6=scaffold-removal, M7=self-host. Consistent. |
| **M1** — `cm_loc` vs `cm_srcloc`/`cm_fileid` | **RESOLVED** | `04` §4.1 now states `cm_loc`/`cm_range` (owned by `03` §3.1) are the token/AST types; `cm_srcloc`/`cm_srcrange` are explicitly an *internal pre-`cm_loc` lexer detail* converted at token creation; §6.1 `cm_token.range` is `cm_range` (`cm_loc`-based). Matches `03`. |
| **M2** — diagnostic engine/handle name divergence | **RESOLVED** | `03` §4 adds a normative ownership note (`cm_diag`=record; sink=`cm_diag_sink`; engine=`cm_diag_engine`); `08` §2.3 now takes a `cm_diag_sink` and explicitly says not to reuse `cm_diag` as a sink; `05` §10.3/§11 reference `cm_diag` as the record + `cm_collect_sink`. Aligned. |
| **M3** — two assumption enums / two "single source of truth" tables | **RESOLVED** | `05` §12.1 declares `cm_ub_assumption`/`CM_UB_*` the single serialized enum, "never renumbered," and retires `cm_assume_id`; `06` §5.1 `#include`s it and states "no separate `cm_assume_id`." The `-O`→default table is single-sourced to `06` §9.1; `05` §12.3 references it and removed its parallel table. (Residual display-name mismatch → new finding N2.) |
| **M4** — non-existent "driver doc" owns `-O` table | **RESOLVED** | `06` §9 now states it *is* the authoritative owner ("no such [driver] doc exists; see `01` §7"); `01` §7.2.7 cites `06` §9.1 for the table and `05` §12.1 for the enum, maintains no table of its own; `05` §12.3 + Q2 (RESOLVED) defer to `06` §9.1. The "future driver doc" language is gone. |
| **M5** — `cm_target_desc` defined twice; ABI-hook drift; `cm_arch` dup | **RESOLVED** | `07` §7.1 owns `cm_target_desc`; `04` §7.9 now defines a *narrower view* `cm_target_layout` "projected out of 07's `cm_target_desc`," not a same-named struct. `layout_record` (frontend record layout) vs `classify_aggregate` (call ABI) relationship is now stated in both `04` §7.9 and `07` §7.4. `cm_arch` single-owned in `08` §2.2, `#include`d/referenced by `07` §7.1. |
| **M6** — `f80`/`long double` arm64 contradiction | **RESOLVED** | `05` §11.1 now a NORMATIVE verifier rule ("`f80` legal only under x86-family triple; rejected elsewhere"); §4.4 mapping table annotated NORMATIVE §11.1; `05` Q4 marked RESOLVED. `07` §7.2/§7.3 and `10` §3.1/Q5 cite the `05` §11.1 rule. Single owner, consistent. |
| **M7** — `cmld` LTO mis-pointer in `01` §2.1 | **RESOLVED** | `01` §2.1 `cmld` row now reads deeper doc `09` "(LTO opt half: `06`)", matching §13 and the rest of the set. |
| **M8** — `format-matrix` RISC-V required at M8 vs "RISC-V later" | **RESOLVED** | `12` §4 `format-matrix` row now notes "RISC-V cells gated to sub-gate M8c"; §5 M8 exit gate scopes `format-matrix` to `{ELF,Mach-O,COFF} × {x86-64,arm64}` only and explicitly moves RISC-V cells to M8c. Matches `07` §7.1 / `08` §1.2 / brief. |
| **M9** — `cmlibc` non-`cm_` symbols vs locked namespace | **RESOLVED** | `DECISIONS.md` §Identity now carries the exemption sentence (ratifies `10` §1.3); `00` §1 carries the matching "Exception (`cmlibc`/`cmrt` shipped runtime symbols)" bullet. `10` §1.3 Invariant N is no longer a divergence from the brief. |
| **m1** — honest-scope-note placement | **RESOLVED** | Confirmed present in `00` §7 and `12` §8 (and brief §"Honest scope note"); no change needed, requirement satisfied. |
| **m2** — `cm_arena_marker.block` `void*` vs determinism | **RESOLVED** | `02` §2.4 now has the inline note: "`cm_arena_marker` is in-memory only — never serialized or emitted, so its raw `void*` does not contravene §7." |
| **m3** — `cmas`/`cmld` `int` return vs `cm_status` | **RESOLVED** | `09` §3.7 `cm_as_assemble` and §5.7 `cm_ld_link` now return `cm_status` ("uses the universal `cm_status` convention (02 §5.1)"), mapped to exit codes via `02` §5.3. (One residual `int`-returning seam → new finding N3, MINOR.) |
| **m4** — disassembler/MC-core ownership mutual open Qs | **RESOLVED** | `07` Q2 now "RESOLVED (this doc commits)": one bidirectional `libcm_*` MC library shared by `cmcc`/`cmas`/`cmobjdump`/unwinder; `08` Q4 and `09` §3.1 cite the commitment rather than re-pose it. |
| **m5** — `cmld.so` exception to "every binary links `libcm_support`" | **RESOLVED** | `01` §2.3 now carves out `cmld.so` ("except `cmld.so` … see `09` §8.1"); `03` §1 explicitly excludes `cmld.so` from the diag-engine clients (syscall-`write` to fd 2). Matches `09` §8.1. |
| **m6** — `-nostdinc++` mentioned in C-only toolchain | **RESOLVED/ACCEPTED** | `04` §4.8 still lists `-nostdinc++` marked "(n/a, C only)"; harmless and explicitly dismissed — acceptable as prior review allowed. |
| **m7** — `cm_reloc_kind` enum vs on-disk `uint32_t` | **RESOLVED** | `08` §3.5 now states on-disk `cm_cmo_rel.kind` "is the underlying `uint32_t` of `cm_reloc_kind` … same value space and same numbering … no remap." |
| **m8** — `vertical-42` owner `05,07,09` but M4 via system as/ld | **RESOLVED** | `12` §4 `vertical-42` row now notes "at M4 it runs via the scaffold system `as`/`ld`; `09`'s `cmas`/`cmld` ownership applies from M6." |
| **m9** — `-Ofast` "all" vs "almost all" assumptions | **RESOLVED** | `05` §12.6 now "turns ON the complete assumption set — every bit … none left OFF at `-Ofast`"; `06` §5.1 states "every assumption flag in the §9.1 table … the earlier 'almost all' phrasing is superseded." `06` §9.1 `Ofast` column is all-✓. Consistent. |

**Counts:** RESOLVED 20 (B1, B2, M1–M9, m1, m2, m3, m4, m5, m6, m7, m8, m9), PARTIAL 0, UNRESOLVED 0.

---

## 2. Fresh scan — new findings introduced by the reconciliation edits

> **POST-SWEEP UPDATE:** N1, N2, N3 were all fixed directly after this pass.
> N1 — `07` §15 verifier failure now reads `CM_ERR_VERIFY`/`CM_ERR_INTERNAL` (`02` §5.1).
> N2 — `06` §9.1 table rows now use the canonical `CM_UB_*` members; the stray
> `NO_SIGNED_OVERFLOW` in `06` §5 prose was also aligned to `CM_UB_STRICT_OVERFLOW`.
> N3 — `cm_lto_run` now returns `cm_status`, signature pinned in `06` §12.2 and
> the `09` §6.5 sketch updated to match. **No residues remain.**


The single-sourcing edits did not create any dangling reference or duplicate type:
`cm_status` (one owner, `02`), `cm_ub_assumption` (one owner, `05`), `cm_target_desc`
(one owner, `07`; `04` consumes a named sub-view), `cm_loc` (one owner, `03`), and
`cm_arch` (one owner, `08`) each now have exactly one definition with every other doc
referencing by name/include. Three **residues** remain — all MINOR; none is a blocker.

### N1 (MINOR) — `07` still uses bare `CM_ERR`, not a defined `cm_status` member
**Docs:** `07-backend.md` §3.6, §15 (and the `emit_module` contract comment in §2.2 prose).
`07` §2.2 correctly says "Status is the canonical `cm_status` … `CM_OK = 0`, `CM_ERR_*`" and
drops the old `cm_result`. But §3.6 ("a hard internal error (`CM_ERR` + diagnostic)") and §15
("`accepts` returns false … MIR verifier failure → hard internal error") still spell the value
**`CM_ERR`**, which is **not** a member of `02` §5.1's enum (the members are `CM_ERR_OOM`,
`CM_ERR_IO`, `CM_ERR_PARSE`, `CM_ERR_VERIFY`, …, `CM_ERR_INTERNAL`). A reader pattern-matching
the canonical enum finds no `CM_ERR`. Cosmetic but it undercuts the B1 fix's "one enum" claim.
**Fix:** replace `CM_ERR` in `07` §3.6/§15 with `CM_ERR_INTERNAL` (the ICE member, per `02` §5.1
and `03` §8.4's ICE routing) — or `CM_ERR_VERIFY` for verifier-trip cases.

### N2 (MINOR) — `06` §9.1 default table uses display names that differ from the now-canonical `CM_UB_*` enum members
**Docs:** `06-optimizer.md` §9.1 vs `05-cmir.md` §12.1.
M3/M4 made `05` §12.1's `cm_ub_assumption`/`CM_UB_*` the single canonical, stable-numbered enum
that `06` consumes by include. But the `06` §9.1 table rows are labelled with a *third* spelling
that matches neither the `CM_UB_*` members nor cleanly maps 1:1:
- `NO_SIGNED_OVERFLOW` (table) vs `CM_UB_STRICT_OVERFLOW` (enum) — different polarity/name.
- `NO_NULL_DEREF` (table) vs `CM_UB_NULL_UB` **and** `CM_UB_DELETE_NULL_DEREF` (two enum bits) — ambiguous which bit the row sets.
- `NO_INF_LOOPS` vs `CM_UB_INFINITE_LOOPS_UB`; `REASSOC_FP` vs `CM_UB_ASSOC_MATH`;
  `DEFINED_OOB_NONE` vs `CM_UB_DEFINED_OOB_NONE` (this one matches);
  `NO_OBJECT_LIFETIME_UB` vs `CM_UB_NO_OBJECT_LIFETIME_UB` (matches).
The *concepts* line up and the prose elsewhere in `06`/`05` uses the `CM_UB_*` names, so this is
not a contradiction of meaning — but the authoritative table should name the exact enum member
it toggles, since `05` promises stable numbering and `06` §9.1 is "the single source of truth."
**Fix:** relabel the `06` §9.1 table rows with the `CM_UB_*` members (one row per bit; if
`NO_NULL_DEREF` is shorthand for two bits, give them separate rows). Low effort; removes the only
remaining place the assumption set is spelled inconsistently.

### N3 (MINOR) — one LTO seam still returns `int`, after m3's `cm_status` standardization
**Docs:** `09-as-ld-loader.md` §6.5 (`cm_lto_run` returns `int`), `06-optimizer.md` §12 (owner).
m3 converted `cm_as_assemble`/`cm_ld_link` to `cm_status`, but the cross-doc LTO entry
`int cm_lto_run(const cm_lto_plan*, …)` (illustrative, "real signature lives in 06") still
returns `int`. `06` does not pin its return type. Trivial inconsistency at the one remaining
sub-tool boundary the m3 note was about.
**Fix:** have `06` §12 declare `cm_lto_run` returns `cm_status`, and update the `09` §6.5 sketch
to match (or add one line that the illustrative `int` is the `02` §5.3 exit-code form). Not
load-bearing.

No new BLOCKER or MAJOR was introduced. No dangling reference (every "owned by NN" / "see NN §X"
pointer checked resolves to an existing, matching section), and no duplicate type definition
survives for the four single-sourced types or `cm_arch`.

---

## 3. Re-check against the five locked principles

- **C-only, forever:** still upheld; no doc introduces a second source language. ✔
- **Determinism:** the B1/M3 enum collisions that the prior pass flagged as caveats are now
  gone; the "one model" discipline determinism relies on is intact. ✔
- **Dual-format posture:** unchanged and consistent (`01` §5, `08` §1, `09` interop). ✔
- **Flag-gated UB:** now single-sourced (one enum in `05`, one default table in `06`); the
  prior ⚠ is cleared except for the cosmetic N2 label mismatch. ✔ (N2 cosmetic)
- **Lead-axis ordering:** unchanged, consistent across `00`/`03`/`12`. ✔

---

## 4. Final verdict

**The set is now internally consistent and implementable.** Every BLOCKER (B1, B2) and
every MAJOR (M1–M9) from the prior pass is **RESOLVED**, and all nine MINORs are resolved or
explicitly accepted. The four single-sourced types — `cm_status` (`02`), `cm_ub_assumption`
(`05`), `cm_target_desc` (`07`, with `04`'s `cm_target_layout` view), `cm_loc` (`03`) — plus
`cm_arch` (`08`) each now have exactly one owning definition and clean by-name/by-include
references everywhere else; no dangling reference or duplicate was introduced.

The only remaining items are **three MINOR naming residues** (N1: `07`'s `CM_ERR` should be
`CM_ERR_INTERNAL`; N2: `06` §9.1 table labels should use the canonical `CM_UB_*` members;
N3: `cm_lto_run` should return `cm_status`). None changes a design decision, none blocks
implementation, and all three are mechanical text fixes. **No new blockers.** The design set
can be implemented as-is; N1–N3 should be tracked and swept in a follow-up polish pass.
