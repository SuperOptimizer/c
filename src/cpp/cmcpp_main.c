// cmcpp_main.c — the standalone cmcpp preprocessor driver (docs/04 §4.11).
//
// Drives the M1 preprocessor pipeline:
//   source manager  -> lexer (phases 1-3)
//                   -> directive dispatcher (#if family / #define / #include ...)
//                   -> macro engine (object/function-like, #/##/__VA_OPT__, hide sets)
//                   -> ppout token buffer -> faithful -E text.
//
// All diagnostics flow through the M0 diag engine (docs/03); all output bytes go
// through cm_textout/cm_bytesink (no host printf), so the result is byte-stable
// (docs/02 §7, docs/13 §00-OQ4). No global mutable state.
//
// CLI (subset for M1): -E (default), -dM, -dD, -D/-U, -I/-iquote/-isystem,
// -nostdinc, -std=, -finput-charset=, -o, -pedantic / -pedantic-errors,
// -fgnu / -std=gnu*, -fdollars-in-identifiers, -P (no line markers),
// -trigraphs, --line-markers/--no-line-markers.
//
// This is a hosted tool: it reads files and writes one output. It is the only TU
// here permitted host stdio for argument errors before the diag engine exists and
// for the final atomic write; everything that reaches the *output artifact* goes
// through the deterministic byte sink.

#if defined(__APPLE__)
#  define _DARWIN_C_SOURCE 1
#else
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cm_status.h"
#include "cm_arena.h"
#include "cm_vector.h"
#include "cm_interner.h"
#include "cm_bytesink.h"
#include "cm_textout.h"
#include "cm_io.h"

#include "cm_loc.h"
#include "cm_source.h"
#include "cm_diag.h"
#include "cm_diag_engine.h"
#include "cm_diag_render.h"

#include "cm_pptok.h"
#include "cm_lex.h"
#include "cm_macro.h"
#include "cm_include.h"
#include "cm_directive.h"
#include "cm_ppout.h"

// ---------------------------------------------------------------------------
// Diagnostic ids local to the driver (the global catalog assigns canonical
// numbers later; these only need to be stable for golden tests).
// ---------------------------------------------------------------------------
enum {
    CM_DIAG_DRV_CHARSET = 4400,
    CM_DIAG_DRV_OPEN,
    CM_DIAG_DRV_INCLUDE_DEPTH,
    CM_DIAG_DRV_UNTERMINATED_COND,
    CM_DIAG_DRV_EMBED_NOT_FOUND,
};
enum { CM_DRV_WGROUP_NONE = 0 };

#define CM_DRV_MAX_INCLUDE_DEPTH 200u

// ---------------------------------------------------------------------------
// Loc space layout.
//
// Each loaded file occupies a contiguous run of cm_loc.raw values. The first
// file's bytes start at raw == 1 (raw 0 is CM_LOC_NONE). A file of `size` bytes
// reserves `size + 1` raw slots (one extra so a token at EOF has a distinct
// loc). Synthesized macro locs live ABOVE all file locs (synth_loc_base), per
// the macro engine's contract.
// ---------------------------------------------------------------------------
typedef struct {
    cm_strid name;        // interned file name as the user named it
    cm_strid dir;         // interned directory of the file (for quote includes)
    const char *data;     // arena-owned file bytes (NUL-terminated past size)
    size_t      size;
    uint32_t    loc_base; // raw loc of byte 0
    uint32_t    inc_level;// #include nesting depth (0 for the primary file)
    bool        is_system;// found in a system dir
} cm_drv_file;

// ---------------------------------------------------------------------------
// The driver context.
// ---------------------------------------------------------------------------
typedef struct {
    cm_arena       *arena;
    cm_interner    *in;
    cm_langopts     lo;
    cm_diag_engine *dg;
    cm_macro_engine*me;
    cm_search_paths*sp;
    cm_directive_proc *dp;
    cm_ppout       *out;

    // file registry (stable order; index == file id)
    cm_vec          files;        // cm_drv_file
    uint32_t        next_loc_base;// next free raw loc

    // the srcmgr view rebuilt from `files` for diag/render (simple srcmgr).
    cm_src_file    *sm_files;     // arena array mirroring `files`
    size_t         *sm_bases;
    size_t          sm_count;
    cm_srcmgr       sm;
    bool            sm_valid;

    // interned operator/keyword ids the reader needs.
    cm_strid        id_pragma;
    cm_strid        id_line;
    cm_strid        id_include;
    cm_strid        id_include_next;
    cm_strid        id_embed;
    cm_strid        id_has_embed;
    cm_strid        id_Pragma;
    cm_strid        id_once;

    // SOURCE_DATE_EPOCH-derived date/time strings (computed once).
    char            date_str[12]; // "Mmm dd yyyy"
    char            time_str[9];  // "hh:mm:ss"

    // #pragma once set: interned file paths that requested once-only inclusion.
    cm_vec          once_files;   // cm_strid

    bool            had_error;
} cm_drv;

// A file frame on the reader stack.
typedef struct {
    cm_lexer  *lx;
    uint32_t   file_id;
    cm_pptok   lookahead;
    bool       have_lookahead;
} cm_drv_frame;

// ---------------------------------------------------------------------------
// Small helpers.
// ---------------------------------------------------------------------------
static cm_strid drv_intern(cm_drv *d, const char *s, size_t n) {
    return cm_intern(d->in, s, n);
}
static cm_strid drv_intern_cstr(cm_drv *d, const char *s) {
    return cm_intern_cstr(d->in, s);
}

// Directory part of a path (without trailing slash). Returns interned id of "".
static cm_strid drv_dirname(cm_drv *d, const char *path, size_t len) {
    size_t slash = len;
    for (size_t i = len; i > 0; i--) {
        if (path[i - 1] == '/') { slash = i - 1; break; }
    }
    if (slash == len) return drv_intern_cstr(d, "");
    return drv_intern(d, path, slash);
}

// ---------------------------------------------------------------------------
// File registry + srcmgr view.
// ---------------------------------------------------------------------------
static uint32_t drv_register_file(cm_drv *d, const char *name, const char *data,
                                  size_t size, uint32_t inc_level,
                                  bool is_system) {
    cm_drv_file f = {
        .name = drv_intern_cstr(d, name),
        .dir  = drv_dirname(d, name, strlen(name)),
        .data = data,
        .size = size,
        .loc_base = d->next_loc_base,
        .inc_level = inc_level,
        .is_system = is_system,
    };
    // reserve size+1 raw slots so EOF has a distinct loc within this file.
    d->next_loc_base += (uint32_t)size + 1u;
    cm_vec_push_value(&d->files, &f);
    d->sm_valid = false;
    return (uint32_t)(d->files.len - 1);
}

