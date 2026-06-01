// cm_status.h — the single canonical status type for the whole toolchain.
//
// Owned by docs/02-support-and-determinism.md §5.1. This is the SOLE definition
// of `cm_status` and the sole owner of the `CM_OK = 0` token across cm. No other
// translation unit may redefine `cm_status` or `CM_OK`. A component needing a
// richer error set uses a *distinct* type name (e.g. `cm_obj_status`) in a
// reserved range and maps it into `cm_status` at its public boundary.
//
// Conventions (docs/02 §1): functions that can fail are [[nodiscard]] and return
// `cm_status`; "out" data flows through pointer params. Diagnostics carry the
// human story; `cm_status` carries control flow.
#ifndef CM_SUPPORT_CM_STATUS_H
#define CM_SUPPORT_CM_STATUS_H

#include <stdbool.h>
#include <stdint.h>

// The single universal status enum. Fixed underlying type so the value is stable
// across translation units and never picks up host int width at a boundary.
typedef enum cm_status : int32_t {
    CM_OK = 0,
    CM_ERR_OOM,            // (rare; usually fatal-aborts instead — see arena)
    CM_ERR_IO,             // open/read/write/rename failed
    CM_ERR_PARSE,          // malformed input handled as a diagnostic
    CM_ERR_VERIFY,         // a stage verifier rejected an artifact (hard error)
    CM_ERR_UNSUPPORTED,    // feature/flag/mode not available
    CM_ERR_INVALID_ARG,    // programmer error at an API boundary
    CM_ERR_LIMIT,          // implementation limit exceeded
    CM_ERR_INTERNAL,       // an invariant we believed held did not (ICE)
} cm_status;

[[nodiscard]] static inline bool cm_ok(cm_status s) { return s == CM_OK; }

// CM_TRY: propagate a non-OK status out of the current function (docs/02 §5.2).
// The temporary uses a reserved `cm__` prefix to avoid colliding with caller
// identifiers. Wrapped in do/while(0) so it is a single statement.
#define CM_TRY(expr)                                                          \
    do {                                                                      \
        cm_status cm__s = (expr);                                             \
        if (cm__s != CM_OK) return cm__s;                                     \
    } while (0)

// Stable, ASCII, locale-free name for a status value (impl in cm_status.c).
// Returned pointer is static read-only data; safe on any determinism path.
[[nodiscard]] const char *cm_status_str(cm_status s);

// Fixed status -> process exit-code mapping (docs/02 §5.3). Lives in one place
// so every binary maps terminal status to exit code identically.
[[nodiscard]] int cm_status_exit_code(cm_status s);

#endif // CM_SUPPORT_CM_STATUS_H
