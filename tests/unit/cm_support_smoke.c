// cm_support_smoke.c — the spine-smoke suite (docs/11 §3.2, docs/02 §9, docs/03 §12).
//
// Exercises the libcm_support + diag spine end-to-end through their public APIs:
//   * arena alloc / reset / mark / reset_to (docs/02 §2);
//   * interner determinism — same strings sort to the same order by BYTES, and
//     a permuted intern order yields identical sorted output (docs/02 §3.4, §8.3);
//   * atomic file write + read round-trip (docs/02 §4.1);
//   * our own integer and float formatting byte-stability (docs/02 §4.2);
//   * the diag engine emitting one error + a note, rendered both human-text and
//     NDJSON (docs/03 §6).
//
// This is the canonical determinism harness target: cm_determinism_check runs the
// binary twice and asserts byte-identical stdout (docs/02 §9). All output here is
// therefore produced via our own deterministic formatting only.
#define CM_TEST_MAIN
#include "cm_test.h"

#include <string.h>
#include <stdint.h>

#include "cm_arena.h"
#include "cm_interner.h"
#include "cm_sort.h"
#include "cm_io.h"
#include "cm_bytesink.h"
#include "cm_textout.h"

#include "cm_loc.h"
#include "cm_source.h"
#include "cm_diag.h"
#include "cm_diag_engine.h"
#include "cm_diag_render.h"

// Deterministic substring search over a byte buffer (we avoid memmem, which is
// POSIX-2024/GNU and not exposed under -std=c23 -pedantic-errors).
static bool cm_contains(const void *hay, size_t hlen, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return true;
    if (nlen > hlen) return false;
    const unsigned char *h = (const unsigned char *)hay;
    for (size_t i = 0; i + nlen <= hlen; i++) {
        if (memcmp(h + i, needle, nlen) == 0) return true;
    }
    return false;
}

// --- arena ------------------------------------------------------------------
CM_TEST(arena, alloc_align_reset_mark) {
    cm_arena *a = cm_arena_create(0);
    CM_EXPECT(T, a != nullptr);
    if (a == nullptr) return;

    // Alignment honored (docs/02 §2.5 I2).
    void *p16 = cm_arena_alloc(a, 1, 16);
    CM_EXPECT_EQ(T, (int64_t)((uintptr_t)p16 % 16u), 0);
    void *p64 = cm_arena_alloc(a, 1, 64);
    CM_EXPECT_EQ(T, (int64_t)((uintptr_t)p64 % 64u), 0);

    // calloc zeroes.
    unsigned char *z = (unsigned char *)cm_arena_calloc(a, 32, 1, 1);
    int nz = 0;
    for (size_t i = 0; i < 32; i++) nz += (z[i] != 0);
    CM_EXPECT_EQ(T, nz, 0);

    // mark / reset_to rewinds (docs/02 §2.2). The bump cursor returns to the
    // marked point, so the next alloc reuses the same address.
    cm_arena_marker m = cm_arena_mark(a);
    void *q1 = cm_arena_alloc(a, 100, 8);
    cm_arena_reset_to(a, m);
    void *q2 = cm_arena_alloc(a, 100, 8);
    CM_EXPECT(T, q1 == q2);

    // strdup round-trips.
    char *s = cm_arena_strdup(a, "hello");
    CM_EXPECT(T, strcmp(s, "hello") == 0);

    cm_arena_reset(a);
    CM_EXPECT_EQ(T, (int64_t)cm_arena_get_stats(a).bytes_used, 0);

    cm_arena_destroy(a);
}

// --- interner determinism ---------------------------------------------------
// Comparator over interned ids that orders by the canonical BYTES, never by id
// (docs/02 §3.4): this is the only id-independent emission key.
typedef struct { const cm_interner *in; } cm_byte_cmp_ctx;

static int cm_cmp_strid_by_bytes(const void *pa, const void *pb, void *vctx) {
    cm_byte_cmp_ctx *c = (cm_byte_cmp_ctx *)vctx;
    cm_strid a = *(const cm_strid *)pa;
    cm_strid b = *(const cm_strid *)pb;
    const char *sa = cm_intern_str(c->in, a, nullptr);
    const char *sb = cm_intern_str(c->in, b, nullptr);
    return strcmp(sa, sb);
}