// Rebuild the simple srcmgr view over the current file set (deterministic order
// == registration order). The simple srcmgr lays files out at bases[i]; we use
// the SAME loc_base each file already has so token locs resolve correctly.
static void drv_rebuild_srcmgr(cm_drv *d) {
    size_t n = d->files.len;
    d->sm_files = CM_ARENA_NEW_N(d->arena, cm_src_file, n ? n : 1);
    d->sm_bases = CM_ARENA_NEW_N(d->arena, size_t, n ? n : 1);
    for (size_t i = 0; i < n; i++) {
        cm_drv_file *f = &CM_VEC_AT(&d->files, cm_drv_file, i);
        d->sm_files[i].name = cm_intern_str(d->in, f->name, nullptr);
        d->sm_files[i].data = f->data;
        d->sm_files[i].size = f->size;
        d->sm_bases[i] = f->loc_base;
    }
    d->sm_count = n;
    // cm_srcmgr_simple_init assumes contiguous layout from base 1 with file i at
    // bases[i]; our loc_bases are exactly that contiguous layout, so we fill the
    // struct directly (the simple init recomputes bases, which we already match).
    d->sm.files = d->sm_files;
    d->sm.bases = d->sm_bases;
    d->sm.file_count = n;
    d->sm_valid = true;
}

static const cm_drv_file *drv_file_of_loc(const cm_drv *d, cm_loc l) {
    if (l.raw == 0) return nullptr;
    const cm_drv_file *best = nullptr;
    for (size_t i = 0; i < d->files.len; i++) {
        const cm_drv_file *f = &CM_VEC_AT((cm_vec *)&d->files, cm_drv_file, i);
        if (l.raw >= f->loc_base && l.raw <= f->loc_base + (uint32_t)f->size) {
            best = f;
        }
    }
    return best;
}

// Compute 1-based line number of a loc within its file (byte scan; deterministic).
static uint32_t drv_line_of_loc(const cm_drv *d, cm_loc l) {
    const cm_drv_file *f = drv_file_of_loc(d, l);
    if (!f) return 0;
    uint32_t off = l.raw - f->loc_base;
    if (off > (uint32_t)f->size) off = (uint32_t)f->size;
    uint32_t line = 1;
    for (uint32_t i = 0; i < off; i++) {
        if (f->data[i] == '\n') line++;
    }
    return line;
}

// ---------------------------------------------------------------------------
// Macro builtin host hooks (__FILE__/__LINE__/__INCLUDE_LEVEL__/__DATE__/__TIME__).
// ---------------------------------------------------------------------------
static cm_strview drv_hook_file(void *ctx, cm_loc loc) {
    cm_drv *d = ctx;
    const cm_drv_file *f = drv_file_of_loc(d, loc);
    if (!f) return CM_SV("<built-in>");
    size_t len = 0;
    const char *s = cm_intern_str(d->in, f->name, &len);
    return (cm_strview){ .ptr = s, .len = len };
}
// Macro-provenance resolver wired into the srcmgr (docs/03 §6.3): one outward
// expansion step for a synthesized loc, delegating to the macro engine. This is
// the bridge that makes diagnostics inside a macro render their "expanded from
// macro 'FOO'" stack. `ctx` is the macro engine.
static bool drv_macro_resolver(void *ctx, cm_loc loc, cm_loc *out_spelling,
                               cm_loc *out_expansion, cm_strview *out_name) {
    const cm_macro_engine *me = ctx;
    cm_macro_prov p = cm_macro_provenance(me, loc);
    if (!p.found) return false;
    if (out_spelling)  *out_spelling  = p.spelling;
    if (out_expansion) *out_expansion = p.expansion;
    if (out_name)      *out_name      = p.macro_name;
    return true;
}

static uint32_t drv_hook_line(void *ctx, cm_loc loc) {
    return drv_line_of_loc((cm_drv *)ctx, loc);
}
static uint32_t drv_hook_inclevel(void *ctx, cm_loc loc) {
    cm_drv *d = ctx;
    const cm_drv_file *f = drv_file_of_loc(d, loc);
    return f ? f->inc_level : 0;
}
static void drv_hook_date(void *ctx, char out[12]) {
    memcpy(out, ((cm_drv *)ctx)->date_str, 12);
}
static void drv_hook_time(void *ctx, char out[9]) {
    memcpy(out, ((cm_drv *)ctx)->time_str, 9);
}

// ---------------------------------------------------------------------------
// SOURCE_DATE_EPOCH -> deterministic __DATE__/__TIME__ (no host time()).
// We compute calendar fields from the epoch ourselves so the result never
// depends on host locale/timezone (docs/02 §7, docs/13 §00-OQ2).
// ---------------------------------------------------------------------------
static void drv_compute_datetime(cm_drv *d) {
    uint64_t epoch = 0;
    const char *e = getenv("SOURCE_DATE_EPOCH");
    if (e) {
        for (const char *p = e; *p >= '0' && *p <= '9'; p++) {
            epoch = epoch * 10u + (uint64_t)(*p - '0');
        }
    }
    uint64_t days = epoch / 86400u;
    uint64_t secs = epoch % 86400u;
    uint32_t hh = (uint32_t)(secs / 3600u);
    uint32_t mm = (uint32_t)((secs % 3600u) / 60u);
    uint32_t ss = (uint32_t)(secs % 60u);

    // Civil-from-days (Howard Hinnant's algorithm), epoch 1970-01-01.
    int64_t z = (int64_t)days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    uint64_t doe = (uint64_t)(z - era * 146097);
    uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = (int64_t)yoe + era * 400;
    uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint64_t mp = (5 * doy + 2) / 153;
    uint64_t day = doy - (153 * mp + 2) / 5 + 1;
    uint64_t month = mp < 10 ? mp + 3 : mp - 9;
    if (month <= 2) y += 1;

    static const char *mon[12] = { "Jan","Feb","Mar","Apr","May","Jun",
                                   "Jul","Aug","Sep","Oct","Nov","Dec" };
    const char *mn = mon[(month - 1) % 12];
    // "Mmm dd yyyy" — day is space-padded per the C standard for __DATE__.
    d->date_str[0] = mn[0]; d->date_str[1] = mn[1]; d->date_str[2] = mn[2];
    d->date_str[3] = ' ';
    d->date_str[4] = (day < 10) ? ' ' : (char)('0' + (day / 10) % 10);
    d->date_str[5] = (char)('0' + day % 10);
    d->date_str[6] = ' ';
    uint64_t yr = (uint64_t)y;
    d->date_str[7]  = (char)('0' + (yr / 1000) % 10);
    d->date_str[8]  = (char)('0' + (yr / 100) % 10);
    d->date_str[9]  = (char)('0' + (yr / 10) % 10);
    d->date_str[10] = (char)('0' + yr % 10);
    d->date_str[11] = '\0';

    d->time_str[0] = (char)('0' + (hh / 10) % 10);
    d->time_str[1] = (char)('0' + hh % 10);
    d->time_str[2] = ':';
    d->time_str[3] = (char)('0' + (mm / 10) % 10);
    d->time_str[4] = (char)('0' + mm % 10);
    d->time_str[5] = ':';
    d->time_str[6] = (char)('0' + (ss / 10) % 10);
    d->time_str[7] = (char)('0' + ss % 10);
    d->time_str[8] = '\0';
}

