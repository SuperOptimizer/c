// cm_diag_render.c — text + NDJSON rendering and the ICE spine (docs/03 §6, §8.4).
//
// All formatting is OUR OWN (docs/02 determinism): no host printf("%g"), no
// strcoll, our own integer-to-decimal. Color escapes are cosmetic and gated on
// cm_platform's cached isatty/NO_COLOR decision; golden tests run color=never.
#include "cm_diag_render.h"

#include <setjmp.h>     // the single carved-out ICE setjmp (docs/13 §02-OQ1)
#include <stdlib.h>     // abort, getenv
#include <unistd.h>     // write(2) for fd sinks (host diagnostic I/O, not artifact)

#include "cm_arena.h"     // Pillar A
#include "cm_bytesink.h"  // Pillar A: cm_bytes + cm_bytes_write
#include "cm_source.h"
#include "cm_platform.h"  // cm_os_want_color

// --- small deterministic formatting helpers ---------------------------------

static void cm_emit(cm_bytes *out, const char *s, size_t n) {
    cm_bytes_write(out, s, n);
}

static void cm_emit_cstr(cm_bytes *out, const char *s) {
    size_t n = 0;
    while (s[n] != '\0') n += 1;
    cm_emit(out, s, n);
}

static void cm_emit_sv(cm_bytes *out, cm_strview sv) {
    if (sv.ptr && sv.len) cm_emit(out, sv.ptr, sv.len);
}

// Unsigned decimal, our own (no printf). Writes into a small local buffer.
static void cm_emit_u64(cm_bytes *out, uint64_t v) {
    char buf[20];
    size_t i = sizeof(buf);
    do {
        buf[--i] = (char)('0' + (int)(v % 10u));
        v /= 10u;
    } while (v != 0);
    cm_emit(out, buf + i, sizeof(buf) - i);
}

static void cm_emit_i64(cm_bytes *out, int64_t v) {
    if (v < 0) {
        cm_emit_cstr(out, "-");
        // Negate via unsigned to handle INT64_MIN safely.
        cm_emit_u64(out, (uint64_t)(~(uint64_t)v + 1u));
    } else {
        cm_emit_u64(out, (uint64_t)v);
    }
}

// JSON string escaping: control chars -> \uXXXX, plus \" \\ \n \t (§6.2).
static void cm_emit_json_str(cm_bytes *out, cm_strview sv) {
    static const char hex[] = "0123456789abcdef";
    cm_emit_cstr(out, "\"");
    for (size_t i = 0; i < sv.len; ++i) {
        unsigned char ch = (unsigned char)sv.ptr[i];
        switch (ch) {
            case '"':  cm_emit_cstr(out, "\\\""); break;
            case '\\': cm_emit_cstr(out, "\\\\"); break;
            case '\n': cm_emit_cstr(out, "\\n");  break;
            case '\t': cm_emit_cstr(out, "\\t");  break;
            case '\r': cm_emit_cstr(out, "\\r");  break;
            default:
                if (ch < 0x20) {
                    char u[6] = { '\\', 'u', '0', '0',
                                  hex[(ch >> 4) & 0xF], hex[ch & 0xF] };
                    cm_emit(out, u, sizeof(u));
                } else {
                    char c = (char)ch;
                    cm_emit(out, &c, 1);
                }
        }
    }
    cm_emit_cstr(out, "\"");
}

// --- config -----------------------------------------------------------------

[[nodiscard]] cm_render_cfg cm_render_cfg_default(int fd) {
    return (cm_render_cfg){
        .column_unit      = CM_COLUMN_BYTE,
        .color            = CM_COLOR_AUTO,
        .show_column      = true,
        .show_option      = true,
        .show_caret       = true,
        .parseable_fixits = false,
        .tabstop          = 8,
        .fd               = fd,
    };
}

