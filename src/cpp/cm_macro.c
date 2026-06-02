// cm_macro.c — macro table + phase-4 expansion engine (docs/04 §4.5). See
// cm_macro.h for the contract. Implementation notes:
//
// Hide sets ("blue paint", docs/04 §4.5.4) are Prosser's: each token under
// expansion carries a hide set = a sorted, interned array of macro-name ids that
// were active when it was produced. A macro is re-expanded only if its name id
// is NOT in the name token's hide set. Object-like adds {M}; function-like adds
// {M} to the intersection of the name token's set with the closing `)`'s set.
// Sorted+interned hide sets give O(1) equality and deterministic union/intersect.
//
// Expansion runs over an explicit pushback stream (cm__strm): an arena-backed
// growable buffer the engine prepends rescanned replacement tokens onto, falling
// back to the caller's source callback when empty. This realizes "rescan R
// prepended to the input stream" without recursion on the token count.
//
// Synthesized tokens (paste / stringize / builtin results) get fresh cm_locs
// from a private monotonic counter and a provenance record keyed by that loc,
// so diagnostics can render the expansion chain through cm_srcmgr_macro_step.
//
// DETERMINISM: macro table iteration for -dM sorts by interned NAME BYTES, never
// by id; hide sets are sorted id arrays; no host qsort / printf reaches output.

#include "cm_macro.h"

#include <string.h>

#include "cm_vector.h"
#include "cm_hashmap.h"
#include "cm_sort.h"
#include "cm_panic.h"

// ---------------------------------------------------------------------------
// Diagnostic ids (local; the global catalog assigns canonical numbers later).
// ---------------------------------------------------------------------------
enum {
    CM_DIAG_MAC_REDEFINED = 4101,
    CM_DIAG_MAC_BUILTIN_REDEF,
    CM_DIAG_MAC_UNTERMINATED_ARGS,
    CM_DIAG_MAC_ARITY_FEW,
    CM_DIAG_MAC_ARITY_MANY,
    CM_DIAG_MAC_PASTE_INVALID,
    CM_DIAG_MAC_STRINGIZE_OPERAND,
    CM_DIAG_MAC_HASH_NOT_PARAM,
    CM_DIAG_MAC_PASTE_AT_EDGE,
    CM_DIAG_MAC_VA_IN_NONVARIADIC,
    CM_DIAG_MAC_VAOPT_MALFORMED,
    CM_DIAG_MAC_RECURSION_DEPTH,
};
enum { CM_WGROUP_NONE = 0 };

// Bound on total emitted tokens from a single run, a determinism/abuse guard
// (docs/04 §4.5.4 recursion safety beyond hide sets). Generous.
enum { CM_MACRO_OUTPUT_CAP = 1u << 24 };

// ---------------------------------------------------------------------------
// Internal token: a pp-token plus its hide set id (index into the hideset pool).
// ---------------------------------------------------------------------------
typedef struct {
    cm_pptok tok;
    uint32_t hs;     // hide-set id (0 == empty set)
} cm__mtok;

// A hide set: a sorted array of interned macro-name ids. Pool entry.
typedef struct {
    const cm_strid *ids;   // sorted ascending, arena-owned
    uint32_t        n;
} cm__hideset;

// A saved macro definition for push/pop (docs/04 §4.9). nullptr def == "was
// undefined at push time".
typedef struct cm__macro_save {
    const cm_macro       *def;
    struct cm__macro_save *prev;
} cm__macro_save;

// Provenance record (docs/03 §3.2), keyed in a map by synthesized loc.raw.
typedef struct {
    cm_loc     spelling;
    cm_loc     expansion;
    cm_strid   macro_name;
} cm__prov;

struct cm_macro_engine {
    cm_arena       *arena;
    const cm_langopts *lo;
    cm_interner    *in;
    cm_diag_engine *dg;

    cm_macro_hooks  hooks;
    bool            have_hooks;

    cm_map         *macros;   // key: cm_strid (interned) -> value: const cm_macro*
    cm_map         *saves;    // key: cm_strid -> value: cm__macro_save* (push stack)

    cm_vec          hs_pool;  // cm__hideset; index 0 is the empty set
    cm_map         *hs_index; // key: bytes of sorted id array -> value: uint32_t hsid

    cm_map         *prov;     // key: u64 loc.raw -> value: cm__prov
    uint32_t        synth_base;
    uint32_t        synth_next;
    uint64_t        counter;  // __COUNTER__

    // Interned spellings used during paste/stringize re-lex and builtins.
    cm_strid        sp_va_args;   // "__VA_ARGS__"
    cm_strid        sp_va_opt;    // "__VA_OPT__"
};

// ---------------------------------------------------------------------------
// Small helpers.
// ---------------------------------------------------------------------------

static cm_strview cm__sv_of(const cm_macro_engine *me, cm_strid id) {
    size_t n = 0;
    const char *s = cm_intern_str(me->in, id, &n);
    return (cm_strview){ .ptr = s, .len = n };
}

static bool cm__tok_is_punct(const cm_pptok *t, cm_punct_id p) {
    return t->kind == CM_PPTOK_PUNCT && t->punct == p;
}

static bool cm__strid_eq(cm_strid a, cm_strid b) { return a == b; }

// Allocate a fresh synthesized loc and (optionally) record provenance for it.
static cm_loc cm__synth_loc(cm_macro_engine *me, cm_loc spelling,
                            cm_loc expansion, cm_strid macro_name) {
    cm_loc l = { .raw = me->synth_next++ };
    if (l.raw == 0) { l.raw = me->synth_next++; } // never hand out raw==0
    bool ins = false;
    cm__prov *p = cm_map_put_u64(me->prov, (uint64_t)l.raw, &ins);
    p->spelling = spelling;
    p->expansion = expansion;
    p->macro_name = macro_name;
    return l;
}

// ---------------------------------------------------------------------------
// Hide-set pool: intern a sorted id array, returning its pool id.
// ---------------------------------------------------------------------------
static uint32_t cm__hs_intern(cm_macro_engine *me, const cm_strid *ids, uint32_t n) {
    if (n == 0) return 0;
    bool ins = false;
    void *slot = cm_map_put(me->hs_index, ids, n * sizeof(cm_strid), &ins);
    uint32_t *hsid = (uint32_t *)slot;
    if (!ins) return *hsid;
    cm_strid *copy = CM_ARENA_NEW_N(me->arena, cm_strid, n);
    memcpy(copy, ids, n * sizeof(cm_strid));
    cm__hideset hsv = { .ids = copy, .n = n };
    *hsid = (uint32_t)me->hs_pool.len;
    CM_VEC_PUSH(&me->hs_pool, cm__hideset, hsv);
    return *hsid;
}

static const cm__hideset *cm__hs_get(const cm_macro_engine *me, uint32_t hs) {
    return &CM_VEC_AT(&me->hs_pool, cm__hideset, hs);
}

static bool cm__hs_contains(const cm_macro_engine *me, uint32_t hs, cm_strid id) {
    if (hs == 0) return false;
    const cm__hideset *h = cm__hs_get(me, hs);
    // sorted -> binary search
    uint32_t lo = 0, hi = h->n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (h->ids[mid] < id) lo = mid + 1;
        else hi = mid;
    }
    return lo < h->n && h->ids[lo] == id;
}

// hs ∪ {id}
static uint32_t cm__hs_add(cm_macro_engine *me, uint32_t hs, cm_strid id) {
    const cm__hideset *h = (hs == 0) ? nullptr : cm__hs_get(me, hs);
    uint32_t n = h ? h->n : 0;
    cm_strid *buf = CM_ARENA_NEW_N(me->arena, cm_strid, n + 1);
    uint32_t k = 0;
    bool placed = false;
    for (uint32_t i = 0; i < n; i++) {
        if (!placed && h->ids[i] == id) { placed = true; }   // already present
        if (!placed && h->ids[i] > id) { buf[k++] = id; placed = true; }
        buf[k++] = h->ids[i];
    }
    if (!placed) buf[k++] = id;
    uint32_t r = cm__hs_intern(me, buf, k);
    return r;
}