// ---------------------------------------------------------------------------
// Predefined object-like macros. We synthesize a tiny source buffer per macro
// and lex its body so the body tokens have valid (synthesized-file) locs.
// ---------------------------------------------------------------------------
static void drv_define_object(cm_drv *d, const char *name, const char *body) {
    cm_strid nm = drv_intern_cstr(d, name);
    // Lex the body into a fresh arena-owned buffer registered as a built-in file
    // so token locs resolve to "<built-in>".
    size_t blen = strlen(body);
    char *buf = CM_ARENA_NEW_N(d->arena, char, blen + 1);
    memcpy(buf, body, blen + 1);
    uint32_t fid = drv_register_file(d, "<built-in>", buf, blen, 0, false);
    cm_drv_file *f = &CM_VEC_AT(&d->files, cm_drv_file, fid);

    cm_lexer *lx = nullptr;
    if (cm_lex_create(&lx, d->arena, &d->lo, d->in, d->dg, buf, blen,
                      f->loc_base) != CM_OK) {
        return;
    }
    cm_vec body_toks; cm_vec_init(&body_toks, sizeof(cm_pptok), d->arena);
    for (;;) {
        cm_pptok t = cm_lex_next(lx);
        if (t.kind == CM_PPTOK_EOF || t.kind == CM_PPTOK_NEWLINE) break;
        cm_vec_push_value(&body_toks, &t);
    }
    cm_macro def = {
        .kind = CM_MACRO_OBJECT,
        .body = (const cm_pptok *)body_toks.data,
        .body_len = (uint32_t)body_toks.len,
    };
    (void)cm_macro_define(d->me, nm, &def);
}

// Install the predefined macro set per -std/dialect (docs/04 §4.10, docs/13 §1).
static void drv_install_predefined(cm_drv *d) {
    // dynamic builtins
    (void)cm_macro_define_builtin(d->me, drv_intern_cstr(d, "__FILE__"),
                                  CM_MACRO_BUILTIN_FILE);
    (void)cm_macro_define_builtin(d->me, drv_intern_cstr(d, "__LINE__"),
                                  CM_MACRO_BUILTIN_LINE);
    (void)cm_macro_define_builtin(d->me, drv_intern_cstr(d, "__DATE__"),
                                  CM_MACRO_BUILTIN_DATE);
    (void)cm_macro_define_builtin(d->me, drv_intern_cstr(d, "__TIME__"),
                                  CM_MACRO_BUILTIN_TIME);
    (void)cm_macro_define_builtin(d->me, drv_intern_cstr(d, "__COUNTER__"),
                                  CM_MACRO_BUILTIN_COUNTER);
    (void)cm_macro_define_builtin(d->me, drv_intern_cstr(d, "__INCLUDE_LEVEL__"),
                                  CM_MACRO_BUILTIN_INCLUDE_LEVEL);

    // standard static macros
    drv_define_object(d, "__STDC__", "1");
    drv_define_object(d, "__STDC_HOSTED__", "1");
    const char *ver = "202311L";
    switch (d->lo.std) {
        case CM_STD_C89: ver = nullptr; break;            // undefined under C89
        case CM_STD_C99: ver = "199901L"; break;
        case CM_STD_C11: ver = "201112L"; break;
        case CM_STD_C17: ver = "201710L"; break;
        case CM_STD_C23: ver = "202311L"; break;
    }
    if (ver) drv_define_object(d, "__STDC_VERSION__", ver);
    drv_define_object(d, "__STDC_UTF_16__", "1");
    drv_define_object(d, "__STDC_UTF_32__", "1");

    // target macros (LP64 x86_64-linux, docs/13 §07) — the M1 minimal set.
    drv_define_object(d, "__x86_64__", "1");
    drv_define_object(d, "__LP64__", "1");
    drv_define_object(d, "__SIZEOF_INT__", "4");
    drv_define_object(d, "__SIZEOF_LONG__", "8");
    drv_define_object(d, "__SIZEOF_POINTER__", "8");
    drv_define_object(d, "__CHAR_BIT__", "8");
    drv_define_object(d, "__ORDER_LITTLE_ENDIAN__", "1234");
    drv_define_object(d, "__ORDER_BIG_ENDIAN__", "4321");
    drv_define_object(d, "__BYTE_ORDER__", "1234");

    // compiler identity
    drv_define_object(d, "__cm__", "1");
    drv_define_object(d, "__cm_major__", "1");
    drv_define_object(d, "__cm_minor__", "0");

    // GNU compat (gated on gnu mode) — fixed at GCC 13 from M1 (docs/13 §0/§1).
    if (d->lo.gnu) {
        drv_define_object(d, "__GNUC__", "13");
        drv_define_object(d, "__GNUC_MINOR__", "0");
        drv_define_object(d, "__GNUC_PATCHLEVEL__", "0");
        drv_define_object(d, "__GNUC_STDC_INLINE__", "1");
    }
}

// Process a -D spec: "NAME" or "NAME=value" (object-like only on the cmdline).
static void drv_cmdline_define(cm_drv *d, const char *spec) {
    const char *eq = strchr(spec, '=');
    if (eq) {
        size_t nlen = (size_t)(eq - spec);
        char *nm = CM_ARENA_NEW_N(d->arena, char, nlen + 1);
        memcpy(nm, spec, nlen); nm[nlen] = '\0';
        drv_define_object(d, nm, eq + 1);
    } else {
        drv_define_object(d, spec, "1");
    }
}

// ---------------------------------------------------------------------------
// Reader: file stack + logical-line gathering + dispatch.
// ---------------------------------------------------------------------------
typedef struct {
    cm_drv      *d;
    cm_drv_frame stack[CM_DRV_MAX_INCLUDE_DEPTH + 1];
    size_t       depth;     // number of active frames
    bool         pending_include;
    cm_resolved_header pending;  // set by the on_include hook
    bool         pending_is_next;
} cm_reader;

// Read the next raw token from the top frame (lexer), with 1 token lookahead.
static cm_pptok reader_next(cm_reader *r) {
    cm_drv_frame *fr = &r->stack[r->depth - 1];
    if (fr->have_lookahead) {
        fr->have_lookahead = false;
        return fr->lookahead;
    }
    return cm_lex_next(fr->lx);
}
static cm_pptok reader_peek(cm_reader *r) {
    cm_drv_frame *fr = &r->stack[r->depth - 1];
    if (!fr->have_lookahead) {
        fr->lookahead = cm_lex_next(fr->lx);
        fr->have_lookahead = true;
    }
    return fr->lookahead;
}
static void reader_set_header_mode(cm_reader *r, bool on) {
    cm_drv_frame *fr = &r->stack[r->depth - 1];
    // Lookahead must be discarded when switching modes (it was lexed in the old
    // mode); re-peeking re-lexes in the new mode. We only toggle header mode at a
    // point where no lookahead is buffered, so assert that invariant softly.
    cm_lex_set_header_mode(fr->lx, on);
}