[[nodiscard]] bool cm_render_use_color(const cm_render_cfg *cfg) {
    switch (cfg->color) {
        case CM_COLOR_NEVER:  return false;
        case CM_COLOR_ALWAYS: return true;
        case CM_COLOR_AUTO:   return cm_os_want_color(cfg->fd);
    }
    return false;
}

// SGR color for a severity (ANSI). Only used when color is on.
static const char *cm_sev_color(cm_severity s) {
    switch (s) {
        case CM_SEV_NOTE:    return "\x1b[1;36m";   // cyan
        case CM_SEV_REMARK:  return "\x1b[1;34m";   // blue
        case CM_SEV_WARNING: return "\x1b[1;35m";   // magenta
        case CM_SEV_ERROR:
        case CM_SEV_FATAL:
        case CM_SEV_ICE:     return "\x1b[1;31m";   // red
        default:             return "\x1b[0m";
    }
}

// --- text rendering (§6.1) --------------------------------------------------

static void cm_render_pos_prefix(cm_bytes *out, const cm_render_cfg *cfg,
                                 cm_pos p) {
    cm_emit_cstr(out, p.filename ? p.filename : "<unknown>");
    cm_emit_cstr(out, ":");
    cm_emit_u64(out, p.line);
    if (cfg->show_column) {
        cm_emit_cstr(out, ":");
        cm_emit_u64(out, p.col);
    }
    cm_emit_cstr(out, ": ");
}

// Render the source line + a caret line under the primary column (§6.1).
static void cm_render_caret(cm_bytes *out, const cm_srcmgr *sm,
                            const cm_render_cfg *cfg, const cm_diag *d) {
    if (!cfg->show_caret || sm == nullptr) return;
    cm_strview line = cm_srcmgr_line_text(sm, d->primary);
    if (line.ptr == nullptr) return;
    cm_pos p = cm_srcmgr_presumed(sm, d->primary);

    // Gutter: right-aligned line number in a max(4,width) field, then " | ".
    cm_emit_cstr(out, "  ");
    cm_emit_u64(out, p.line);
    cm_emit_cstr(out, " | ");
    cm_emit_sv(out, line);
    cm_emit_cstr(out, "\n");

    // Caret line. Byte-column placement (display-column mapping is a later flag).
    cm_emit_cstr(out, "      | ");
    uint32_t col = p.col == 0 ? 1 : p.col;
    for (uint32_t i = 1; i < col; ++i) cm_emit_cstr(out, " ");
    cm_emit_cstr(out, "^");
    cm_emit_cstr(out, "\n");
}

// Render the source line + caret for an arbitrary loc (used by the macro stack).
static void cm_render_caret_at(cm_bytes *out, const cm_srcmgr *sm,
                               const cm_render_cfg *cfg, cm_loc loc) {
    if (!cfg->show_caret || sm == nullptr) return;
    cm_strview line = cm_srcmgr_line_text(sm, loc);
    if (line.ptr == nullptr) return;
    cm_pos p = cm_srcmgr_presumed(sm, loc);
    cm_emit_cstr(out, "  ");
    cm_emit_u64(out, p.line);
    cm_emit_cstr(out, " | ");
    cm_emit_sv(out, line);
    cm_emit_cstr(out, "\n");
    cm_emit_cstr(out, "      | ");
    uint32_t col = p.col == 0 ? 1 : p.col;
    for (uint32_t i = 1; i < col; ++i) cm_emit_cstr(out, " ");
    cm_emit_cstr(out, "^");
    cm_emit_cstr(out, "\n");
}

