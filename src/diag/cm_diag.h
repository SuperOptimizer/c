// cm_diag.h — the diagnostic record (data-first) + builder.
//
// Owned by docs/03-diagnostics.md §4. A diagnostic is a *value*, fully built
// before any rendering decision: the same record drives the text renderer, the
// JSON/NDJSON renderer, golden tests, and replay. Rendering is a pure function of
// (record + render config). This header owns: cm_severity, cm_diag_span,
// cm_fixit, cm_diag_arg, and the cm_diag record itself (§4). The builder
// (cm_diag_builder) assembles one record into an arena.
//
// Type-ownership (docs/03 §4 normative): cm_diag is the *record*. The sink is
// cm_diag_sink (cm_diag_engine.h §5.3); the engine is cm_diag_engine. Never reuse
// cm_diag for a sink.
#ifndef CM_DIAG_CM_DIAG_H
#define CM_DIAG_CM_DIAG_H

#include <stddef.h>
#include <stdint.h>

#include "cm_status.h"
#include "cm_loc.h"

// Pillar A provides the arena. We only need its forward declaration here; the
// builder stores into arena memory. (The .c includes the full cm_arena.h.)
typedef struct cm_arena cm_arena;

// Severity ladder (docs/03 §4). Fixed width: this value is serialized to JSON
// and used as a sort/grade key, so it must not pick up host int width.
typedef enum : uint8_t {
    CM_SEV_IGNORED = 0,  // suppressed (e.g. disabled warning group)
    CM_SEV_NOTE,         // attaches to a prior diagnostic; never standalone-fatal
    CM_SEV_REMARK,       // optimization remarks (-Rpass=...), opt-in
    CM_SEV_WARNING,      // may be promoted to error by -Werror[=group]
    CM_SEV_ERROR,        // compilation fails; may continue to find more
    CM_SEV_FATAL,        // cannot continue this TU at all
    CM_SEV_ICE,          // internal compiler error / failed verifier assertion
} cm_severity;

// Lowercase severity word for text/JSON rendering (docs/03 §6). Stable strings;
// never localized in machine output.
[[nodiscard]] const char *cm_severity_word(cm_severity s);

// A secondary/primary span: a sub-range with an optional inline label.
typedef struct {
    cm_range   range;   // carets under [begin, end)
    cm_strview label;   // optional inline label ("expected here"); len==0 if none
} cm_diag_span;

// A fix-it: a textual edit at a *spelling* range (docs/03 §4). begin==end => pure
// insertion. Multiple fix-its on one diag must be non-overlapping.
typedef struct {
    cm_range   remove;   // spelling range to delete
    cm_strview insert;   // text to insert at remove.begin
} cm_fixit;

// Typed diagnostic argument (docs/03 §4.2). Keeps JSON faithful and text pretty.
// The type/decl renderers are frontend callbacks; the engine stores raw data.
typedef enum : uint8_t {
    CM_ARG_TOKEN = 0,   // 'spelling' (quoted in text)
    CM_ARG_TYPE,        // pretty C type via type-printer callback
    CM_ARG_DECL,        // declared name + kind
    CM_ARG_STR,         // as-is text
    CM_ARG_INT,         // signed decimal
    CM_ARG_UINT,        // unsigned decimal
    CM_ARG_QUAL,        // qualifier word(s)
} cm_diag_arg_kind;

typedef struct {
    cm_diag_arg_kind kind;
    union {
        cm_strview text;     // TOKEN/TYPE/DECL/STR/QUAL spelling-or-text
        int64_t    i;        // INT
        uint64_t   u;        // UINT
    } v;
    cm_loc loc;              // for DECL: where it was declared (else CM_LOC_NONE)
} cm_diag_arg;