// a ∩ b  (both sorted)
static uint32_t cm__hs_intersect(cm_macro_engine *me, uint32_t a, uint32_t b) {
    if (a == 0 || b == 0) return 0;
    const cm__hideset *ha = cm__hs_get(me, a);
    const cm__hideset *hb = cm__hs_get(me, b);
    cm_strid *buf = CM_ARENA_NEW_N(me->arena, cm_strid, ha->n < hb->n ? ha->n : hb->n);
    uint32_t i = 0, j = 0, k = 0;
    while (i < ha->n && j < hb->n) {
        if (ha->ids[i] < hb->ids[j]) i++;
        else if (ha->ids[i] > hb->ids[j]) j++;
        else { buf[k++] = ha->ids[i]; i++; j++; }
    }
    return cm__hs_intern(me, buf, k);
}

// ---------------------------------------------------------------------------
// Token stream: a pushback deque over which expansion runs.
//   - `buf` holds pending tokens, `head` is the next-to-read index.
//   - prepend() pushes a run to the front (for rescanning a replacement list).
//   - when empty, pull() falls back to the caller's source callback.
// ---------------------------------------------------------------------------
// Optional source callback (internal; the public API is array-based). Kept so
// the rescan loop can also drive a streaming source when the directive layer
// adopts one without reworking the core.
typedef cm_pptok (*cm__src_fn)(void *ctx);

typedef struct {
    cm_macro_engine *me;
    cm_vec       buf;        // cm__mtok; consumed from `head`, appended at end
    size_t       head;
    cm__src_fn   src;        // may be null (pure array expansion path)
    void        *src_ctx;
    bool         src_done;   // src returned EOF
    bool         stop_nl;    // stop pulling from src at a top-level NEWLINE
    bool         hit_nl;     // saw the stopping NEWLINE
} cm__strm;

static void cm__strm_init(cm__strm *s, cm_macro_engine *me,
                          cm__src_fn src, void *src_ctx, bool stop_nl) {
    s->me = me;
    cm_vec_init(&s->buf, sizeof(cm__mtok), me->arena);
    s->head = 0;
    s->src = src;
    s->src_ctx = src_ctx;
    s->src_done = false;
    s->stop_nl = stop_nl;
    s->hit_nl = false;
}

// Compact occasionally so head does not run away on long lines.
static void cm__strm_maybe_compact(cm__strm *s) {
    if (s->head > 4096 && s->head * 2 > s->buf.len) {
        size_t rem = s->buf.len - s->head;
        memmove(s->buf.data, (cm__mtok *)s->buf.data + s->head,
                rem * sizeof(cm__mtok));
        s->buf.len = rem;
        s->head = 0;
    }
}

static bool cm__strm_peek(cm__strm *s, cm__mtok *out) {
    if (s->head < s->buf.len) {
        *out = CM_VEC_AT(&s->buf, cm__mtok, s->head);
        return true;
    }
    if (s->src && !s->src_done && !(s->stop_nl && s->hit_nl)) {
        cm_pptok t = s->src(s->src_ctx);
        if (t.kind == CM_PPTOK_EOF) { s->src_done = true; return false; }
        cm__mtok m = { .tok = t, .hs = 0 };
        CM_VEC_PUSH(&s->buf, cm__mtok, m);
        *out = m;
        return true;
    }
    return false;
}

static bool cm__strm_next(cm__strm *s, cm__mtok *out) {
    if (!cm__strm_peek(s, out)) return false;
    s->head++;
    cm__strm_maybe_compact(s);
    return true;
}

// Prepend `n` tokens (in order) to the front of the stream.
static void cm__strm_prepend(cm__strm *s, const cm__mtok *toks, size_t n) {
    if (n == 0) return;
    // Make room before `head`; if not enough, rebuild the buffer.
    if (s->head >= n) {
        s->head -= n;
        memcpy((cm__mtok *)s->buf.data + s->head, toks, n * sizeof(cm__mtok));
        return;
    }
    cm_vec nw;
    cm_vec_init(&nw, sizeof(cm__mtok), s->me->arena);
    cm_vec_reserve(&nw, n + (s->buf.len - s->head));
    for (size_t i = 0; i < n; i++) CM_VEC_PUSH(&nw, cm__mtok, toks[i]);
    for (size_t i = s->head; i < s->buf.len; i++)
        CM_VEC_PUSH(&nw, cm__mtok, CM_VEC_AT(&s->buf, cm__mtok, i));
    s->buf = nw;
    s->head = 0;
}

// ---------------------------------------------------------------------------
// Diagnostic emit helper.
// ---------------------------------------------------------------------------
static void cm__diag(cm_macro_engine *me, cm_severity sev, uint32_t id,
                     cm_loc primary, cm_range span, cm_strview msg) {
    cm_diag_builder b = cm_diag_engine_begin(me->dg, sev, id, CM_WGROUP_NONE,
                                             false, primary, msg);
    cm_diag_span_primary(&b, span, CM_SV(""));
    (void)cm_diag_engine_emit(me->dg, &b);
}

// ===========================================================================
// Engine lifecycle.
// ===========================================================================
cm_status cm_macro_engine_create(cm_macro_engine **out, cm_arena *arena,
                                 const cm_langopts *lo, cm_interner *in,
                                 cm_diag_engine *dg) {
    if (!out || !arena || !lo || !in || !dg) return CM_ERR_INVALID_ARG;
    cm_macro_engine *me = CM_ARENA_NEW(arena, cm_macro_engine);
    *me = (cm_macro_engine){ 0 };
    me->arena = arena;
    me->lo = lo;
    me->in = in;
    me->dg = dg;
    me->have_hooks = false;
    // NOT insertion-order tracked: #undef removes entries (cm_map_remove panics
    // on an insertion-ordered map). The -dM dump uses the sort-by-name path,
    // which snapshots physical slots and sorts, so insertion order is unneeded.
    me->macros   = cm_map_create(arena, CM_MAP_KEY_INTERNED, sizeof(const cm_macro *), false);
    me->saves    = cm_map_create(arena, CM_MAP_KEY_INTERNED, sizeof(cm__macro_save *), false);
    me->hs_index = cm_map_create(arena, CM_MAP_KEY_BYTES, sizeof(uint32_t), false);
    me->prov     = cm_map_create(arena, CM_MAP_KEY_U64, sizeof(cm__prov), false);
    cm_vec_init(&me->hs_pool, sizeof(cm__hideset), arena);
    // Index 0 reserved for the empty hide set.
    cm__hideset empty = { .ids = nullptr, .n = 0 };
    CM_VEC_PUSH(&me->hs_pool, cm__hideset, empty);
    me->synth_base = 0xF0000000u;   // default; overridden by set_hooks
    me->synth_next = me->synth_base;
    me->counter = 0;
    me->sp_va_args = cm_intern_cstr(in, "__VA_ARGS__");
    me->sp_va_opt  = cm_intern_cstr(in, "__VA_OPT__");
    *out = me;
    return CM_OK;
}

void cm_macro_engine_set_hooks(cm_macro_engine *me, const cm_macro_hooks *hooks,
                               uint32_t synth_loc_base) {
    if (!me) return;
    if (hooks) { me->hooks = *hooks; me->have_hooks = true; }
    me->synth_base = synth_loc_base;
    me->synth_next = synth_loc_base;
}

// ===========================================================================
// Define / undef / lookup.
// ===========================================================================