// The diag helper.
static void drv_diag(cm_drv *d, cm_severity sev, uint32_t id, cm_loc at,
                     cm_strview msg, cm_strview arg, bool has_arg) {
    cm_diag_builder b = cm_diag_engine_begin(d->dg, sev, id, CM_DRV_WGROUP_NONE,
                                             false, at, msg);
    if (has_arg) cm_diag_arg_tok(&b, arg);
    cm_diag_span_primary(&b, cm_range_point(at), CM_SV(""));
    (void)cm_diag_engine_emit(d->dg, &b);
    if (sev >= CM_SEV_ERROR) d->had_error = true;
}

// on_include hook: record the resolved header for the reader to push.
static cm_status reader_on_include(void *ctx, const cm_resolved_header *hdr,
                                   bool is_next, cm_loc at) {
    (void)at;
    cm_reader *r = ctx;
    r->pending_include = true;
    r->pending = *hdr;
    r->pending_is_next = is_next;
    return CM_OK;
}

// Push a resolved header file onto the reader stack. Returns false on failure
// (already diagnosed) — the reader continues with the parent frame.
static bool reader_push_file(cm_reader *r, const cm_resolved_header *hdr,
                             cm_loc at) {
    cm_drv *d = r->d;
    if (r->depth > CM_DRV_MAX_INCLUDE_DEPTH) {
        drv_diag(d, CM_SEV_FATAL, CM_DIAG_DRV_INCLUDE_DEPTH, at,
                 CM_SV("#include nested too deeply"), CM_SV(""), false);
        return false;
    }
    size_t plen = 0;
    const char *path = cm_intern_str(d->in, hdr->path, &plen);

    // #pragma once: skip if already included once-only.
    cm_strid pid = hdr->path;
    CM_VEC_FOREACH(&d->once_files, cm_strid, it) {
        if (*it == pid) return true;   // silently skip (already included)
    }

    cm_span sp;
    if (cm_read_file(d->arena, path, &sp) != CM_OK) {
        drv_diag(d, CM_SEV_FATAL, CM_DIAG_DRV_OPEN, at,
                 CM_SV("cannot open included file"),
                 (cm_strview){ .ptr = path, .len = plen }, true);
        return false;
    }
    uint32_t parent_level = 0;
    if (r->depth > 0) {
        const cm_drv_file *pf =
            &CM_VEC_AT(&d->files, cm_drv_file, r->stack[r->depth - 1].file_id);
        parent_level = pf->inc_level;
    }
    char *namebuf = CM_ARENA_NEW_N(d->arena, char, plen + 1);
    memcpy(namebuf, path, plen + 1);
    uint32_t fid = drv_register_file(d, namebuf, (const char *)sp.data, sp.len,
                                     parent_level + 1, hdr->is_system);
    cm_drv_file *f = &CM_VEC_AT(&d->files, cm_drv_file, fid);

    cm_lexer *lx = nullptr;
    if (cm_lex_create(&lx, d->arena, &d->lo, d->in, d->dg,
                      (const char *)sp.data, sp.len, f->loc_base) != CM_OK) {
        return false;
    }
    r->stack[r->depth].lx = lx;
    r->stack[r->depth].file_id = fid;
    r->stack[r->depth].have_lookahead = false;
    r->depth++;
    return true;
}

// Gather the rest of the current logical line into `line` (a cm_vec<cm_pptok>),
// up to and including the terminating NEWLINE/EOF (which is appended). The first
// token (already consumed) is the caller's responsibility to push first.
static void reader_gather_line(cm_reader *r, cm_vec *line) {
    for (;;) {
        cm_pptok t = reader_next(r);
        cm_vec_push_value(line, &t);
        if (t.kind == CM_PPTOK_NEWLINE || t.kind == CM_PPTOK_EOF) break;
    }
}

// Reconstruct header-name bytes from a gathered directive operand that the lexer
// produced in header mode (a single HEADERNAME token) — used for #embed, which
// the directive layer defers to the reader.
static bool reader_embed_operand(cm_drv *d, const cm_pptok *line, size_t n,
                                 const char **name, size_t *name_len,
                                 bool *angled) {
    if (n == 0 || line[0].kind != CM_PPTOK_HEADERNAME) return false;
    size_t len = 0;
    const char *s = cm_intern_str(d->in, line[0].spelling, &len);
    return cm_directive_split_header(s, len, name, name_len, angled);
}

// Classify a directive name token spelling.
static cm_directive_kind reader_classify(cm_drv *d, const cm_pptok *t) {
    if (t->kind != CM_PPTOK_IDENT) {
        if (t->kind == CM_PPTOK_NUMBER) return CM_DIR_NONE; // GNU line marker
        return CM_DIR_UNKNOWN;
    }
    size_t len = 0;
    const char *s = cm_intern_str(d->in, t->spelling, &len);
    return cm_directive_classify(s, len);
}

// Lex an arbitrary NUL-terminated byte buffer into a token vector (no newline/EOF
// appended). Used to destringize a _Pragma operand into pragma tokens. The bytes
// are registered as a synthetic "<_Pragma>" file so token locs resolve.
static void reader_lex_buffer(cm_drv *d, const char *buf, size_t len,
                              cm_vec *out_toks) {
    char *copy = CM_ARENA_NEW_N(d->arena, char, len + 1);
    memcpy(copy, buf, len); copy[len] = '\0';
    uint32_t fid = drv_register_file(d, "<_Pragma>", copy, len, 0, false);
    cm_drv_file *f = &CM_VEC_AT(&d->files, cm_drv_file, fid);
    cm_lexer *lx = nullptr;
    if (cm_lex_create(&lx, d->arena, &d->lo, d->in, d->dg, copy, len,
                      f->loc_base) != CM_OK) {
        return;
    }
    for (;;) {
        cm_pptok t = cm_lex_next(lx);
        if (t.kind == CM_PPTOK_EOF || t.kind == CM_PPTOK_NEWLINE) break;
        cm_vec_push_value(out_toks, &t);
    }
}

