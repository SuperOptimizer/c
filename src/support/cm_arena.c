// cm_arena.c — implementation of the bump/region allocator (docs/02 §2).
//
// Block list: each block is a header followed by its slab. The arena bumps a
// cursor within the current block; an oversized request (> block payload) gets
// its own dedicated block. reset rewinds to the first block; mark/reset_to
// rewind to an arbitrary earlier point (docs/02 §2.2).
//
// Determinism (docs/02 §2.1, I4): the bump allocator yields the same relative
// layout for the same allocation sequence. No address is ever serialized.
//
// OOM is fatal (docs/02 §2.6): we emit a fixed banner and abort. libcm_support
// is the lowest layer and holds no context, so the fatal path is self-contained
// here rather than calling up into a context handler.

#include "cm_arena.h"

#include <stdalign.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>   // write, STDERR_FILENO
#include <stdlib.h>   // abort

#include "cm_platform.h"
#include "cm_panic.h"

// Default block payload size (docs/02 §2.2: e.g. 64 KiB).
#define CM_ARENA_DEFAULT_BLOCK ((size_t)(64u * 1024u))

// One block: a header immediately followed by `cap` payload bytes. The whole
// region (header + payload) is a single cm_os_alloc, so cm_os_free needs the
// total length, which we store in `total`.
typedef struct cm_arena_block {
    struct cm_arena_block *next;   // next block in the list (older blocks)
    size_t                 cap;    // payload capacity in bytes
    size_t                 used;   // payload bytes consumed (the bump cursor)
    size_t                 total;  // header + payload bytes (for cm_os_free)
    // payload follows here; obtained via cm_block_payload().
} cm_arena_block;

struct cm_arena {
    cm_arena_block *head;          // current (newest) block; nullptr if empty
    size_t          block_size;    // default payload size for fresh blocks
    uint64_t        bytes_used;    // live bytes across all blocks (for stats)
    uint64_t        bytes_reserved;
    uint64_t        blocks;
    uint64_t        peak_used;
    // The arena header is its own small cm_os_alloc; blocks are owned by the
    // linked list and freed in cm_arena_destroy.
};

// Header size rounded up to max alignment so payload[0] is maximally aligned.
static size_t cm_arena_block_header_size(void) {
    size_t hs = sizeof(cm_arena_block);
    size_t a = alignof(max_align_t);
    return (hs + (a - 1)) & ~(a - 1);
}

// Payload base of a block: just past the header, max-aligned. The header is
// allocated so that the payload begins at a max_align_t boundary.
static unsigned char *cm_block_payload(cm_arena_block *b) {
    return (unsigned char *)b + cm_arena_block_header_size();
}

// The single fatal-abort primitive (cm_panic.h), defined here because cm_arena
// is the first link-level user of it and the build graph has no separate
// cm_panic node. Deterministic banner to stderr (no printf / locale), then
// abort (docs/02 §2.6, §5.1).
[[noreturn]] void cm_panic(const char *msg) {
    static const char pre[]  = "cm: fatal: ";
    static const char post[] = "\n";
    const char *m = msg ? msg : "(null)";
    (void)!write(STDERR_FILENO, pre, sizeof pre - 1);
    (void)!write(STDERR_FILENO, m, strlen(m));
    (void)!write(STDERR_FILENO, post, sizeof post - 1);
    abort();
}

static bool cm_is_pow2(size_t x) { return x != 0 && (x & (x - 1)) == 0; }

cm_arena *cm_arena_create(size_t block_hint) {
    cm_arena *a = (cm_arena *)cm_os_alloc(sizeof *a);
    if (!a) return nullptr;
    a->head = nullptr;
    a->block_size = block_hint ? block_hint : CM_ARENA_DEFAULT_BLOCK;
    a->bytes_used = 0;
    a->bytes_reserved = 0;
    a->blocks = 0;
    a->peak_used = 0;
    return a;
}

void cm_arena_destroy(cm_arena *a) {
    if (!a) return;
    cm_arena_block *b = a->head;
    while (b) {
        cm_arena_block *next = b->next;
        cm_os_free(b, b->total);
        b = next;
    }
    cm_os_free(a, sizeof *a);
}

// Chain a new block with payload capacity >= need. Aborts on OOM.
static cm_arena_block *cm_arena_grow(cm_arena *a, size_t need) {
    size_t payload = a->block_size;
    if (need > payload) payload = need;  // oversized request: dedicated block
    size_t hs = cm_arena_block_header_size();
    size_t total = hs + payload;
    if (total < payload) cm_panic("block size overflow");

    // RAM safety cap: a runaway/pathological compile (e.g. a fuzz-generated
    // monster, or a real unbounded-allocation bug in a pass) must die cleanly
    // here rather than mmap until the whole machine OOMs. The cap is a
    // high-water bound on bytes reserved by THIS arena; override via
    // CM_ARENA_MAX_MB (0 = unlimited). Default 3 GiB — far above any real TU
    // (cm self-hosts well under this) but well below "take down the host".
    {
        static size_t cap_bytes = SIZE_MAX;   // computed once
        if (cap_bytes == SIZE_MAX) {
            const char *e = getenv("CM_ARENA_MAX_MB");
            unsigned long mb = 3072;          // 3 GiB default
            if (e && *e) { mb = 0; for (const char *p = e; *p >= '0' && *p <= '9'; p++) mb = mb*10 + (unsigned long)(*p-'0'); }
            cap_bytes = (mb == 0) ? 0 : (size_t)mb * 1024u * 1024u;  // 0 => unlimited
        }
        if (cap_bytes && a->bytes_reserved + (uint64_t)total > (uint64_t)cap_bytes)
            cm_panic("arena memory limit exceeded (CM_ARENA_MAX_MB) — likely a "
                     "runaway/pathological compile");
    }

    cm_arena_block *b = (cm_arena_block *)cm_os_alloc(total);
    if (!b) cm_panic("out of memory");
    b->next = a->head;
    b->cap = payload;
    b->used = 0;
    b->total = total;
    a->head = b;
    a->bytes_reserved += (uint64_t)total;
    a->blocks += 1;
    return b;
}