// Walk the macro-expansion provenance chain outward from `loc`, emitting one
// "expanded from macro 'FOO'" note per step (docs/03 §6.3). Each note carries the
// presumed prefix of the *spelling* site (where the body token was written) plus
// a caret under it. Deterministic: the walk order is the engine's stable outward
// chain, bounded by a fixed limit so a (defensively) cyclic chain cannot loop.
static void cm_render_macro_stack_text(cm_bytes *out, const cm_srcmgr *sm,
                                       const cm_render_cfg *cfg, cm_loc primary) {
    if (sm == nullptr) return;
    cm_loc loc = primary;
    for (unsigned step = 0; step < 256u; ++step) {
        cm_loc spelling = CM_LOC_NONE, expansion = CM_LOC_NONE;
        cm_strview name = { .ptr = nullptr, .len = 0 };
        if (!cm_srcmgr_macro_step(sm, loc, &spelling, &expansion, &name)) return;
        cm_pos sp = cm_srcmgr_presumed(sm, spelling);
        if (sp.filename != nullptr) cm_render_pos_prefix(out, cfg, sp);
        bool color = cm_render_use_color(cfg);
        if (color) cm_emit_cstr(out, cm_sev_color(CM_SEV_NOTE));
        cm_emit_cstr(out, cm_severity_word(CM_SEV_NOTE));
        if (color) cm_emit_cstr(out, "\x1b[0m");
        cm_emit_cstr(out, ": expanded from macro '");
        cm_emit_sv(out, name);
        cm_emit_cstr(out, "'\n");
        cm_render_caret_at(out, sm, cfg, spelling);
        loc = expansion;   // step outward toward the original call site
    }
}

void cm_diag_render_text(cm_bytes *out, const cm_srcmgr *sm,
                         const cm_render_cfg *cfg, const cm_diag *d) {
    if (d->severity == CM_SEV_IGNORED) return;
    bool color = cm_render_use_color(cfg);

    cm_pos p = (sm != nullptr) ? cm_srcmgr_presumed(sm, d->primary)
                               : (cm_pos){ .filename = nullptr };
    if (p.filename != nullptr) cm_render_pos_prefix(out, cfg, p);

    if (color) cm_emit_cstr(out, cm_sev_color(d->severity));
    cm_emit_cstr(out, cm_severity_word(d->severity));
    if (color) cm_emit_cstr(out, "\x1b[0m");
    cm_emit_cstr(out, ": ");
    cm_emit_sv(out, d->message);
    cm_emit_cstr(out, "\n");

    cm_render_caret(out, sm, cfg, d);

    // Macro-expansion provenance stack (docs/03 §6.3): one note per outward step.
    cm_render_macro_stack_text(out, sm, cfg, d->primary);

    // Parseable fix-its (clang-compatible "fix-it:" lines), if requested.
    if (cfg->parseable_fixits && sm != nullptr) {
        for (size_t i = 0; i < d->fixit_count; ++i) {
            cm_pos fp = cm_srcmgr_spelling(sm, d->fixits[i].remove.begin);
            cm_emit_cstr(out, "fix-it:\"");
            cm_emit_cstr(out, fp.filename ? fp.filename : "<unknown>");
            cm_emit_cstr(out, "\":{");
            cm_emit_u64(out, fp.line);
            cm_emit_cstr(out, ":");
            cm_emit_u64(out, fp.col);
            cm_emit_cstr(out, "}:\"");
            cm_emit_sv(out, d->fixits[i].insert);
            cm_emit_cstr(out, "\"\n");
        }
    }

    // Notes render immediately after the parent (§5.4).
    for (size_t i = 0; i < d->note_count; ++i) {
        cm_diag_render_text(out, sm, cfg, &d->notes[i]);
    }
}

// --- JSON / NDJSON rendering (§6.2) -----------------------------------------

static cm_strview cm_cstr_view(const char *s) {
    size_t n = 0;
    if (s) { while (s[n] != '\0') n += 1; }
    return (cm_strview){ .ptr = s, .len = n };
}

// Proper file-position JSON: emit the filename as a real escaped string.
static void cm_render_pos_json2(cm_bytes *out, cm_pos p) {
    cm_emit_cstr(out, "{\"file\":");
    cm_emit_json_str(out, cm_cstr_view(p.filename));
    cm_emit_cstr(out, ",\"line\":");
    cm_emit_u64(out, p.line);
    cm_emit_cstr(out, ",\"col\":");
    cm_emit_u64(out, p.col);
    cm_emit_cstr(out, ",\"byte\":");
    cm_emit_u64(out, p.byte_off);
    cm_emit_cstr(out, ",\"in_macro\":");
    cm_emit_cstr(out, p.in_macro ? "true" : "false");
    cm_emit_cstr(out, "}");
}

