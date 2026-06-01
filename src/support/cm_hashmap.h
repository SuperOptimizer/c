// cm_hashmap.h — open-addressing hash map keyed by bytes / u64 / interned id
// (docs/02 §3.3).
//
// THE determinism rule (docs/02 §3.1): iteration order MUST NEVER depend on hash
// values, addresses, or insertion-time layout. Therefore this map exposes NO
// bucket walk and NO "internal order" iterator. The only ordered views are:
//   * insertion order  — cm_map_entries_insertion_order (requires the map to be
//                        created with track_insertion_order == true);
//   * stable sort      — cm_map_entries_sorted (caller supplies a comparator over
//                        a STABLE key; this is the canonical emission path, §7.3).
//
// The hash seed is a fixed compile-time constant (docs/02 §3.6 C3): no per-run
// randomization, so lookups are reproducible (and never observable in output
// anyway). Backing storage is a single slab from an arena or the OS allocator.
#ifndef CM_SUPPORT_CM_HASHMAP_H
#define CM_SUPPORT_CM_HASHMAP_H

#include <stddef.h>
#include <stdint.h>

#include "cm_arena.h"
#include "cm_status.h"
#include "cm_vector.h"

typedef struct cm_map cm_map;

// A view of one entry, handed out by the (deterministic) iteration calls. `key`
// points into map-owned storage; `value` points at the inline payload slot.
typedef struct {
    const void *key;      // key bytes (for U64 keys, the 8 little-endian bytes)
    size_t      key_len;  // key length in bytes (8 for U64)
    void       *value;    // pointer to the value payload (value_size bytes)
} cm_map_entry;

typedef enum {
    CM_MAP_KEY_BYTES,     // arbitrary byte span
    CM_MAP_KEY_U64,       // 64-bit integer key
    CM_MAP_KEY_INTERNED,  // a cm_strid (treated as 4 key bytes)
} cm_map_keykind;

// Create a map. `arena` nullptr ⇒ heap-backed (call cm_map_destroy to release).
// `value_size` may be 0 for a set. `track_insertion_order` enables the
// insertion-order view (costs one parallel vector of indices).
[[nodiscard]] cm_map *cm_map_create(cm_arena *arena, cm_map_keykind kk,
                                    size_t value_size,
                                    bool track_insertion_order);

// Release a heap-backed map (no-op for arena-backed; those die with the arena).
void cm_map_destroy(cm_map *m);

// Lookup. Returns the value slot, or nullptr if absent.
[[nodiscard]] void *cm_map_get(const cm_map *m, const void *key, size_t key_len);

// Insert-or-find. Returns the value slot (zero-initialized on first insert).
// *inserted (if non-null) reports whether the key was newly added. Aborts on OOM.
[[nodiscard]] void *cm_map_put(cm_map *m, const void *key, size_t key_len,
                               bool *inserted);

// Remove a key. Returns true if it was present.
bool   cm_map_remove(cm_map *m, const void *key, size_t key_len);
size_t cm_map_count(const cm_map *m);

// Convenience for U64 keys.
[[nodiscard]] void *cm_map_get_u64(const cm_map *m, uint64_t key);
[[nodiscard]] void *cm_map_put_u64(cm_map *m, uint64_t key, bool *inserted);

// ---- The ONLY iteration entry points (both deterministic) ----

// Append entries in insertion order into `out` (a cm_vec of cm_map_entry,
// already initialized by the caller). Returns CM_ERR_UNSUPPORTED if the map was
// not created with track_insertion_order.
[[nodiscard]] cm_status cm_map_entries_insertion_order(const cm_map *m,
                                                       cm_vec *out);

// Append entries sorted by `cmp` (a STABLE comparator over entry keys/values)
// into `out`. This is the canonical path for emitted collections (docs/02 §7.3):
// the comparator must order by a stable key (name bytes, deterministic offsets),
// never by a cm_strid, pointer, or hash. `scratch_arena` (nullptr ⇒ heap) backs
// the sort buffer.
[[nodiscard]] cm_status cm_map_entries_sorted(
    const cm_map *m, cm_vec *out,
    int (*cmp)(const cm_map_entry *, const cm_map_entry *, void *ctx),
    void *ctx, cm_arena *scratch_arena);

#endif // CM_SUPPORT_CM_HASHMAP_H
