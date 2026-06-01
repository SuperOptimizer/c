// cm_platform.h — tiny OS abstraction surface for libcm_support.
//
// DECLARATIONS ONLY. The macOS/arm64 and Linux/musl implementations land in
// phase 2 (src/support/cm_platform_posix.c). This header is the seam through
// which the rest of the toolchain touches the host OS, so that:
//
//   * raw allocation goes through one place (cm_os_alloc/cm_os_free), letting
//     arenas (docs/02 §2) sit on a single audited primitive;
//   * TTY/color detection is centralized and reads the environment exactly once
//     (docs/02 §6.2 bans scattered getenv); NO_COLOR is honored (no-color.org);
//   * the ICE path can install a backtrace handler (docs/02 §5.1 CM_ERR_INTERNAL).
//
// Fixed-width type policy (docs/02 §1): `size_t` for in-memory sizes/indices;
// fixed-width types (uint32_t/uint64_t) for anything serialized or crossing a
// determinism boundary. Nothing in *this* surface is serialized, so the byte
// counts here use size_t intentionally; emitters elsewhere must not leak host
// width into output bytes (docs/02 §7.4).
#ifndef CM_SUPPORT_CM_PLATFORM_H
#define CM_SUPPORT_CM_PLATFORM_H

#include <stddef.h>
#include <stdbool.h>

#include "cm_status.h"

// --- Raw OS memory ----------------------------------------------------------
// Coarse-grained allocation under the arena layer; NOT a general malloc shim.
// Returns nullptr on failure (the arena decides whether that is fatal).
[[nodiscard]] void *cm_os_alloc(size_t bytes);

// Free a region previously returned by cm_os_alloc. `bytes` must match the
// original request (some backends, e.g. mmap, need the length to release).
void cm_os_free(void *p, size_t bytes);

// --- Terminal / color detection ---------------------------------------------
// Whether the given fd (typically stderr=2 / stdout=1) is an interactive TTY.
[[nodiscard]] bool cm_os_isatty(int fd);

// Resolve whether colorized diagnostics should be emitted on `fd`. Honors the
// NO_COLOR convention and is intended to be evaluated once at startup and cached
// in cm_options (docs/02 §6.2), never re-read ad hoc.
[[nodiscard]] bool cm_os_want_color(int fd);

// --- ICE / crash backtrace --------------------------------------------------
// Install a fatal-signal handler that prints a deterministic "compiler bug"
// banner (no addresses in normal output; see docs/02 §7.4) and exits with the
// ICE code. Idempotent; safe to call once during startup. Returns CM_OK on
// success, CM_ERR_UNSUPPORTED where the host offers no backtrace facility.
[[nodiscard]] cm_status cm_os_install_ice_handler(void);

#endif // CM_SUPPORT_CM_PLATFORM_H