// Intern the same set of strings in two DIFFERENT orders; assert that sorting
// each id set by bytes yields the identical string sequence (docs/02 §8.3).
CM_TEST(interner, id_independent_sorted_output) {
    static const char *order_a[] = { "delta", "alpha", "charlie", "bravo", "alpha" };
    static const char *order_b[] = { "bravo", "charlie", "alpha", "delta", "charlie" };
    const size_t na = sizeof order_a / sizeof order_a[0];
    const size_t nb = sizeof order_b / sizeof order_b[0];

    cm_arena *aa = cm_arena_create(0);
    cm_arena *ab = cm_arena_create(0);
    cm_interner *ia = cm_interner_create(aa);
    cm_interner *ib = cm_interner_create(ab);

    cm_strid ids_a[8]; size_t cnt_a = 0;
    for (size_t i = 0; i < na; i++) {
        cm_strid id = cm_intern_cstr(ia, order_a[i]);
        bool seen = false;
        for (size_t j = 0; j < cnt_a; j++) if (ids_a[j] == id) seen = true;
        if (!seen) ids_a[cnt_a++] = id;
    }
    cm_strid ids_b[8]; size_t cnt_b = 0;
    for (size_t i = 0; i < nb; i++) {
        cm_strid id = cm_intern_cstr(ib, order_b[i]);
        bool seen = false;
        for (size_t j = 0; j < cnt_b; j++) if (ids_b[j] == id) seen = true;
        if (!seen) ids_b[cnt_b++] = id;
    }

    // Dedup interning gives 4 distinct strings in both.
    CM_EXPECT_EQ(T, (int64_t)cnt_a, 4);
    CM_EXPECT_EQ(T, (int64_t)cnt_b, 4);

    cm_byte_cmp_ctx ca = { .in = ia };
    cm_byte_cmp_ctx cb = { .in = ib };
    CM_EXPECT_EQ(T, (int64_t)cm_sort_stable(ids_a, cnt_a, sizeof ids_a[0],
                                            cm_cmp_strid_by_bytes, &ca), CM_OK);
    CM_EXPECT_EQ(T, (int64_t)cm_sort_stable(ids_b, cnt_b, sizeof ids_b[0],
                                            cm_cmp_strid_by_bytes, &cb), CM_OK);

    // The sorted-by-bytes sequences must be byte-identical strings even though
    // the underlying ids differ between the two interners.
    bool same = true;
    for (size_t i = 0; i < cnt_a; i++) {
        const char *xa = cm_intern_str(ia, ids_a[i], nullptr);
        const char *xb = cm_intern_str(ib, ids_b[i], nullptr);
        if (strcmp(xa, xb) != 0) same = false;
    }
    CM_EXPECT(T, same);
    // And it is the expected lexicographic order.
    CM_EXPECT(T, strcmp(cm_intern_str(ia, ids_a[0], nullptr), "alpha")   == 0);
    CM_EXPECT(T, strcmp(cm_intern_str(ia, ids_a[3], nullptr), "delta")   == 0);

    cm_arena_destroy(aa);
    cm_arena_destroy(ab);
}

// --- atomic file write + read round-trip ------------------------------------
CM_TEST(io, atomic_write_read_roundtrip) {
    cm_arena *a = cm_arena_create(0);
    const char *path = "out/.smoke_io_roundtrip.bin";
    static const uint8_t payload[] = { 0x00, 0x01, 0x7f, 0x80, 0xff, 'c', 'm', '\n' };

    CM_EXPECT_EQ(T, (int64_t)cm_write_file_atomic(path, payload, sizeof payload),
                 CM_OK);

    cm_span sp = { .data = nullptr, .len = 0 };
    CM_EXPECT_EQ(T, (int64_t)cm_read_file(a, path, &sp), CM_OK);
    CM_EXPECT_EQ(T, (int64_t)sp.len, (int64_t)sizeof payload);
    CM_EXPECT_EQ_BYTES(T, payload, sizeof payload, sp.data, sp.len);

    cm_arena_destroy(a);
    (void)remove(path);
}

// --- own integer + float formatting stability -------------------------------
CM_TEST(textout, integer_format_stable) {
    cm_bytes b; cm_bytes_init(&b, nullptr);
    cm_text_i64(&b, -1234567890123LL);
    cm_text_putc(&b, ' ');
    cm_text_u64(&b, 18446744073709551615ULL);  // UINT64_MAX
    cm_text_putc(&b, ' ');
    cm_text_u64_pad(&b, 42, 5);
    cm_text_putc(&b, ' ');
    cm_text_hex_u64(&b, 0xdeadbeefULL, 8);

    static const char want[] = "-1234567890123 18446744073709551615 00042 deadbeef";
    CM_EXPECT_EQ_BYTES(T, want, sizeof want - 1, b.data, b.len);
    cm_bytes_free(&b);
}

