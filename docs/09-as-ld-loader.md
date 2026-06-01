# 09 — Assembler, Linker, and Dynamic Loader (`cmas`, `cmld`, `cmld.so`)

> Scope: this document specifies the three "bottom of the pipeline" binaries that
> turn assembly text and relocatable objects into running processes: the
> **assembler** `cmas` (asm text → relocatable object), the **linker** `cmld`
> (objects + archives → executable / shared object; static and dynamic; LTO entry
> point), and the **dynamic loader** `cmld.so` (load-time relocation, lazy
> binding, TLS setup, `dlopen`/`dlsym` backing). It also pins the **system
> `as`/`ld` scaffolding** contract and the exact **milestone gate** at which the
> scaffold is removed and the toolchain becomes self-contained.
>
> This is a **design document written before any implementation exists.** All C
> below is **illustrative C23 API sketch**, not shipping code. Names obey the
> locked namespace (`DECISIONS.md` §Identity): binaries `cm*`, libraries
> `libcm_*`, macros `CM_*`, public symbols `cm_*`.
>
> **Boundaries with sibling docs (do not duplicate):**
> - **Byte-level format layout** — ELF/CMO header fields, section/segment
>   encoding, relocation type numbers, symbol-table on-disk form, archive format,
>   the `libcm_object` read/write API — lives in **08-formats-binutils.md**. This
>   doc names relocations and sections *semantically* and defers their bytes to 08.
> - **CMIR model, verifier, textual round-trip** — **05-cmir.md**.
> - **The optimizer + LTO pass pipeline** that `cmld` calls back into — owned by
>   **06-optimizer.md**; this doc specifies only the *linker-side entry point*.
> - **Backend, `-S` text printer, integrated emitter, ABI, debug info** —
>   **07-backend.md**. `cmas` consumes the `-S` printer's output; the grammar it
>   must accept is co-owned with 07 (see §3.1).
> - **`cmrt` startup objects, the unwinder, `cmlibc`'s `dlfcn`, TLS ABI from libc's
>   side** — **10-libc-runtime.md**. `cmld.so` *backs* `dlopen`/`dlsym`; libc
>   provides the `<dlfcn.h>` veneer.
> - **Driver orchestration, the sub-tool argv contract, scaffold transparency** —
>   **01-architecture.md** §7–§8. This doc realizes that contract.
> - **Milestone numbering, the scaffold-removal gate** — **12-roadmap.md**; §9
>   here proposes the gate, 12 owns the milestone ledger.

---

## 1. Purpose and position in the pipeline

```
   (07 backend, -S path)                 (07 integrated emitter, default path)
        « foo.s »                              « foo.o » ──────────────┐
            │                                                          │
            ▼                                                          │
   ┌──────────────────┐                                                │
   │      cmas         │  asm text → relocatable object                │
   │ (asm → CMO/ELF)   │  via libcm_object  (08)                       │
   └────────┬─────────┘                                                │
            ▼                                                          │
        « foo.o, bar.o »  ◄────────────────────────────────────────────┘
            │            (+ hand-written .s assembled by cmas)
            │            (+ archives from cmar — 08)
            │            (+ crt*.o from cmrt, libc.a/.so from cmlibc — 10)
            ▼
   ┌──────────────────┐
   │      cmld         │  symbol resolution, relocation, section GC,
   │  (objects → image)│  linker scripts, static + dynamic, LTO entry → 06
   └────────┬─────────┘
            ▼
   « a.out »  (ELF static exe | dynamic exe | shared object | CMO image)
            │
            │  exec()  ── only if dynamically linked:
            ▼
   ┌──────────────────┐
   │     cmld.so       │  map segments, resolve DT_NEEDED, relocate,
   │ (runtime linker)  │  TLS setup, lazy PLT binding, run init/fini,
   └────────┬─────────┘  back dlopen/dlsym for libc's <dlfcn.h>
            ▼
       running process
```

These three tools sit at translation **phase 8** (linking) and below. They are
the last components between CMIR/codegen and a live process. Per the lead axis
(`DECISIONS.md` §"Lead axis"), each carries its share of the three cross-cutting
requirements stated in 01 §1: a **verifier** at its output boundary, **`--debug-`
/ `--dump-`** introspection of every artifact it touches, and **total bit-identical
determinism**.

**Static-first ordering (load-bearing).** Per `DECISIONS.md` §Targets, the first
vertical slice is **Linux / x86-64 / ELF / static**. `cmld` therefore ships
**static linking first and complete**, then grows dynamic output (dynamic
section, PLT/GOT, TLS, symbol versioning); `cmld.so` is only meaningful once
`cmld` can emit dynamic images. The arm64/AAPCS target is co-equal in the
abstraction from day one (`DECISIONS.md` §Targets), even where the first
*shipped* relocation tables are x86-64.

---

## 2. Shared substrate and conventions

All three binaries are thin drivers over the substrate libraries (01 §2.3):

- **`libcm_object`** — every byte of object/archive/image format is read and
  written here, bimodal (CMO native path / ELF exact path), per 08. `cmas` emits
  objects through it; `cmld` reads objects/archives and writes images through it;
  `cmld.so` reads its own image's dynamic metadata through a *minimal, no-malloc*
  read-only subset of it (see §8.2).
- **`libcm_ir`** — only `cmld` links it, and only for LTO (§6.5): deserialize
  CMIR-in-object, hand to the optimizer.
- **`libcm_support`** — arenas, deterministic containers (no hash-ordered
  iteration), the diagnostics engine, the source manager, deterministic buffered
  I/O. `cmas` and `cmld` link it fully. **`cmld.so` does NOT** — the runtime
  loader runs before libc is up and cannot allocate via normal arenas or use the
  diagnostics engine; it carries a tiny freestanding subset (§8.1).

**Determinism rules these tools must honor** (`DECISIONS.md` §Determinism):

- Symbol tables, relocation lists, section orders, dynamic-symbol tables, hash
  tables, and version tables are emitted **sorted by a stable key** (defined per
  table in 08), never in input or hash-bucket order.
- No timestamps, no absolute build paths, no PIDs, no raw addresses in output.
  Honor `SOURCE_DATE_EPOCH` where any tool would otherwise stamp time.
- Output files are written to a temp path and **atomically renamed** so a failed
  run never leaves a half-valid object/image (01 §11).
- `cmld.so` has its own determinism concern: **bind order**. Lazy vs eager
  binding must not change observable program behavior; symbol search order is
  fixed and documented (§8.4).

**Diagnostic + structured-output stream.** `cmas` and `cmld` emit diagnostics
through the same engine as the rest of the toolchain (03), gcc/clang-compatible
text plus optional machine-readable JSON. They honor the sub-tool argv contract
of 01 §7.3: results via files + exit status + structured diagnostics on a known
stream, never shared in-process state. (Open question 01-OQ4 — exact stream — is
inherited; see §11.)

---

## 3. `cmas` — the assembler

### 3.1 Purpose and responsibilities

`cmas` translates **assembly text → one relocatable object** (CMO or ELF, chosen
by flag/target, dispatched in `libcm_object`). It is the GNU `as` analogue. Two
input sources:

1. **`cmcc -S` output** (the primary, machine-generated source). The grammar
   `cmas` accepts is **co-owned with 07**: whatever the `-S` text printer emits,
   `cmas` must parse, and the round-trip must satisfy the **asm-path equivalence
   invariant** (01 §4, §10.4): for any TU,

   ```
   cmcc -c foo.c                  ≡   cmcc -S foo.c && cmas foo.s
   ```

   byte-for-byte, per target/format. Divergence is an ICE-class bug (01 §11),
   because it means the integrated emitter and the text printer disagree.