// Destringize a string-literal spelling (drop encoding prefix + quotes, unescape
// \" and \\) into an arena buffer; returns false if not a string literal.
static bool reader_destringize(cm_drv *d, cm_strid spelling,
                               const char **out, size_t *out_len) {
    size_t len = 0;
    const char *s = cm_intern_str(d->in, spelling, &len);
    size_t i = 0;
    while (i < len && s[i] != '"') i++;          // skip L/u/U/u8 prefix
    if (i >= len || s[i] != '"') return false;
    size_t b = i + 1;
    size_t e = len;
    while (e > b && s[e - 1] != '"') e--;
    if (e <= b) { *out = ""; *out_len = 0; return true; }
    e--;                                          // drop closing quote
    char *buf = CM_ARENA_NEW_N(d->arena, char, (e - b) + 1);
    size_t o = 0;
    for (size_t k = b; k < e; k++) {
        if (s[k] == '\\' && k + 1 < e && (s[k + 1] == '"' || s[k + 1] == '\\')) {
            buf[o++] = s[k + 1]; k++;
        } else {
            buf[o++] = s[k];
        }
    }
    buf[o] = '\0';
    *out = buf; *out_len = o;
    return true;
}

// Process a single _Pragma("...") operator occurrence: destringize, lex, and
// route as a #pragma through the directive dispatcher (which handles once/
// push_macro/pop_macro and forwards the rest via the on_pragma hook).
static void reader_do_pragma_operator(cm_reader *r, cm_strid str_spelling,
                                      cm_loc at) {
    cm_drv *d = r->d;
    const char *body = nullptr; size_t blen = 0;
    if (!reader_destringize(d, str_spelling, &body, &blen)) return;
    cm_vec ptoks; cm_vec_init(&ptoks, sizeof(cm_pptok), d->arena);
    // synthesize the leading `pragma` keyword so cm_directive_line sees a #pragma
    cm_pptok kw = { .kind = CM_PPTOK_IDENT, .spelling = d->id_pragma,
                    .range = cm_range_point(at) };
    cm_vec_push_value(&ptoks, &kw);
    reader_lex_buffer(d, body, blen, &ptoks);
    (void)cm_directive_line(d->dp, (const cm_pptok *)ptoks.data, ptoks.len, at);
}

// Expand a run of live, non-directive tokens through the macro engine, process
// any _Pragma operators in the result, and push the rest to the output buffer.
static void reader_emit_expanded(cm_reader *r, const cm_pptok *toks, size_t n) {
    cm_drv *d = r->d;
    if (n == 0) return;
    cm_vec exp; cm_vec_init(&exp, sizeof(cm_pptok), d->arena);
    (void)cm_macro_expand_run(d->me, toks, n, &exp);
    const cm_pptok *et = (const cm_pptok *)exp.data;
    for (size_t i = 0; i < exp.len; i++) {
        // _Pragma ( "string" )
        if (et[i].kind == CM_PPTOK_IDENT && et[i].spelling == d->id_Pragma &&
            i + 1 < exp.len && et[i + 1].kind == CM_PPTOK_PUNCT &&
            et[i + 1].punct == CM_PUNCT_LPAREN &&
            i + 2 < exp.len && et[i + 2].kind == CM_PPTOK_STRINGLIT &&
            i + 3 < exp.len && et[i + 3].kind == CM_PPTOK_PUNCT &&
            et[i + 3].punct == CM_PUNCT_RPAREN) {
            reader_do_pragma_operator(r, et[i + 2].spelling, et[i].range.begin);
            i += 3;
            continue;
        }
        cm_ppout_push(d->out, et[i]);
    }
}

// Handle a #embed directive at the reader level (the directive layer defers it).
static void reader_do_embed(cm_reader *r, const cm_pptok *body, size_t blen,
                            cm_loc at, bool bol) {
    cm_drv *d = r->d;
    const char *name = nullptr; size_t nl = 0; bool ang = false;
    if (!reader_embed_operand(d, body, blen, &name, &nl, &ang)) {
        drv_diag(d, CM_SEV_ERROR, CM_DIAG_DRV_EMBED_NOT_FOUND, at,
                 CM_SV("#embed expects <resource> or \"resource\""),
                 CM_SV(""), false);
        return;
    }
    const cm_drv_file *cur =
        &CM_VEC_AT(&d->files, cm_drv_file, r->stack[r->depth - 1].file_id);
    size_t dlen = 0;
    const char *dir = cm_intern_str(d->in, cur->dir, &dlen);

    cm_embed_params params = {0};   // M1: no limit/prefix/suffix/if_empty parsing
    const cm_pptok *toks = nullptr; size_t cnt = 0;
    cm_status es = cm_embed_expand(d->sp, d->arena, d->in, name, nl, ang,
                                   dir, dlen, &params, at, bol, &toks, &cnt);
    if (es != CM_OK) {
        drv_diag(d, CM_SEV_FATAL, CM_DIAG_DRV_EMBED_NOT_FOUND, at,
                 CM_SV("embed resource not found"),
                 (cm_strview){ .ptr = name, .len = nl }, true);
        return;
    }
    cm_ppout_push_n(d->out, toks, cnt);
}

// Record a #pragma once for the current file.
static void reader_pragma_once(cm_reader *r) {
    cm_drv *d = r->d;
    const cm_drv_file *cur =
        &CM_VEC_AT(&d->files, cm_drv_file, r->stack[r->depth - 1].file_id);
    cm_strid pid = cur->name;
    CM_VEC_FOREACH(&d->once_files, cm_strid, it) {
        if (*it == pid) return;
    }
    cm_vec_push_value(&d->once_files, &pid);
}

// on_pragma hook: handle once here; forward unknown pragmas to the output stream
// (gcc -E preserves them). We push the reconstructed `#pragma ...` line.
static cm_status reader_on_pragma(void *ctx, const cm_pptok *toks, size_t n,
                                  cm_loc at) {
    (void)at;
    cm_reader *r = ctx;
    cm_drv *d = r->d;
    if (n >= 1 && toks[0].kind == CM_PPTOK_IDENT) {
        size_t len = 0;
        const char *s = cm_intern_str(d->in, toks[0].spelling, &len);
        if (len == 4 && memcmp(s, "once", 4) == 0) {
            reader_pragma_once(r);
            return CM_OK;
        }
    }
    // Preserve unknown pragmas in -E output: emit "#pragma <toks>".
    cm_pptok hash = {
        .kind = CM_PPTOK_PUNCT, .punct = CM_PUNCT_HASH, .at_bol = true,
        .spelling = drv_intern_cstr(d, "#"),
    };
    cm_pptok kw = {
        .kind = CM_PPTOK_IDENT, .has_leading_space = false,
        .spelling = drv_intern_cstr(d, "pragma"),
    };
    cm_ppout_push(d->out, hash);
    cm_ppout_push(d->out, kw);
    for (size_t i = 0; i < n; i++) {
        cm_pptok t = toks[i];
        t.at_bol = false;
        t.has_leading_space = true;
        cm_ppout_push(d->out, t);
    }
    cm_pptok nl = { .kind = CM_PPTOK_NEWLINE, .at_bol = false };
    cm_ppout_push(d->out, nl);
    return CM_OK;
}

