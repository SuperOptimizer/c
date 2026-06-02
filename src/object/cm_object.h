// cm_object.h — the format-neutral object model for libcm_object (docs/08 §2).
//
// ONE in-memory model (cm_obj / cm_section / cm_symbol / cm_reloc) shared by the
// integrated emitter (07), cmas, cmld, cmar, and every binutils tool. Backends
// (CMO, ELF64) translate bytes <-> model. The model owns NO policy: it represents
// and serializes, nothing more. Arena-owned; deterministic emission (sorted
// symbol/section order, no timestamps, no addresses, no host qsort/printf/time).
//
// Symbols and relocations are first-class arrays attached to the object/section,
// never opaque sections the caller must cross-reference (docs/08 §2.2 note).
// Backends synthesize .symtab/.strtab/.rela.* on write and dissolve them on read.
#ifndef CM_OBJECT_CM_OBJECT_H
#define CM_OBJECT_CM_OBJECT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_reloc.h"      // cm_reloc_kind (arch-neutral)

// Forward decl from libcm_support. Diagnostics flow through an opaque sink passed
// as `void *` (the diag engine's cm_diag_sink), keeping the model decoupled from
// the diag headers; callers cast their cm_diag_sink* in. Errors are also returned
// via cm_status so a NULL sink is always valid.
typedef struct cm_arena cm_arena;

// ---------------------------------------------------------------------------
// Enumerations (docs/08 §2.2). Fixed underlying types so values are stable
// across translation units and on disk.
// ---------------------------------------------------------------------------

typedef enum cm_format : uint8_t {
    CM_FMT_UNKNOWN = 0,
    CM_FMT_CMO,            // our in-house format (self-compatible only)
    CM_FMT_ELF,            // ELF64 (ELFCLASS64) — read + write
    CM_FMT_MACHO,          // later
    CM_FMT_COFF,           // later (PE/COFF)
} cm_format;

// `cm_arch` is owned HERE per docs/08 §2.2. src/codegen/cm_target.h carries a
// guarded stand-in under the SAME guard with the SAME numbering; this is the
// canonical owner and the value layout MUST stay identical (X86_64 == 0).
#ifndef CM_ARCH_DEFINED
#define CM_ARCH_DEFINED
typedef enum cm_arch : uint8_t {
    CM_ARCH_X86_64 = 0,    // SysV
    CM_ARCH_AARCH64,       // AAPCS64
    // CM_ARCH_RISCV64     // later
} cm_arch;
#endif
// "no arch" sentinel kept out of the enum to preserve the codegen layout.
#define CM_ARCH_NONE ((cm_arch)0xFF)

typedef enum cm_byteorder : uint8_t {
    CM_BYTEORDER_LE = 0,   // both targets are LE; CMO is always LE
    CM_BYTEORDER_BE = 1,   // modeled but unused for now
} cm_byteorder;

typedef enum cm_obj_kind : uint8_t {
    CM_OBJ_REL  = 1,       // relocatable object (.o)
    CM_OBJ_EXEC = 2,       // executable
    CM_OBJ_DYN  = 3,       // shared object / PIE
    CM_OBJ_CORE = 4,       // read-only; introspection
} cm_obj_kind;

// ---- sections ----
typedef enum cm_sec_kind : uint8_t {
    CM_SEC_NULL = 0,
    CM_SEC_PROGBITS,       // code/data with bytes on disk
    CM_SEC_NOBITS,         // .bss — size only, no bytes
    CM_SEC_SYMTAB,         // symbol table (model owns it separately)
    CM_SEC_STRTAB,         // string table
    CM_SEC_RELOC,          // relocation table for a target section
    CM_SEC_NOTE,           // ELF notes / CMO notes
    CM_SEC_GROUP,          // COMDAT/section group
    CM_SEC_CMIR,           // serialized CMIR (CMO LTO container) — §3.6
    CM_SEC_OTHER,          // anything carried verbatim (round-trip)
} cm_sec_kind;

