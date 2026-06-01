// cm_status.c — out-of-line helpers for the canonical status type (docs/02 §5).
//
// cm_status itself is defined once in cm_status.h; cm_ok is a static inline
// there. This TU exists so the build graph's `support/cm_status` node has a
// real object to compile/archive, and to host the status->string mapping and
// the status->exit-code table (docs/02 §5.3). Both are pure, side-effect-free,
// and host-independent (no locale, no formatting), so they are safe to use on
// any determinism path.
#include "cm_status.h"

// Stable, ASCII, locale-free name for a status value. Returned strings are
// static read-only data; never freed. Used in ICE banners and test output.
const char *cm_status_str(cm_status s) {
    switch (s) {
        case CM_OK:              return "CM_OK";
        case CM_ERR_OOM:         return "CM_ERR_OOM";
        case CM_ERR_IO:          return "CM_ERR_IO";
        case CM_ERR_PARSE:       return "CM_ERR_PARSE";
        case CM_ERR_VERIFY:      return "CM_ERR_VERIFY";
        case CM_ERR_UNSUPPORTED: return "CM_ERR_UNSUPPORTED";
        case CM_ERR_INVALID_ARG: return "CM_ERR_INVALID_ARG";
        case CM_ERR_LIMIT:       return "CM_ERR_LIMIT";
        case CM_ERR_INTERNAL:    return "CM_ERR_INTERNAL";
    }
    return "CM_ERR_<unknown>";
}

// Fixed status -> process exit-code mapping (docs/02 §5.3). The exact table is
// shared by every binary so scripts/CI see consistent codes. 0 ok, 1 user
// error, 70 ICE (EX_SOFTWARE), 71 OOM (EX_OSERR-ish). Returned as int because
// it feeds main()'s return / exit() at the host boundary only.
int cm_status_exit_code(cm_status s) {
    switch (s) {
        case CM_OK:              return 0;
        case CM_ERR_OOM:         return 71;
        case CM_ERR_INTERNAL:    return 70;
        case CM_ERR_IO:
        case CM_ERR_PARSE:
        case CM_ERR_VERIFY:
        case CM_ERR_UNSUPPORTED:
        case CM_ERR_INVALID_ARG:
        case CM_ERR_LIMIT:       return 1;
    }
    return 1;
}