// The main reader loop: pull tokens from the file stack, dispatch directives,
// macro-expand and emit live content, manage includes.
static void reader_run(cm_reader *r) {
    cm_drv *d = r->d;
    cm_vec linebuf;  // reused per non-directive logical line
    cm_vec_init(&linebuf, sizeof(cm_pptok), d->arena);

    while (r->depth > 0) {
        cm_pptok t = reader_next(r);

        if (t.kind == CM_PPTOK_EOF) {
            // Pop the frame; unterminated conditionals are checked once at end.
            r->depth--;
            continue;
        }
        if (t.kind == CM_PPTOK_NEWLINE) {
            if (cm_directive_is_live(d->dp)) cm_ppout_push(d->out, t);
            continue;
        }

        // Directive? `#` (or `%:`) at beginning of line.
        if (t.at_bol && t.kind == CM_PPTOK_PUNCT && t.punct == CM_PUNCT_HASH) {
            cm_loc hash_loc = t.range.begin;
            // Peek the directive name to decide header-mode gathering.
            cm_pptok name = reader_peek(r);
            cm_directive_kind k = (name.kind == CM_PPTOK_NEWLINE ||
                                   name.kind == CM_PPTOK_EOF)
                                      ? CM_DIR_NONE
                                      : reader_classify(d, &name);

            bool header_dir = (k == CM_DIR_INCLUDE || k == CM_DIR_INCLUDE_NEXT ||
                               k == CM_DIR_EMBED);
            // For header directives we must lex the operand in header-name mode.
            // The name token is in lookahead; consume it, then enable header mode
            // for the operand, gather, then disable.
            cm_vec line; cm_vec_init(&line, sizeof(cm_pptok), d->arena);
            if (header_dir && cm_directive_is_live(d->dp)) {
                cm_pptok nmtok = reader_next(r);   // the directive-name ident
                cm_vec_push_value(&line, &nmtok);
                reader_set_header_mode(r, true);
                // gather operand tokens until newline/eof
                for (;;) {
                    cm_pptok ot = reader_next(r);
                    cm_vec_push_value(&line, &ot);
                    if (ot.kind == CM_PPTOK_NEWLINE || ot.kind == CM_PPTOK_EOF)
                        break;
                }
                reader_set_header_mode(r, false);
            } else {
                reader_gather_line(r, &line);
            }

            const cm_pptok *lp = (const cm_pptok *)line.data;
            size_t ln = line.len;

            // #embed / #line need reader-level handling in addition to the
            // dispatcher's conditional bookkeeping.
            bool live = cm_directive_is_live(d->dp);

            // Always route through the dispatcher to keep the cond stack correct.
            r->pending_include = false;
            cm_status ds = cm_directive_line(d->dp, lp, ln, hash_loc);
            (void)ds;

            // Pull in an include the dispatcher resolved.
            if (r->pending_include) {
                r->pending_include = false;
                (void)reader_push_file(r, &r->pending, hash_loc);
            }

            // #embed: dispatcher deferred it; expand here when live.
            if (live && k == CM_DIR_EMBED) {
                // body is line minus the name token (lp[0]) and trailing nl.
                size_t blen = ln;
                while (blen > 0 && (lp[blen - 1].kind == CM_PPTOK_NEWLINE ||
                                    lp[blen - 1].kind == CM_PPTOK_EOF)) blen--;
                if (blen >= 1)
                    reader_do_embed(r, lp + 1, blen - 1, hash_loc,
                                    /*bol=*/true);
            }
            continue;
        }

        // Not a directive: it's the start of a (possibly multi-token) logical
        // line of ordinary content. Gather to end-of-line, macro-expand if live.
        cm_vec_clear(&linebuf);
        cm_vec_push_value(&linebuf, &t);
        for (;;) {
            cm_pptok nx = reader_peek(r);
            if (nx.kind == CM_PPTOK_NEWLINE || nx.kind == CM_PPTOK_EOF) break;
            // a `#` that is at_bol cannot occur mid-line; stop at bol tokens.
            if (nx.at_bol) break;
            cm_vec_push_value(&linebuf, &nx);
            (void)reader_next(r);
        }
        if (cm_directive_is_live(d->dp)) {
            reader_emit_expanded(r, (const cm_pptok *)linebuf.data,
                                 linebuf.len);
        }
    }

    // Unterminated conditional at end of the primary file.
    if (cm_directive_cond_depth(d->dp) != 0) {
        drv_diag(d, CM_SEV_ERROR, CM_DIAG_DRV_UNTERMINATED_COND, CM_LOC_NONE,
                 CM_SV("unterminated conditional directive"), CM_SV(""), false);
    }
}

// ---------------------------------------------------------------------------
// -dM / -dD dump: stable byte-sorted macro table.
// ---------------------------------------------------------------------------
typedef struct {
    cm_drv  *d;
    cm_bytes*out;
    bool     defines_only;  // -dM: emit "#define" lines for all macros
} cm_dump_ctx;

static void drv_dump_one(void *ctx, cm_strid name, const cm_macro *m) {
    cm_dump_ctx *dc = ctx;
    cm_drv *d = dc->d;
    cm_bytes *b = dc->out;
    cm_text_puts(b, "#define ");
    size_t nlen = 0;
    const char *nm = cm_intern_str(d->in, name, &nlen);
    cm_text_write(b, nm, nlen);

    if (m->builtin) {
        // Dynamic builtins print with no body (their value is computed at use).
        cm_text_putc(b, '\n');
        return;
    }
    if (m->kind == CM_MACRO_FUNCTION) {
        cm_text_putc(b, '(');
        for (uint32_t i = 0; i < m->param_count; i++) {
            if (i) cm_text_puts(b, ", ");
            size_t pl = 0;
            const char *ps = cm_intern_str(d->in, m->params[i], &pl);
            cm_text_write(b, ps, pl);
        }
        if (m->variadic) {
            if (m->param_count) cm_text_puts(b, ", ");
            cm_text_puts(b, "...");
        }
        cm_text_putc(b, ')');
    }
    // body
    for (uint32_t i = 0; i < m->body_len; i++) {
        const cm_pptok *t = &m->body[i];
        if (i == 0 || t->has_leading_space) cm_text_putc(b, ' ');
        size_t sl = 0;
        const char *s = cm_intern_str(d->in, t->spelling, &sl);
        cm_text_write(b, s, sl);
    }
    cm_text_putc(b, '\n');
}

static void drv_dump_macros(cm_drv *d, cm_bytes *out) {
    cm_dump_ctx dc = { .d = d, .out = out, .defines_only = true };
    (void)cm_macro_for_each_sorted(d->me, drv_dump_one, &dc);
}

// ---------------------------------------------------------------------------
// CLI.
// ---------------------------------------------------------------------------
typedef struct {
    const char *input;
    const char *output;
    bool        dM, dD, E;
    bool        line_markers;
    // pending -D/-U/-I specs applied after the engine exists, in order.
} cm_opts;

