// cm_macro.h — macro table + expansion engine (docs/04 §4.5).
//
// COORDINATION HEADER. The macro engine is developed as Phase 2 Part A; this
// header is the contract its consumers (the directive dispatcher cm_directive.c
// and, later, the top-level cm_pp_next reader) rely on. It owns the macro-table
// data model (cm_macro / cm_macro_kind, docs/04 §4.5.1), object/function-like
// expansion with Prosser hide sets (§4.5.2-4.5.4), stringize/paste/__VA_OPT__
// (§4.5.3), and the predefined-macro install (§4.10). All storage is arena-owned;
// nothing here carries host-global mutable state (docs/02).
//
// The split with cm_directive.c: the directive layer parses `#define`/`#undef`
// bodies into pp-token runs and hands them here; it asks here whether a name is
// defined (for `#ifdef`/`defined`); and for a `#if` line it asks here to expand a
// token run. The macro engine never reads directives or files itself.
#ifndef CM_CPP_CM_MACRO_H
#define CM_CPP_CM_MACRO_H

#include <stddef.h>
#include <stdint.h>

#include "cm_status.h"
#include "cm_arena.h"
#include "cm_interner.h"
#include "cm_diag_engine.h"
#include "cm_loc.h"
#include "cm_pptok.h"
#include "cm_lex.h"   // cm_langopts

// Macro flavor (docs/04 §4.5.1).
typedef enum : uint8_t { CM_MACRO_OBJECT = 0, CM_MACRO_FUNCTION } cm_macro_kind;

// One macro definition (docs/04 §4.5.1). Plain data; arrays arena-owned.
typedef struct cm_macro {
    cm_macro_kind kind;
    bool          variadic;      // function-like with ... (or gnu named-varargs)
    bool          gnu_named_va;  // #define M(args...) -> 'args' is the varargs id
    bool          builtin;       // __FILE__ etc. expanded specially (§4.10)
    uint8_t       builtin_id;    // CM_MACRO_BUILTIN_* when builtin (else NONE)
    uint32_t      param_count;
    const cm_strid *params;      // interned param identifier ids (param_count long)
    const cm_pptok *body;        // replacement list as pp-tokens
    uint32_t        body_len;
    cm_range        def_range;   // where #define started (for redefinition notes)
} cm_macro;

// Dynamic builtin selectors (docs/04 §4.10). The driver registers these via
// cm_macro_define_builtin; the engine computes their value at each use from the
// host hooks below. Static predefined macros (__STDC__, __GNUC__=13, target
// macros) are NOT here — those are ordinary object-like #defines the driver
// installs with cm_macro_define.
enum {
    CM_MACRO_BUILTIN_NONE = 0,
    CM_MACRO_BUILTIN_FILE,          // __FILE__         -> presumed file string literal
    CM_MACRO_BUILTIN_LINE,          // __LINE__         -> presumed line number
    CM_MACRO_BUILTIN_DATE,          // __DATE__         -> "Mmm dd yyyy" (SOURCE_DATE_EPOCH)
    CM_MACRO_BUILTIN_TIME,          // __TIME__         -> "hh:mm:ss"   (SOURCE_DATE_EPOCH)
    CM_MACRO_BUILTIN_COUNTER,       // __COUNTER__      -> increasing int per use
    CM_MACRO_BUILTIN_INCLUDE_LEVEL, // __INCLUDE_LEVEL__-> #include nesting depth
};

// Host hooks the engine queries to expand dynamic builtins (docs/04 §4.10) at
// their use site. Any field may be null; a null hook makes its builtin expand to
// a defined deterministic fallback so the engine is usable standalone in tests.
typedef struct {
    void *ctx;
    cm_strview (*presumed_file)(void *ctx, cm_loc loc); // __FILE__
    uint32_t   (*presumed_line)(void *ctx, cm_loc loc); // __LINE__
    uint32_t   (*include_level)(void *ctx, cm_loc loc); // __INCLUDE_LEVEL__
    void       (*date_str)(void *ctx, char out[12]);    // "Mmm dd yyyy"
    void       (*time_str)(void *ctx, char out[9]);     // "hh:mm:ss"
} cm_macro_hooks;

// The macro engine: owns the macro table + the expansion machinery.
typedef struct cm_macro_engine cm_macro_engine;

// Create over an arena. `lo`, `in`, `dg` borrowed for its lifetime; the lexer
// `lx` is borrowed so the engine can re-lex pasted tokens (`##`) and destringize
// _Pragma operands. Returns CM_ERR_INVALID_ARG on null required args.
[[nodiscard]] cm_status cm_macro_engine_create(cm_macro_engine **out,
                                               cm_arena *arena,
                                               const cm_langopts *lo,
                                               cm_interner *in,
                                               cm_diag_engine *dg);

// Install the dynamic-builtin host hooks and the synthesized-loc base. The
// engine allocates a private, monotonically increasing cm_loc range starting at
// `synth_loc_base` for the tokens it synthesizes (paste/stringize/builtin
// results) and their expansion provenance; that range must not overlap the
// lexer's file loc space. `hooks` is copied (may be null for defaults). Call
// once after create, before expanding. Optional: defaults apply if never called.
void cm_macro_engine_set_hooks(cm_macro_engine *me, const cm_macro_hooks *hooks,
                               uint32_t synth_loc_base);