static void cm_render_arg_json(cm_bytes *out, const cm_diag_arg *a) {
    switch (a->kind) {
        case CM_ARG_TOKEN:
            cm_emit_cstr(out, "{\"kind\":\"token\",\"spelling\":");
            cm_emit_json_str(out, a->v.text);
            cm_emit_cstr(out, "}");
            break;
        case CM_ARG_TYPE:
            cm_emit_cstr(out, "{\"kind\":\"type\",\"text\":");
            cm_emit_json_str(out, a->v.text);
            cm_emit_cstr(out, "}");
            break;
        case CM_ARG_DECL:
            cm_emit_cstr(out, "{\"kind\":\"decl\",\"name\":");
            cm_emit_json_str(out, a->v.text);
            cm_emit_cstr(out, "}");
            break;
        case CM_ARG_STR:
        case CM_ARG_QUAL:
            cm_emit_cstr(out, "{\"kind\":\"text\",\"text\":");
            cm_emit_json_str(out, a->v.text);
            cm_emit_cstr(out, "}");
            break;
        case CM_ARG_INT:
            cm_emit_cstr(out, "{\"kind\":\"int\",\"value\":");
            cm_emit_i64(out, a->v.i);
            cm_emit_cstr(out, "}");
            break;
        case CM_ARG_UINT:
            cm_emit_cstr(out, "{\"kind\":\"uint\",\"value\":");
            cm_emit_u64(out, a->v.u);
            cm_emit_cstr(out, "}");
            break;
    }
}