static void usage(FILE *f) {
    fputs("cmcpp — cm C preprocessor (docs/04 §4)\n"
          "usage: cmcpp [options] file\n"
          "  -E                preprocess to stdout (default)\n"
          "  -dM               dump the macro table (sorted) instead of text\n"
          "  -dD               like -E but also emit #define lines\n"
          "  -D NAME[=val]     define a macro\n"
          "  -U NAME           undefine a macro\n"
          "  -I dir            add an angle/user include dir\n"
          "  -iquote dir       add a quote include dir\n"
          "  -isystem dir      add a system include dir\n"
          "  -nostdinc         do not add built-in system dirs\n"
          "  -std=<c89|c99|c11|c17|c23|gnu*>  select the language standard\n"
          "  -finput-charset=utf-8   (utf-8 only; else error)\n"
          "  -pedantic / -pedantic-errors\n"
          "  -fdollars-in-identifiers / -ftrigraphs\n"
          "  -P                suppress line markers\n"
          "  -o file           write output to file (default stdout)\n",
          f);
}

int main(int argc, char **argv) {
    cm_arena *arena = cm_arena_create(0);
    if (!arena) { fprintf(stderr, "cmcpp: out of memory\n"); return 1; }
    cm_interner *in = cm_interner_create(arena);

    cm_drv d = {0};
    d.arena = arena;
    d.in = in;
    d.lo = cm_langopts_default();

    cm_vec_init(&d.files, sizeof(cm_drv_file), arena);
    cm_vec_init(&d.once_files, sizeof(cm_strid), arena);
    d.next_loc_base = 1;

    cm_opts opts = { .E = true, .line_markers = true };

    // Deferred command-line actions (applied in order after the engine exists).
    cm_vec defines;  cm_vec_init(&defines, sizeof(char *), arena);
    cm_vec undefs;   cm_vec_init(&undefs, sizeof(char *), arena);

    bool nostdinc = false;
    // Search path adds must be ordered; collect first.
    typedef struct { cm_incdir_class cls; const char *path; bool sys; } incadd;
    cm_vec incadds; cm_vec_init(&incadds, sizeof(incadd), arena);

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-E") == 0) { opts.E = true; }
        else if (strcmp(a, "-dM") == 0) { opts.dM = true; }
        else if (strcmp(a, "-dD") == 0) { opts.dD = true; }
        else if (strcmp(a, "-P") == 0) { opts.line_markers = false; }
        else if (strcmp(a, "-nostdinc") == 0) { nostdinc = true; }
        else if (strcmp(a, "-pedantic") == 0) { d.lo.pedantic = true; }
        else if (strcmp(a, "-pedantic-errors") == 0) {
            d.lo.pedantic = true; d.lo.pedantic_errors = true;
        }
        else if (strcmp(a, "-fdollars-in-identifiers") == 0) { d.lo.dollar_in_ident = true; }
        else if (strcmp(a, "-ftrigraphs") == 0 || strcmp(a, "-trigraphs") == 0) { d.lo.trigraphs = true; }
        else if (strcmp(a, "-o") == 0 && i + 1 < argc) { opts.output = argv[++i]; }
        else if (strncmp(a, "-o", 2) == 0 && a[2]) { opts.output = a + 2; }
        else if (strcmp(a, "-D") == 0 && i + 1 < argc) { char *s = argv[++i]; cm_vec_push_value(&defines, &s); }
        else if (strncmp(a, "-D", 2) == 0 && a[2]) { const char *s = a + 2; cm_vec_push_value(&defines, &s); }
        else if (strcmp(a, "-U") == 0 && i + 1 < argc) { char *s = argv[++i]; cm_vec_push_value(&undefs, &s); }
        else if (strncmp(a, "-U", 2) == 0 && a[2]) { const char *s = a + 2; cm_vec_push_value(&undefs, &s); }
        else if (strcmp(a, "-I") == 0 && i + 1 < argc) { incadd ia = { CM_INCDIR_ANGLE, argv[++i], false }; cm_vec_push_value(&incadds, &ia); }
        else if (strncmp(a, "-I", 2) == 0 && a[2]) { incadd ia = { CM_INCDIR_ANGLE, a + 2, false }; cm_vec_push_value(&incadds, &ia); }
        else if (strcmp(a, "-iquote") == 0 && i + 1 < argc) { incadd ia = { CM_INCDIR_QUOTE, argv[++i], false }; cm_vec_push_value(&incadds, &ia); }
        else if (strcmp(a, "-isystem") == 0 && i + 1 < argc) { incadd ia = { CM_INCDIR_SYSTEM, argv[++i], true }; cm_vec_push_value(&incadds, &ia); }
        else if (strncmp(a, "-std=", 5) == 0) {
            const char *s = a + 5;
            bool gnu = (strncmp(s, "gnu", 3) == 0);
            const char *num = gnu ? s + 3 : (s[0] == 'c' ? s + 1 : s);
            d.lo.gnu = gnu;
            if      (strcmp(num, "89") == 0 || strcmp(num, "90") == 0) d.lo.std = CM_STD_C89;
            else if (strcmp(num, "99") == 0) d.lo.std = CM_STD_C99;
            else if (strcmp(num, "11") == 0) d.lo.std = CM_STD_C11;
            else if (strcmp(num, "17") == 0 || strcmp(num, "18") == 0) d.lo.std = CM_STD_C17;
            else if (strcmp(num, "23") == 0 || strcmp(num, "2x") == 0) d.lo.std = CM_STD_C23;
            else { fprintf(stderr, "cmcpp: unknown -std=%s\n", s); return 2; }
        }
        else if (strncmp(a, "-finput-charset=", 16) == 0) {
            const char *cs = a + 16;
            if (strcmp(cs, "utf-8") != 0 && strcmp(cs, "UTF-8") != 0) {
                fprintf(stderr, "cmcpp: error: -finput-charset only supports utf-8 (got '%s')\n", cs);
                return 1;
            }
        }
        else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) { usage(stdout); return 0; }
        else if (a[0] == '-' && a[1] != '\0') {
            // Unknown flag: ignore benign ones, error otherwise to stay strict.
            fprintf(stderr, "cmcpp: unknown option '%s'\n", a);
            return 2;
        }
        else { opts.input = a; }
    }

    if (!opts.input) { fprintf(stderr, "cmcpp: no input file\n"); usage(stderr); return 2; }

    // C23 removed trigraphs by default; older stds keep them off unless asked.
    // digraphs on for C94+; C89 leaves them off unless gnu.
    if (d.lo.std == CM_STD_C89 && !d.lo.gnu) d.lo.digraphs = false;

    drv_compute_datetime(&d);

    // diag engine -> text sink on stderr (color never for determinism in tests).
    cm_text_sink tsink;
    cm_render_cfg rcfg = cm_render_cfg_default(2);
    rcfg.color = CM_COLOR_NEVER;
    // srcmgr is rebuilt lazily; bind the engine to d.sm (updated as files load).
    if (cm_text_sink_init(&tsink, arena, &d.sm, rcfg, 2) != CM_OK) {
        fprintf(stderr, "cmcpp: cannot init diagnostics\n"); return 1;
    }
    cm_diag_engine eng;
    cm_diag_engine_cfg ecfg = { .arena = arena, .srcmgr = &d.sm,
                                .sink = cm_text_sink_as_sink(&tsink),
                                .error_limit = CM_DIAG_DEFAULT_ERROR_LIMIT };
    cm_diag_policy_init(&ecfg.policy);
    if (d.lo.pedantic) cm_diag_policy_pedantic(&ecfg.policy, d.lo.pedantic_errors);
    if (cm_diag_engine_init(&eng, &ecfg) != CM_OK) {
        fprintf(stderr, "cmcpp: cannot init diag engine\n"); return 1;
    }
    d.dg = &eng;

    // search paths
    if (cm_search_paths_create(&d.sp, arena, in) != CM_OK) {
        fprintf(stderr, "cmcpp: cannot create search paths\n"); return 1;
    }
    CM_VEC_FOREACH(&incadds, incadd, ia) {
        cm_search_paths_add(d.sp, ia->cls, ia->path, strlen(ia->path), ia->sys);
    }
    (void)nostdinc;  // M1: no compiled-in system dirs to suppress yet.

    // macro engine + hooks
    if (cm_macro_engine_create(&d.me, arena, &d.lo, in, &eng) != CM_OK) {
        fprintf(stderr, "cmcpp: cannot create macro engine\n"); return 1;
    }
    cm_macro_hooks hooks = {
        .ctx = &d,
        .presumed_file = drv_hook_file,
        .presumed_line = drv_hook_line,
        .include_level = drv_hook_inclevel,
        .date_str = drv_hook_date,
        .time_str = drv_hook_time,
    };
    // synthesized loc base must sit above all file locs; reserve a large gap.
    cm_macro_engine_set_hooks(d.me, &hooks, 0x40000000u);

    // Bridge macro-expansion provenance into the srcmgr so diagnostics raised
    // inside a macro render their expansion stack (docs/03 §6.3). The simple
    // srcmgr's resolver is otherwise unset (cmas/cmld keep the no-macro stub).
    cm_srcmgr_set_macro_resolver(&d.sm, d.me, drv_macro_resolver);

    // intern reader-relevant ids
    d.id_pragma = drv_intern_cstr(&d, "pragma");
    d.id_once   = drv_intern_cstr(&d, "once");
    d.id_Pragma = drv_intern_cstr(&d, "_Pragma");

    drv_install_predefined(&d);
    for (size_t i2 = 0; i2 < defines.len; i2++) {
        drv_cmdline_define(&d, CM_VEC_AT(&defines, char *, i2));
    }
    for (size_t i2 = 0; i2 < undefs.len; i2++) {
        cm_macro_undef(d.me, drv_intern_cstr(&d, CM_VEC_AT(&undefs, char *, i2)));
    }

    // output buffer
    if (cm_ppout_create(&d.out, arena, in) != CM_OK) {
        fprintf(stderr, "cmcpp: cannot create output buffer\n"); return 1;
    }

    // reader (drives the directive proc through callbacks)
    cm_reader reader = {0};
    reader.d = &d;

    cm_directive_cfg dcfg = {
        .arena = arena, .lo = &d.lo, .in = in, .dg = &eng,
        .macros = d.me, .includes = d.sp,
        .hooks = { .on_include = reader_on_include,
                   .on_pragma  = reader_on_pragma, .ctx = &reader },
        .max_cond_depth = 0,
    };
    if (cm_directive_proc_create(&d.dp, &dcfg) != CM_OK) {
        fprintf(stderr, "cmcpp: cannot create directive proc\n"); return 1;
    }

    // load + push the primary file
    cm_span main_sp;
    if (cm_read_file(arena, opts.input, &main_sp) != CM_OK) {
        fprintf(stderr, "cmcpp: cannot open '%s'\n", opts.input);
        return 1;
    }
    uint32_t mfid = drv_register_file(&d, opts.input, (const char *)main_sp.data,
                                      main_sp.len, 0, false);
    cm_drv_file *mf = &CM_VEC_AT(&d.files, cm_drv_file, mfid);
    cm_lexer *mlx = nullptr;
    if (cm_lex_create(&mlx, arena, &d.lo, in, &eng, (const char *)main_sp.data,
                      main_sp.len, mf->loc_base) != CM_OK) {
        fprintf(stderr, "cmcpp: cannot create lexer\n"); return 1;
    }
    reader.stack[0].lx = mlx;
    reader.stack[0].file_id = mfid;
    reader.stack[0].have_lookahead = false;
    reader.depth = 1;

    // Keep the srcmgr fresh so diagnostics resolve loc -> line/col. We rebuild it
    // once up front and again after the run captured all included files (the
    // engine holds &d.sm by reference, so updates are visible).
    drv_rebuild_srcmgr(&d);

    // Always run the reader: -dM dumps the macro table AFTER the file's
    // directives have executed (gcc semantics); we just ignore the token output.
    reader_run(&reader);

    cm_diag_engine_flush(&eng);

    // Refresh the srcmgr to include all loaded files for any late rendering.
    drv_rebuild_srcmgr(&d);

    // build the output bytes
    cm_bytes outbuf; cm_bytes_init(&outbuf, arena);
    if (opts.dM) {
        drv_dump_macros(&d, &outbuf);
    } else {
        cm_ppout_render_cfg pcfg = { .line_markers = opts.line_markers,
                                     .use_presumed = true };
        if (cm_ppout_render(d.out, &d.sm, pcfg, &outbuf) != CM_OK) {
            // fall back to a flat render without markers
            pcfg.line_markers = false;
            (void)cm_ppout_render(d.out, nullptr, pcfg, &outbuf);
        }
        if (opts.dD) {
            cm_bytes mb; cm_bytes_init(&mb, arena);
            drv_dump_macros(&d, &mb);
            cm_bytes_write(&mb, outbuf.data, outbuf.len);
            outbuf = mb;
        }
    }

    // write output (atomic to a file, or to stdout)
    if (opts.output) {
        if (cm_write_file_atomic(opts.output, outbuf.data, outbuf.len) != CM_OK) {
            fprintf(stderr, "cmcpp: cannot write '%s'\n", opts.output);
            return 1;
        }
    } else {
        fwrite(outbuf.data, 1, outbuf.len, stdout);
    }

    bool failed = d.had_error || cm_diag_error_count(&eng) > 0 ||
                  cm_diag_has_fatal(&eng);
    return failed ? 1 : 0;
}