#define CM_SEC_F_ALLOC   (1u << 0)   // occupies memory at runtime
#define CM_SEC_F_WRITE   (1u << 1)   // writable at runtime
#define CM_SEC_F_EXEC    (1u << 2)   // executable
#define CM_SEC_F_MERGE   (1u << 3)   // mergeable constant pool
#define CM_SEC_F_STRINGS (1u << 4)   // NUL-terminated strings (with MERGE)
#define CM_SEC_F_GROUP   (1u << 5)   // member of a COMDAT group
#define CM_SEC_F_TLS     (1u << 6)   // thread-local storage
#define CM_SEC_F_LINKORD (1u << 7)   // SHF_LINK_ORDER semantics

// ---- symbols ----
typedef enum cm_bind : uint8_t {
    CM_BIND_LOCAL = 0, CM_BIND_GLOBAL = 1, CM_BIND_WEAK = 2,
} cm_bind;

typedef enum cm_sym_type : uint8_t {
    CM_SYM_NOTYPE = 0, CM_SYM_FUNC, CM_SYM_OBJECT, CM_SYM_SECTION,
    CM_SYM_FILE, CM_SYM_TLS, CM_SYM_IFUNC, CM_SYM_COMMON,
} cm_sym_type;

typedef enum cm_vis : uint8_t {
    CM_VIS_DEFAULT = 0, CM_VIS_HIDDEN, CM_VIS_PROTECTED, CM_VIS_INTERNAL,
} cm_vis;

// Model section-index sentinels (NOT ELF SHN_* values; mapped at the boundary).
#define CM_SHN_UNDEF   UINT32_C(0xFFFFFFFF)   // undefined/external
#define CM_SHN_ABS     UINT32_C(0xFFFFFFFE)   // absolute value
#define CM_SHN_COMMON  UINT32_C(0xFFFFFFFD)   // tentative/common
#define CM_NO_INDEX    UINT32_C(0xFFFFFFFC)

// ---------------------------------------------------------------------------
// Structures (docs/08 §2.2). Semantics are binding; field order may be refined.
// ---------------------------------------------------------------------------

typedef struct cm_reloc {
    uint64_t      offset;     // offset within the owning section
    uint32_t      sym;        // index into cm_obj.syms[]
    cm_reloc_kind kind;       // ARCH-NEUTRAL intent (cm_reloc.h §4)
    int64_t       addend;     // explicit (RELA-style); always explicit in model
} cm_reloc;

typedef struct cm_section {
    const char  *name;        // interned; never NULL
    cm_sec_kind  kind;
    uint32_t     flags;       // CM_SEC_F_*
    uint64_t     vaddr;       // 0 for unlinked .o
    uint64_t     size;        // logical size (== data length unless NOBITS)
    uint32_t     align;       // power of two; >= 1
    uint32_t     entsize;     // for tables/merge sections; 0 if N/A

    const uint8_t *data;      // NULL iff NOBITS; else `size` bytes

    cm_reloc    *relocs;      // relocations targeting THIS section
    size_t       nreloc;

    // backend round-trip escape hatch (verbatim preservation):
    uint32_t     fmt_type;    // raw on-disk type (ELF sh_type / COFF char.)
    uint64_t     fmt_flags;   // raw on-disk flags
    uint32_t     link;        // model index into secs[] / symtab, or CM_NO_INDEX
    uint32_t     info;        // raw sh_info-style field
    uint32_t     group_id;    // COMDAT group key, or 0
} cm_section;

typedef struct cm_symbol {
    const char  *name;        // interned; "" for anonymous
    uint32_t     section;     // model section index, or CM_SHN_* sentinel
    uint64_t     value;       // offset within section / abs value / common align
    uint64_t     size;
    cm_bind      bind;
    cm_sym_type  type;
    cm_vis       vis;
    bool         is_defined;  // derived: section != CM_SHN_UNDEF
    uint32_t     name_off_cache;  // writer scratch (strtab offset); not authoritative
} cm_symbol;

