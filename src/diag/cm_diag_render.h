// cm_diag_render.h — diagnostic rendering: human text + NDJSON (docs/03 §6).
//
// Rendering is a PURE function of (cm_diag record + cm_render_cfg). The same
// record drives both the gcc/clang-compatible text sink (§6.1) and the
// machine-readable JSON/NDJSON sink (§6.2). Byte offsets are ALWAYS present in
// JSON (§3.3, docs/13 §01-OQ4). Color is gated on isatty/NO_COLOR through
// cm_platform (§6.1) and never affects golden tests (tests run color=never).
//
// Also declares the single top-level ICE setjmp hook surface (docs/13 §02-OQ1)
// and the backtrace-handler hook (docs/03 §8.4) — declarations only; the driver
// (§02-OQ1) and Pillar C (backtrace impl) wire them later.
#ifndef CM_DIAG_CM_DIAG_RENDER_H
#define CM_DIAG_CM_DIAG_RENDER_H

#include <stddef.h>
#include <stdint.h>

#include "cm_status.h"
#include "cm_loc.h"
#include "cm_diag.h"
#include "cm_diag_engine.h"
#include "cm_bytesink.h"   // Pillar A: cm_bytes (anonymous-struct typedef)

typedef struct cm_arena  cm_arena;
typedef struct cm_srcmgr cm_srcmgr;

// Column unit (docs/03 §3.3). Bytes is the determinism default (docs/13 §03-OQ1).
typedef enum : uint8_t {
    CM_COLUMN_BYTE = 0,    // byte columns (gcc default, locale-independent)
    CM_COLUMN_DISPLAY,     // tab-expanded, fixed east-asian-width table
} cm_column_unit;

// Color mode (docs/03 §6.1). auto = isatty AND $TERM!=dumb AND $NO_COLOR unset.
typedef enum : uint8_t {
    CM_COLOR_NEVER = 0,
    CM_COLOR_ALWAYS,
    CM_COLOR_AUTO,
} cm_color_mode;

// Render configuration (docs/03 §6). Defined here (forward-declared in engine).
struct cm_render_cfg {
    cm_column_unit column_unit;     // default CM_COLUMN_BYTE
    cm_color_mode  color;           // default CM_COLOR_AUTO
    bool           show_column;     // file:line:col vs file:line (default true)
    bool           show_option;     // append " [-Wgroup]" (default true, §5.2)
    bool           show_caret;      // print source line + caret (default true)
    bool           parseable_fixits;// emit "fix-it:" lines (§6.1, default false)
    uint32_t       tabstop;         // §3.3 (default 8)
    int            fd;              // target fd for resolving color=auto (e.g. 2)
};

// A render config with the documented defaults (docs/03 §6.1), targeting `fd`.
[[nodiscard]] cm_render_cfg cm_render_cfg_default(int fd);

// Resolve whether color should be used for this config (consults cm_platform for
// AUTO). Pure given the platform's cached TTY/NO_COLOR decision (docs/02 §6.2).
[[nodiscard]] bool cm_render_use_color(const cm_render_cfg *cfg);

// --- Text rendering (docs/03 §6.1) ------------------------------------------
// Render one diagnostic (and its notes) as gcc/clang-compatible text into the
// byte sink `out`. `sm` may be null (then no source line / caret, just the
// message). Deterministic: no host printf, our own integer formatting.
void cm_diag_render_text(cm_bytes *out, const cm_srcmgr *sm,
                         const cm_render_cfg *cfg, const cm_diag *d);

// --- JSON / NDJSON rendering (docs/03 §6.2, docs/13 §01-OQ4) -----------------
// Render one diagnostic as a single JSON object (no trailing newline) into
// `out`. Byte offsets always included. Key order is fixed (determinism). Notes
// render as the "children" array.
void cm_diag_render_json(cm_bytes *out, const cm_srcmgr *sm, const cm_diag *d);