// The diagnostic record (docs/03 §4). Pure data; all pointers are arena-owned.
typedef struct cm_diag {
    cm_severity severity;
    uint32_t    group_id;    // CM_WGROUP_* (0 == always-on / ungrouped)
    uint32_t    diag_id;     // stable enum id of this message kind
    bool        is_extension;// extension diag (escalated by -pedantic*) (§5.2)
    cm_loc      primary;     // the "at this point" location
    cm_strview  message;     // rendered message text (already formatted)

    const cm_diag_arg *args;
    size_t             arg_count;

    const cm_diag_span *spans;        // spans[0] is the primary span
    size_t              span_count;
    const cm_fixit     *fixits;
    size_t              fixit_count;

    const struct cm_diag *notes;      // attached notes (array, note_count long)
    size_t                note_count;
} cm_diag;

// --- Builder (docs/03 §4.1) -------------------------------------------------
// Assembles one diagnostic into an arena. The caller obtains a builder from the
// engine (cm_diag_engine.h) so policy can early-out a disabled warning before any
// formatting work. For standalone use (tools/tests), cm_diag_builder_init builds
// a record directly into an arena with no engine.
//
// Capacity is fixed and small: real diagnostics carry only a handful of args,
// spans, fix-its and notes. Overflow past capacity is dropped (and flagged) so
// the builder never allocates mid-build and stays trivially deterministic.
#define CM_DIAG_MAX_ARGS   8
#define CM_DIAG_MAX_SPANS  8
#define CM_DIAG_MAX_FIXITS 8
#define CM_DIAG_MAX_NOTES  8

typedef struct cm_diag_builder {
    cm_arena   *arena;            // where the finished record's arrays live
    cm_diag     diag;             // the record under construction
    bool        active;           // false once finalized or if disabled by policy
    bool        overflowed;       // a fixed-capacity bucket overflowed

    cm_diag_arg  arg_buf[CM_DIAG_MAX_ARGS];
    size_t       arg_n;
    cm_diag_span span_buf[CM_DIAG_MAX_SPANS];
    size_t       span_n;
    cm_fixit     fixit_buf[CM_DIAG_MAX_FIXITS];
    size_t       fixit_n;
    cm_diag      note_buf[CM_DIAG_MAX_NOTES];
    size_t       note_n;
} cm_diag_builder;

// Begin a record with the given severity/ids/primary loc. `message` is the
// already-formatted text (the catalog formats it; this layer is format-agnostic).
[[nodiscard]] cm_diag_builder cm_diag_builder_init(cm_arena *arena,
                                                   cm_severity sev,
                                                   uint32_t diag_id,
                                                   uint32_t group_id,
                                                   cm_loc primary,
                                                   cm_strview message);

// Add typed arguments (docs/03 §4.2). No-ops once inactive or over capacity.
void cm_diag_arg_tok (cm_diag_builder *b, cm_strview spelling);
void cm_diag_arg_type(cm_diag_builder *b, cm_strview text);
void cm_diag_arg_str (cm_diag_builder *b, cm_strview text);
void cm_diag_arg_int (cm_diag_builder *b, int64_t  value);
void cm_diag_arg_uint(cm_diag_builder *b, uint64_t value);

// The primary span (spans[0]) and additional secondary spans (docs/03 §4/§6.1).
void cm_diag_span_primary  (cm_diag_builder *b, cm_range r, cm_strview label);
void cm_diag_span_secondary(cm_diag_builder *b, cm_range r, cm_strview label);

// Fix-it edits at spelling ranges (docs/03 §4 / §6.1).
void cm_diag_fixit_insert (cm_diag_builder *b, cm_loc at, cm_strview text);
void cm_diag_fixit_replace(cm_diag_builder *b, cm_range r, cm_strview text);

// Attach a fully-formatted note (rendered immediately after the parent, §5.4).
void cm_diag_note(cm_diag_builder *b, cm_loc loc, uint32_t diag_id,
                  cm_strview message);

// Finalize: copy the fixed buffers into arena-owned arrays and return the record.
// After this the builder is inactive. The returned record points into the arena.
[[nodiscard]] cm_status cm_diag_builder_finish(cm_diag_builder *b, cm_diag *out);

#endif // CM_DIAG_CM_DIAG_H