// Register a dynamic builtin object-like macro (docs/04 §4.10), e.g. __LINE__.
// Idempotent per name. Builtins participate in expansion like object-like macros
// but compute their replacement at use via the hooks.
[[nodiscard]] cm_status cm_macro_define_builtin(cm_macro_engine *me,
                                                cm_strid name, uint8_t builtin_id);

// --- Definition / removal (driven by #define/#undef and -D/-U) --------------
// Define `name` from an already-parsed replacement body. For object-like macros
// pass kind==CM_MACRO_OBJECT and params==nullptr/param_count==0. A redefinition
// that is not token-identical is diagnosed here (docs/04 §4.5). Returns CM_OK
// even on a benign redefinition (the diagnostic is the product, not the status).
[[nodiscard]] cm_status cm_macro_define(cm_macro_engine *me, cm_strid name,
                                        const cm_macro *def);

// Remove a definition (no-op + benign if undefined). __defined builtins refuse
// to be undef'd silently per the standard? — they may be undef'd; engine tracks.
void cm_macro_undef(cm_macro_engine *me, cm_strid name);

// Existence test (for #ifdef/#ifndef and the `defined` operator, docs/04 §4.7).
[[nodiscard]] bool cm_macro_is_defined(const cm_macro_engine *me, cm_strid name);

// Look up a definition (nullptr if undefined). Borrowed; valid until undef/arena.
[[nodiscard]] const cm_macro *cm_macro_lookup(const cm_macro_engine *me,
                                              cm_strid name);

// #pragma push_macro / pop_macro (docs/04 §4.9). Save/restore one name's def.
void cm_macro_push(cm_macro_engine *me, cm_strid name);
void cm_macro_pop (cm_macro_engine *me, cm_strid name);

// --- Expansion --------------------------------------------------------------
// Fully macro-expand a run of pp-tokens (`in[0..n)`), appending the result to
// `out` (a cm_vec of cm_pptok, caller-owned, already initialized). Used by the
// #if evaluator to expand a controlling line after `defined`/`__has_*` handling
// (docs/04 §4.7) and by the operator `_Pragma` path. `defined`/`__has_*` are NOT
// interpreted here — the caller pre-substitutes them (order is specified, §4.7).
// Identifiers that are not macros pass through unchanged. Never fails on input;
// constraint violations (bad `##`, etc.) are diagnosed and recovered.
[[nodiscard]] cm_status cm_macro_expand_run(cm_macro_engine *me,
                                            const cm_pptok *in, size_t n,
                                            void *out_vec /* cm_vec<cm_pptok>* */);

// Streaming expansion of ONE logical line. `src(src_ctx)` yields the next raw
// pp-token (returning a CM_PPTOK_EOF token at end of input); the engine pulls
// tokens lazily so a function-like macro invocation whose argument list spans
// physical newlines is collected correctly (docs/04 §4.5). Expansion stops at
// the first TOP-LEVEL newline (which is emitted into `out`) or at EOF. The
// expanded cm_pptok run is appended to `out` (a cm_vec<cm_pptok>). On return,
// `*hit_eof` (optional) is set true iff the source reached EOF before a
// top-level newline.
[[nodiscard]] cm_status cm_macro_expand_stream(
    cm_macro_engine *me, cm_pptok (*src)(void *ctx), void *src_ctx,
    void *out_vec /* cm_vec<cm_pptok>* */, bool *hit_eof);

// Stable-sorted (-dM) dump key support: visit all macro names in byte order.
// `fn` is called once per defined macro with its name id and definition. The
// engine sorts by interned bytes (never by id) per the determinism contract.
[[nodiscard]] cm_status cm_macro_for_each_sorted(
    const cm_macro_engine *me,
    void (*fn)(void *ctx, cm_strid name, const cm_macro *m), void *ctx);

// --- Expansion provenance (docs/03 §3.2) ------------------------------------
// One outward step of the expansion chain for an engine-synthesized cm_loc: the
// data behind cm_srcmgr_macro_step ("in expansion of macro FOO"). A srcmgr
// backend wires this into that API. Keyed by the synthesized loc (never by
// pointer), so the chain renders deterministically (docs/02 §7).
typedef struct {
    bool       found;       // false => `loc` is an ordinary (non-synthesized) loc
    cm_loc     spelling;    // where the token's bytes physically come from
    cm_loc     expansion;   // the macro-use (call) site one level out
    cm_strview macro_name;  // the macro whose expansion produced the token
} cm_macro_prov;

// Provenance for a synthesized `loc`; prov.found==false for any loc the engine
// did not synthesize. Stable for the engine (arena) lifetime.
[[nodiscard]] cm_macro_prov cm_macro_provenance(const cm_macro_engine *me,
                                                cm_loc loc);

#endif // CM_CPP_CM_MACRO_H