// Token-identical body comparison for the redefinition rule (docs/04 §4.5.1):
// same kind, same params (count + spelling), and same body spellings with the
// same has_leading_space pattern (whitespace separation must agree).
static bool cm__macro_identical(const cm_macro *a, const cm_macro *b) {
    if (a->kind != b->kind) return false;
    if (a->variadic != b->variadic) return false;
    if (a->gnu_named_va != b->gnu_named_va) return false;
    if (a->param_count != b->param_count) return false;
    for (uint32_t i = 0; i < a->param_count; i++)
        if (!cm__strid_eq(a->params[i], b->params[i])) return false;
    if (a->body_len != b->body_len) return false;
    for (uint32_t i = 0; i < a->body_len; i++) {
        const cm_pptok *x = &a->body[i], *y = &b->body[i];
        if (x->kind != y->kind || x->punct != y->punct) return false;
        if (!cm__strid_eq(x->spelling, y->spelling)) return false;
        // Internal whitespace separation must match (not the first token's).
        if (i > 0 && x->has_leading_space != y->has_leading_space) return false;
    }
    return true;
}

// Deep-copy a definition into the engine arena.
static const cm_macro *cm__macro_copy(cm_macro_engine *me, cm_strid name,
                                      const cm_macro *src) {
    cm_macro *m = CM_ARENA_NEW(me->arena, cm_macro);
    *m = *src;
    if (src->param_count > 0 && src->params) {
        cm_strid *p = CM_ARENA_NEW_N(me->arena, cm_strid, src->param_count);
        memcpy(p, src->params, src->param_count * sizeof(cm_strid));
        m->params = p;
    } else {
        m->params = nullptr;
        m->param_count = src->param_count;
    }
    if (src->body_len > 0 && src->body) {
        cm_pptok *b = CM_ARENA_NEW_N(me->arena, cm_pptok, src->body_len);
        memcpy(b, src->body, src->body_len * sizeof(cm_pptok));
        m->body = b;
    } else {
        m->body = nullptr;
    }
    // store name on the record for dumps / hide-set keys
    (void)name;
    return m;
}

// Validate a function-like body's `#` / `##` / __VA_ARGS__ / __VA_OPT__ usage.
static void cm__validate_body(cm_macro_engine *me, const cm_macro *m) {
    bool variadic = m->variadic;
    for (uint32_t i = 0; i < m->body_len; i++) {
        const cm_pptok *t = &m->body[i];
        // `##` may not be first or last in the replacement list.
        if (cm__tok_is_punct(t, CM_PUNCT_HASHHASH) &&
            (i == 0 || i + 1 == m->body_len)) {
            cm__diag(me, CM_SEV_ERROR, CM_DIAG_MAC_PASTE_AT_EDGE, t->range.begin,
                     t->range, CM_SV("'##' cannot appear at either end of a macro expansion"));
        }
        // `#` (function-like) must be followed by a parameter name.
        if (m->kind == CM_MACRO_FUNCTION && cm__tok_is_punct(t, CM_PUNCT_HASH)) {
            const cm_pptok *nx = (i + 1 < m->body_len) ? &m->body[i + 1] : nullptr;
            bool ok = false;
            if (nx && nx->kind == CM_PPTOK_IDENT) {
                if (variadic && (cm__strid_eq(nx->spelling, me->sp_va_args) ||
                                 cm__strid_eq(nx->spelling, me->sp_va_opt)))
                    ok = true;
                for (uint32_t p = 0; !ok && p < m->param_count; p++)
                    if (cm__strid_eq(nx->spelling, m->params[p])) ok = true;
            }
            if (!ok)
                cm__diag(me, CM_SEV_ERROR, CM_DIAG_MAC_HASH_NOT_PARAM, t->range.begin,
                         t->range, CM_SV("'#' is not followed by a macro parameter"));
        }
        // __VA_ARGS__ / __VA_OPT__ only valid in a variadic macro.
        if (!variadic && t->kind == CM_PPTOK_IDENT &&
            (cm__strid_eq(t->spelling, me->sp_va_args) ||
             cm__strid_eq(t->spelling, me->sp_va_opt))) {
            cm__diag(me, CM_SEV_ERROR, CM_DIAG_MAC_VA_IN_NONVARIADIC, t->range.begin,
                     t->range, CM_SV("'__VA_ARGS__'/'__VA_OPT__' can only appear in a variadic macro"));
        }
    }
}

cm_status cm_macro_define(cm_macro_engine *me, cm_strid name,
                          const cm_macro *def) {
    if (!me || !def || name == CM_STRID_NONE) return CM_ERR_INVALID_ARG;
    const cm_macro *existing = cm_macro_lookup(me, name);
    const cm_macro *m = cm__macro_copy(me, name, def);
    // store the canonical name id where dumps can find it
    ((cm_macro *)m)->def_range = def->def_range;
    if (existing) {
        if (existing->builtin) {
            cm__diag(me, CM_SEV_WARNING, CM_DIAG_MAC_BUILTIN_REDEF,
                     def->def_range.begin, def->def_range,
                     CM_SV("redefining a builtin macro"));
        } else if (!cm__macro_identical(existing, m)) {
            cm_diag_builder b = cm_diag_engine_begin(
                me->dg, CM_SEV_WARNING, CM_DIAG_MAC_REDEFINED, CM_WGROUP_NONE,
                false, def->def_range.begin, CM_SV("macro redefined"));
            cm_diag_span_primary(&b, def->def_range, CM_SV(""));
            cm_diag_note(&b, existing->def_range.begin, CM_DIAG_MAC_REDEFINED,
                         CM_SV("previous definition is here"));
            (void)cm_diag_engine_emit(me->dg, &b);
        }
    }
    cm__validate_body(me, m);
    bool ins = false;
    void *slot = cm_map_put(me->macros, &name, sizeof name, &ins);
    *(const cm_macro **)slot = m;
    return CM_OK;
}

cm_status cm_macro_define_builtin(cm_macro_engine *me, cm_strid name,
                                  uint8_t builtin_id) {
    if (!me || name == CM_STRID_NONE) return CM_ERR_INVALID_ARG;
    cm_macro *m = CM_ARENA_NEW(me->arena, cm_macro);
    *m = (cm_macro){ .kind = CM_MACRO_OBJECT, .builtin = true,
                     .builtin_id = builtin_id, .def_range = cm_range_point(CM_LOC_NONE) };
    bool ins = false;
    void *slot = cm_map_put(me->macros, &name, sizeof name, &ins);
    *(const cm_macro **)slot = m;
    return CM_OK;
}

void cm_macro_undef(cm_macro_engine *me, cm_strid name) {
    if (!me || name == CM_STRID_NONE) return;
    (void)cm_map_remove(me->macros, &name, sizeof name);
}

bool cm_macro_is_defined(const cm_macro_engine *me, cm_strid name) {
    return cm_macro_lookup(me, name) != nullptr;
}

const cm_macro *cm_macro_lookup(const cm_macro_engine *me, cm_strid name) {
    if (!me || name == CM_STRID_NONE) return nullptr;
    void *slot = cm_map_get(me->macros, &name, sizeof name);
    return slot ? *(const cm_macro **)slot : nullptr;
}

void cm_macro_push(cm_macro_engine *me, cm_strid name) {
    if (!me || name == CM_STRID_NONE) return;
    cm__macro_save *sv = CM_ARENA_NEW(me->arena, cm__macro_save);
    sv->def = cm_macro_lookup(me, name);
    bool ins = false;
    void *slot = cm_map_put(me->saves, &name, sizeof name, &ins);
    sv->prev = ins ? nullptr : *(cm__macro_save **)slot;
    *(cm__macro_save **)slot = sv;
}

