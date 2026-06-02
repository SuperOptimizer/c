// cm_cmo.h — the CMO in-house object format (docs/08 §3).
//
// Self-compatible only. Fixed-width, little-endian, naturally aligned, versioned,
// mmap-parseable with O(1) table lookups and NO timestamps. Reader + writer plug
// into the format-neutral model (cm_object.h). Canonical layout makes byte-output
// a pure function of the model -> byte-idempotent (read(CMO) -> write(CMO)).
#ifndef CM_OBJECT_CM_CMO_H
#define CM_OBJECT_CM_CMO_H

#include <stddef.h>
#include <stdint.h>

#include "cm_object.h"

#define CM_CMO_MAGIC   0x004F4D43u   // "CMO\0" little-endian
#define CM_CMO_VERSION 1u

// On-disk header (fixed 64 bytes, 8-aligned). All fields LE on disk; this struct
// is the logical layout, serialized field-by-field (never blitted) for host
// independence.
typedef struct {
    uint32_t magic;        // CM_CMO_MAGIC
    uint16_t version;      // CM_CMO_VERSION; bump = incompatible
    uint8_t  arch;         // cm_arch
    uint8_t  kind;         // cm_obj_kind
    uint8_t  byteorder;    // always CM_BYTEORDER_LE (0)
    uint8_t  reserved0[3];
    uint32_t fmt_flags;    // arch sub-flags (mirrors ELF e_flags)

    uint64_t shdr_off;
    uint32_t shdr_count;
    uint32_t shdr_entsize; // == 64

    uint64_t sym_off;
    uint32_t sym_count;
    uint32_t sym_entsize;  // == 32

    uint64_t str_off;
    uint64_t str_size;

    uint64_t file_size;    // total bytes; == actual length
    uint8_t  reserved1[8]; // zero
} cm_cmo_header;           // logical layout; on-disk size == CM_CMO_HDR_SIZE (80)

typedef struct {
    uint64_t name_off;
    uint64_t payload_off;  // 0 for NOBITS
    uint64_t size;
    uint64_t vaddr;
    uint32_t align;
    uint32_t entsize;
    uint8_t  kind;         // cm_sec_kind
    uint8_t  reserved[3];
    uint32_t flags;        // CM_SEC_F_*
    uint64_t reloc_off;    // 0 if none
    uint32_t reloc_count;
    uint32_t group_id;
} cm_cmo_shdr;             // sizeof == 64

typedef struct {
    uint64_t name_off;
    uint64_t value;
    uint64_t size;
    uint32_t section;      // section index or CM_SHN_* sentinel
    uint8_t  bind;
    uint8_t  type;
    uint8_t  vis;
    uint8_t  reserved;
} cm_cmo_sym;              // sizeof == 32

typedef struct {
    uint64_t offset;
    uint32_t sym;
    uint32_t kind;         // cm_reloc_kind underlying value (no remap)
    int64_t  addend;
} cm_cmo_rel;              // sizeof == 24

// CMIR-in-CMO framing header (docs/08 §3.6); the IR blob follows.
typedef struct {
    uint32_t magic;             // 0x52494D43 -> "CMIR"
    uint16_t container_version;
    uint16_t ir_version;
    uint64_t ir_byte_len;
} cm_cmir_frame;
#define CM_CMIR_MAGIC 0x52494D43u

#define CM_CMO_HDR_SIZE   80u
#define CM_CMO_SHDR_SIZE  64u
#define CM_CMO_SYM_SIZE   32u
#define CM_CMO_REL_SIZE   24u

// Backend entry points (called via cm_obj_read/write dispatch).
[[nodiscard]] cm_obj_status cm_cmo_read(const uint8_t *buf, size_t len,
                                        cm_arena *into, cm_obj **out,
                                        const char **err);
[[nodiscard]] cm_obj_status cm_cmo_write(const cm_obj *o, cm_arena *scratch,
                                         const uint8_t **out_data, size_t *out_len,
                                         const char **err);

#endif // CM_OBJECT_CM_CMO_H
