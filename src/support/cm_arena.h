// cm_arena.h — bump/region allocator for libcm_support (docs/02 §2).
//
// An arena is a singly linked list of contiguous blocks. Allocation is an O(1)
// bump within the current block; a new block is chained when a request does not
// fit. There is no per-object free: a whole arena is reset or destroyed at a
// phase boundary (docs/02 §2.1). Backing memory comes from cm_os_alloc /
// cm_os_free (cm_platform.h).
//
// OOM is fatal (docs/02 §2.6): cm_arena_alloc never returns nullptr on a
// successful call; on backing-allocation failure it aborts the process with a
// defined exit code rather than propagating a status. This is the one place the
// toolchain permits abort instead of a cm_status (docs/02 §5.1).
#ifndef CM_SUPPORT_CM_ARENA_H
#define CM_SUPPORT_CM_ARENA_H

#include <stddef.h>
#include <stdint.h>

typedef struct cm_arena cm_arena;

// A rewind marker: (block, offset) within that block. In-memory only — never
// serialized, so the raw pointer here does not contravene docs/02 §7 (the
// "no raw pointers reach output" rule). See docs/02 §2.4.
typedef struct {
    void  *block;   // opaque; identifies the block live at mark time
    size_t offset;  // cursor within that block at mark time
} cm_arena_marker;

// Introspection counters (docs/02 §2.4). Fixed-width because tests/--debug-arena
// may render them; the values themselves never reach an emitted artifact.
typedef struct {
    uint64_t bytes_used;      // live bytes handed out since last reset
    uint64_t bytes_reserved;  // total bytes mapped across all blocks
    uint64_t blocks;          // number of blocks currently held
    uint64_t peak_used;       // high-water mark of bytes_used
} cm_arena_stats;

// Create/destroy. block_hint == 0 selects the default block size. Returns
// nullptr only if the very first backing allocation fails (callers at startup
// may treat that as fatal themselves); steady-state OOM during alloc aborts.
[[nodiscard]] cm_arena *cm_arena_create(size_t block_hint);
void                    cm_arena_destroy(cm_arena *a);

// Bump allocate `size` bytes aligned to `align` (a power of two). On OOM this
// aborts (docs/02 §2.6); it never returns nullptr for a valid request. A zero
// `size` returns a valid, uniquely-bumped, suitably-aligned pointer.
[[nodiscard]] void *cm_arena_alloc(cm_arena *a, size_t size, size_t align);

// As cm_arena_alloc but the returned region is zeroed. `n * size` must not
// overflow (checked; overflow aborts as a fatal limit).
[[nodiscard]] void *cm_arena_calloc(cm_arena *a, size_t n, size_t size,
                                    size_t align);

// Copy a NUL-terminated string / arbitrary span into the arena.
[[nodiscard]] char *cm_arena_strdup(cm_arena *a, const char *s);
[[nodiscard]] void *cm_arena_memdup(cm_arena *a, const void *p, size_t n,
                                    size_t align);

// Typed convenience (docs/02 §2.4).
#define CM_ARENA_NEW(a, T)      ((T *)cm_arena_alloc((a), sizeof(T), alignof(T)))
#define CM_ARENA_NEW_N(a, T, n) ((T *)cm_arena_alloc((a), sizeof(T) * (n), alignof(T)))

// Bulk lifetime control (docs/02 §2.4).
void            cm_arena_reset(cm_arena *a);                  // keep blocks, rewind
cm_arena_marker cm_arena_mark(const cm_arena *a);
void            cm_arena_reset_to(cm_arena *a, cm_arena_marker m);

cm_arena_stats  cm_arena_get_stats(const cm_arena *a);

#endif // CM_SUPPORT_CM_ARENA_H