void cm_macro_pop(cm_macro_engine *me, cm_strid name) {
    if (!me || name == CM_STRID_NONE) return;
    void *slot = cm_map_get(me->saves, &name, sizeof name);
    if (!slot || !*(cm__macro_save **)slot) return;
    cm__macro_save *sv = *(cm__macro_save **)slot;
    if (sv->def) {
        bool ins = false;
        void *mslot = cm_map_put(me->macros, &name, sizeof name, &ins);
        *(const cm_macro **)mslot = sv->def;
    } else {
        (void)cm_map_remove(me->macros, &name, sizeof name);
    }
    *(cm__macro_save **)slot = sv->prev;
}

// ===========================================================================
// Stringize (`#`) and paste (`##`).
// ===========================================================================

// Append a token's spelling to `bs` (a cm_vec<char>), honoring stringize escape
// rules: inside the resulting string literal, `\` and `"` are backslash-escaped
// (docs/04 §4.5.3 step 2). `leading_space` inserts one space first.
static void cm__append_spelling_escaped(cm_macro_engine *me, cm_vec *bs,
                                        const cm_pptok *t, bool leading_space) {
    if (leading_space) CM_VEC_PUSH(bs, char, ' ');
    size_t n = 0;
    const char *s = cm_intern_str(me->in, t->spelling, &n);
    bool quoted = (t->kind == CM_PPTOK_STRINGLIT || t->kind == CM_PPTOK_CHARCONST);
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (quoted && (c == '\\' || c == '"')) CM_VEC_PUSH(bs, char, '\\');
        CM_VEC_PUSH(bs, char, c);
    }
}

// Stringize a token run into a single STRINGLIT pp-token (docs/04 §4.5.3 step 2).
static cm__mtok cm__stringize(cm_macro_engine *me, const cm__mtok *toks, size_t n,
                              cm_loc at) {
    cm_vec bs; cm_vec_init(&bs, 1, me->arena);
    CM_VEC_PUSH(&bs, char, '"');
    for (size_t i = 0; i < n; i++) {
        bool sp = (i > 0) && toks[i].tok.has_leading_space;
        cm__append_spelling_escaped(me, &bs, &toks[i].tok, sp);
    }
    CM_VEC_PUSH(&bs, char, '"');
    cm_strid sid = cm_intern(me->in, (const char *)bs.data, bs.len);
    cm_loc sl = cm__synth_loc(me, at, at, CM_STRID_NONE);
    cm__mtok r = {
        .tok = { .kind = CM_PPTOK_STRINGLIT, .punct = CM_PUNCT_NONE,
                 .at_bol = false, .has_leading_space = false,
                 .from_digraph = false, .had_ucn = false,
                 .range = cm_range_point(sl), .spelling = sid },
        .hs = 0,
    };
    return r;
}

// Classify a freshly-pasted spelling by re-lexing it (a private one-shot lexer).
// On success fills *out (kind/punct/spelling) and returns true; false if the
// bytes do not form exactly one pp-token (constraint violation, §4.5.3 step 3).
static bool cm__relex_one(cm_macro_engine *me, const char *bytes, size_t len,
                          cm_loc loc, cm_pptok *out) {
    cm_lexer *lx = nullptr;
    // The re-lexer must not emit diagnostics of its own; route to the same
    // engine but we only consume token shape. loc.raw seeds ranges arbitrarily.
    if (cm_lex_create(&lx, me->arena, me->lo, me->in, me->dg, bytes, len,
                      loc.raw) != CM_OK)
        return false;
    cm_pptok a = cm_lex_next(lx);
    if (a.kind == CM_PPTOK_EOF || a.kind == CM_PPTOK_NEWLINE) return false;
    cm_pptok b = cm_lex_next(lx);
    // Allow a trailing NEWLINE/EOF only.
    if (!(b.kind == CM_PPTOK_EOF || b.kind == CM_PPTOK_NEWLINE)) return false;
    *out = a;
    out->spelling = cm_intern(me->in, bytes, len);  // canonical pasted spelling
    out->range = cm_range_point(loc);
    out->has_leading_space = false;
    out->at_bol = false;
    return true;
}

// Paste `l` and `r` (spellings concatenated), producing one token. On failure,
// diagnoses and yields the two tokens unpasted (recovery): returns false and
// leaves *out unset; caller keeps both.
static bool cm__paste(cm_macro_engine *me, const cm__mtok *l, const cm__mtok *r,
                      cm__mtok *out, cm_strid macro_name, cm_loc call_site) {
    size_t ln = 0, rn = 0;
    const char *ls = cm_intern_str(me->in, l->tok.spelling, &ln);
    const char *rs = cm_intern_str(me->in, r->tok.spelling, &rn);
    cm_vec bs; cm_vec_init(&bs, 1, me->arena);
    for (size_t i = 0; i < ln; i++) CM_VEC_PUSH(&bs, char, ls[i]);
    for (size_t i = 0; i < rn; i++) CM_VEC_PUSH(&bs, char, rs[i]);
    // Synthesize the paste result loc with macro-expansion provenance so a paste
    // diagnostic walks the "expanded from macro 'FOO'" stack (docs/03 §6.3): its
    // spelling is the left operand's written site; its expansion is the call site.
    cm_loc sl = cm__synth_loc(me, l->tok.range.begin, call_site, macro_name);
    cm_pptok pasted;
    if (!cm__relex_one(me, (const char *)bs.data, bs.len, sl, &pasted)) {
        cm_vec msg; cm_vec_init(&msg, 1, me->arena);
        const char *pfx = "pasting \"";
        for (const char *p = pfx; *p; p++) CM_VEC_PUSH(&msg, char, *p);
        for (size_t i = 0; i < ln; i++) CM_VEC_PUSH(&msg, char, ls[i]);
        const char *mid = "\" and \"";
        for (const char *p = mid; *p; p++) CM_VEC_PUSH(&msg, char, *p);
        for (size_t i = 0; i < rn; i++) CM_VEC_PUSH(&msg, char, rs[i]);
        const char *suf = "\" does not give a valid preprocessing token";
        for (const char *p = suf; *p; p++) CM_VEC_PUSH(&msg, char, *p);
        cm__diag(me, CM_SEV_ERROR, CM_DIAG_MAC_PASTE_INVALID, sl,
                 cm_range_point(sl),
                 (cm_strview){ .ptr = (const char *)msg.data, .len = msg.len });
        return false;
    }
    // Hide set of a pasted token: intersection of operands' (Prosser).
    out->tok = pasted;
    out->hs = cm__hs_intersect(me, l->hs, r->hs);
    return true;
}

// ===========================================================================
// Argument collection + substitution for function-like macros.
// ===========================================================================

typedef struct {
    cm_vec raw;        // cm__mtok: the unexpanded argument tokens
    cm_vec expanded;   // cm__mtok: fully macro-expanded (lazily filled)
    bool   did_expand;
} cm__arg;

// Forward decls for the mutual recursion expand<->subst.
static cm_status cm__expand_stream(cm_macro_engine *me, cm__strm *s,
                                   cm_vec *out, size_t *budget);

// Fully expand a token vector into `dst` (a fresh expansion context, no source
// callback). Used for argument prescan and __VA_OPT__ content.
static cm_status cm__expand_vec(cm_macro_engine *me, const cm__mtok *toks,
                                size_t n, cm_vec *dst, size_t *budget) {
    cm__strm s;
    cm__strm_init(&s, me, nullptr, nullptr, false);
    cm__strm_prepend(&s, toks, n);
    return cm__expand_stream(me, &s, dst, budget);
}