[[nodiscard]] void *cm_arena_alloc(cm_arena *a, size_t size, size_t align) {
    if (!a) cm_panic("alloc on null arena");
    if (!cm_is_pow2(align)) cm_panic("alignment not a power of two");

    // Align the ABSOLUTE pointer, not just the offset: the block payload base is
    // only max_align_t-aligned, so for over-alignment (align > max_align_t,
    // docs/02 §2.3) we must round the (payload + used) address up to `align`.
    cm_arena_block *b = a->head;
    size_t off = 0;
    if (b) {
        unsigned char *base = cm_block_payload(b);
        uintptr_t cur = (uintptr_t)base + (uintptr_t)b->used;
        uintptr_t aligned = (cur + (align - 1)) & ~(uintptr_t)(align - 1);
        off = (size_t)(aligned - (uintptr_t)base);
        if (off > b->cap || size > b->cap - off) b = nullptr;  // does not fit
    }
    if (!b) {
        // Need a block big enough for aligned `size`. Reserve align-1 slack so
        // the aligned cursor always fits regardless of the slab's base.
        size_t need = size;
        if (align > 1) {
            need = size + (align - 1);
            if (need < size) cm_panic("allocation size overflow");
        }
        b = cm_arena_grow(a, need);
        unsigned char *base = cm_block_payload(b);
        uintptr_t cur = (uintptr_t)base + (uintptr_t)b->used;
        uintptr_t aligned = (cur + (align - 1)) & ~(uintptr_t)(align - 1);
        off = (size_t)(aligned - (uintptr_t)base);
    }
    unsigned char *p = cm_block_payload(b) + off;
    b->used = off + size;
    a->bytes_used += (uint64_t)size;
    if (a->bytes_used > a->peak_used) a->peak_used = a->bytes_used;
    return p;
}

[[nodiscard]] void *cm_arena_calloc(cm_arena *a, size_t n, size_t size,
                                    size_t align) {
    size_t bytes;
    if (n != 0 && size > (size_t)-1 / n) cm_panic("calloc overflow");
    bytes = n * size;
    void *p = cm_arena_alloc(a, bytes, align);
    if (bytes) memset(p, 0, bytes);
    return p;
}

[[nodiscard]] char *cm_arena_strdup(cm_arena *a, const char *s) {
    size_t n = s ? strlen(s) : 0;
    char *p = (char *)cm_arena_alloc(a, n + 1, alignof(char));
    if (n) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

[[nodiscard]] void *cm_arena_memdup(cm_arena *a, const void *p, size_t n,
                                    size_t align) {
    void *q = cm_arena_alloc(a, n, align);
    if (n) memcpy(q, p, n);
    return q;
}

void cm_arena_reset(cm_arena *a) {
    if (!a) return;
    // Keep the newest block, free the rest, rewind the cursor. Freeing the tail
    // keeps reset O(extra blocks) and steady-state allocation-free for a phase
    // whose peak fits one block.
    cm_arena_block *keep = a->head;
    if (keep) {
        cm_arena_block *b = keep->next;
        while (b) {
            cm_arena_block *next = b->next;
            a->bytes_reserved -= (uint64_t)b->total;
            a->blocks -= 1;
            cm_os_free(b, b->total);
            b = next;
        }
        keep->next = nullptr;
        keep->used = 0;
    }
    a->bytes_used = 0;
    // peak_used is a high-water mark and intentionally preserved across resets.
}

cm_arena_marker cm_arena_mark(const cm_arena *a) {
    cm_arena_marker m = { nullptr, 0 };
    if (a && a->head) {
        m.block = a->head;
        m.offset = a->head->used;
    }
    return m;
}

void cm_arena_reset_to(cm_arena *a, cm_arena_marker m) {
    if (!a) return;
    if (m.block == nullptr) {
        // Mark was taken on an empty arena: free everything.
        cm_arena_reset(a);
        if (a->head) {
            // reset keeps one block; for an empty-mark rewind we also clear it.
            a->head->used = 0;
        }
        return;
    }
    // Free every block newer than the marked block, then restore its cursor.
    // Recompute bytes_used by summing remaining blocks' `used`.
    cm_arena_block *b = a->head;
    while (b && b != (cm_arena_block *)m.block) {
        cm_arena_block *next = b->next;
        a->bytes_reserved -= (uint64_t)b->total;
        a->blocks -= 1;
        cm_os_free(b, b->total);
        b = next;
    }
    a->head = b;                 // b is the marked block (or nullptr if missing)
    uint64_t live = 0;
    if (b) {
        b->used = m.offset;
        for (cm_arena_block *q = b; q; q = q->next) live += (uint64_t)q->used;
    }
    a->bytes_used = live;
}

cm_arena_stats cm_arena_get_stats(const cm_arena *a) {
    cm_arena_stats s = { 0, 0, 0, 0 };
    if (a) {
        s.bytes_used = a->bytes_used;
        s.bytes_reserved = a->bytes_reserved;
        s.blocks = a->blocks;
        s.peak_used = a->peak_used;
    }
    return s;
}

// adversarial-review touch
