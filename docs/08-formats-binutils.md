# 08 — Object Formats, `libcm_object`, and the binutils Suite

> **Status:** design (pre-implementation). No code exists yet; this document and its
> siblings `00`–`12` are the deliverable.
> **Authority:** Subordinate to `DECISIONS.md` (the locked decision brief). Where this
> document elaborates, it does so without contradicting the brief. Genuine tensions are
> flagged in [Open questions](#13-open-questions), never silently resolved.

This document owns the **byte-level object/archive format layer** of the `cm` toolchain.
It specifies:

1. **`libcm_object`** — the single in-memory model for objects, sections, symbols, and
   relocations, with **pluggable format backends**.
2. **CMO** — our in-house object/archive format: *self-compatible only*, designed clean.
   CMO also acts as the **CMIR-in-object container** for LTO (the serialization wire
   format is owned by `06-optimizer.md`; the *container framing* is owned here).
3. **ELF64** — full **read and write** with **exact external compatibility** (link with
   gcc/clang objects; precise x86-64 and arm64 relocation semantics). Mach-O and COFF/PE
   are scoped as later backends, sketched only.
4. **Archives** — the static `.a` and **thin** archive formats, and `cmar`'s
   archiver + ranlib (symbol-index) role.
5. The **binutils suite**: `cmnm`, `cmobjdump`, `cmobjcopy`, `cmreadelf`, `cmstrip`,
   `cmsize`, `cmstrings`, `cmaddr2line` — each **bimodal** (native CMO path + exact
   standard-format path) behind one `libcm_object` interface.
6. **Differential testing** of our binutils against LLVM/GNU binutils on identical bytes.

**Scope boundaries / deferrals.** This doc is consumed by:
- `07-backend.md` — the integrated object emitter writes through `libcm_object`'s
  *writer* API; `07` defers all relocation **encoding** and section/symbol **byte layout**
  here. `07` owns *which* relocations and sections it requests; *this* doc owns how they
  are emitted as bytes.
- `09-as-ld-loader.md` — `cmas` emits objects through this writer; `cmld` consumes objects
  and archives through this reader, and resolves relocations using the relocation **type
  table and addend semantics** defined here. `09` owns linking *policy* (symbol
  resolution, layout, relaxation, linker scripts, dynamic-section synthesis); `09` defers
  the *meaning and encoding* of each relocation type and the *parsing* of inputs here.
- `05-cmir.md` / `06-optimizer.md` — CMIR's textual/binary serialization is theirs; we
  only frame the bytes inside a CMO section (see [§3.6](#36-cmir-in-cmo-the-lto-container)).
- `02-support-and-determinism.md` — arenas, growable buffers, sorted containers,
  deterministic I/O, and `SOURCE_DATE_EPOCH` come from `libcm_support`; we restate the
  determinism obligations specific to byte emission but do not re-specify the primitives.
- `03-diagnostics.md` — all parse/verify failures route through the shared diagnostic
  engine; we define the **failure modes**, not the rendering.

---

## 1. Design goals and non-goals

### 1.1 Goals

- **One model, many formats.** A reader for any supported format produces the *same*
  in-memory `cm_obj` structure; a writer for any format consumes the same structure. Tools
  and the linker are written **once** against the model, not per-format.
- **Bimodality is invisible to callers.** Whether a file is CMO or ELF is detected by
  magic; the caller asks for "the object," not "the ELF object." Format-specific knobs are
  reachable through a narrow, typed escape hatch, never by leaking raw `Elf64_*` structs
  into tool logic.
- **Exact ELF compatibility.** Our ELF output is byte-plausible to `gcc`/`clang`/`lld`/GNU
  `ld`, and our reader accepts anything they emit (within the subset C toolchains use). The
  authority for "correct" is the **differential harness** ([§11](#11-differential-and-conformance-testing)),
  not our own intuition.
- **CMO is ideal, not legacy-bound.** Because no external tool reads CMO, it is fixed-size,
  little-endian, naturally aligned, versioned, and trivially `mmap`-parseable with O(1)
  table lookups and zero relocation-of-pointers on load.
- **Total determinism.** Same input → byte-identical output, always (`DECISIONS.md` §
  "Determinism contract"). No hash-order iteration, no timestamps, no addresses, no
  uninitialized padding. Every collection emitted in a defined sort order.
- **Verify at the boundary.** Reading produces a *verified* model or a hard error; writing
  runs a self-check before bytes leave the buffer. A malformed object is never silently
  half-loaded (`DECISIONS.md` lead axis: "verifier at every stage boundary").

### 1.2 Non-goals

- **No external compatibility for CMO.** We will not document CMO for third parties, will
  not promise cross-version on-disk stability beyond what our own LTO needs, and may bump
  its version freely (our tools refuse mismatched versions with a clear message).
- **Not a general BFD.** We support the formats and relocation types real C toolchains
  emit, not the full historical zoo (no a.out, no IRIX/VMS variants, no ELF for
  architectures we do not target). RISC-V relocations are deferred with the RISC-V target.
- **No in-place mutation of foreign quirks we do not model.** If we round-trip an ELF we do
  not understand a corner of, we either model it faithfully or refuse — never "drop it
  silently."

---

## 2. The `libcm_object` model

### 2.1 Layered structure

```
                +-------------------------------------------------------+
   tools / cmld |  cmnm  cmobjdump  cmobjcopy  cmreadelf  cmstrip ...    |
   /cmas/cmcc   |  cmld   cmas   cmcc integrated emitter                 |
                +------------------------+------------------------------+
                                         | uses ONLY the model + verbs
                +------------------------v------------------------------+
   model layer  |  cm_obj / cm_section / cm_symbol / cm_reloc           |  (format-neutral)
                |  + cm_obj_read() / cm_obj_write() / cm_obj_verify()    |
                +------------------------+------------------------------+
                                         | dispatch by cm_format
                +-----------+-----------+-----------+-------------------+
   backends     |   CMO     |   ELF64   |  Mach-O*  |   COFF/PE*        |  (*later)
                | reader/   | reader/   |  later    |   later           |
                | writer    | writer    |           |                   |
                +-----------+-----------+-----------+-------------------+
                                         | bytes via
                +------------------------v------------------------------+
   I/O layer    |  libcm_support: cm_buf, deterministic file I/O,       |
                |  mmap-or-read, SOURCE_DATE_EPOCH, sorted containers   |
                +-------------------------------------------------------+
```

The **model layer** is format-neutral and the only surface tools see. Backends translate
bytes ↔ model. The I/O and container primitives are `libcm_support` (`02`).

### 2.2 Format-neutral structures (C23 sketch)

These are *illustrative* — the implementation may refine field order/packing, but the
**semantics** below are binding. All offsets/sizes are 64-bit; the model is internally
arch-independent and stores the target in `cm_obj`.

```c
// cm_object.h  (public; symbols cm_*, macros CM_*)
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef enum : uint8_t {
    CM_FMT_UNKNOWN = 0,
    CM_FMT_CMO,        // our in-house format
    CM_FMT_ELF,        // ELF64 (ELFCLASS64) — read+write
    CM_FMT_MACHO,      // later
    CM_FMT_COFF,       // later (PE/COFF)
} cm_format;

// `cm_arch` is owned HERE (single owner). The backend (07-backend.md §7.1)
// references this type rather than redefining it.
typedef enum : uint8_t {
    CM_ARCH_NONE = 0,
    CM_ARCH_X86_64,    // SysV
    CM_ARCH_AARCH64,   // AAPCS64
    // CM_ARCH_RISCV64  // later
} cm_arch;

typedef enum : uint8_t {
    CM_BYTEORDER_LE = 0,   // both targets are LE; CMO is always LE
    CM_BYTEORDER_BE = 1,   // modeled but unused for now
} cm_byteorder;

typedef enum : uint8_t {
    CM_OBJ_REL  = 1,       // relocatable object (.o)
    CM_OBJ_EXEC = 2,       // executable
    CM_OBJ_DYN  = 3,       // shared object / PIE
    CM_OBJ_CORE = 4,       // (read-only; introspection)
} cm_obj_kind;

// ---- sections ----
typedef enum : uint8_t {
    CM_SEC_NULL = 0,
    CM_SEC_PROGBITS,       // code/data with bytes on disk
    CM_SEC_NOBITS,         // .bss — size only, no bytes
    CM_SEC_SYMTAB,         // symbol table (model owns it separately; see note)
    CM_SEC_STRTAB,         // string table
    CM_SEC_RELOC,          // relocation table for a target section
    CM_SEC_NOTE,           // ELF notes / CMO notes
    CM_SEC_GROUP,          // COMDAT/section group
    CM_SEC_CMIR,           // serialized CMIR (CMO LTO container) — see §3.6
    CM_SEC_OTHER,          // anything we carry verbatim (round-trip)
} cm_sec_kind;

typedef struct {
    CM_SEC_FLAG_NONE  = 0u,
} cm_sec_flag_marker_;   // placeholder; flags are CM_SEC_F_* below
#define CM_SEC_F_ALLOC   (1u << 0)   // occupies memory at runtime
#define CM_SEC_F_WRITE   (1u << 1)   // writable at runtime
#define CM_SEC_F_EXEC    (1u << 2)   // executable
#define CM_SEC_F_MERGE   (1u << 3)   // mergeable constant pool
#define CM_SEC_F_STRINGS (1u << 4)   // contains NUL-terminated strings (with MERGE)
#define CM_SEC_F_GROUP   (1u << 5)   // member of a COMDAT group
#define CM_SEC_F_TLS     (1u << 6)   // thread-local storage
#define CM_SEC_F_LINKORD (1u << 7)   // SHF_LINK_ORDER semantics

typedef struct cm_section {
    const char  *name;        // interned (arena/strtab); never NULL
    cm_sec_kind  kind;
    uint32_t     flags;       // CM_SEC_F_*
    uint64_t     vaddr;       // 0 for unlinked .o
    uint64_t     size;        // logical size (== data.len unless NOBITS)
    uint32_t     align;       // power of two; >=1
    uint32_t     entsize;     // for tables/merge sections; 0 if N/A

    const uint8_t *data;      // NULL iff NOBITS; else size bytes (arena/mmap-backed)

    // relocations targeting THIS section (model stores them attached, not as a
    // separate section the caller must correlate):
    struct cm_reloc *relocs;
    size_t           nreloc;

    // backend round-trip escape hatch (opaque; preserves bytes we model but do not
    // interpret, e.g. an exotic ELF sh_type we pass through):
    uint32_t     fmt_type;    // raw on-disk type (ELF sh_type / COFF char.)
    uint64_t     fmt_flags;   // raw on-disk flags
    uint32_t     link;        // model index into sections[] or symtab, or CM_NO_INDEX
    uint32_t     info;        // raw sh_info-style field
    uint32_t     group_id;    // COMDAT group key, or 0
} cm_section;

// ---- symbols ----
typedef enum : uint8_t { CM_BIND_LOCAL=0, CM_BIND_GLOBAL=1, CM_BIND_WEAK=2 } cm_bind;
typedef enum : uint8_t {
    CM_SYM_NOTYPE=0, CM_SYM_FUNC, CM_SYM_OBJECT, CM_SYM_SECTION,
    CM_SYM_FILE, CM_SYM_TLS, CM_SYM_IFUNC, CM_SYM_COMMON
} cm_sym_type;
typedef enum : uint8_t { CM_VIS_DEFAULT=0, CM_VIS_HIDDEN, CM_VIS_PROTECTED, CM_VIS_INTERNAL } cm_vis;

#define CM_SHN_UNDEF   UINT32_C(0xFFFFFFFF)   // model sentinel for "undefined/external"
#define CM_SHN_ABS     UINT32_C(0xFFFFFFFE)   // absolute value, not section-relative
#define CM_SHN_COMMON  UINT32_C(0xFFFFFFFD)   // tentative/common
#define CM_NO_INDEX    UINT32_C(0xFFFFFFFC)

typedef struct cm_symbol {
    const char  *name;        // interned; "" for anonymous
    uint32_t     section;     // model section index, or CM_SHN_* sentinel
    uint64_t     value;       // offset within section (or abs value / common align)
    uint64_t     size;
    cm_bind      bind;
    cm_sym_type  type;
    cm_vis       vis;
    bool         is_defined;  // derived: section != CM_SHN_UNDEF
    uint32_t     name_off_cache;  // writer scratch (strtab offset); not authoritative
} cm_symbol;

// ---- relocations ----
typedef struct cm_reloc {
    uint64_t     offset;      // offset within the owning section
    uint32_t     sym;         // index into cm_obj.syms[]
    cm_reloc_kind kind;       // ARCH-NEUTRAL relocation intent (see §4.2)
    int64_t      addend;      // explicit addend (RELA-style); always explicit in model
} cm_reloc;

// ---- the object ----
typedef struct cm_obj {
    cm_format    format;
    cm_arch      arch;
    cm_byteorder order;
    cm_obj_kind  kind;
    uint32_t     abi_os;       // ELF OSABI (0 = SysV); informational
    uint32_t     fmt_flags;    // e_flags-style (arch flags)

    cm_section  *secs;  size_t nsec;
    cm_symbol   *syms;  size_t nsym;     // unified; LOCAL sorted before GLOBAL on write

    // notes, build-id, comment, etc. live as sections (CM_SEC_NOTE).
    cm_arena    *arena;        // owns all interned strings + decoded buffers
} cm_obj;
```

> **Note on the symbol/string tables.** The model stores symbols and relocations as
> first-class arrays *attached to the object/section*, not as opaque sections the caller
> must cross-reference. Backends synthesize the on-disk `.symtab`/`.strtab`/`.rela.*`
> sections at write time and dissolve them at read time. This is the single most important
> ergonomic decision: tools manipulate `cm_symbol`/`cm_reloc`, never raw indices into a
> foreign string table.

### 2.3 Top-level verbs (C23 sketch)

```c
typedef struct cm_io      cm_io;       // mmap-or-buffer source (libcm_support)
// Diagnostic types are owned by 03-diagnostics.md. The sink/engine handles are
// `cm_diag_sink` (03 §5.3) and `cm_diag_engine` (03 §5.1); `cm_diag` is the
// *record* type (03 §4) and must NOT be reused as a sink. We take a sink.

// `libcm_object`'s component-local error enum. This is a DISTINCT type from the
// canonical `cm_status` (owned by `02-support-and-determinism.md` §5.1); it lives
// in a reserved value range and maps into `cm_status` at the public boundary
// (e.g. CM_E_BADMAGIC/CM_E_TRUNCATED/CM_E_MALFORMED → CM_ERR_PARSE,
// CM_E_UNSUPPORTED/CM_E_VERSION → CM_ERR_UNSUPPORTED, CM_E_VERIFY → CM_ERR_VERIFY,
// CM_E_IO → CM_ERR_IO). It does NOT redefine `cm_status` or `CM_OK`.
typedef enum : int {
    CM_OBJ_OK = 0,
    CM_E_BADMAGIC,      // not a recognized format
    CM_E_TRUNCATED,     // header/section/table extends past EOF
    CM_E_MALFORMED,     // structurally invalid (bad offsets, cycles, overlaps)
    CM_E_UNSUPPORTED,   // recognized but unsupported (e.g. ELF32, BE, unknown reloc)
    CM_E_VERSION,       // CMO version mismatch
    CM_E_VERIFY,        // failed post-load / pre-write invariant check
    CM_E_IO,            // underlying read/write error
} cm_obj_status;

// Detect format by magic without fully parsing.
cm_format  cm_obj_sniff(const uint8_t *buf, size_t len);

// Public verbs return the canonical `cm_status`; internal helpers may carry the
// richer `cm_obj_status` and map it at this boundary.

// Read: produces a fully-verified model or a hard error with diagnostics.
cm_status  cm_obj_read(cm_io *src, cm_arena *into, cm_diag_sink *diag, cm_obj **out);

// Write: serialize model to `fmt`. Runs cm_obj_verify() first. Deterministic.
cm_status  cm_obj_write(const cm_obj *o, cm_format fmt, cm_io *dst, cm_diag_sink *diag);

// Standalone verifier (boundary check). Pure; no I/O.
cm_status  cm_obj_verify(const cm_obj *o, cm_diag_sink *diag);

// Convenience: read whatever format the bytes are; convert is just write-as.
```

**Invariant: read→write idempotence (per format).** For an object originally in format
`F`, `read` then `write F` MUST reproduce the same *model*; for CMO it MUST reproduce the
same *bytes* (CMO is canonical). For ELF, byte-identity holds when we authored the input;
for *foreign* ELF we guarantee semantic round-trip (same relocations/symbols/section
contents), and byte-identity is a tested goal but not a hard guarantee where foreign
encoders made arbitrary choices (see [§5.7](#57-foreign-elf-round-trip-policy)).

---

## 3. CMO — the in-house format

CMO is *self-compatible only* (`DECISIONS.md` "Dual-format posture"). We owe nothing to
any external tool, so CMO is designed for **zero-copy parsing, O(1) lookup, trivial
determinism, and easy verification.**

### 3.1 Principles

- **Little-endian, fixed-width, naturally aligned.** Every multi-byte field is LE; every
  table entry is a power-of-two size; every table starts on its natural alignment. Parsing
  is pointer-casting after one bounds check, on both x86-64 and arm64 (both LE).
- **Offset-based, position-independent.** All internal references are 64-bit byte offsets
  from file start (or table-relative indices), never pointers. The file can be `mmap`-ed
  and used in place with no fixups.
- **One string table, one symbol table, explicit RELA-style relocs.** No implicit addends,
  no overlapping string sharing tricks beyond simple suffix-merge (deterministically
  ordered).
- **Versioned and self-describing.** A header version + a section-kind enum mean an old
  tool meeting a new CMO fails loudly (`CM_E_VERSION`), never misparses.
- **Verifiable by construction.** Tables are bounded, sorted, and non-overlapping by
  invariant; the verifier checks these in linear time.

### 3.2 File layout

```
+================= CMO file (all offsets from byte 0) =================+
| cm_cmo_header        (fixed 64 bytes, 8-aligned)                     |
+---------------------------------------------------------------------+
| section header table : nsec * cm_cmo_shdr (each 64 B, 8-aligned)    |
+---------------------------------------------------------------------+
| symbol table         : nsym * cm_cmo_sym  (each 32 B)               |  (CM_SEC_SYMTAB)
+---------------------------------------------------------------------+
| string table         : NUL-separated, [0]=='\0'                     |  (CM_SEC_STRTAB)
+---------------------------------------------------------------------+
| reloc tables         : per-section arrays of cm_cmo_rel (24 B each) |
+---------------------------------------------------------------------+
| section payloads     : PROGBITS / CMIR bytes, each 16-aligned       |
+---------------------------------------------------------------------+
| (NOBITS sections occupy no payload bytes)                           |
+=====================================================================+
```

Layout order is **fixed and canonical**: header, shdrs, symtab, strtab, relocs, payloads.
This makes byte-output a pure function of the model.

### 3.3 Header (C23)

```c
#define CM_CMO_MAGIC   0x004F4D43u   // 'C''M''O''\0' little-endian -> "CMO\0"
#define CM_CMO_VERSION 1u

typedef struct {
    uint32_t magic;        // CM_CMO_MAGIC
    uint16_t version;      // CM_CMO_VERSION; bump = incompatible
    uint8_t  arch;         // cm_arch
    uint8_t  kind;         // cm_obj_kind
    uint8_t  byteorder;    // always CM_BYTEORDER_LE (0)
    uint8_t  reserved0[3];
    uint32_t fmt_flags;    // arch sub-flags (mirrors ELF e_flags meaning)

    uint64_t shdr_off;     // -> section header table
    uint32_t shdr_count;
    uint32_t shdr_entsize; // == sizeof(cm_cmo_shdr) (== 64); self-check

    uint64_t sym_off;      // -> symbol table
    uint32_t sym_count;
    uint32_t sym_entsize;  // == 32

    uint64_t str_off;      // -> string table
    uint64_t str_size;

    uint64_t file_size;    // total bytes; must equal actual length (verify)
    uint8_t  reserved1[8]; // zero
} cm_cmo_header;           // sizeof == 64
```

`reserved*` fields MUST be zero on write and are checked on read (catches accidental
nondeterministic padding). No timestamp field exists by design — determinism by
construction (`SOURCE_DATE_EPOCH` is irrelevant to CMO because CMO carries no time).

### 3.4 Section header (C23)

```c
typedef struct {
    uint64_t name_off;     // offset into strtab
    uint64_t payload_off;  // file offset of bytes (0 for NOBITS)
    uint64_t size;         // logical size
    uint64_t vaddr;        // 0 for unlinked
    uint32_t align;        // power of two
    uint32_t entsize;      // 0 if N/A
    uint8_t  kind;         // cm_sec_kind
    uint8_t  reserved[3];
    uint32_t flags;        // CM_SEC_F_*
    uint64_t reloc_off;    // file offset of this section's reloc array (0 if none)
    uint32_t reloc_count;
    uint32_t group_id;     // COMDAT key or 0
} cm_cmo_shdr;             // sizeof == 64
```

### 3.5 Symbol and relocation entries (C23)

```c
typedef struct {
    uint64_t name_off;     // strtab offset
    uint64_t value;        // section-relative offset / abs / common align
    uint64_t size;
    uint32_t section;      // section index or CM_SHN_* sentinel
    uint8_t  bind;         // cm_bind
    uint8_t  type;         // cm_sym_type
    uint8_t  vis;          // cm_vis
    uint8_t  reserved;     // zero
} cm_cmo_sym;              // sizeof == 32

typedef struct {
    uint64_t offset;       // within owning section
    uint32_t sym;          // symtab index
    uint32_t kind;         // cm_reloc_kind (arch-neutral; see §4.2)
    int64_t  addend;       // explicit
} cm_cmo_rel;              // sizeof == 24
```

> **CMO relocation kinds are the arch-neutral `cm_reloc_kind`, not ELF numbers.** Because
> CMO is ours, it stores the *intent* (e.g. `CM_REL_PC32`) and the writer for a *standard*
> format lowers that intent to the exact target relocation number. This is the crux of the
> single-model design (see [§4](#4-relocations-the-arch-neutral-model)).
>
> **On-disk `cm_cmo_rel.kind` is the underlying `uint32_t` of `cm_reloc_kind`; the two
> must not diverge.** The in-memory model types `cm_reloc.kind` as the enum `cm_reloc_kind`
> (§2.2); the on-disk field is a bare `uint32_t` only for fixed-width framing. They are the
> same value space and the same numbering — a reader reinterprets the stored `uint32_t` as
> `cm_reloc_kind` directly, with no remap.

### 3.6 CMIR in CMO (the LTO container)

For LTO, `cmcc` emits a CMO whose code/data sections may be *thin or absent* and which
carries a `CM_SEC_CMIR` section holding **serialized CMIR** (the wire format is owned by
`05-cmir.md`/`06-optimizer.md`). This doc owns only the **framing**:

- The section name is canonical: `.cmir`. `kind == CM_SEC_CMIR`, not allocated, not
  executable.
- The first 16 bytes of the payload are a framing header we own:

```c
typedef struct {
    uint32_t magic;     // 0x52494D43  -> "CMIR"
    uint16_t container_version;  // framing version (this doc)
    uint16_t ir_version;         // CMIR serialization version (05-cmir owns meaning)
    uint64_t ir_byte_len;        // length of the serialized CMIR blob that follows
} cm_cmir_frame;        // followed by ir_byte_len bytes
```

- A CMO may carry **both** real machine sections *and* `.cmir` (so it is usable with or
  without LTO — "fat" object). `cmld` LTO policy (`06`, `09`) decides which to consume; we
  merely guarantee both are present, addressable, and verified independently.
- Symbols referenced by CMIR vs. by machine sections share the **one** CMO symbol table;
  the verifier checks that every CMIR-referenced symbol index is in range. CMIR-internal
  symbol semantics belong to `05`; index validity belongs to us.

### 3.7 CMO verifier obligations (linear-time)

`cm_obj_verify` for CMO checks, in order, returning `CM_E_VERIFY`/`CM_E_MALFORMED` with a
located diagnostic on first failure:

1. `magic`/`version`/`entsize` self-consistency; `file_size == actual`.
2. Every offset+size pair lies within `[0, file_size)` and does not overflow `uint64`.
3. Tables do not overlap the header or each other; payloads are within file; payload
   alignment honored.
4. `str_off..str_off+str_size`: `str[0]=='\0'`, terminal `'\0'` present; every `name_off`
   points at a valid NUL-terminated string within the table.
5. Every `sym.section` is a valid index or a known sentinel; every `reloc.sym` indexes a
   real symbol; every `reloc.offset < section.size`.
6. **Determinism invariants** (these make CMO output canonical): symbols sorted LOCAL→
   GLOBAL→WEAK then by `(name, section, value)`; relocations within a section sorted by
   `offset`; sections in canonical order; all reserved bytes zero.

If (6) fails on *read*, that means some non-`cm` tool produced the file — impossible by
policy — so it is a hard error, not a fix-up.

---

## 4. Relocations — the arch-neutral model

This is the load-bearing abstraction shared by `cmas` (`09`), the integrated emitter
(`07`), `cmld` (`09`), and every binutils tool.

### 4.1 Why arch-neutral kinds

ELF assigns *different numbers* to the *same conceptual* relocation per architecture
(`R_X86_64_PC32` vs `R_AARCH64_PREL32`). The model stores **intent**; backends map intent
⇄ exact per-arch ELF numbers via a static table. Tools and the linker reason about intent;
only the ELF backend and the linker's resolver touch real numbers.

```c
typedef enum : uint32_t {
    CM_REL_NONE = 0,

    // absolute
    CM_REL_ABS64,     // S + A, 64-bit absolute
    CM_REL_ABS32,     // S + A, 32-bit absolute (zero/sign per type below)
    CM_REL_ABS32S,    // S + A, 32-bit, must sign-extend (x86-64 R_X86_64_32S)
    CM_REL_ABS16, CM_REL_ABS8,

    // pc-relative (call/jump/data-rel)
    CM_REL_PC64, CM_REL_PC32, CM_REL_PC16, CM_REL_PC8,

    // GOT / PLT
    CM_REL_GOT32,     // G + A
    CM_REL_GOTPC32,   // GOT + A - P  (x86-64 GOTPC)
    CM_REL_GOTPCREL,  // x86-64 R_X86_64_GOTPCREL[X]
    CM_REL_PLT32,     // L + A - P
    CM_REL_GOTOFF,    // S + A - GOT

    // TLS (general/local dynamic, initial/local exec)
    CM_REL_TLSGD, CM_REL_TLSLD, CM_REL_DTPOFF, CM_REL_GOTTPOFF, CM_REL_TPOFF,

    // arm64-specific addressing (lowered ONLY by the arm64 ELF backend)
    CM_REL_AARCH64_ADR_PREL_PG_HI21,   // ADRP page
    CM_REL_AARCH64_ADD_ABS_LO12_NC,    // ADD :lo12:
    CM_REL_AARCH64_CALL26,             // BL
    CM_REL_AARCH64_JUMP26,             // B
    CM_REL_AARCH64_LDST_ABS_LO12_NC,   // load/store :lo12:
    CM_REL_AARCH64_MOVW_*,             // movz/movk groups (enumerated in impl)
    // ... x86-64-specific likewise (e.g. CM_REL_X86_64_GOTPCRELX for relaxation)
} cm_reloc_kind;
```

> Some kinds are inherently arch-specific (arm64 page/`:lo12:` pairs have no x86 analogue).
> The enum therefore has a **portable core** plus **arch-tagged extensions**. The verifier
> rejects an arch-tagged kind appearing in an object whose `arch` does not match.

### 4.2 The mapping table (binding contract for `09` and `07`)

For each `(arch, cm_reloc_kind)` the ELF backend defines a row:

| field | meaning |
|------|---------|
| `elf_type` | the exact `R_<ARCH>_*` number written/read |
| `width`    | bytes patched (1/2/4/8) or bitfield descriptor for arm64 |
| `formula`  | symbolic value (`S+A`, `S+A-P`, `G+GOT-P`, page(S+A)-page(P), …) |
| `pcrel`    | whether `P` participates |
| `overflow` | none / signed / unsigned / bitfield — checked at link time |

`cmld` (`09`) consumes `formula`+`overflow`+`width` to apply relocations; it does **not**
re-derive ELF numbers — it asks `libcm_object` to read/write them. `07`/`cmas` produce
`cm_reloc_kind` only; they never write ELF numbers directly. **This table is the single
source of truth for x86-64 and arm64 relocation semantics**; `07` and `09` defer to it.

The full per-arch table (every `R_X86_64_*` and `R_AARCH64_*` we support) is enumerated in
an appendix of the implementation header and validated against the psABI documents by the
differential tests ([§11](#11-differential-and-conformance-testing)).

---

## 5. ELF64 backend (read + write, externally compatible)

ELF is the **first** standard format and the only one fully specified here (Mach-O/COFF
deferred, [§6](#6-mach-o-and-coffpe-later-backends-sketch)). We target **ELFCLASS64**,
**ELFDATA2LSB**, OSABI SysV (0), machines `EM_X86_64` (62) and `EM_AARCH64` (183).

### 5.1 What we read

- `ET_REL` (objects), `ET_EXEC`, `ET_DYN` (PIE/.so), and `ET_CORE` (read-only, for
  `cmaddr2line`/introspection).
- Section headers (`Elf64_Shdr`), program headers (`Elf64_Phdr`) for `ET_EXEC`/`ET_DYN`.
- `.symtab` + `.strtab`, `.dynsym` + `.dynstr`, `.rela.*` (we require RELA on our targets;
  we *read* REL where a foreign x86-64 producer used it and synthesize explicit addends
  from the section bytes).
- `SHT_NOTE` (build-id, ABI tag, GNU property), `SHT_GROUP` (COMDAT), `SHF_MERGE`/
  `SHF_STRINGS`, `SHT_NOBITS`, versioned symbols (`.gnu.version*` — modeled, preserved on
  round-trip; full version-script *authoring* is a linker concern in `09`).
- `.eh_frame`/`.eh_frame_hdr`, `.debug_*` DWARF sections — carried as `CM_SEC_OTHER`/
  PROGBITS verbatim (the *meaning* of DWARF belongs to `07` debug-info; we preserve bytes
  and relocations so `cmaddr2line` and the linker work).

We **reject** with `CM_E_UNSUPPORTED` (clear message, not a crash): ELFCLASS32, big-endian,
machines other than our targets, and relocation types absent from our mapping table.

### 5.2 What we write

Byte-plausible ELF that `gcc`/`clang`/`lld`/GNU `ld` accept:

- Correct `e_ident`, `e_type`, `e_machine`, `e_flags`, section/program header tables.
- `.symtab`/`.strtab` with **LOCAL symbols before GLOBAL** (`sh_info` = index of first
  global — an ELF hard requirement; the model's sort order satisfies it by construction).
- `.rela.<sec>` (RELA, explicit addends) with `sh_link`→symtab, `sh_info`→target section.
- Proper `SHT_NULL` section 0, `.shstrtab`, and a deterministic section ordering.
- Notes (build-id is a *hash of content*, not time — determinism preserved).

### 5.3 ELF read pipeline

```
mmap/read bytes
   -> validate e_ident (mag, class=64, data=LSB, version=1)
   -> bounds-check e_shoff/e_shnum/e_shentsize, e_phoff/...
   -> load section headers; resolve .shstrtab; name every section
   -> classify sh_type/sh_flags -> cm_sec_kind + CM_SEC_F_*
   -> decode .symtab/.dynsym -> cm_symbol[]  (st_info -> bind/type; st_other -> vis)
   -> decode .rela.*/.rel.* -> attach cm_reloc[] to target section
         (REL -> read in-place addend from section bytes; RELA -> r_addend)
         (ELF r_info -> (sym, type); type -> cm_reloc_kind via reverse map)
   -> verify (cm_obj_verify) -> model or CM_E_*
```

### 5.4 ELF write pipeline (deterministic)

```
cm_obj_verify(o)                       // refuse to emit a malformed model
   -> assign deterministic section order + indices
   -> build .shstrtab, .strtab (suffix-merged, sorted insertion)
   -> emit .symtab (LOCAL<GLOBAL<WEAK, then name) ; compute sh_info
   -> lower each cm_reloc_kind -> R_<ARCH>_* ; emit .rela.<sec>
   -> lay out: ehdr | section payloads (aligned) | shdrs | phdrs(if exec/dyn)
   -> patch e_shoff/e_phoff/offsets ; zero every pad byte
   -> single write of the assembled buffer (cm_buf) via deterministic I/O
```

**Determinism specifics for ELF:** section order is a fixed canonical sort
(`.text, .rodata, .data, .bss, .rela.*, .symtab, .strtab, notes, debug, …, .shstrtab`
last); string-table insertion order is deterministic; build-id (if requested) is a content
hash; no timestamps anywhere; `SOURCE_DATE_EPOCH` honored where a date is unavoidable
(e.g. a `.comment` we choose not to date at all).

### 5.5 Relocation fidelity (x86-64 and arm64)

The mapping table ([§4.2](#42-the-mapping-table-binding-contract-for-09-and-07)) enumerates
every supported `R_X86_64_*` (e.g. `64, PC32, PLT32, GOTPCREL, GOTPCRELX,
REX_GOTPCRELX, 32, 32S, 16, 8, GOTTPOFF, TLSGD, TLSLD, DTPOFF32/64, TPOFF32/64, GOTOFF64,
GOTPC32, GOTPC64, ...`) and every `R_AARCH64_*` (e.g. `ABS64/32/16, PREL64/32/16,
ADR_PREL_PG_HI21, ADD_ABS_LO12_NC, LDST{8,16,32,64,128}_ABS_LO12_NC, CALL26, JUMP26,
MOVW_* groups, TLSDESC_*, TLSLE_*, TLSIE_* ...`). Read maps number→kind; write maps
kind→number. **Any number not in the table is `CM_E_UNSUPPORTED` on read** (never silently
ignored) — a deliberate verify-at-boundary choice. The set is grown as the differential
suite demands.

### 5.6 ELF ⇄ CMO conversion

`cmobjcopy` and LTO flows convert between formats by `read F → write G`. Conversions:
- **CMO→ELF:** lower neutral reloc kinds to ELF numbers; synthesize `.symtab`/`.strtab`/
  `.rela.*`/`.shstrtab`. `.cmir` sections are dropped by default (an ELF consumer cannot
  use them) unless `--keep-cmir` packs them into an `SHT_NOTE`/`SHT_PROGBITS` named
  `.cmir` (round-trippable back to CMO).
- **ELF→CMO:** dissolve ELF tables into the model; reverse-map relocs. Foreign ELF
  features we model are preserved; features we only carry verbatim go into `CM_SEC_OTHER`.

### 5.7 Foreign ELF round-trip policy

For ELF we authored, `read→write ELF` is **byte-identical** (a tested invariant). For
*foreign* ELF (gcc/clang/lld), we guarantee **semantic** round-trip: identical sections,
symbols, relocations, and content; byte-identity is attempted but not contractual where the
foreign encoder made free choices (string-table packing order, section ordering, optional
padding). The differential harness records the diff and classifies it as *benign reorder*
vs. *semantic change* (the latter is a bug).

---

## 6. Mach-O and COFF/PE (later backends — sketch)

Deferred per `DECISIONS.md` ("ELF first, then Mach-O, then COFF/PE"). The model already
carries what they need; only backends are missing.

- **Mach-O (arm64/x86-64):** `mach_header_64`, load commands (`LC_SEGMENT_64`,
  `LC_SYMTAB`, `LC_DYSYMTAB`, `LC_BUILD_VERSION`), `nlist_64` symbols, `relocation_info`/
  scattered relocs, sections-in-segments. Reloc kinds map to `cm_reloc_kind` extensions
  (`ARM64_RELOC_*`, `X86_64_RELOC_*`). Needed for the macOS dev box's *native* tooling
  parity, but not for the Linux-first slice.
- **COFF/PE:** `IMAGE_FILE_HEADER`, section table, COFF symbols + string table,
  `IMAGE_REL_*`. Most divergent; tied to the MSVC-extension milestone in `04`.

Each, when implemented, gets its own subsection mirroring [§5](#5-elf64-backend-read--write-externally-compatible)
and its own differential suite vs. `llvm-objdump`/`dumpbin`.

---

## 7. Archives — static, thin, and `cmar`

### 7.1 Format

We implement the **System V / GNU `ar`** archive format (externally compatible — system
`.a` files must be consumed by `cmld`, and our `.a` must be consumed by system `ld`):

```
"!<arch>\n"                              (8-byte global magic)
[ symbol index member ]                  "/" or "/SYM64/" (ranlib table)
[ long-name table member ]               "//"             (GNU extended names)
[ member header (60 bytes) ][ data ]...  (each 2-aligned, '\n' padded)
```

Member header fields (name/16, mtime/12, uid/6, gid/6, mode/8, size/10, `` `\n ``/2) are
ASCII. **Determinism:** `mtime`, `uid`, `gid` are written as `0` (honoring
`SOURCE_DATE_EPOCH` is moot since we emit `0`); mode is a fixed `100644`; members appear in
**command-line order** (stable), and the symbol index lists symbols in a stable sort.

### 7.2 Thin archives

GNU **thin** archives use magic `"!<thin>\n"` and store **member path references** instead
of data (the long-name table holds the paths). `cmar` and `cmld` both read/write thin
archives; `libcm_object` exposes members as lazily-loaded `cm_obj`s resolved against a base
directory. Thin archives never embed member bytes; the symbol index still lives inline.

### 7.3 The symbol index (ranlib role)

The leading `/` member maps **defined global symbol name → byte offset of the member that
defines it**, enabling the linker to pull members on demand. `/SYM64/` is the 64-bit-offset
variant for large archives. `cmar`'s ranlib mode regenerates this index. The index is
**sorted by symbol name** (determinism) — note GNU `ranlib` is insertion-ordered; we
deliberately sort, which remains spec-valid (order is not significant to consumers) and
gives byte-reproducibility.

### 7.4 `cmar` interface

`cmar` rivals `ar` + `ranlib`. Operations (GNU-compatible flags):
`r` (replace/insert), `q` (quick-append), `d` (delete), `t` (table/list), `x` (extract),
`p` (print to stdout), `s` (write symbol index = ranlib), `c` (create quietly), `T` (thin),
`v` (verbose), `D` (deterministic — *our default, always on*), and a `cmranlib` alias /
`cmar s`. `cmar` reads members through `libcm_object` so it indexes **both CMO and ELF**
members (and refuses to silently mix incompatible arch/format unless asked).

### 7.5 LTO and archives

A CMO "fat" archive member (carrying `.cmir`, [§3.6](#36-cmir-in-cmo-the-lto-container)) is
indexed by its **machine-level** defined globals so a non-LTO link still resolves; the LTO
plugin path in `cmld` (`09`/`06`) additionally consults `.cmir` symbols. `cmar` itself does
no IR work — it only frames members; LTO policy is the linker's.

---

## 8. The binutils suite

Every tool is **bimodal**: it auto-detects CMO vs. ELF (via `cm_obj_sniff`) and works on
both through the one model. Standard formats get GNU/LLVM-compatible output (so the
differential harness can diff us against them); CMO gets the same conceptual output with
our clean field names. A global `--format=cmo|elf|auto` override exists; `--json` provides
machine-readable output everywhere (lead axis: machine-readable introspection).

Common flags (all tools): `--format`, `--json`, `--color=auto|always|never`, `--demangle`
(no-op for C — there is no C++ mangling, but we recognize and pass through), `--help`,
`--version`, and `--debug-*` per `DECISIONS.md` lead axis.

### 8.1 `cmnm` — list symbols (rivals `nm`)

- **Output:** `value  type  name`, one per line. Type letters match GNU `nm`
  (`T/t` text, `D/d` data, `B/b` bss, `U` undefined, `W/w` weak, `A` absolute, `C` common,
  `i` ifunc, `N` debug). Uppercase = global, lowercase = local.
- **Sort:** by name (default), `-n` numeric by value, `-r` reverse, `-p` no-sort
  (definition order) — but our default sort is *stable* for determinism.
- **Modes:** `-g` externals only, `-u` undefined only, `-D` dynamic symbols, `-S` show
  sizes, `--defined-only`, `-A`/`-o` prefix filename (archive members).
- **CMO mode:** identical letters derived from `cm_sym_type`/`cm_bind`/section flags.

### 8.2 `cmobjdump` — disassemble & dump (rivals `objdump`/`llvm-objdump`)

The richest tool. Modes:
- `-d` disassemble executable sections; `-D` disassemble all; `-S` source-interleave
  (uses DWARF via `07`'s line tables; we provide the bytes + relocs). The **disassembler
  engine** for x86-64/arm64 is shared with `07`'s codegen tables (one encoder/decoder
  pair); this doc consumes it, `07` owns the instruction tables.
- `-r`/`-R` relocations (dynamic); `-t`/`-T` symbol table (dynamic); `-h` section headers;
  `-x` all headers; `-s` full hex+ASCII section contents; `-g` debug info; `-f` file
  header; `--dwarf=<...>` DWARF dump.
- **Reloc annotation:** disassembly interleaves relocation arrows
  (`call <reloc PLT32 foo>`), driven by attached `cm_reloc`s — readable because the model
  attaches relocs to sections.
- **CMO mode:** same disassembly; section/symbol/reloc views use CMO field semantics and
  print arch-neutral `cm_reloc_kind` names *plus* the would-be ELF name in a comment.

### 8.3 `cmobjcopy` — copy/convert/transform (rivals `objcopy`)

- **Format conversion:** `-O elf|cmo` / `-I ...` — implemented as `read → transform →
  write` ([§5.6](#56-elf--cmo-conversion)). This is the canonical ELF⇄CMO path.
- **Section ops:** `--remove-section`, `--only-section`, `--rename-section`,
  `--set-section-flags`, `--add-section name=file`, `--dump-section name=file`.
- **Symbol ops:** `--strip-all`, `--strip-debug`, `--strip-unneeded`, `--keep-symbol`,
  `--localize-symbol`, `--globalize-symbol`, `--weaken`, `--redefine-sym old=new`.
- **Other:** `--extract-symbol`, `--set-start`, `--change-addresses`, `-B`/`-O binary`
  (raw bytes out), `--gap-fill`, `--pad-to`.
- All transforms operate on the **model**, then re-verify before write. `--keep-cmir`
  controls CMIR survival across format conversion.

### 8.4 `cmreadelf` — ELF structural dump (rivals `readelf`)

ELF-focused (companion to `cmobjdump`). `-h` ELF header, `-l` program headers/segments,
`-S` section headers, `-s` symbols, `-r` relocations, `-d` dynamic section, `-n` notes,
`-V` version info, `-A` arch-specific, `-x <sec>` hex dump, `-p <sec>` string dump,
`--debug-dump=<...>` DWARF, `-e` (`-hlS`). Output **byte-format-matches GNU `readelf`** for
the differential harness. **CMO mode:** `cmreadelf --format=cmo` dumps the CMO header /
shdr table / symtab / relocs using CMO's native field layout (a clean parallel of
`readelf` for our own format — useful for self-debugging).

### 8.5 `cmstrip` — remove symbols/debug (rivals `strip`)

`--strip-all` (default), `--strip-debug`, `--strip-unneeded`, `-K`/`--keep-symbol`,
`-R`/`--remove-section`, `-g`. Implemented as a `cmobjcopy` transform subset; preserves
allocatable sections and the dynamic symbol table for `.so`/exec; re-verifies and re-emits
deterministically. Works on CMO and ELF and on archive members.

### 8.6 `cmsize` — section sizes (rivals `size`)

Default **Berkeley** format (`text data bss dec hex filename`); `-A` **System V** format
(per-section sizes + total + addresses); `-d`/`-o`/`-x` radix; `-t` totals across multiple
files. Sums `CM_SEC_F_ALLOC` sections by class (text=ALLOC+EXEC, data=ALLOC+WRITE non-bss,
bss=NOBITS+ALLOC). Identical accounting for CMO and ELF (the model makes this trivial).

### 8.7 `cmstrings` — printable strings (rivals `strings`)

Scans for runs of ≥ N (default 4) printable bytes. `-n N` min length, `-t d|o|x` offset
radix, `-a` whole file (default for non-objects), `-` (section-aware: only loaded/initial
sections for objects), `-e <enc>` for wide/encoded scans. For objects it can use the model
to restrict to data sections; raw files are scanned byte-wise. Format-agnostic at the byte
level; object-awareness is a refinement, not a requirement.

### 8.8 `cmaddr2line` — address → file:line (rivals `addr2line`)

Maps a runtime/section address to `file:line[:column]` and function name using DWARF line
tables + `.symtab` (DWARF parsing shared with `07`'s debug-info reader; we supply the
section bytes/relocs). `-e <file>` object, `-f` show function, `-C` demangle (C no-op),
`-i` inline frames, `-s` basenames, `-p` pretty, `-a` show address, `--llvm` (LLVM-style
output for differential parity). Reads addresses from argv or stdin. Works on ELF
`ET_EXEC`/`ET_DYN`/`ET_REL` and on CMO; for CMO the DWARF lives in carried debug sections.

---

## 9. Interfaces to other components (summary)

| Component | Direction | Contract |
|----------|-----------|----------|
| `07-backend.md` | writes | integrated emitter builds a `cm_obj`, calls `cm_obj_write(ELF or CMO)`. Requests `cm_reloc_kind`s; never touches ELF numbers. Shares the disassembler/encoder tables consumed by `cmobjdump`. |
| `09-as-ld-loader.md` (`cmas`) | writes | assembler emits `cm_obj` → ELF/CMO via the writer. |
| `09-as-ld-loader.md` (`cmld`) | reads | linker reads objects/archives via `cm_obj_read` + archive API; applies relocations using the [§4.2](#42-the-mapping-table-binding-contract-for-09-and-07) formula/width/overflow table; synthesizes dynamic sections itself (its policy). |
| `05/06` (CMIR/LTO) | embeds | CMIR bytes framed inside `CM_SEC_CMIR` ([§3.6](#36-cmir-in-cmo-the-lto-container)); we frame, they serialize. |
| `02-support` | uses | arenas, `cm_buf`, sorted containers, deterministic I/O, `SOURCE_DATE_EPOCH`. |
| `03-diagnostics` | uses | all `CM_E_*` failures emit located diagnostics through the shared engine; tools share the JSON output mode. |

The model deliberately **owns no policy**: it does not resolve symbols, lay out memory, or
choose relocations — it only represents and serializes. Policy lives in `cmld`/`cmcc`.

---

## 10. Failure modes (verify-at-boundary)

Per `DECISIONS.md` ("verifier at every stage boundary; malformed object is a hard error,
not a silent miscompile"):

- **Bad magic / wrong class:** `CM_E_BADMAGIC` / `CM_E_UNSUPPORTED` with a one-line reason
  (`"ELFCLASS32 unsupported; cm targets ELF64 only"`).
- **Truncation / out-of-bounds offset:** `CM_E_TRUNCATED` / `CM_E_MALFORMED` naming the
  table and the offending offset; never read past the buffer (all access bounds-checked).
- **Unknown relocation number:** `CM_E_UNSUPPORTED` naming the `R_<ARCH>_<n>` — we refuse
  rather than guess, so a miscompile can never hide in a dropped reloc.
- **Version mismatch (CMO):** `CM_E_VERSION` with both versions printed.
- **Verifier failure (read or pre-write):** `CM_E_VERIFY` with the violated invariant
  (e.g. `"symtab not LOCAL-before-GLOBAL at index 12"`).
- **I/O error:** `CM_E_IO`; partial output files are written to a temp path and atomically
  renamed only on success (no truncated objects left behind — determinism + safety).
- **Crash-freedom on hostile input:** the readers are fuzzed (`11-build-and-test.md`); any
  input either parses, errors cleanly, or is a reported bug — never UB. (Relevant to the
  UB policy in `DECISIONS.md`: the format layer itself is built `-O0`-safe / no UB
  weaponization on untrusted bytes.)

---

## 11. Differential and conformance testing

This is the **authority for "correct"** — our intuition is not. Three harness families,
all run under the QEMU/Alpine + `qemu-user` environment from `DECISIONS.md`
(`11-build-and-test.md` owns the runner; this doc owns *what* is compared).

### 11.1 Differential: our tools vs. LLVM/GNU on identical bytes

For a corpus of objects (see [§11.4](#114-corpus)), run **our** tool and the **reference**
tool on the *same input file* and compare normalized output:

```
            same .o / .a (gcc OR clang OR our own)
              |                         |
          cmobjdump -d              llvm-objdump -d / objdump -d
              |                         |
        normalize(addresses,        normalize(...)
        whitespace, comment style)      |
              +-----------> diff <-------+
                           must be empty (mod known-benign)
```

Pairings:
- `cmnm` ↔ `nm` / `llvm-nm`
- `cmobjdump -d/-r/-t/-h` ↔ `objdump` / `llvm-objdump`
- `cmreadelf -a` ↔ `readelf -a` (binutils is the byte-format reference)
- `cmsize`/`cmstrings`/`cmstrip` ↔ their GNU/LLVM counterparts
- `cmaddr2line` ↔ `addr2line` / `llvm-addr2line`
- `cmar t/s` ↔ `ar t` / `llvm-ar`, and `cmranlib` index ↔ `ranlib`

Disassembly diffs that stem from *legitimate* style differences (mnemonic case, comment
syntax) are absorbed by a normalizer; **any semantic difference is a test failure.** The
normalizer is itself reviewed so it cannot mask real bugs.

### 11.2 Round-trip and idempotence

- **CMO byte-idempotence:** `read(CMO) → write(CMO)` is byte-identical (canonical form).
- **ELF authored-idempotence:** for ELF *we* produced, `read → write ELF` is byte-identical.
- **ELF foreign semantic round-trip:** for gcc/clang/lld ELF, `read → write → read` yields
  an *equal model* (sections, symbols, relocs, content); byte diffs are classified
  benign/semantic ([§5.7](#57-foreign-elf-round-trip-policy)).
- **Cross-format:** `ELF → CMO → ELF` preserves all linkable semantics (verified by linking
  the result and running it under `qemu-user`).
- **Linkability:** the ultimate oracle — objects we write are linked by **system `ld`/lld**
  *and* by `cmld` (`09`), and objects gcc/clang write are linked by `cmld`; the resulting
  binary runs and produces expected output. A relocation we encode wrong shows up as a
  wrong runtime answer, caught end-to-end.

### 11.3 Conformance to psABI

The [§4.2](#42-the-mapping-table-binding-contract-for-09-and-07) mapping table is checked
against the x86-64 SysV psABI and the AArch64 ELF psABI relocation enumerations: every
documented reloc we claim to support has a matching number, width, and formula. A test
asserts the table is exhaustive over the relocs the differential corpus actually exercises.

### 11.4 Corpus

- Objects emitted by `gcc` and `clang` at `-O0/-O2/-Os`, PIC and non-PIC, for x86-64 and
  arm64, covering: plain functions, globals, TLS, weak symbols, COMDAT (C `inline`), GOT/
  PLT references, large/small code models, `.eh_frame`, and DWARF.
- Hand-written edge cases: empty objects, NOBITS-only, max-alignment sections, huge symbol
  counts (stress the sort/determinism), thin archives, `/SYM64/` archives.
- Self-emitted objects from `cmas`/`cmcc` (closes the loop once those exist).
- Hostile/corrupt inputs for the fuzzers (truncated headers, lying offsets, cyclic links).

### 11.5 Determinism tests

Emit the same object/archive twice (different machines, different `TMPDIR`, different
`SOURCE_DATE_EPOCH`) and assert **byte-identical** output; assert no timestamp/uid/address
leaks via a "scan for forbidden bytes" check. This feeds the global determinism gate and
the `stage2 ≡ stage3` bootstrap (`DECISIONS.md`).

---

## 12. Implementation phasing (within this component)

Aligned to the Linux/x86-64/ELF/static first vertical slice (`DECISIONS.md`), arm64 kept
co-equal in the model:

1. **Model + CMO** (read/write/verify) — unblocks `cmas`/`cmcc` early with a clean format.
2. **ELF read** — unblocks `cmld` and binutils on gcc/clang objects; `cmreadelf`/`cmnm`
   first (pure read), differential-tested immediately.
3. **ELF write** (x86-64 relocs) — unblocks emitting linkable objects; idempotence tests.
4. **arm64 relocs** in the same ELF backend (co-equal target abstraction validated).
5. **Archives + `cmar`/ranlib**; thin archives.
6. **`cmobjdump` disassembly** (shares `07` tables) + remaining binutils.
7. **CMIR-in-CMO framing** for LTO (coordinated with `05`/`06`).
8. Mach-O, then COFF/PE backends (later milestones).

---

## 13. Open questions

> **RESOLVED.** Every item below is adjudicated with a binding ruling in [`13-resolutions.md`](13-resolutions.md). The text is retained for rationale/traceability; where an item says "needs a decision / confirm / needs owner," read it as **decided in `13`** — consult that doc for the ruling.

These are genuine tensions or under-specified points to resolve with the owner / sibling
docs; flagged rather than silently decided (per the brief).

1. **Sorted archive symbol index vs. GNU insertion order.** We sort the ranlib index by
   name for determinism ([§7.3](#73-the-symbol-index-ranlib-role)). This is spec-valid
   (consumers do not rely on order) and matches `ar -D` intent, but *byte*-differs from
   default GNU `ranlib`. Confirm the differential harness treats index reordering as benign
   (it must, or we cannot be both deterministic and byte-equal to GNU here). **Likely
   benign; needs an explicit normalizer rule.**
2. **REL vs. RELA on read for x86-64.** Our targets use RELA. Some foreign x86-64 objects
   carry `.rel.*` (implicit addends). We synthesize explicit addends on read; confirm that
   `read(REL) → write(RELA)` is acceptable for the foreign-round-trip oracle (it changes
   the on-disk reloc form but not semantics). **Proposed: semantic round-trip only; not
   byte-identical for REL inputs.**
3. **`.cmir` survival across `cmstrip`/`cmobjcopy`.** Should `--strip-all` remove `.cmir`
   by default? It is not allocatable, so stripping it is natural, but it silently disables
   LTO for that object. **Proposed: strip `.cmir` only with `--strip-debug`/`--strip-all`
   *and* a warning; keep by default in plain copies.** Needs `06`/`09` sign-off.
4. **Disassembler ownership — RESOLVED.** Per `07` Q2, the MC assembler +
   instruction tables are a single `libcm_*` library, **bidirectional
   (encode + decode)**, shared by `cmcc`/`cmas`/`cmobjdump`/unwinder.
   [§8.2](#82-cmobjdump--disassemble--dump)'s shared encoder/decoder table pair is
   therefore guaranteed; `cmobjdump` consumes the decoder side of `07`'s tables and
   does not budget a separate decoder.
5. **DWARF dumping depth.** `cmobjdump --dwarf`/`cmaddr2line` need DWARF parsing. We assume
   `07`'s debug-info module exposes a *reader*. If `07` only *writes* DWARF, this component
   must own a DWARF reader. **Boundary to confirm with `07`.**
6. **CMO endianness for a future big-endian target.** CMO is fixed little-endian. If a BE
   target ever appears (none planned: x86-64, arm64, later RISC-V are all LE), CMO would
   need an endianness flag or a version bump. **Noted, not blocking.**
7. **Core file scope.** We read `ET_CORE` for `cmaddr2line`/introspection but do not write
   cores. Confirm that is sufficient (no `cm`-generated core dumps expected;
   crash-introspection is the loader/runtime's concern in `09`/`10`).