// --- Sinks (docs/03 §5.3) ---------------------------------------------------
// A text sink that writes rendered diagnostics to a file descriptor (stderr by
// default). Storage is caller-provided.
typedef struct {
    cm_arena      *arena;     // scratch for the per-diag render buffer
    const cm_srcmgr *srcmgr;
    cm_render_cfg  cfg;
    int            fd;
} cm_text_sink;

[[nodiscard]] cm_status cm_text_sink_init(cm_text_sink *s, cm_arena *arena,
                                          const cm_srcmgr *sm,
                                          cm_render_cfg cfg, int fd);
[[nodiscard]] cm_diag_sink cm_text_sink_as_sink(cm_text_sink *s);

// An NDJSON sink: one JSON object per line on a dedicated fd. The driver sets
// CM_DIAG_FD=<n> for sub-tools (docs/13 §01-OQ4); otherwise this targets the fd
// the caller supplies. Bytes columns are always present in the JSON.
typedef struct {
    cm_arena       *arena;
    const cm_srcmgr *srcmgr;
    int             fd;
} cm_ndjson_sink;

[[nodiscard]] cm_status cm_ndjson_sink_init(cm_ndjson_sink *s, cm_arena *arena,
                                            const cm_srcmgr *sm, int fd);
[[nodiscard]] cm_diag_sink cm_ndjson_sink_as_sink(cm_ndjson_sink *s);

// Resolve the NDJSON fd from the environment per docs/13 §01-OQ4: returns the fd
// in CM_DIAG_FD when set to a valid non-negative integer, else -1 (use stderr,
// human-rendered). Reads the environment once (docs/02 §6.2).
[[nodiscard]] int cm_ndjson_fd_from_env(void);

// ---------------------------------------------------------------------------
// ICE self-debugging spine (declarations only).
// ---------------------------------------------------------------------------
// The single top-level ICE setjmp hook (docs/13 §02-OQ1): the driver installs
// exactly one top-level setjmp; an internal-compiler-error path longjmps to it,
// converting an ICE into a clean "compiler bug — please report" exit instead of
// abort(). longjmp is forbidden for ALL other control flow. EX_SOFTWARE (70).
#define CM_EXIT_ICE 70

// Opaque ICE context the driver owns. Holds the one jmp_buf (defined in the .c
// so this header pulls in no <setjmp.h>). The driver creates it, arms it with
// cm_ice_arm(), and on a caught ICE prints the banner + repro path.
typedef struct cm_ice_ctx cm_ice_ctx;

// Install `ctx` as THE process ICE landing pad. Idempotent within a process;
// a second non-null install is an invariant violation (returns CM_ERR_INTERNAL).
[[nodiscard]] cm_status cm_ice_install(cm_ice_ctx *ctx);

// Raise an internal compiler error: routes a CM_SEV_ICE diagnostic through `eng`
// (if non-null), flushes sinks, then longjmps to the installed landing pad. If
// no pad is installed it aborts (last-resort). Does not return. (docs/03 §8.4)
[[noreturn]] void cm_ice_raise(cm_diag_engine *eng, cm_loc at, cm_strview what);

// Backtrace handler (docs/03 §8.4): installs a fatal-signal handler that prints
// the active stage, the current cm_loc breadcrumb, and a backtrace, then
// re-raises. IMPLEMENTATION lives in Pillar C; this is the declaration the diag
// spine exposes so the driver can wire it. Returns CM_ERR_UNSUPPORTED where the
// host offers no backtrace facility.
[[nodiscard]] cm_status cm_ice_install_backtrace_handler(void);

// Set the thread-local "current location" breadcrumb (docs/03 §8.4), updated
// cheaply at phase boundaries so a signal crash can name the loc in flight.
void cm_ice_set_current_loc(cm_loc loc);
[[nodiscard]] cm_loc cm_ice_current_loc(void);

#endif // CM_DIAG_CM_DIAG_RENDER_H