// Lazily compute the prescan-expanded form of argument i.
static cm_status cm__arg_expanded(cm_macro_engine *me, cm__arg *a, size_t *budget) {
    if (a->did_expand) return CM_OK;
    cm_vec_init(&a->expanded, sizeof(cm__mtok), me->arena);
    CM_TRY(cm__expand_vec(me, (const cm__mtok *)a->raw.data, a->raw.len,
                          &a->expanded, budget));
    a->did_expand = true;
    return CM_OK;
}

// Collect function-like macro arguments. `s` is positioned just AFTER the macro
// name; this consumes the `(` ... `)`. Fills `args` (one cm__arg per supplied
// argument, including the merged varargs tail). Sets *close_hs to the `)` token's
// hide set. Returns false (and diagnoses) on an unterminated argument list.
static bool cm__collect_args(cm_macro_engine *me, cm__strm *s,
                             const cm_macro *m, cm_vec *args, uint32_t *close_hs) {
    cm__mtok t;
    // Skip to the '(' (already confirmed by peek in the caller).
    if (!cm__strm_next(s, &t) || !cm__tok_is_punct(&t.tok, CM_PUNCT_LPAREN))
        return false;

    size_t fixed = m->gnu_named_va ? (m->param_count - 1) : m->param_count;
    bool variadic = m->variadic;

    cm__arg cur;
    cm_vec_init(&cur.raw, sizeof(cm__mtok), me->arena);
    cur.did_expand = false;
    cur.expanded = (cm_vec){ 0 };
    int depth = 0;
    // If the macro is variadic with no fixed params, the whole list is the
    // varargs tail from the first token (commas do not split it).
    bool in_varargs = variadic && fixed == 0;
    bool any_token = false;
    size_t argno = 0;              // index of the argument currently building

    for (;;) {
        if (!cm__strm_next(s, &t)) {
            cm__diag(me, CM_SEV_ERROR, CM_DIAG_MAC_UNTERMINATED_ARGS,
                     t.tok.range.begin, t.tok.range,
                     CM_SV("unterminated argument list invoking macro"));
            return false;
        }
        if (t.tok.kind == CM_PPTOK_NEWLINE) continue;   // newlines inside args vanish
        if (cm__tok_is_punct(&t.tok, CM_PUNCT_LPAREN)) { depth++; }
        else if (cm__tok_is_punct(&t.tok, CM_PUNCT_RPAREN)) {
            if (depth == 0) { *close_hs = t.hs; break; }
            depth--;
        } else if (depth == 0 && cm__tok_is_punct(&t.tok, CM_PUNCT_COMMA) &&
                   !in_varargs) {
            // Top-level comma: finish current arg, start next — unless we have
            // reached the varargs tail.
            CM_VEC_PUSH(args, cm__arg, cur);
            argno++;
            cm_vec_init(&cur.raw, sizeof(cm__mtok), me->arena);
            cur.did_expand = false; cur.expanded = (cm_vec){ 0 };
            if (variadic && argno == fixed) in_varargs = true;
            continue;
        }
        // Strip a leading space from the first token of an argument.
        if (cur.raw.len == 0) t.tok.has_leading_space = false;
        CM_VEC_PUSH(&cur.raw, cm__mtok, t);
        any_token = true;
    }
    CM_VEC_PUSH(args, cm__arg, cur);
    (void)any_token;
    return true;
}

// Find parameter index for an identifier spelling; -1 if not a parameter.
static int cm__param_index(const cm_macro *m, cm_strid id) {
    uint32_t fixed = m->gnu_named_va ? (m->param_count - 1) : m->param_count;
    for (uint32_t i = 0; i < fixed; i++)
        if (m->params[i] == id) return (int)i;
    return -1;
}

// Is the variadic argument present and non-empty (controls __VA_OPT__)?
static bool cm__va_nonempty(const cm_macro *m, cm_vec *args) {
    if (!m->variadic) return false;
    size_t fixed = m->gnu_named_va ? (m->param_count - 1) : m->param_count;
    // varargs tail occupies args[fixed] (single merged arg) if present.
    if (args->len <= fixed) return false;
    cm__arg *va = &CM_VEC_AT(args, cm__arg, fixed);
    return va->raw.len > 0;
}

// Push the tokens of an arg (raw or expanded), assigning hide set hs to each.
static void cm__push_arg(cm_vec *dst, const cm__mtok *toks, size_t n) {
    for (size_t i = 0; i < n; i++) CM_VEC_PUSH(dst, cm__mtok, toks[i]);
}