2. **Hand-written `.s` / `.S`** (`.S` is pre-run through `cmcpp`; `.s` is not).
   This is the human-audit and kernel/freestanding path; the kernel ships large
   amounts of hand asm with directives, alternatives, and section tricks.

**Syntax dialects required** (`DECISIONS.md` §Targets, §Standards — must build the
kernel, which on x86-64 is overwhelmingly AT&T but with Intel-syntax pockets):

- **x86-64 AT&T** (default for x86-64; `%`-registers, `src, dst` order, `movq`
  size suffixes, `(base, index, scale)` memory) — what `cmcc -S` emits by default.
- **x86-64 Intel** (`dst, src` order, `[base+index*scale]`, `ptr` size keywords) —
  selected by `.intel_syntax noprefix` directive or `-msyntax=intel`. Required
  for compatibility with code using `__asm__(".intel_syntax …")`.
- **arm64 / AArch64** (AAPCS) — single canonical syntax; co-equal from day one.

`cmas` is **target-locked per invocation**: one object, one target ISA, chosen by
`-target` / `-m…` or inferred from the `-S` file's `.arch`/`.target` directive
(emitted by 07). Mixing ISAs in one file is an error.

**MC core (shared library).** `cmas`'s encoder and instruction tables are the
same `libcm_*` MC library `07` commits to in its Q2: a single, **bidirectional
(encode + decode)** instruction-table set shared by `cmcc` (integrated emitter +
inline/module-asm), `cmas`, `cmobjdump` (disassembly), and the `cmrt` unwinder.
`cmas` does not own a private assembler implementation; it drives this shared MC
core. (See `07` Q2 and `08` Q4.)

### 3.2 Pipeline inside `cmas`

```
   .s text
     │
     ▼  (1) lexer  ── tokens: mnemonics, regs, immediates, labels,
     │                 directives, strings, expressions
     ▼  (2) parser ── per-statement: directive | label | instruction
     │
     ▼  (3) section/symbol state machine
     │        - current section, alignment, location counter
     │        - local/global label table, fixups (forward refs)
     ▼  (4) encoder (per target: x86-64 | arm64)
     │        - instruction → machine bytes + relocation requests
     │        - resolves intra-section pc-relative fixups now
     ▼  (5) relocation lowering
     │        - unresolved refs → named relocations (deferred to cmld)
     ▼  (6) object builder (libcm_object — 08)
     │        - sections, symbol table (sorted), reloc tables (sorted)
     ▼  (7) object verifier (libcm_object — 08)
     │
     ▼  « foo.o »  (atomic rename on success)
```

Stages 1–5 are `cmas`-owned; stages 6–7 are `libcm_object` (08). The encoder is
the only target-specific part beyond the lexer's register/mnemonic tables.

### 3.3 Directives

`cmas` must accept the GNU-`as` directive set the kernel and `cmcc -S` use. A
non-exhaustive but **normative** list (semantics here; byte effects in 08):

**Section / location:**
- `.text`, `.data`, `.bss`, `.rodata`, `.section NAME, "flags", @type`,
  `.pushsection` / `.popsection`, `.previous`
- `.align N` / `.balign` / `.p2align`, `.org`, `.skip` / `.space`, `.zero`
- `.subsection`, `.set`/`.equ`/`.equiv` (symbol assignment)

**Data emission:**
- `.byte`, `.short`/`.hword`/`.word`/`.long`/`.quad`/`.octa` (target-width aware;
  arm64 vs x86-64 word sizes documented per target in 08),
  `.ascii`, `.asciz`/`.string`, `.float`/`.double`, `.uleb128`/`.sleb128`,
  `.fill`, `.dc.*` family.

**Symbol attributes:**
- `.globl`/`.global`, `.local`, `.weak`, `.hidden`/`.protected`/`.internal`
  (visibility), `.type SYM, @function|@object`, `.size SYM, EXPR`,
  `.comm`/`.lcomm` (common symbols), `.symver SYM, NAME@VER` (symbol versioning,
  feeds dynamic output — §6.4), `.set SYM, EXPR` (alias).

**Function/CFI/EH:**
- `.cfi_startproc` / `.cfi_endproc`, `.cfi_def_cfa*`, `.cfi_offset`,
  `.cfi_rel_offset`, `.cfi_register`, `.cfi_remember_state` / `.cfi_restore_state`,
  `.cfi_escape`, `.cfi_personality`, `.cfi_lsda`. These build `.eh_frame` /
  `.eh_frame_hdr` (the unwinder consumes them — 10). CFI semantics are
  ABI/DWARF; the byte encoding is 08, the unwinder is 10. `cmas` records CFI
  state and emits CFI/FDE rows; it does **not** interpret them.

**Misc / control:**
- `.file`, `.loc` (line tables for debug info — DWARF rows from 07/08),
  `.intel_syntax`/`.att_syntax`, `.arch`/`.cpu`/`.target`, `.code64`,
  `.macro`/`.endm` + `.rept`/`.endr` (assembler macros — see §3.6),
  `.if`/`.ifdef`/`.else`/`.endif` (conditional assembly), `.error`/`.warning`,
  `.altmacro`, `.include` (resolved via search path).

**Unrecognized directive policy:** hard, located diagnostic naming the directive
— never silently ignored (silent-ignore is how miscompiles hide; `DECISIONS.md`
Lead axis). A `-W` may downgrade specific known-benign ones, but the default is
error.

### 3.4 Sections, the location counter, and alignment

`cmas` maintains, per output section:
- a **byte buffer** (accumulated machine code / data),
- a **location counter** (current offset within the section),
- an **alignment requirement** (max of all `.align`/`.p2align` seen + natural
  alignment of emitted data),
- a list of **fixups** (sites needing a value not yet known) and the
  **relocations** they lower to.

`.pushsection`/`.popsection` and `.previous` maintain a section stack; the
kernel and `cmcc -S` both emit interleaved sections heavily. The set of live
sections, their contents, and their order are deterministic functions of input
order (no hashing).

### 3.5 Symbols: local vs global labels, fixups, relocations

**Label classes** `cmas` must model:

| Class | Syntax | Scope | Goes in object symtab? |
|-------|--------|-------|------------------------|
| Global | `name:` after `.globl name` | external | yes, `STB_GLOBAL` |
| File-local | `name:` (no `.globl`) | this object | yes, `STB_LOCAL` (unless GC'd) |
| Weak | `.weak name` | external, overridable | yes, `STB_WEAK` |
| Numeric local | `1:`, `2:`, … ref'd as `1f`/`1b` | reusable, directional | no (resolved in-assembler) |
| Local temp | `.Lname` (`.L` prefix) | assembler-local, not emitted | no (unless debug) |
| Common | `.comm name, size` | tentative, merged by linker | yes, `SHN_COMMON` |

**Numeric local labels** (`1f` = next `1:` forward, `1b` = previous `1:`
backward) are resolved entirely inside `cmas`; they never reach the object. This
is the dominant intra-function branch target form in machine-generated and kernel
asm.

**Fixup resolution order:**
1. Two-pass over each section: pass 1 places labels and sizes instructions
   (variable-length x86-64 encoding requires worst-case-then-relax; arm64 is
   fixed-width so pass 1 is exact).
2. Intra-section, same-section PC-relative references to **defined** labels are
   resolved to immediate displacements now.
3. References to **undefined** symbols, to symbols in **other** sections, or
   needing a **GOT/PLT/TLS** indirection are lowered to **named relocations**
   (semantic names defined in 08, e.g. PC32, PLT32, GOTPCREL, TLSGD/TLSLD/GOTTPOFF
   for x86-64; ADR_PREL_*, CALL26, TLSDESC for arm64) emitted in the object's
   reloc table for `cmld` to process (§6.3).

**x86-64 relaxation:** because x86-64 has short/near jump forms, `cmas` performs a
**branch-relaxation** fixpoint (start optimistic short, grow to near where the
displacement doesn't fit) before final encoding. This must be **deterministic and
convergent** (monotone growth, bounded iterations). arm64 needs none for direct
branches (fixed `±128 MiB` range; out-of-range is a linker veneer concern, §6.6).

### 3.6 Assembler macros and conditionals

`.macro`/`.endm`, `.rept`/`.endr`, `.irp`/`.irpc`, and `.if`-family conditionals
are expanded **inside `cmas`**, before encoding. The kernel uses these heavily
(e.g. `ALTERNATIVE`, register-save macros). Expansion:
- is hygienic w.r.t. numeric local labels (`\@` macro-invocation counter
  supported, as in GNU as);
- has a bounded recursion/expansion depth with a clear diagnostic on overflow;
- preserves source locations through expansion so diagnostics point at both the
  macro definition and the invocation (03 macro-expansion-stack rendering, reused).

### 3.7 `cmas` public surface (CLI + library sketch)

```c
// libcm_as.h — ILLUSTRATIVE C23 sketch, not implementation.

typedef struct cm_as_options {
    const char    *input_path;          // ".s"/".S"; "-" = stdin
    const char    *output_path;         // ".o"; required
    cm_target_id   target;              // x86-64 | arm64 | ...
    cm_obj_format  format;              // CMO | ELF (08); default per target
    enum { CM_AS_ATT, CM_AS_INTEL } x86_syntax;  // x86 only; default ATT
    bool           gen_debug;           // honor .loc/.file → DWARF rows
    bool           emit_json_diag;      // structured diagnostics (03)
    const char   **include_paths;       // for .include
    // determinism: SOURCE_DATE_EPOCH honored from env; no flag needed.
} cm_as_options;

// Assemble one TU. Returns CM_OK on success; a CM_ERR_* status on error
// (diagnostics already emitted to the sink). Never writes a partial object
// (atomic rename). Uses the universal cm_status convention (02 §5.1) like the
// rest of the toolchain — the binary's main maps it to the shared exit-code
// table (02 §5.3).
cm_status cm_as_assemble(const cm_as_options *opts, cm_diag_sink *diags);
```

The `cmas` binary `main` is a thin argv parser over `cm_as_assemble`. The
**driver invokes `cmas` out-of-process** with stable argv (01 §7.1, §7.3); the
in-process compile path never calls `cmas` (it uses the integrated emitter).

### 3.8 `cmas` invariants

1. **Asm-path equivalence (01 §10.4):** integrated emit ≡ `-S` + `cmas`,
   byte-for-byte.
2. **Round-trip stability:** `cmas` output, disassembled by `cmobjdump` (08) and
   re-assembled, is byte-identical.
3. **Determinism:** symbol/reloc tables sorted by stable key; no input-order or
   hash leakage.
4. **No silent ignores:** every unknown directive/mnemonic/operand is a located
   error.
5. **Convergent relaxation:** x86-64 branch relaxation terminates and is
   deterministic.

---

## 4. `cmld` — the linker (overview)

`cmld` consumes relocatable objects (CMO/ELF), archives (`.a`, thin or fat, from
`cmar` — 08), and shared objects (`.so`, ours or the system's), and produces one
output image: a **static executable**, a **dynamic executable**, or a **shared
object**. It is the `ld`/`lld` analogue. It is also the **LTO entry point** that
calls back into the optimizer (06) and the **linker-script** engine the kernel
requires.

### 4.1 High-level phase order

```
   inputs: objs, archives, .so, linker script, flags
     │
     ▼  (1) input resolution & archive selection
     │        - parse each input via libcm_object (08)
     │        - pull archive members that satisfy undefined symbols
     ▼  (2) symbol resolution  → global symbol table
     │        - one definition wins per rules (§6.2); record undefined→so
     ▼  (3) [if -flto] LTO: deserialize CMIR-in-object, call 06, get objects
     ▼  (4) section merging & layout
     │        - linker script OR default layout drives section→segment mapping
     ▼  (5) section GC  (--gc-sections): mark from roots, sweep unreached
     ▼  (6) [if dynamic] build dynamic machinery:
     │        .dynsym/.dynstr, .gnu.hash, PLT/GOT, .dynamic, .rela.*,
     │        version sections, TLS layout, DT_NEEDED list
     ▼  (7) relocation processing
     │        - apply static relocs; emit dynamic relocs for load-time
     ▼  (8) address assignment & final layout (segments, alignment, p_flags)
     ▼  (9) write image (libcm_object — 08)
     ▼ (10) image verifier (08) — hard error on malformed image
     │
     ▼  « a.out »  (atomic rename)
```

The remainder of §5–§7 details the load-bearing parts. Byte layout of every
section named here is 08's; `cmld` decides **contents and order**, 08 encodes
**bytes**.

---

## 5. `cmld` — static linking (first and complete)

Static linking is the first slice and must be **complete and correct before any
dynamic work**. Its pieces:

### 5.1 Input resolution and archive semantics

- Inputs are processed **left to right**; this order is semantically significant
  for archives (traditional `ld` rule): an archive member is pulled in **only if,
  at the point the archive is encountered, it defines a currently-undefined
  symbol**. `--start-group`/`--end-group` (and `-(`/`-)`) re-scan a set of
  archives to a fixpoint for mutual references.
- `--whole-archive` / `--no-whole-archive` force/limit member inclusion.
- Thin archives (08) reference member objects by path; `cmld` reads them
  transparently through `libcm_object`.

### 5.2 Symbol resolution rules

The global symbol table maps name → best definition. Resolution precedence
(`DECISIONS.md` requires gcc/clang interop, so these match SysV/ELF conventions):

1. A **strong (global) definition** wins; **two strong definitions** of the same
   symbol is a **multiple-definition error** (unless `--allow-multiple-definition`
   or `-z muldefs`).
2. A **weak definition** is overridden by any strong one; absent a strong one, the
   weak definition is used.
3. An **undefined** strong reference with no definition is an **unresolved-symbol
   error** for executables (for shared objects, may be left to load-time unless
   `-z defs`/`--no-undefined`).
4. **Common symbols** (tentative) are merged: the largest size wins; a strong
   definition subsumes commons.
5. Symbol **visibility** (default/hidden/protected/internal) constrains what is
   exported to `.dynsym` (§6) and whether a reference can be preempted.

Resolution is **deterministic**: the table is keyed and iterated by stable sort,
and "first wins" ties (where order matters) follow the documented left-to-right
input order, not hash order.

### 5.3 Default section → segment layout

Absent a linker script, `cmld` uses a built-in default layout (semantic; exact
addresses/alignments per target/ABI in 07/08):

```
   PT_LOAD (R-X) : .init .text .fini .rodata .eh_frame .eh_frame_hdr
   PT_LOAD (RW-) : .init_array .fini_array .data .data.rel.ro .got [.got.plt]
   PT_LOAD (RW-, .bss is NOBITS, occupies memsz only) : .bss
   PT_TLS        : .tdata .tbss          (§7 TLS)
   PT_GNU_STACK  : (non-exec stack flag)
   PT_GNU_RELRO  : .data.rel.ro .got [+ .got.plt if -z now]   (hardening)
   [dynamic only] PT_DYNAMIC, PT_INTERP
```

`.init_array`/`.fini_array` ordering and the `crt*` glue from `cmrt` (10) bracket
user constructors/destructors; `cmld` concatenates priority-sorted arrays
deterministically.

### 5.4 Relocation processing (static)

For a static executable, **all** relocations are resolved at link time to final
absolute/relative values and patched into section bytes; **no dynamic relocations
remain** (except where `-pie`/`-static-pie` is requested, which needs `R_*_RELATIVE`
relocs applied by a minimal self-relocator in `cmrt`/`cmld.so` — see §7 and 10).

`cmld` dispatches each relocation by its semantic kind (08 owns the numeric type
and the exact arithmetic). Categories `cmld` must handle for the first slice:

| Category | x86-64 examples | arm64 examples | Meaning |
|----------|-----------------|----------------|---------|
| Absolute | `64`, `32`, `32S` | `ABS64`, `ABS32` | `S + A` |
| PC-relative | `PC32`, `PLT32` | `PREL32`, `CALL26`, `JUMP26` | `S + A − P` |
| GOT-relative | `GOTPCREL`, `GOTOFF` | `ADR_GOT_PAGE`, `LD64_GOT_LO12` | via GOT slot |
| TLS | `TLSGD`, `TLSLD`, `GOTTPOFF`, `TPOFF32` | `TLSDESC*`, `TLSLE_*`, `TLSIE_*` | §7 |
| PLT/branch | `PLT32` | `CALL26` (→ veneer) | via PLT (§6.6) |

Out-of-range relocations are **hard, located errors** naming the symbol, the
relocation, and the overflow — never silently truncated.

### 5.5 Section garbage collection (`--gc-sections`)

`cmld` supports dead-section elimination:

1. Compilation must place functions/data in **distinct sections**
   (`-ffunction-sections`/`-fdata-sections`, emitted by 07) so GC is granular.
2. **Roots**: the entry point (`_start`/`-e`), exported dynamic symbols,
   `KEEP()`-marked sections in the linker script, `.init_array`/`.fini_array`,
   sections marked `SHF_GNU_RETAIN` / `[[gnu::retain]]`, and anything reachable
   from a root via a relocation edge.
3. **Mark**: BFS/DFS over the section reachability graph (section → symbols it
   references → defining sections).
4. **Sweep**: unreached sections are dropped; their symbols and relocations
   vanish from the output.
5. `--print-gc-sections` lists what was removed (introspection, lead axis).

GC must be **deterministic** (worklist seeded and ordered by stable key) and
**conservative w.r.t. roots** — never drop a `KEEP`/retained section.

### 5.6 Linker scripts (REQUIRED for the kernel)

The kernel cannot be linked without a custom linker script (`vmlinux.lds`). `cmld`
ships a **GNU-`ld`-script-compatible** engine sufficient for kernel and embedded
use. Required language coverage:

- **`SECTIONS { … }`** with output-section descriptions, input-section patterns
  with wildcards and sort (`*(.text .text.*)`, `SORT_BY_NAME`,
  `SORT_BY_ALIGNMENT`), and explicit address (`. = 0xffffffff80000000;`).
- **The location counter `.`** with assignment and arithmetic (`. = ALIGN(4096);`,
  `. += SIZE;`).
- **Symbol assignments** producing linker-defined symbols
  (`_etext = .;`, `__bss_start = .;`, `PROVIDE(sym = …)`,
  `PROVIDE_HIDDEN`, `HIDDEN`).
- **`MEMORY { … }`** regions (embedded), `REGION_ALIAS`.
- **`PHDRS { … }`** explicit program-header definitions and `:phdr` section
  assignment (the kernel uses these).
- **`ENTRY(sym)`**, **`OUTPUT_FORMAT`**, **`OUTPUT_ARCH`**, **`TARGET`**.
- **`KEEP(…)`** (GC root anchoring — §5.5), **`ASSERT(cond, msg)`**,
  **`ALIGN`/`ADDR`/`LOADADDR`/`SIZEOF`/`MIN`/`MAX`** builtin functions.
- **`AT(lma)` / `AT>region`** (load-address ≠ virtual-address — kernel decompressor,
  embedded ROM→RAM copy).
- **`INCLUDE`**, **`INPUT`/`GROUP`**, **`OVERLAY`** (later).

The linker-script parser is a separate front-end inside `cmld` with its own
located diagnostics. A script **overrides** the default layout (§5.3) entirely
for the sections it names; un-named input sections follow orphan-placement rules
(GNU-`ld`-compatible: placed by attributes after the most similar named section),
which must be **deterministic and documented**.

> The full linker-script grammar is large; this doc fixes the **required subset
> and semantics**. The exact orphan-placement algorithm and the complete builtin
> function list are an implementation appendix to be co-developed with the kernel
> milestone (12-roadmap.md). See Open question §11-Q2.

### 5.7 `cmld` public surface (sketch)

```c
// libcm_ld.h — ILLUSTRATIVE C23 sketch.

typedef enum cm_link_kind {
    CM_LINK_STATIC_EXE = 0,   // first slice: no dynamic relocs
    CM_LINK_STATIC_PIE,       // PIE, RELATIVE relocs self-applied
    CM_LINK_DYNAMIC_EXE,      // PT_INTERP=cmld.so, PLT/GOT, DT_NEEDED
    CM_LINK_SHARED,           // -shared → .so
    CM_LINK_RELOCATABLE,      // -r → merged .o (partial link)
} cm_link_kind;

typedef struct cm_ld_options {
    const char  **inputs;          // objs, .a, .so, in left-to-right order
    size_t        n_inputs;
    const char   *output_path;     // required
    cm_link_kind  kind;
    cm_target_id  target;
    cm_obj_format format;          // CMO | ELF
    const char   *linker_script;   // nullable; overrides default layout
    const char   *entry;           // -e; default _start
    bool          gc_sections;     // --gc-sections
    bool          lto;             // -flto: invoke 06 over CMIR-in-object
    bool          relro, now;      // hardening: PT_GNU_RELRO, -z now
    const char  **needed;          // explicit DT_NEEDED / -l libs
    const char   *dynamic_linker;  // PT_INTERP; default cmld.so path
    const char  **rpath;           // DT_RPATH/DT_RUNPATH
    bool          strip, emit_json_diag;
    // SOURCE_DATE_EPOCH honored; no timestamps emitted regardless.
} cm_ld_options;

// Returns CM_OK on success; a CM_ERR_* status on error (diagnostics already
// emitted). Uses the universal cm_status convention (02 §5.1); main maps it to
// the shared exit-code table (02 §5.3).
cm_status cm_ld_link(const cm_ld_options *opts, cm_diag_sink *diags);
```

The `cmld` binary parses a **GNU-`ld`-compatible argv** (so the driver and
existing build systems can call it as a drop-in) onto `cm_ld_options`.

---

## 6. `cmld` — dynamic output (after static is solid)

Dynamic support is added **on top of** the working static linker. It produces
dynamic executables and shared objects and emits the metadata `cmld.so` consumes.

### 6.1 The dynamic section

A dynamic image carries `PT_DYNAMIC` → `.dynamic`, an array of tagged entries
(`DT_*`) the loader reads. `cmld` populates at minimum:

- `DT_NEEDED` (one per dependency `.so`, in deterministic order),
- `DT_STRTAB`/`DT_SYMTAB`/`DT_STRSZ`/`DT_SYMENT` (dynamic string/symbol tables),
- `DT_GNU_HASH` (symbol lookup acceleration — §6.3),
- `DT_RELA`/`DT_RELASZ`/`DT_RELAENT` and `DT_JMPREL`/`DT_PLTRELSZ`/`DT_PLTGOT`
  (relocations),
- `DT_INIT`/`DT_FINI`, `DT_INIT_ARRAY`/`DT_FINI_ARRAY` (+ sizes),
- `DT_FLAGS`/`DT_FLAGS_1` (`DF_BIND_NOW`, `DF_1_PIE`, `DF_1_NOW`, …),
- `DT_RPATH`/`DT_RUNPATH`, `DT_SONAME` (for `.so`),
- version tags (`DT_VERSYM`/`DT_VERDEF`/`DT_VERNEED` — §6.4),
- TLS tags as needed (§7).

### 6.2 GOT and PLT

- **GOT (Global Offset Table)** — indirection slots for data/function addresses
  resolved at load time. `cmld` allocates a `.got` slot per externally-referenced
  symbol that needs one and emits a corresponding dynamic relocation
  (`GLOB_DAT` for data, `JUMP_SLOT` for PLT entries) or applies a `RELATIVE`
  reloc for local PIE-relative refs.
- **PLT (Procedure Linkage Table)** — call stubs for external functions. The
  default is **lazy binding**: the first call to an external function jumps
  through a PLT stub that calls the loader's resolver (`cmld.so` §8.4), which
  resolves the symbol, patches the GOT slot, and tail-calls the target;
  subsequent calls go direct. `-z now` / `DF_BIND_NOW` forces **eager** binding
  (all PLT/GOT resolved at load, then RELRO-protected).
- The PLT/GOT stub encodings are **target-specific** (x86-64 vs arm64) and their
  bytes are 08's; `cmld` decides slot counts, ordering (stable), and the
  reloc/stub pairing.

```
   call printf@PLT
        │
        ▼
   PLT[printf] ──(first call)──► push reloc index; jmp PLT[0] ──► cmld.so resolver
        │                                                              │
        │◄──────────────── patches GOT[printf] = &printf ◄─────────────┘
        ▼
   (subsequent calls)  jmp *GOT[printf]   ── direct
```

### 6.3 Dynamic symbol table and hashing

`.dynsym`/`.dynstr` hold exported and imported symbols. Lookup is accelerated by
**`.gnu.hash`** (the modern, faster-than-SysV-hash scheme). `cmld` builds the
hash table **deterministically** (bucket assignment is a pure function of the
symbol set and a fixed bucket count formula — no randomization). It may also emit
the legacy `.hash` (`DT_HASH`) for maximal compatibility, behind a flag.

### 6.4 Symbol versioning

For glibc/system interop and stable ABIs, `cmld` supports **symbol versioning**:

- **Version definitions** (`.symver`, version scripts — `--version-script`)
  produce `.gnu.version_d` (`VERDEF`) and `.gnu.version` (`VERSYM`) for symbols
  this object defines, with `name@VERSION` (default) and `name@@VERSION` (the one
  unversioned references bind to).
- **Version needs** produce `.gnu.version_r` (`VERNEED`) recording which versions
  of which `DT_NEEDED` libraries are required.
- A **version script** also controls global/local symbol scope (`global:`/`local:`
  with patterns) — the primary mechanism for limiting a `.so`'s exported surface,
  used pervasively by glibc and required to mirror its ABI.

`cmld.so` (§8.4) must honor versions during resolution: a versioned reference
binds only to a matching versioned definition.

### 6.5 LTO entry point (calling back into 06)

When `-flto` is set, some inputs carry **CMIR-in-object** (a CMO container holding
serialized CMIR, 01 §6, 05/08) instead of (or beside) machine code. `cmld`:

1. During input resolution (§4.1 step 3), detects CMIR-bearing objects via
   `libcm_object` and deserializes their CMIR via `libcm_ir` (05).
2. Performs **symbol resolution across the whole program first** (so the optimizer
   knows which symbols are externally visible / can be internalized).
3. Hands the merged CMIR module set plus the resolution result to the
   **optimizer's LTO entry point (owned by 06)** — `cmld` does **not** contain
   optimization passes; it provides the cross-module symbol-resolution oracle and
   receives back optimized, code-generated objects.
4. Feeds the resulting objects back into the normal layout/reloc/emit phases
   (§4.1 steps 4–9).

```c
// Illustrative seam — the real signature lives in 06.
typedef struct cm_lto_plan {
    cm_module      **modules;     // deserialized CMIR (libcm_ir, 05)
    size_t           n_modules;
    cm_symbol_res   *resolution;  // cmld's whole-program resolution result
    cm_target_id     target;
    cm_opt_level     olevel;      // -O at link (LTO recompile level)
} cm_lto_plan;

// Implemented in the optimizer (06 §12.2, which owns this signature). cmld calls
// it; cmld owns neither passes nor codegen. Returns the canonical cm_status
// (02 §5.1); out_objs are folded back into layout.
cm_status cm_lto_run(const cm_lto_plan *plan, cm_objbuf ***out_objs,
                     size_t *out_n, cm_diag_sink *diags);
```

The CMIR verifier (05) runs at this link-time boundary too: malformed
CMIR-in-object is a hard error / ICE, never linked through (01 §11).

> Whether `-flto` objects destined for an ELF link carry CMIR in a CMO wrapper,
> an ELF section, or a fat object is 01-OQ2, owned by 06/08. `cmld`'s seam is the
> same regardless. See §11.

### 6.6 Veneers / range extension

arm64 direct branches (`CALL26`/`JUMP26`) reach only `±128 MiB`. When a call
crosses that range (large images, kernel), `cmld` synthesizes **veneers** (long-
branch thunks) and redirects the branch through them. x86-64's `PC32` PLT calls
have a similar `±2 GiB` limit handled via the PLT/large-code-model path. Veneer
insertion changes layout, so it iterates with address assignment to a fixpoint —
**deterministic and convergent**, like `cmas` relaxation (§3.5).

### 6.7 `cmld` invariants

1. **Static completeness first:** a correct static executable is producible before
   any dynamic code exists (`DECISIONS.md` §Targets static-first).
2. **External compatibility:** our ELF dynamic images run under the **system**
   loader; our `cmld.so` loads **system** `.so`s; our `.so`s load under the
   system loader (`DECISIONS.md` §Dual-format). This is a hard interop invariant,
   CI-checked against gcc/clang-produced inputs.
3. **Determinism:** every emitted table (dynsym, hash, reloc, version, PLT/GOT
   slot order) is sorted by a stable key; no addresses/timestamps; veneer/relax
   fixpoints converge identically run-to-run.
4. **No silent unresolved symbols** in executables (unless explicitly allowed).
5. **RELRO honored:** with `-z relro`/`-z now`, the GOT/`.data.rel.ro` are placed
   in `PT_GNU_RELRO` and marked read-only post-relocation.

---

## 7. TLS (thread-local storage) — linker + loader split

TLS spans `cmld` (layout, relocs, dynamic tags) and `cmld.so` (per-thread setup).
The C-side ABI (`_Thread_local`, the TLS register, `__tls_get_addr`) is 10's.

**`cmld` responsibilities:**
- Lay out `.tdata` (initialized TLS) and `.tbss` (zero TLS) into the **TLS
  template** described by `PT_TLS` (size, alignment, file image).
- Choose the **TLS access model** per relocation, lowering general-dynamic /
  local-dynamic / initial-exec / local-exec sequences (the four SysV TLS models;
  arm64 uses TLSDESC). Relax to a tighter model where provably possible
  (GD→IE→LE) — deterministically.
- Emit TLS dynamic relocations (`DTPMOD`, `DTPOFF`, `TPOFF`) and the GOT slots /
  `__tls_get_addr` calls the model requires.

**`cmld.so` responsibilities** (§8.3):
- Build the per-thread **TCB / DTV** (thread-control-block / dynamic-thread-vector)
  at thread creation and at `dlopen` of a TLS-bearing module.
- Implement `__tls_get_addr` (x86-64) / TLSDESC resolvers (arm64) for
  general/local-dynamic access.
- Allocate static-TLS blocks for initial-exec at load and dynamic blocks lazily.

The **static-TLS surplus** (the reserve for initial-exec in `dlopen`'d modules) is
a fixed, documented quantity so behavior is deterministic.

---

## 8. `cmld.so` — the dynamic loader / runtime linker

`cmld.so` is the program interpreter (`PT_INTERP`) for our dynamic executables.
It maps the image and its dependencies, relocates them, sets up TLS, runs
initializers, and stays resident to service lazy binding, `dlopen`/`dlsym`, and
`dlclose`. It is the `ld.so` / `dyld` analogue.

### 8.1 The bootstrap constraint (defines its whole design)

`cmld.so` runs **before libc is initialized** and **must relocate itself** before
it can call most of its own functions. Consequences:

- **No `cmlibc`, no `libcm_support` arenas, no diagnostics engine, no `malloc`.**
  `cmld.so` is built `-ffreestanding`-style against direct **syscalls** (the musl/
  syscall model — `DECISIONS.md` §Host/dev/CI: Alpine/musl is the reference).
- It uses a **self-contained mini allocator** (mmap-backed bump/region) for its
  own bookkeeping.
- Its first act (`_dl_start`/`_start`) is **self-relocation**: walk its own
  `RELATIVE` relocations using only PC-relative access, before any global is
  touched.
- It links a **tiny read-only subset of `libcm_object`** (ELF dynamic-metadata
  parsing only — no writing, no allocation beyond mmap). This subset is a
  documented, separately-tested slice of 08.

These constraints make `cmld.so` the one component in the whole toolchain that
does **not** link the normal substrate (§2); it is the exception, called out in
01 §2.3's "every binary links `libcm_support`" by design.

### 8.2 Load-time sequence

```
   kernel maps the exe + PT_INTERP (cmld.so), jumps to cmld.so entry
     │
     ▼ (1) self-relocate cmld.so (apply own RELATIVE relocs, PC-relative only)
     ▼ (2) read auxv (AT_PHDR, AT_PHENT, AT_PHNUM, AT_ENTRY, AT_RANDOM, …)
     ▼ (3) build the link map from the main exe's PT_DYNAMIC
     ▼ (4) dependency resolution: BFS over DT_NEEDED
     │        - search order: DT_RPATH(legacy) → LD_LIBRARY_PATH → DT_RUNPATH
     │          → /etc/ld.so.cache analogue → default paths
     │        - load each .so via mmap of its PT_LOAD segments
     ▼ (5) relocation: for each object in reverse-dependency order,
     │        - apply RELATIVE, GLOB_DAT, JUMP_SLOT(if -z now), COPY relocs
     │        - symbol lookup across the global scope (§8.4), version-aware (§6.4)
     ▼ (6) TLS setup: build initial DTV, allocate static-TLS, run TLSDESC init
     ▼ (7) set up lazy-binding hook (GOT[1]/GOT[2] = resolver + link-map)
     ▼ (8) run init: DT_INIT then DT_INIT_ARRAY, dependency order (deps first)
     ▼ (9) transfer control to the program entry (_start in cmrt → main, 10)
```

Termination runs `DT_FINI_ARRAY` then `DT_FINI` in reverse order, via the
`__cxa_atexit`/`atexit` machinery in libc (10) calling back through registered
fini.

### 8.3 TLS at runtime

As in §7: `cmld.so` constructs the **TCB** and **DTV** for the initial thread at
load and provides `__tls_get_addr` / TLSDESC resolvers. libc's thread-creation
path (10) calls into `cmld.so` to allocate per-thread TLS blocks for new threads
and on `dlopen`.

### 8.4 Symbol lookup, scope, and lazy binding

- **Global lookup scope:** the main executable first, then its dependencies in
  **breadth-first DT_NEEDED order** (the standard ELF global-scope order). This
  order is **fixed and deterministic**; preemption follows visibility (default
  symbols are preemptible, protected/hidden are not).
- **Versioned lookup:** a versioned reference binds only to a matching
  `VERDEF` (§6.4); an unversioned reference binds to the `@@`-default version.
- **Lazy binding (default):** PLT calls trampoline into `_dl_runtime_resolve`,
  which looks up the symbol, patches `GOT[n]`, and tail-calls the target. The
  resolver is reentrancy-safe and **must produce the same binding** as eager
  resolution would (determinism of observable behavior — §2).
- **Eager binding (`-z now`/`DF_BIND_NOW`):** all PLT slots resolved at load;
  GOT then RELRO-protected.

### 8.5 `dlopen` / `dlsym` / `dlclose` (backing libc's `<dlfcn.h>`)

`cmld.so` exports the runtime entry points that `cmlibc`'s `dlfcn` veneer (10)
forwards to:

```c
// Internal loader API surfaced to libc's <dlfcn.h>. Names illustrative.
void  *cm_dl_open (const char *path, int mode);   // RTLD_LAZY|NOW|GLOBAL|LOCAL
void  *cm_dl_sym  (void *handle, const char *sym);// + RTLD_DEFAULT/RTLD_NEXT
int    cm_dl_close(void *handle);
int    cm_dl_addr (const void *addr, cm_dl_info *info);  // dladdr
const char *cm_dl_error(void);                    // thread-local error string
```

- `dlopen` runs the **full §8.2 sequence (4)–(8)** for the newly-loaded subtree:
  map, resolve deps, relocate, TLS-register, run that subtree's init_array.
- `dlsym` performs scoped lookup (handle-local, global, or `RTLD_NEXT`/`DEFAULT`).
- `dlclose` runs fini, unmaps when the reference count hits zero, and updates the
  link map and DTVs. (Unloading is conservative; like glibc, modules with
  unresolved TLS or registered destructors may be retained.)
- These are the **only** `cmld.so` entry points that may allocate via its mini
  allocator after startup; they remain async-signal-unsafe (documented, as in
  every libc).

### 8.6 `cmld.so` invariants

1. **No reliance on libc / arenas / diagnostics engine.** Freestanding + syscalls
   only; self-relocates before first global access.
2. **Deterministic bind order;** lazy and eager binding produce identical
   observable results.
3. **Interop:** loads **system** `.so`s and is itself a valid ELF interpreter the
   kernel will exec (`DECISIONS.md` §Dual-format external-compat).
4. **Honors versioning and visibility** during resolution (§6.4, §8.4).
5. **No nondeterministic randomization** in lookup structure (the *security*
   ASLR comes from the kernel/PIE, not from loader data-structure ordering).

---

## 9. System `as`/`ld` scaffolding and the self-contained gate

Per `DECISIONS.md` §"Bootstrap / dependency floor" and 01 §8, during bring-up
`cmcc` may emit `-S` text and shell out to the **system `as`/`ld`** so it can
produce runnable binaries before `cmas`/`cmld` exist.

### 9.1 The scaffold contract (already designed-for)

The scaffold sits **behind the identical sub-tool argv contract** of 01 §7.3:
files + exit status + structured diagnostics, never shared state. The driver
swaps `cmas → as` and `cmld → ld` by configuration; **no other code knows**
(invariant 01 §10.7, "scaffold transparency"). Because the seam is
format-agnostic, the early-bring-up scaffold may even be clang/LLVM's Mach-O
tools on the current macOS checkout before a Linux box exists (01 §8, 01-OQ3) —
though the **first target slice remains Linux/x86-64/ELF**.

### 9.2 What "self-contained" means

The toolchain is **self-contained** when **no system `as`, `ld`, or `ld.so`** is
invoked anywhere in the build, test, bootstrap, or run of a `cm`-produced binary —
i.e. `cmas`, `cmld`, and `cmld.so` fully replace them for the supported slice.

### 9.3 The removal gate (proposed; 12-roadmap.md owns the ledger)

Removal of each scaffold is **staged by capability**, gated on differential
correctness, not a date:

1. **`as` scaffold removed** when `cmas` can assemble:
   - the entire `cmcc -S` corpus for the slice with **byte-identical objects** to
     the integrated emitter (asm-path-equivalence, 01 §10.4), **and**
   - a hand-asm conformance corpus (kernel-style directives, both x86-64 syntaxes,
     arm64), all passing the object verifier (08).
   At this gate the driver stops offering `--use-system-as`.

2. **`ld` scaffold removed (static)** when `cmld` can link the **static** slice:
   - link `cmrt` + `cmlibc` + user objects into a working static ELF executable,
   - pass the static link conformance suite and `--gc-sections`/linker-script
     tests, **and**
   - re-pass the slice corpora (`vertical-42` and the M5 corpora) using
     `cmas` + `cmld` with **zero system `as`/`ld`**.
   This is the **scaffold-removal (static) gate**: a *precondition* of the
   later self-host gate, but not itself the `stage2 ≡ stage3` event.

3. **`ld`/`ld.so` scaffold removed (dynamic)** when `cmld` emits dynamic images
   and `cmld.so` loads them: a dynamic executable + `.so` set builds, loads under
   `cmld.so`, resolves/relocates/lazy-binds/TLS-inits correctly, passes the
   dynamic + `dlopen` conformance suite, and interoperates with **system** `.so`s
   (external-compat).

These are **two separate gates**, and `12-roadmap.md` owns their numbering:
gate (2) above is the **scaffold-removal (static) gate** — `cmas` + `cmld` (+
`cmar`) replace system `as`/`ld` and the slice corpora re-pass — and is a
**precondition** of the distinct **self-host gate**, at which the **static**
3-stage bootstrap reaches `stage2 ≡ stage3` bit-identical (`DECISIONS.md`
§Bootstrap, §Honest scope) using only our tools. The self-host gate is one
milestone *later* than scaffold removal, not the same event. Dynamic
self-sufficiency (3) and the kernel build (linker scripts §5.6, far-horizon
capstone) follow. The precise milestone numbers (M-…) live in
**12-roadmap.md**; this doc fixes only the **capability conditions** each gate
tests.

```
   bring-up ──────────────► gate (1) ─────► gate (2) ──────────► gate (3) ─────► capstone
   cmcc -S +                cmas replaces    cmld replaces        cmld.so          kernel
   system as/ld             system as        system ld (static);  replaces         (linker
                                             stage2≡stage3 =      system ld.so;    scripts,
                                             SELF-HOST GATE       dynamic+dlopen   per-arch ABI)
```

---

## 10. Failure modes

Per the global posture (01 §11): **fail loud and located; never silently
miscompile/mislink.** A verifier trip on *our* output is an ICE (our bug); a
malformed *user* input is a normal diagnostic. The two are never confused.

| Failure | Tool | Where caught | Response |
|---------|------|--------------|----------|
| Unknown directive / mnemonic / operand | `cmas` | parser/encoder | located error naming it; no silent skip |
| Operand out of encodable range | `cmas` | encoder | located error (value, instruction) |
| `-S` output `cmas` can't parse | `cmas` | parser | **ICE-class** — printer/assembler disagree (01 §11) |
| Branch relaxation non-convergent | `cmas` | relax loop | internal error w/ iteration dump (bug) |
| Multiple strong definitions | `cmld` | symbol resolution | error listing both defining objects (unless allowed) |
| Unresolved symbol (exe) | `cmld` | symbol resolution | error listing the symbol and referencing objects |
| Relocation overflow / unencodable | `cmld` | reloc processing | located error (symbol, reloc kind, overflow) |
| Linker-script syntax/semantic error | `cmld` | LDS front-end | located error with script line/column |
| `KEEP`/retained section GC'd | `cmld` | GC mark | impossible-by-construction; assert is an ICE |
| Malformed CMIR-in-object (LTO) | `cmld` | CMIR verifier (05) | **ICE** — never link through (01 §11) |
| Output image fails verifier | `cmld` | image verifier (08) | hard error; atomic-rename prevents partial output |
| Missing dependency `.so` | `cmld.so` | dep resolution | loader abort with the missing soname + search path tried |
| Unresolved symbol at load (eager) | `cmld.so` | relocation | abort naming the symbol and the object |
| Version mismatch at load | `cmld.so` | versioned lookup | abort naming symbol@version required vs found |
| Self-relocation failure | `cmld.so` | bootstrap | hard fault — loader cannot proceed (catastrophic) |
| `dlopen` of missing/incompatible module | `cmld.so` | `cm_dl_open` | return `NULL`; `dlerror()` set (not abort — library API contract) |
| System scaffold missing/failing | driver | 01 §8 | clear "scaffold unavailable/failed" naming the system tool + argv |

`cmld.so` cannot use the diagnostics engine (§8.1); its errors are minimal
syscall-`write` messages to fd 2 plus a nonzero exit / abort — the one place in
the toolchain where the rich diagnostics spine (03) is unavailable, by necessity.

---

## 11. Testing approach (this component's scope)

Detailed strategy and CI wiring are in **11-build-and-test.md**; here is what
*this* doc owns. All tests run on the first slice (Linux/x86-64/ELF) with arm64
coverage as the abstraction matures; QEMU modes per `DECISIONS.md` §Host/dev/CI
(`qemu-user` for single-binary differential runs, full Alpine VM for bootstrap/
kernel).

**`cmas`:**
- **Asm-path equivalence (the headline test, 01 §10.4):** for a large TU corpus,
  assert `cmcc -c` object ≡ `cmcc -S` + `cmas` object, byte-for-byte, per target.
- **Round-trip:** `cmas` object → `cmobjdump` disasm → `cmas` → byte-identical.
- **Directive conformance:** a hand-asm suite covering every directive in §3.3,
  both x86-64 syntaxes and arm64.
- **Differential:** assemble the same `.s` with system `as`, compare semantically
  (objects need not be byte-identical to `as`, but must be functionally
  equivalent — same symbols/relocs/section contents) on a curated corpus.
- **Relaxation determinism/convergence:** adversarial near/short-branch inputs.
- **Fuzzing:** structure-aware fuzz of the asm grammar; every crash → a test.

**`cmld`:**
- **Static link suite:** link `cmrt`+`cmlibc`+user objects → working static ELF;
  run under `qemu-user`.
- **Symbol resolution:** strong/weak/common/multiple-def/undefined matrices.
- **`--gc-sections`:** assert dead sections removed, roots/`KEEP`/retained kept;
  `--print-gc-sections` golden output.
- **Linker scripts:** a suite from trivial to a `vmlinux.lds`-shaped script
  (custom addresses, `PHDRS`, `AT`, `KEEP`, `ASSERT`, `PROVIDE`); golden layouts.
- **External compat:** link our ELF objects with **gcc/clang-produced** objects
  and against **system `.so`s**; resulting binary runs (`DECISIONS.md`
  §Dual-format).
- **Dynamic:** build dynamic exe + `.so`; verify `.dynamic`/PLT/GOT/versioning via
  `cmreadelf` golden (08); run under **system loader** and under **`cmld.so`**,
  same result.
- **LTO seam:** `-flto` over CMIR-in-object invokes 06 and produces a correct
  image; CMIR verifier runs at the link boundary.
- **Determinism:** every emitted image hashed across two runs / two machines must
  match; veneer/relax fixpoints reproduce identically.

**`cmld.so`:**
- **Load + run:** dynamic exe loads, relocates, lazy-binds, runs `init_array`,
  reaches `main`, returns correctly.
- **TLS:** initial-exec / general-dynamic / local-dynamic access across the main
  exe and `dlopen`'d modules, multi-threaded.
- **`dlopen`/`dlsym`/`dlclose`/`dladdr`:** including `RTLD_NEXT`/`RTLD_DEFAULT`,
  `RTLD_LAZY` vs `RTLD_NOW`, ref-counting, `dlerror`.
- **Interop:** `cmld.so` loads **system** `.so`s; our `.so`s load under the
  **system** loader.
- **Bind-order determinism:** lazy vs eager produce identical observable behavior.
- **Self-relocation:** exercised on every load (it is step 1 of every run).

**Cross-tool seam tests (shared with 01 §12):**
- **Scaffold-swap (01 §10.7):** full pipeline twice — once with `cmas`/`cmld`,
  once with system `as`/`ld` — both yield a working binary.
- **Self-host gate (§9.3 gate 2):** the static 3-stage bootstrap reaches
  `stage2 ≡ stage3` bit-identical using `cmas`+`cmld` with zero system tools
  (the global determinism capstone, `DECISIONS.md` §Bootstrap; 11/12).

---

## 12. Cross-references

- `DECISIONS.md` — source of truth: static-first/dynamic-later, ELF-first, dual
  format, determinism, bootstrap chain, scaffold removal, kernel as capstone.
- `01-architecture.md` — pipeline position, sub-tool argv contract (§7.3),
  scaffold transparency (§8), asm-path equivalence (§4, §10.4), open questions
  inherited here (OQ2, OQ3, OQ4).
- `05-cmir.md` — CMIR model + verifier used at the `cmld` LTO boundary (§6.5).
- `06-optimizer.md` — owns `cm_lto_run`; `cmld` only provides the resolution
  oracle and re-folds results (§6.5).
- `07-backend.md` — co-owns the `-S` asm grammar `cmas` must accept (§3.1);
  emits `-ffunction-sections`/`-fdata-sections` for GC (§5.5); ABI/CFI/DWARF rows.
- `08-formats-binutils.md` — **all byte-level format detail**: ELF/CMO layout,
  relocation type numbers and arithmetic, section/symbol/archive encoding, the
  `libcm_object` API, PLT/GOT/dynamic-table bytes, the image/object/archive
  verifiers, the read-only loader subset (§8.1). This doc defers every concrete
  byte to 08.
- `10-libc-runtime.md` — `cmrt` `crt*`/self-relocator/unwinder, `cmlibc`'s
  `<dlfcn.h>` veneer over `cmld.so` (§8.5), the TLS C-ABI and thread creation
  (§7, §8.3).
- `11-build-and-test.md` — CI wiring of §11, QEMU modes, determinism/bootstrap
  gates.
- `12-roadmap.md` — owns the milestone ledger; §9.3 here fixes the **capability
  conditions** of each scaffold-removal gate, 12 numbers them.

---

## Open questions

> **RESOLVED.** Every item below is adjudicated with a binding ruling in [`13-resolutions.md`](13-resolutions.md). The text is retained for rationale/traceability; where an item says "needs a decision / confirm / needs owner," read it as **decided in `13`** — consult that doc for the ruling.

These are tensions or under-specified points surfaced by this doc. None
contradicts `DECISIONS.md`; each needs an owner in a deeper doc.

1. **(inherited 01-OQ2) LTO transport for ELF-destined links.** Whether `-flto`
   objects carry CMIR in a CMO wrapper, an ELF section, or a fat object affects
   how `cmld` *detects and demultiplexes* CMIR vs machine code during input
   resolution (§6.5). The seam (`libcm_ir` ↔ `libcm_object`) is invariant, but
   `cmld`'s input classifier needs the concrete carrier pinned by 06/08.

2. **Linker-script completeness vs the kernel.** §5.6 fixes a required subset, but
   the exact **orphan-section placement algorithm** and the **complete builtin
   function set** are large and kernel-driven. Proposed: co-develop the final
   grammar against the actual `vmlinux.lds` at the kernel capstone milestone (12),
   keeping the documented subset as the contract until then. Owner: this doc +
   12-roadmap.md.

3. **(inherited 01-OQ1) Default object format for `cmld` inputs.** 01 leaves
   "CMO vs ELF default for ordinary `cmcc -c`" to 08/09. For `cmld` specifically:
   a static link of **all-CMO** inputs is the clean fast path, but external-compat
   links (gcc/clang objects, system `.a`/`.so`) are necessarily ELF. `cmld` must
   accept **mixed** CMO+ELF input sets in one link (different inputs, different
   formats, one output format). This doc **assumes mixed-input linking is
   supported and the output format is chosen by flag/target**; 08 must confirm the
   `libcm_object` interface presents CMO and ELF inputs uniformly enough that
   `cmld`'s resolver/relocator are format-agnostic above the read layer.

4. **(inherited 01-OQ4) Structured-diagnostic stream for sub-tools.** `cmas`/`cmld`
   honor 01 §7.3 (structured diagnostics on a known stream) but `cmld.so` **cannot**
   (no diagnostics engine, §8.1) — it writes minimal syscall messages to fd 2.
   This is a deliberate, documented exception; 03/11 should acknowledge that the
   rich diagnostics spine does not extend into the runtime loader, and decide
   whether `cmas`/`cmld` use JSON-on-fd vs stderr-framing (does not affect
   `cmld.so`).

5. **`cmld.so`'s dependence on a slice of `libcm_object`.** §8.1 posits a tiny,
   no-malloc, read-only ELF-parsing subset of `libcm_object` usable in the
   pre-libc environment. Whether this is a compile-time-carved subset of the real
   library or a separate hand-written mini-parser is an 08/09 implementation
   decision with determinism and code-sharing implications. Proposed: a
   `CM_OBJECT_FREESTANDING` build mode of `libcm_object` exposing only the
   read-only dynamic-metadata path, sharing struct definitions with the full
   library to avoid drift. Owner: 08.