typedef struct cm_obj {
    cm_format    format;
    cm_arch      arch;
    cm_byteorder order;
    cm_obj_kind  kind;
    uint32_t     abi_os;      // ELF OSABI (0 = SysV); informational
    uint32_t     fmt_flags;   // e_flags-style (arch flags)

    cm_section  *secs;  size_t nsec;
    cm_symbol   *syms;  size_t nsym;   // unified; LOCAL<GLOBAL<WEAK on write

    cm_arena    *arena;       // owns all interned strings + decoded buffers
} cm_obj;

// ---------------------------------------------------------------------------
// Component-local error enum (docs/08 §2.3). DISTINCT from canonical cm_status;
// mapped into cm_status at the public boundary by cm_obj_status_to_status().
// ---------------------------------------------------------------------------
typedef enum cm_obj_status : int {
    CM_OBJ_OK = 0,
    CM_E_BADMAGIC,      // not a recognized format
    CM_E_TRUNCATED,     // header/section/table extends past EOF
    CM_E_MALFORMED,     // structurally invalid (bad offsets, cycles, overlaps)
    CM_E_UNSUPPORTED,   // recognized but unsupported (ELF32, BE, unknown reloc)
    CM_E_VERSION,       // CMO version mismatch
    CM_E_VERIFY,        // failed post-load / pre-write invariant check
    CM_E_IO,            // underlying read/write error
} cm_obj_status;

#include "cm_status.h"   // canonical cm_status for the public verbs

// Map the component-local status into the canonical one (docs/08 §2.3).
[[nodiscard]] cm_status cm_obj_status_to_status(cm_obj_status s);

// ---------------------------------------------------------------------------
// Top-level verbs (docs/08 §2.3).
// ---------------------------------------------------------------------------

// Detect format by magic without fully parsing. Never reads OOB.
[[nodiscard]] cm_format cm_obj_sniff(const uint8_t *buf, size_t len);

// Read whatever format `buf`/`len` hold into `into`; produces a fully-verified
// model or a hard error with a diagnostic on `diag` (diag may be NULL).
[[nodiscard]] cm_status cm_obj_read(const uint8_t *buf, size_t len,
                                    cm_arena *into, void *diag,
                                    cm_obj **out);

// Serialize `o` to `fmt` into an arena-owned byte span (*out_data/*out_len).
// Runs cm_obj_verify() first. Deterministic, byte-identical across runs.
[[nodiscard]] cm_status cm_obj_write(const cm_obj *o, cm_format fmt,
                                     cm_arena *scratch, void *diag,
                                     const uint8_t **out_data, size_t *out_len);

// Standalone verifier (boundary check). Pure; no I/O.
[[nodiscard]] cm_status cm_obj_verify(const cm_obj *o, void *diag);

// ---------------------------------------------------------------------------
// Model construction helpers (used by emitter / cmas / readers). Arena-owned.
// ---------------------------------------------------------------------------

// Allocate a zeroed cm_obj bound to `arena`. arch/kind set; order = LE.
[[nodiscard]] cm_obj *cm_obj_new(cm_arena *arena, cm_arch arch, cm_obj_kind kind);

// Append a section (shallow copy of `tmpl`; name must be arena/interned).
// Returns the model section index, or CM_NO_INDEX on limit.
[[nodiscard]] uint32_t cm_obj_add_section(cm_obj *o, const cm_section *tmpl);

// Append a symbol (shallow copy). Returns the model symbol index.
[[nodiscard]] uint32_t cm_obj_add_symbol(cm_obj *o, const cm_symbol *tmpl);

// Sort symbols into canonical order (LOCAL<GLOBAL<WEAK, then name/section/value)
// and relocations within each section by offset. Call before write; idempotent.
// Returns the rebuilt symbol-index remap (old->new) in *remap (arena-owned, len
// nsym) so callers can fix reloc.sym; pass NULL if no relocs reference symbols.
[[nodiscard]] cm_status cm_obj_canonicalize(cm_obj *o, uint32_t **remap);

#endif // CM_OBJECT_CM_OBJECT_H