// Substitute the body of function-like macro `m` given collected `args`,
// producing `seq` (cm__mtok) BEFORE rescanning. Handles #, ##, __VA_ARGS__,
// __VA_OPT__, placemarkers, and the GNU ,##__VA_ARGS__ comma swallow.
static cm_status cm__substitute(cm_macro_engine *me, const cm_macro *m,
                                cm_vec *args, cm_loc call_site, cm_vec *seq,
                                size_t *budget, cm_strid macro_name) {
    size_t fixed = m->gnu_named_va ? (m->param_count - 1) : m->param_count;
    bool va_present = cm__va_nonempty(m, args);

    // A placemarker sentinel: kind==EOF used INTERNALLY only; removed after paste.
    cm__mtok placemarker = { .tok = { .kind = CM_PPTOK_EOF }, .hs = 0 };

    const cm_pptok *body = m->body;
    uint32_t bn = m->body_len;
    for (uint32_t i = 0; i < bn; i++) {
        const cm_pptok *bt = &body[i];
        bool next_is_paste = (i + 1 < bn) && cm__tok_is_punct(&body[i + 1], CM_PUNCT_HASHHASH);
        bool prev_is_paste = (i > 0) && cm__tok_is_punct(&body[i - 1], CM_PUNCT_HASHHASH);

        // `#` stringize (function-like only): operand is the next param/va.
        if (m->kind == CM_MACRO_FUNCTION && cm__tok_is_punct(bt, CM_PUNCT_HASH) &&
            i + 1 < bn) {
            const cm_pptok *op = &body[i + 1];
            const cm__mtok *src = nullptr; size_t srcn = 0;
            if (op->kind == CM_PPTOK_IDENT) {
                int pi = cm__param_index(m, op->spelling);
                if (pi >= 0) {
                    cm__arg *a = &CM_VEC_AT(args, cm__arg, (size_t)pi);
                    src = (const cm__mtok *)a->raw.data; srcn = a->raw.len;
                } else if (m->variadic && op->spelling == me->sp_va_args &&
                           args->len > fixed) {
                    cm__arg *a = &CM_VEC_AT(args, cm__arg, fixed);
                    src = (const cm__mtok *)a->raw.data; srcn = a->raw.len;
                }
            }
            cm__mtok sl = cm__stringize(me, src, srcn, bt->range.begin);
            sl.tok.has_leading_space = bt->has_leading_space;
            CM_VEC_PUSH(seq, cm__mtok, sl);
            i++; // consumed operand
            continue;
        }

        // __VA_OPT__ ( content )
        if (m->variadic && bt->kind == CM_PPTOK_IDENT &&
            bt->spelling == me->sp_va_opt) {
            // expect '(' ... ')'
            uint32_t j = i + 1;
            if (j >= bn || !cm__tok_is_punct(&body[j], CM_PUNCT_LPAREN)) {
                cm__diag(me, CM_SEV_ERROR, CM_DIAG_MAC_VAOPT_MALFORMED,
                         bt->range.begin, bt->range,
                         CM_SV("missing '(' after '__VA_OPT__'"));
                continue;
            }
            uint32_t depth = 1; uint32_t start = j + 1; uint32_t end = start;
            for (; end < bn && depth > 0; end++) {
                if (cm__tok_is_punct(&body[end], CM_PUNCT_LPAREN)) depth++;
                else if (cm__tok_is_punct(&body[end], CM_PUNCT_RPAREN)) { depth--; if (depth == 0) break; }
            }
            // content is body[start..end)
            if (va_present) {
                // Recurse on the content as a sub-replacement list.
                cm_macro sub = *m;
                sub.body = &body[start];
                sub.body_len = (end > start) ? (end - start) : 0;
                cm_vec subseq; cm_vec_init(&subseq, sizeof(cm__mtok), me->arena);
                CM_TRY(cm__substitute(me, &sub, args, call_site, &subseq, budget,
                                      macro_name));
                if (subseq.len == 0)
                    CM_VEC_PUSH(seq, cm__mtok, placemarker);
                else
                    cm__push_arg(seq, (const cm__mtok *)subseq.data, subseq.len);
            } else {
                CM_VEC_PUSH(seq, cm__mtok, placemarker);  // vanishes; pastes safely
            }
            i = end; // skip to the ')'
            continue;
        }

        // Parameter / __VA_ARGS__ reference.
        if (bt->kind == CM_PPTOK_IDENT) {
            int pi = cm__param_index(m, bt->spelling);
            bool is_va = m->variadic &&
                         (bt->spelling == me->sp_va_args ||
                          (m->gnu_named_va && bt->spelling == m->params[m->param_count - 1]));
            if (pi >= 0 || is_va) {
                size_t ai = (pi >= 0) ? (size_t)pi : fixed;
                cm__arg *a = (args->len > ai) ? &CM_VEC_AT(args, cm__arg, ai) : nullptr;

                // GNU comma-swallow: `, ## __VA_ARGS__` with empty varargs drops
                // the preceding comma. Detect: prev body token is `##`, the one
                // before that is `,`, this is __VA_ARGS__, and va is empty.
                if (is_va && prev_is_paste && i >= 2 &&
                    cm__tok_is_punct(&body[i - 2], CM_PUNCT_COMMA) && me->lo->gnu) {
                    // GNU `, ## __VA_ARGS__` idiom (docs/04 §4.5.3). seq currently
                    // ends with [..., COMMA, HASHHASH]. Empty varargs => swallow
                    // BOTH the comma and the `##` (emit nothing). Non-empty =>
                    // keep the comma, drop only the `##`, then emit the args
                    // normally (no real paste happens — that would be invalid).
                    bool empty = (!a || a->raw.len == 0);
                    if (empty) {
                        if (seq->len >= 2) seq->len -= 2; else seq->len = 0;
                        continue;
                    }
                    if (seq->len >= 1) seq->len -= 1;  // drop the `##`, keep comma
                    CM_TRY(cm__arg_expanded(me, a, budget));
                    cm__push_arg(seq, (const cm__mtok *)a->expanded.data,
                                 a->expanded.len);
                    continue;
                }

                // An operand of `##` is substituted UNEXPANDED (raw); otherwise it
                // is prescan-expanded (docs/04 §4.5.3 step 1/3). An empty operand
                // leaves a placemarker so a neighbouring `##` has something to eat.
                bool use_raw = next_is_paste || prev_is_paste;
                const cm__mtok *sub = nullptr; size_t subn = 0;
                if (a) {
                    if (use_raw) { sub = (const cm__mtok *)a->raw.data; subn = a->raw.len; }
                    else {
                        CM_TRY(cm__arg_expanded(me, a, budget));
                        sub = (const cm__mtok *)a->expanded.data; subn = a->expanded.len;
                    }
                }
                size_t before = seq->len;
                if (subn == 0) {
                    CM_VEC_PUSH(seq, cm__mtok, placemarker);
                } else {
                    cm__push_arg(seq, sub, subn);
                }
                // The first substituted token inherits the body token's spacing.
                if (seq->len > before)
                    CM_VEC_AT(seq, cm__mtok, before).tok.has_leading_space =
                        bt->has_leading_space;
                continue;
            }
        }

        // Ordinary body token (incl. `##` itself): copy through verbatim.
        cm__mtok mt = { .tok = *bt, .hs = 0 };
        CM_VEC_PUSH(seq, cm__mtok, mt);
    }

    // ---- Execute `##` pastes left-to-right over `seq`, then drop placemarkers.
    cm_vec pasted; cm_vec_init(&pasted, sizeof(cm__mtok), me->arena);
    for (size_t k = 0; k < seq->len; k++) {
        cm__mtok cur = CM_VEC_AT(seq, cm__mtok, k);
        if (cm__tok_is_punct(&cur.tok, CM_PUNCT_HASHHASH)) {
            // paste pasted.back() with seq[k+1]
            if (pasted.len == 0 || k + 1 >= seq->len) continue; // edge (already diagnosed)
            cm__mtok left = CM_VEC_AT(&pasted, cm__mtok, pasted.len - 1);
            cm__mtok right = CM_VEC_AT(seq, cm__mtok, k + 1);
            k++; // consume right operand
            bool lph = left.tok.kind == CM_PPTOK_EOF;
            bool rph = right.tok.kind == CM_PPTOK_EOF;
            if (lph && rph) {
                pasted.len--; // result is a placemarker; drop left, push placemarker
                cm__mtok pm = { .tok = { .kind = CM_PPTOK_EOF }, .hs = 0 };
                CM_VEC_PUSH(&pasted, cm__mtok, pm);
            } else if (lph) {
                CM_VEC_AT(&pasted, cm__mtok, pasted.len - 1) = right;
            } else if (rph) {
                /* keep left as-is */
            } else {
                cm__mtok out;
                if (cm__paste(me, &left, &right, &out, macro_name, call_site)) {
                    CM_VEC_AT(&pasted, cm__mtok, pasted.len - 1) = out;
                } else {
                    // recovery: keep both unpasted
                    CM_VEC_PUSH(&pasted, cm__mtok, right);
                }
            }
            continue;
        }
        CM_VEC_PUSH(&pasted, cm__mtok, cur);
    }
    // Drop placemarkers; copy survivors back into seq.
    cm_vec_clear(seq);
    for (size_t k = 0; k < pasted.len; k++) {
        cm__mtok mt = CM_VEC_AT(&pasted, cm__mtok, k);
        if (mt.tok.kind == CM_PPTOK_EOF) continue; // placemarker
        CM_VEC_PUSH(seq, cm__mtok, mt);
    }
    return CM_OK;
}

// ===========================================================================
// Object-like substitution: just copy the body as a token run (no params).
// `##` pastes still apply.
// ===========================================================================
static cm_status cm__substitute_object(cm_macro_engine *me, const cm_macro *m,
                                        cm_vec *seq, cm_strid macro_name,
                                        cm_loc call_site) {
    for (uint32_t i = 0; i < m->body_len; i++) {
        cm__mtok mt = { .tok = m->body[i], .hs = 0 };
        CM_VEC_PUSH(seq, cm__mtok, mt);
    }
    // paste pass
    cm_vec pasted; cm_vec_init(&pasted, sizeof(cm__mtok), me->arena);
    for (size_t k = 0; k < seq->len; k++) {
        cm__mtok cur = CM_VEC_AT(seq, cm__mtok, k);
        if (cm__tok_is_punct(&cur.tok, CM_PUNCT_HASHHASH) && pasted.len &&
            k + 1 < seq->len) {
            cm__mtok left = CM_VEC_AT(&pasted, cm__mtok, pasted.len - 1);
            cm__mtok right = CM_VEC_AT(seq, cm__mtok, k + 1);
            k++;
            cm__mtok out;
            if (cm__paste(me, &left, &right, &out, macro_name, call_site))
                CM_VEC_AT(&pasted, cm__mtok, pasted.len - 1) = out;
            else
                CM_VEC_PUSH(&pasted, cm__mtok, right);
            continue;
        }
        CM_VEC_PUSH(&pasted, cm__mtok, cur);
    }
    cm_vec_clear(seq);
    for (size_t k = 0; k < pasted.len; k++)
        CM_VEC_PUSH(seq, cm__mtok, CM_VEC_AT(&pasted, cm__mtok, k));
    return CM_OK;
}