void cm_diag_render_json(cm_bytes *out, const cm_srcmgr *sm, const cm_diag *d) {
    cm_emit_cstr(out, "{\"schema\":\"cm-diag/1\",\"severity\":");
    cm_emit_json_str(out, cm_cstr_view(cm_severity_word(d->severity)));
    cm_emit_cstr(out, ",\"diag_id\":");
    cm_emit_u64(out, d->diag_id);
    cm_emit_cstr(out, ",\"group\":");
    cm_emit_u64(out, d->group_id);
    cm_emit_cstr(out, ",\"message\":");
    cm_emit_json_str(out, d->message);

    cm_emit_cstr(out, ",\"args\":[");
    for (size_t i = 0; i < d->arg_count; ++i) {
        if (i) cm_emit_cstr(out, ",");
        cm_render_arg_json(out, &d->args[i]);
    }
    cm_emit_cstr(out, "]");

    cm_emit_cstr(out, ",\"location\":");
    if (sm != nullptr) {
        cm_render_pos_json2(out, cm_srcmgr_presumed(sm, d->primary));
    } else {
        cm_render_pos_json2(out, (cm_pos){ .filename = "", .line = 0, .col = 0,
                                           .byte_off = 0, .in_macro = false });
    }

    cm_emit_cstr(out, ",\"ranges\":[");
    for (size_t i = 0; i < d->span_count; ++i) {
        if (i) cm_emit_cstr(out, ",");
        cm_emit_cstr(out, "{\"label\":");
        if (d->spans[i].label.len) cm_emit_json_str(out, d->spans[i].label);
        else cm_emit_cstr(out, "null");
        cm_emit_cstr(out, ",\"start\":");
        cm_render_pos_json2(out, sm ? cm_srcmgr_presumed(sm, d->spans[i].range.begin)
                                    : (cm_pos){ .filename = "" });
        cm_emit_cstr(out, ",\"end\":");
        cm_render_pos_json2(out, sm ? cm_srcmgr_presumed(sm, d->spans[i].range.end)
                                    : (cm_pos){ .filename = "" });
        cm_emit_cstr(out, "}");
    }
    cm_emit_cstr(out, "]");

    cm_emit_cstr(out, ",\"fixits\":[");
    for (size_t i = 0; i < d->fixit_count; ++i) {
        if (i) cm_emit_cstr(out, ",");
        cm_emit_cstr(out, "{\"start\":");
        cm_render_pos_json2(out, sm ? cm_srcmgr_spelling(sm, d->fixits[i].remove.begin)
                                    : (cm_pos){ .filename = "" });
        cm_emit_cstr(out, ",\"end\":");
        cm_render_pos_json2(out, sm ? cm_srcmgr_spelling(sm, d->fixits[i].remove.end)
                                    : (cm_pos){ .filename = "" });
        cm_emit_cstr(out, ",\"insert\":");
        cm_emit_json_str(out, d->fixits[i].insert);
        cm_emit_cstr(out, "}");
    }
    cm_emit_cstr(out, "]");

    // Macro-expansion provenance stack (docs/03 §6.2/§6.3). Empty when the loc is
    // not inside a macro (or the srcmgr has no resolver, e.g. cmas/cmld).
    cm_emit_cstr(out, ",\"macro_stack\":[");
    if (sm != nullptr) {
        cm_loc mloc = d->primary;
        bool first = true;
        for (unsigned step = 0; step < 256u; ++step) {
            cm_loc spelling = CM_LOC_NONE, expansion = CM_LOC_NONE;
            cm_strview name = { .ptr = nullptr, .len = 0 };
            if (!cm_srcmgr_macro_step(sm, mloc, &spelling, &expansion, &name)) break;
            if (!first) cm_emit_cstr(out, ",");
            first = false;
            cm_emit_cstr(out, "{\"macro\":");
            cm_emit_json_str(out, name);
            cm_emit_cstr(out, ",\"location\":");
            cm_render_pos_json2(out, cm_srcmgr_presumed(sm, spelling));
            cm_emit_cstr(out, "}");
            mloc = expansion;
        }
    }
    cm_emit_cstr(out, "]");

    cm_emit_cstr(out, ",\"children\":[");
    for (size_t i = 0; i < d->note_count; ++i) {
        if (i) cm_emit_cstr(out, ",");
        cm_diag_render_json(out, sm, &d->notes[i]);
    }
    cm_emit_cstr(out, "]}");
}

// --- sinks ------------------------------------------------------------------

static void cm_write_all(int fd, const uint8_t *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n <= 0) break;          // best-effort: diagnostic I/O, not artifact
        off += (size_t)n;
    }
}

static void cm_text_sink_emit(void *ctx, const cm_diag *d) {
    cm_text_sink *s = (cm_text_sink *)ctx;
    cm_bytes buf;
    cm_bytes_init(&buf, s->arena);
    cm_diag_render_text(&buf, s->srcmgr, &s->cfg, d);
    cm_write_all(s->fd, buf.data, buf.len);
}

[[nodiscard]] cm_status cm_text_sink_init(cm_text_sink *s, cm_arena *arena,
                                          const cm_srcmgr *sm,
                                          cm_render_cfg cfg, int fd) {
    if (s == nullptr || arena == nullptr) return CM_ERR_INVALID_ARG;
    s->arena = arena;
    s->srcmgr = sm;
    s->cfg = cfg;
    s->cfg.fd = fd;
    s->fd = fd;
    return CM_OK;
}

[[nodiscard]] cm_diag_sink cm_text_sink_as_sink(cm_text_sink *s) {
    return (cm_diag_sink){ .emit = cm_text_sink_emit, .flush = nullptr,
                           .ctx = s };
}

static void cm_ndjson_sink_emit(void *ctx, const cm_diag *d) {
    cm_ndjson_sink *s = (cm_ndjson_sink *)ctx;
    cm_bytes buf;
    cm_bytes_init(&buf, s->arena);
    cm_diag_render_json(&buf, s->srcmgr, d);
    cm_bytes_write(&buf, "\n", 1);   // newline-delimited
    cm_write_all(s->fd, buf.data, buf.len);
}