CM_TEST(textout, float_shortest_roundtrip) {
    // Shortest round-trip decimal, host-independent (docs/02 §4.2, docs/13 00-OQ4).
    struct { double v; const char *want; } cases[] = {
        { 0.0,   "0"   },
        { 1.5,   "1.5" },
        { -2.25, "-2.25" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char buf[CM_F64_BUF_MIN];
        size_t n = cm_format_f64(cases[i].v, buf, sizeof buf);
        CM_EXPECT_EQ(T, (int64_t)n, (int64_t)strlen(cases[i].want));
        CM_EXPECT_EQ_BYTES(T, cases[i].want, strlen(cases[i].want), buf, n);
    }
}

// --- diag engine: one error + note, human + NDJSON --------------------------
CM_TEST(diag, error_with_note_human_and_ndjson) {
    cm_arena *a = cm_arena_create(0);

    // A one-line "source" so the srcmgr resolves real line/col for the loc.
    static const char src[] = "int x = ;\n";
    cm_src_file files[1] = {
        { .name = "smoke.c", .data = src, .size = sizeof src - 1 },
    };
    size_t bases[1];
    cm_srcmgr sm;
    CM_EXPECT_EQ(T, (int64_t)cm_srcmgr_simple_init(&sm, files, bases, 1), CM_OK);

    // Loc at the ';' (byte offset 8 -> raw 1-based = 9).
    cm_loc at = (cm_loc){ .raw = 9 };

    cm_diag_collector *col = cm_diag_collector_create(a, &sm);
    CM_EXPECT(T, col != nullptr);

    cm_diag_engine eng;
    cm_diag_engine_cfg cfg = {
        .arena = a, .srcmgr = &sm,
        .sink = cm_diag_collector_sink(col),
        .error_limit = CM_DIAG_DEFAULT_ERROR_LIMIT,
    };
    cm_diag_policy_init(&cfg.policy);
    CM_EXPECT_EQ(T, (int64_t)cm_diag_engine_init(&eng, &cfg), CM_OK);

    cm_diag_builder b = cm_diag_engine_begin(&eng, CM_SEV_ERROR,
                                             /*diag_id*/ 1, /*group*/ 0,
                                             /*is_extension*/ false, at,
                                             CM_SV("expected expression"));
    cm_diag_span_primary(&b, cm_range_point(at), CM_SV("expected here"));
    cm_diag_note(&b, at, /*diag_id*/ 2, CM_SV("to satisfy the initializer"));
    CM_EXPECT_EQ(T, (int64_t)cm_diag_engine_emit(&eng, &b), CM_OK);

    cm_diag_engine_flush(&eng);
    CM_EXPECT_EQ(T, (int64_t)cm_diag_error_count(&eng), 1);

    const cm_diag *recs = nullptr; size_t nrec = 0;
    cm_diag_collector_sorted(col, &recs, &nrec);
    CM_EXPECT_EQ(T, (int64_t)nrec, 1);
    if (nrec != 1) { cm_arena_destroy(a); return; }

    // Render the SAME record both ways; both must be non-empty and deterministic.
    cm_render_cfg rcfg = cm_render_cfg_default(2);
    rcfg.color = CM_COLOR_NEVER;   // golden stability (docs/03 §6.1)

    cm_bytes human; cm_bytes_init(&human, a);
    cm_diag_render_text(&human, &sm, &rcfg, &recs[0]);
    CM_EXPECT(T, human.len > 0);
    // Human text carries the presumed location prefix and severity word.
    CM_EXPECT(T, cm_contains(human.data, human.len, "smoke.c:1:9:"));
    CM_EXPECT(T, cm_contains(human.data, human.len, "error:"));
    CM_EXPECT(T, cm_contains(human.data, human.len, "note:"));

    cm_bytes json; cm_bytes_init(&json, a);
    cm_diag_render_json(&json, &sm, &recs[0]);
    CM_EXPECT(T, json.len > 0);
    // JSON is data-faithful: byte offsets always present (docs/03 §6.2).
    CM_EXPECT(T, cm_contains(json.data, json.len, "\"severity\""));
    CM_EXPECT(T, cm_contains(json.data, json.len, "\"byte\""));
    CM_EXPECT(T, cm_contains(json.data, json.len, "\"children\""));

    // Rendering twice produces byte-identical output (pure function, docs/03 I-DATA).
    cm_bytes json2; cm_bytes_init(&json2, a);
    cm_diag_render_json(&json2, &sm, &recs[0]);
    CM_EXPECT_EQ_BYTES(T, json.data, json.len, json2.data, json2.len);

    cm_arena_destroy(a);
}