// ===========================================================================
// Dynamic builtin expansion (docs/04 §4.10).
// ===========================================================================
static cm__mtok cm__expand_builtin(cm_macro_engine *me, const cm_macro *m,
                                   cm_loc use) {
    cm_vec bs; cm_vec_init(&bs, 1, me->arena);
    cm_pptok_kind kind = CM_PPTOK_NUMBER;
    switch (m->builtin_id) {
        case CM_MACRO_BUILTIN_FILE: {
            cm_strview f = me->have_hooks && me->hooks.presumed_file
                ? me->hooks.presumed_file(me->hooks.ctx, use) : CM_SV("<builtin>");
            CM_VEC_PUSH(&bs, char, '"');
            for (size_t i = 0; i < f.len; i++) {
                char c = f.ptr[i];
                if (c == '\\' || c == '"') CM_VEC_PUSH(&bs, char, '\\');
                CM_VEC_PUSH(&bs, char, c);
            }
            CM_VEC_PUSH(&bs, char, '"');
            kind = CM_PPTOK_STRINGLIT;
            break;
        }
        case CM_MACRO_BUILTIN_LINE: {
            uint32_t ln = me->have_hooks && me->hooks.presumed_line
                ? me->hooks.presumed_line(me->hooks.ctx, use) : 0;
            char tmp[12]; int p = 0;
            if (ln == 0) tmp[p++] = '0';
            else { char rev[12]; int r = 0; while (ln) { rev[r++] = (char)('0' + ln % 10); ln /= 10; }
                   while (r) tmp[p++] = rev[--r]; }
            for (int i = 0; i < p; i++) CM_VEC_PUSH(&bs, char, tmp[i]);
            break;
        }
        case CM_MACRO_BUILTIN_INCLUDE_LEVEL: {
            uint32_t lv = me->have_hooks && me->hooks.include_level
                ? me->hooks.include_level(me->hooks.ctx, use) : 0;
            char tmp[12]; int p = 0;
            if (lv == 0) tmp[p++] = '0';
            else { char rev[12]; int r = 0; while (lv) { rev[r++] = (char)('0' + lv % 10); lv /= 10; }
                   while (r) tmp[p++] = rev[--r]; }
            for (int i = 0; i < p; i++) CM_VEC_PUSH(&bs, char, tmp[i]);
            break;
        }
        case CM_MACRO_BUILTIN_COUNTER: {
            uint64_t v = me->counter++;
            char tmp[24]; int p = 0;
            if (v == 0) tmp[p++] = '0';
            else { char rev[24]; int r = 0; while (v) { rev[r++] = (char)('0' + v % 10); v /= 10; }
                   while (r) tmp[p++] = rev[--r]; }
            for (int i = 0; i < p; i++) CM_VEC_PUSH(&bs, char, tmp[i]);
            break;
        }
        case CM_MACRO_BUILTIN_DATE: {
            char d[12];
            if (me->have_hooks && me->hooks.date_str) me->hooks.date_str(me->hooks.ctx, d);
            else memcpy(d, "Jan 01 1970", 12);
            CM_VEC_PUSH(&bs, char, '"');
            for (int i = 0; i < 11; i++) CM_VEC_PUSH(&bs, char, d[i]);
            CM_VEC_PUSH(&bs, char, '"');
            kind = CM_PPTOK_STRINGLIT;
            break;
        }
        case CM_MACRO_BUILTIN_TIME: {
            char tt[9];
            if (me->have_hooks && me->hooks.time_str) me->hooks.time_str(me->hooks.ctx, tt);
            else memcpy(tt, "00:00:00", 9);
            CM_VEC_PUSH(&bs, char, '"');
            for (int i = 0; i < 8; i++) CM_VEC_PUSH(&bs, char, tt[i]);
            CM_VEC_PUSH(&bs, char, '"');
            kind = CM_PPTOK_STRINGLIT;
            break;
        }
        default:
            CM_VEC_PUSH(&bs, char, '0');
            break;
    }
    cm_strid sid = cm_intern(me->in, (const char *)bs.data, bs.len);
    cm_loc sl = cm__synth_loc(me, use, use, CM_STRID_NONE);
    cm__mtok r = {
        .tok = { .kind = kind, .punct = CM_PUNCT_NONE, .at_bol = false,
                 .has_leading_space = false, .from_digraph = false,
                 .had_ucn = false, .range = cm_range_point(sl), .spelling = sid },
        .hs = 0,
    };
    return r;
}

// ===========================================================================
// The core rescan loop (Prosser, docs/04 §4.5.4).
// ===========================================================================
static cm_status cm__expand_stream(cm_macro_engine *me, cm__strm *s,
                                   cm_vec *out, size_t *budget) {
    cm__mtok t;
    while (cm__strm_next(s, &t)) {
        if (s->stop_nl && t.tok.kind == CM_PPTOK_NEWLINE && s->head <= s->buf.len) {
            // Top-level newline terminates the run; mark and emit it.
            s->hit_nl = true;
            CM_VEC_PUSH(out, cm__mtok, t);
            break;
        }
        if (--(*budget) == 0) {
            cm__diag(me, CM_SEV_FATAL, CM_DIAG_MAC_RECURSION_DEPTH,
                     t.tok.range.begin, t.tok.range,
                     CM_SV("macro expansion produced too many tokens"));
            return CM_ERR_LIMIT;
        }

        if (t.tok.kind != CM_PPTOK_IDENT) { CM_VEC_PUSH(out, cm__mtok, t); continue; }

        const cm_macro *m = cm_macro_lookup(me, t.tok.spelling);
        if (!m || cm__hs_contains(me, t.hs, t.tok.spelling)) {
            CM_VEC_PUSH(out, cm__mtok, t);  // not a macro, or blue-painted
            continue;
        }

        if (m->kind == CM_MACRO_OBJECT) {
            if (m->builtin) {
                cm__mtok r = cm__expand_builtin(me, m, t.tok.range.begin);
                r.tok.has_leading_space = t.tok.has_leading_space;
                r.tok.at_bol = t.tok.at_bol;
                r.hs = cm__hs_add(me, t.hs, t.tok.spelling);
                cm__strm_prepend(s, &r, 1);
                continue;
            }
            cm_vec seq; cm_vec_init(&seq, sizeof(cm__mtok), me->arena);
            CM_TRY(cm__substitute_object(me, m, &seq, t.tok.spelling,
                                         t.tok.range.begin));
            uint32_t newhs = cm__hs_add(me, t.hs, t.tok.spelling);
            for (size_t i = 0; i < seq.len; i++) {
                cm__mtok *mt = &CM_VEC_AT(&seq, cm__mtok, i);
                mt->hs = cm__hs_add(me, mt->hs ? cm__hs_intersect(me, mt->hs, newhs) : newhs,
                                    t.tok.spelling);
            }
            if (seq.len > 0) {
                CM_VEC_AT(&seq, cm__mtok, 0).tok.has_leading_space =
                    t.tok.has_leading_space;
                CM_VEC_AT(&seq, cm__mtok, 0).tok.at_bol = t.tok.at_bol;
            }
            cm__strm_prepend(s, (const cm__mtok *)seq.data, seq.len);
            continue;
        }

        // Function-like: expand only if the next non-space token is '('.
        cm__mtok pk;
        if (!cm__strm_peek(s, &pk) || !cm__tok_is_punct(&pk.tok, CM_PUNCT_LPAREN)) {
            CM_VEC_PUSH(out, cm__mtok, t);  // name not followed by '(' -> literal
            continue;
        }
        cm_vec args; cm_vec_init(&args, sizeof(cm__arg), me->arena);
        uint32_t close_hs = 0;
        if (!cm__collect_args(me, s, m, &args, &close_hs)) {
            CM_VEC_PUSH(out, cm__mtok, t);  // recovery
            continue;
        }
        // Arity check (docs/04 §4.5.2). C23 allows M() to pass one empty arg to a
        // one-param macro; varargs may be empty.
        size_t fixed = m->gnu_named_va ? (m->param_count - 1) : m->param_count;
        size_t supplied = args.len;
        // A single empty arg counts as zero args for a zero-param macro.
        if (m->param_count == 0 && !m->variadic) {
            bool empty = (args.len == 1 &&
                          CM_VEC_AT(&args, cm__arg, 0).raw.len == 0);
            if (!empty && args.len > 0 &&
                !(args.len == 1 && CM_VEC_AT(&args, cm__arg, 0).raw.len == 0)) {
                cm__diag(me, CM_SEV_ERROR, CM_DIAG_MAC_ARITY_MANY, t.tok.range.begin,
                         t.tok.range, CM_SV("too many arguments provided to function-like macro"));
            }
        } else {
            if (supplied < fixed) {
                // A lone empty arg for a one-param macro is fine (supplied==1,fixed==1,len0).
                cm__diag(me, CM_SEV_ERROR, CM_DIAG_MAC_ARITY_FEW, t.tok.range.begin,
                         t.tok.range, CM_SV("too few arguments provided to function-like macro"));
            } else if (!m->variadic && supplied > fixed) {
                cm__diag(me, CM_SEV_ERROR, CM_DIAG_MAC_ARITY_MANY, t.tok.range.begin,
                         t.tok.range, CM_SV("too many arguments provided to function-like macro"));
            }
        }

        cm_vec seq; cm_vec_init(&seq, sizeof(cm__mtok), me->arena);
        CM_TRY(cm__substitute(me, m, &args, t.tok.range.begin, &seq, budget,
                              t.tok.spelling));
        // Function-like hide set: (HS(name) ∩ HS(')')) ∪ {M}.
        uint32_t base = cm__hs_intersect(me, t.hs, close_hs);
        uint32_t newhs = cm__hs_add(me, base, t.tok.spelling);
        for (size_t i = 0; i < seq.len; i++) {
            cm__mtok *mt = &CM_VEC_AT(&seq, cm__mtok, i);
            uint32_t combined = mt->hs ? cm__hs_intersect(me, mt->hs, newhs) : newhs;
            // ensure {M} present
            mt->hs = cm__hs_add(me, combined, t.tok.spelling);
        }
        if (seq.len > 0) {
            CM_VEC_AT(&seq, cm__mtok, 0).tok.has_leading_space =
                t.tok.has_leading_space;
            CM_VEC_AT(&seq, cm__mtok, 0).tok.at_bol = t.tok.at_bol;
        }
        cm__strm_prepend(s, (const cm__mtok *)seq.data, seq.len);
    }
    return CM_OK;
}

