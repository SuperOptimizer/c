// cm_archive.h — System V / GNU `ar` archive reader + writer (docs/08 §7).
//
// Shared by cmld (consumes .a inputs, pulls members that satisfy undefined
// symbols) and cmar (creates/lists/extracts archives + ranlib symbol index).
// External-compatible: our .a is consumed by system ld; we consume system .a.
//
// Determinism (docs/08 §7.1, §7.3): mtime/uid/gid written as 0, mode fixed
// 0100644, members in command-line order, symbol index SORTED by symbol name.
// No timestamps regardless of SOURCE_DATE_EPOCH (we always emit 0).
#ifndef CM_LD_CM_ARCHIVE_H
#define CM_LD_CM_ARCHIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_arena.h"
#include "cm_status.h"

#define CM_AR_MAGIC      "!<arch>\n"
#define CM_AR_THIN_MAGIC "!<thin>\n"
#define CM_AR_MAGIC_LEN  8
#define CM_AR_HDR_SIZE   60

// One member of a parsed archive. `name` is the logical member name (long-name
// table resolved); `data`/`size` point into the source buffer (fat) or into a
// lazily-read file (thin). `offset` is the byte offset of the member header in
// the archive file (the value the symbol index references).
typedef struct cm_ar_member {
    const char    *name;     // arena-interned logical name
    const uint8_t *data;     // member bytes (NULL until loaded for thin members)
    size_t         size;     // member size in bytes
    uint64_t       offset;   // header offset within the archive file
    const char    *path;     // thin: filesystem path to the member; else NULL
} cm_ar_member;

// A parsed archive (all members, in file order). Symbol index is NOT exposed as
// a structure — cmld re-derives defined-symbol → member by reading each member
// through libcm_object, which works uniformly for CMO and ELF (docs/09 §5.1).
typedef struct cm_archive {
    bool          thin;
    cm_ar_member *members;
    size_t        nmember;
} cm_archive;

// Sniff: does `buf`/`len` begin with an ar magic (fat or thin)?
[[nodiscard]] bool cm_archive_sniff(const uint8_t *buf, size_t len);

// Parse an in-memory archive. `base_dir` resolves thin-member relative paths
// (may be NULL → "."). Members' bytes are referenced in-place for fat archives;
// thin members carry `path` and are loaded on demand by the caller.
[[nodiscard]] cm_status cm_archive_read(const uint8_t *buf, size_t len,
                                        const char *base_dir, cm_arena *arena,
                                        cm_archive *out);

// A member to be written. `name` is the on-disk member name; `data`/`size` its
// bytes (ignored for thin archives, which store `path`).
typedef struct cm_ar_input {
    const char    *name;
    const uint8_t *data;
    size_t         size;
    const char    *path;     // thin only: stored path reference
} cm_ar_input;

// Serialize `n` members into a deterministic System V archive (fat unless
// `thin`). When `with_index` is set, an up-front `/` symbol-index member maps
// every defined global symbol (read from each member via libcm_object) to its
// member offset, sorted by name. Output is arena-owned.
[[nodiscard]] cm_status cm_archive_write(const cm_ar_input *members, size_t n,
                                         bool thin, bool with_index,
                                         cm_arena *arena,
                                         const uint8_t **out_data,
                                         size_t *out_len);

#endif // CM_LD_CM_ARCHIVE_H