[[nodiscard]] cm_status cm_ndjson_sink_init(cm_ndjson_sink *s, cm_arena *arena,
                                            const cm_srcmgr *sm, int fd) {
    if (s == nullptr || arena == nullptr) return CM_ERR_INVALID_ARG;
    s->arena = arena;
    s->srcmgr = sm;
    s->fd = fd;
    return CM_OK;
}

[[nodiscard]] cm_diag_sink cm_ndjson_sink_as_sink(cm_ndjson_sink *s) {
    return (cm_diag_sink){ .emit = cm_ndjson_sink_emit, .flush = nullptr,
                           .ctx = s };
}

[[nodiscard]] int cm_ndjson_fd_from_env(void) {
    const char *v = getenv("CM_DIAG_FD");   // read once (docs/02 §6.2)
    if (v == nullptr || v[0] == '\0') return -1;
    // Parse a non-negative decimal ourselves (no locale).
    long fd = 0;
    for (const char *p = v; *p; ++p) {
        if (*p < '0' || *p > '9') return -1;
        fd = fd * 10 + (*p - '0');
        if (fd > 1 << 20) return -1;        // implausible fd; reject
    }
    return (int)fd;
}

// ---------------------------------------------------------------------------
// ICE spine (docs/13 §02-OQ1, docs/03 §8.4).
//
// Carve-out from the "no global mutable state" rule: the single top-level ICE
// landing pad and the current-loc breadcrumb are explicitly sanctioned internal
// tooling that affects no output bytes (docs/13 §02-OQ1). They are thread-local
// so per-worker engines stay independent (docs/03 §5.1).
// ---------------------------------------------------------------------------

struct cm_ice_ctx {
    jmp_buf landing;   // the one top-level setjmp target
    bool    armed;     // setjmp has been taken
};

static _Thread_local cm_ice_ctx *cm_ice_pad = nullptr;
static _Thread_local cm_loc      cm_ice_loc = { 0 };

[[nodiscard]] cm_status cm_ice_install(cm_ice_ctx *ctx) {
    if (ctx == nullptr) { cm_ice_pad = nullptr; return CM_OK; }
    if (cm_ice_pad != nullptr) return CM_ERR_INTERNAL;  // exactly once
    cm_ice_pad = ctx;
    ctx->armed = false;
    return CM_OK;
}

[[noreturn]] void cm_ice_raise(cm_diag_engine *eng, cm_loc at, cm_strview what) {
    if (eng != nullptr) {
        cm_diag_builder b = cm_diag_builder_init(eng->arena, CM_SEV_ICE,
                                                 /*diag_id*/ 0, /*group*/ 0,
                                                 at, what);
        cm_diag rec;
        if (cm_ok(cm_diag_builder_finish(&b, &rec))) {
            (void)cm_diag_engine_emit_record(eng, &rec);
        }
        cm_diag_engine_flush(eng);
    }
    if (cm_ice_pad != nullptr && cm_ice_pad->armed) {
        longjmp(cm_ice_pad->landing, 1);   // the SOLE sanctioned longjmp
    }
    abort();   // last resort if no pad armed
}

[[nodiscard]] cm_status cm_ice_install_backtrace_handler(void) {
    // The signal/backtrace implementation lives in Pillar C
    // (src/support/cm_platform_posix.c, docs/03 §8.4). Delegate to it so this
    // diag-spine seam installs the real SIGSEGV/SIGABRT handler on both macOS
    // and Linux. Returns CM_ERR_* where the host install fails.
    return cm_os_install_ice_handler();
}

void cm_ice_set_current_loc(cm_loc loc) { cm_ice_loc = loc; }
[[nodiscard]] cm_loc cm_ice_current_loc(void) { return cm_ice_loc; }