// ===========================================================================
// Public expansion entry points.
// ===========================================================================
cm_status cm_macro_expand_run(cm_macro_engine *me, const cm_pptok *in, size_t n,
                              void *out_vec) {
    if (!me || (!in && n) || !out_vec) return CM_ERR_INVALID_ARG;
    cm_vec *dst = (cm_vec *)out_vec;
    cm__strm s;
    cm__strm_init(&s, me, nullptr, nullptr, false);
    // seed the stream with the input run
    for (size_t i = 0; i < n; i++) {
        cm__mtok m = { .tok = in[i], .hs = 0 };
        CM_VEC_PUSH(&s.buf, cm__mtok, m);
    }
    cm_vec mout; cm_vec_init(&mout, sizeof(cm__mtok), me->arena);
    size_t budget = CM_MACRO_OUTPUT_CAP;
    CM_TRY(cm__expand_stream(me, &s, &mout, &budget));
    for (size_t i = 0; i < mout.len; i++)
        CM_VEC_PUSH(dst, cm_pptok, CM_VEC_AT(&mout, cm__mtok, i).tok);
    return CM_OK;
}

cm_status cm_macro_expand_stream(cm_macro_engine *me, cm__src_fn src,
                                 void *src_ctx, void *out_vec, bool *hit_eof) {
    if (!me || !src || !out_vec) return CM_ERR_INVALID_ARG;
    cm_vec *dst = (cm_vec *)out_vec;
    cm__strm s;
    cm__strm_init(&s, me, src, src_ctx, /*stop_nl=*/true);
    cm_vec mout; cm_vec_init(&mout, sizeof(cm__mtok), me->arena);
    size_t budget = CM_MACRO_OUTPUT_CAP;
    cm_status st = cm__expand_stream(me, &s, &mout, &budget);
    for (size_t i = 0; i < mout.len; i++)
        CM_VEC_PUSH(dst, cm_pptok, CM_VEC_AT(&mout, cm__mtok, i).tok);
    if (hit_eof) *hit_eof = s.src_done && !s.hit_nl;
    return st;
}

// ===========================================================================
// -dM dump: stable sort by interned macro NAME bytes (docs/02 §7.3).
// ===========================================================================
// Comparator over map entries whose key is a cm_strid macro name: order by the
// interned NAME BYTES (deterministic; never by id/pointer/hash). Names are
// unique keys, so this is a total order and the result is byte-stable.
static int cm__cmp_entry_name(const cm_map_entry *a, const cm_map_entry *b,
                              void *ctx) {
    const cm_macro_engine *me = (const cm_macro_engine *)ctx;
    cm_strid na = 0, nb = 0;
    memcpy(&na, a->key, sizeof na);
    memcpy(&nb, b->key, sizeof nb);
    size_t la = 0, lb = 0;
    const char *sa = cm_intern_str(me->in, na, &la);
    const char *sb = cm_intern_str(me->in, nb, &lb);
    size_t n = la < lb ? la : lb;
    int c = memcmp(sa, sb, n);
    if (c) return c;
    if (la < lb) return -1;
    if (la > lb) return 1;
    return 0;
}

cm_status cm_macro_for_each_sorted(
    const cm_macro_engine *me,
    void (*fn)(void *ctx, cm_strid name, const cm_macro *m), void *ctx) {
    if (!me || !fn) return CM_ERR_INVALID_ARG;
    cm_vec entries; cm_vec_init(&entries, sizeof(cm_map_entry), me->arena);
    // Snapshot occupied slots and sort by name bytes (does NOT require the map
    // to track insertion order, so #undef-capable maps work here).
    CM_TRY(cm_map_entries_sorted(me->macros, &entries, cm__cmp_entry_name,
                                 (void *)me, me->arena));
    for (size_t i = 0; i < entries.len; i++) {
        cm_map_entry *e = &CM_VEC_AT(&entries, cm_map_entry, i);
        cm_strid name = 0;
        memcpy(&name, e->key, sizeof name);
        fn(ctx, name, *(const cm_macro **)e->value);
    }
    return CM_OK;
}

// ===========================================================================
// Provenance accessor (docs/03 §3.2).
// ===========================================================================
cm_macro_prov cm_macro_provenance(const cm_macro_engine *me, cm_loc loc) {
    cm_macro_prov r = { .found = false, .spelling = loc, .expansion = loc,
                        .macro_name = (cm_strview){ 0 } };
    if (!me) return r;
    void *slot = cm_map_get_u64(me->prov, (uint64_t)loc.raw);
    if (!slot) return r;
    cm__prov *p = (cm__prov *)slot;
    r.found = true;
    r.spelling = p->spelling;
    r.expansion = p->expansion;
    if (p->macro_name != CM_STRID_NONE) r.macro_name = cm__sv_of(me, p->macro_name);
    return r;
}
