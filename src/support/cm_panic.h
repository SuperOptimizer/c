// cm_panic.h — the single fatal-abort primitive for libcm_support.
//
// docs/02 §2.6 / §5.1: OOM and a handful of unrecoverable invariant breaks abort
// the process rather than propagating a cm_status. libcm_support is the lowest
// layer and carries no context object, so the fatal path lives here as a free
// function (no global state) used by the arena and the containers.
//
// The message is written with a single raw write(2) to stderr (no printf, so no
// locale, no buffering, async-signal-safe enough for the panic case) followed by
// abort(). Output goes only to stderr and is never a hashed artifact (docs/02
// §7.7), so a fixed human-readable banner is fine.
#ifndef CM_SUPPORT_CM_PANIC_H
#define CM_SUPPORT_CM_PANIC_H

// Emit "cm: fatal: <msg>\n" to stderr and abort(). Never returns.
[[noreturn]] void cm_panic(const char *msg);

#endif // CM_SUPPORT_CM_PANIC_H
