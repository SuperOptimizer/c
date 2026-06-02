// cm_io.h — deterministic hosted I/O helpers (docs/02 §4.3, §4.1).
//
// Whole-file read into an arena, and atomic file commit (write to a temp file in
// the same directory, fsync, rename over the target) so a crashed run never
// leaves a half-written, hashable artifact (docs/02 §4.1). Directory/archive
// enumeration ordering belongs to callers; this layer only does single files.
//
// Reading is not itself a determinism concern, but the returned span is a clean
// arena-owned buffer the rest of the toolchain can scan deterministically.
#ifndef CM_SUPPORT_CM_IO_H
#define CM_SUPPORT_CM_IO_H

#include <stddef.h>
#include <stdint.h>

#include "cm_arena.h"
#include "cm_status.h"

// An immutable view of bytes (e.g. file contents). `data` is arena-owned and
// NUL-terminated one past `len` for scanner convenience (the NUL is not counted).
typedef struct {
    const uint8_t *data;
    size_t         len;
} cm_span;

// Read the whole file at `path` into `arena`. On success sets *out and returns
// CM_OK. Returns CM_ERR_IO on open/read failure. The buffer is NUL-terminated.
[[nodiscard]] cm_status cm_read_file(cm_arena *arena, const char *path,
                                     cm_span *out);

// Atomically write `len` bytes to `path`: create "<path>.tmp.XXXX" in the same
// directory, write fully, fsync, then rename over `path`. On any failure the
// target is left untouched and CM_ERR_IO is returned.
[[nodiscard]] cm_status cm_write_file_atomic(const char *path,
                                             const uint8_t *data, size_t len);

// Like cm_write_file_atomic but the created file gets POSIX permission bits
// `mode` (e.g. 0755 for a linked executable). `mode` is applied to the temp
// file before rename, so the final artifact never transiently lacks +x.
[[nodiscard]] cm_status cm_write_file_atomic_mode(const char *path,
                                                  const uint8_t *data, size_t len,
                                                  unsigned mode);

#endif // CM_SUPPORT_CM_IO_H
