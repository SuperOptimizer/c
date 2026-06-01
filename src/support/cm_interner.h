// cm_interner.h — string interner (docs/02 §3.4).
//
// Interning maps each distinct string to a small dense integer id (cm_strid,
// uint32_t per docs/13 [02-OQ4]) and a stable canonical pointer. Comparing ids
// is O(1); the pointer is stable for the interner's lifetime. Used pervasively:
// identifiers, section/symbol names, paths.
//
// DETERMINISM CAVEAT (docs/02 §3.4, §7.3): ids are assigned in first-encounter
// order, which is stable for a fixed input but is NOT a stable key for emission —
// two inputs (or two visit orders) could assign different ids to the same
// string. Therefore emitted collections MUST be sorted by the interned string's
// BYTES (via cm_intern_str), never by cm_strid. Ids are an in-memory accelerator
// only.
#ifndef CM_SUPPORT_CM_INTERNER_H
#define CM_SUPPORT_CM_INTERNER_H

#include <stddef.h>
#include <stdint.h>

#include "cm_arena.h"

typedef uint32_t cm_strid;          // 0 reserved = "no string"
enum { CM_STRID_NONE = 0 };

typedef struct cm_interner cm_interner;

// Create an interner backed by `arena` (required; the interner's strings and
// tables live in it and die with it). Returns nullptr only if arena is null.
[[nodiscard]] cm_interner *cm_interner_create(cm_arena *arena);

// Intern a byte span / C string. Returns its id (stable for this interner).
// Interning the empty string yields a real non-NONE id distinct from
// CM_STRID_NONE. Aborts on OOM (arena path) or if the id space is exhausted.
cm_strid cm_intern(cm_interner *in, const char *s, size_t len);
cm_strid cm_intern_cstr(cm_interner *in, const char *s);

// Resolve an id back to its canonical NUL-terminated bytes. *len_out (if
// non-null) receives the length excluding the terminator. CM_STRID_NONE returns
// "" with length 0. An out-of-range id aborts (programmer error).
const char *cm_intern_str(const cm_interner *in, cm_strid id, size_t *len_out);

// Number of distinct strings interned (excludes CM_STRID_NONE).
size_t cm_interner_count(const cm_interner *in);

#endif // CM_SUPPORT_CM_INTERNER_H
