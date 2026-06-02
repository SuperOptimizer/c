// cm_io.c — whole-file read + atomic write (docs/02 §4.3, §4.1).
//
// POSIX-only (hosted). The atomic-write path writes a sibling temp file, fsyncs
// it, then rename(2)s it over the target — rename is atomic within a filesystem,
// so readers never observe a partial artifact (docs/02 §4.1). The temp name is
// derived from the target plus the pid; it lives only between create and rename
// and is unlinked on any error, so it never becomes a hashed artifact and its
// (pid-bearing) name never reaches output.

// Feature-test macros before any system header (mirrors build.c / platform).
#if defined(__APPLE__)
#  define _DARWIN_C_SOURCE 1
#else
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include "cm_io.h"

#include <stdint.h>
#include <stdio.h>     // rename
#include <string.h>

#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>

[[nodiscard]] cm_status cm_read_file(cm_arena *arena, const char *path,
                                     cm_span *out) {
    if (!arena || !path || !out) return CM_ERR_INVALID_ARG;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return CM_ERR_IO;

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0) { close(fd); return CM_ERR_IO; }
    size_t size = (size_t)st.st_size;

    uint8_t *buf = (uint8_t *)cm_arena_alloc(arena, size + 1, alignof(max_align_t));
    size_t got = 0;
    while (got < size) {
        ssize_t r = read(fd, buf + got, size - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return CM_ERR_IO;
        }
        if (r == 0) break;            // EOF earlier than stat said
        got += (size_t)r;
    }
    close(fd);
    buf[got] = '\0';                  // scanner-friendly terminator (not counted)
    out->data = buf;
    out->len = got;
    return CM_OK;
}

// Build "<path>.tmp.<pid>" into dst (cap bytes). Returns false if it would not
// fit. The pid only ever names the transient temp file; it is unlinked before
// any observer and never reaches an emitted artifact (docs/02 §7.5).
static bool cm_make_temp_name(const char *path, char *dst, size_t cap) {
    long pid = (long)getpid();
    char pidbuf[24];
    size_t pn = 0;
    long p = pid < 0 ? -pid : pid;
    do { pidbuf[pn++] = (char)('0' + p % 10); p /= 10; } while (p);
    // assemble: path + ".tmp." + reversed pid digits
    size_t plen = strlen(path);
    const char *mid = ".tmp.";
    size_t mlen = strlen(mid);
    if (plen + mlen + pn + 1 > cap) return false;
    memcpy(dst, path, plen);
    memcpy(dst + plen, mid, mlen);
    size_t k = plen + mlen;
    while (pn > 0) dst[k++] = pidbuf[--pn];
    dst[k] = '\0';
    return true;
}

[[nodiscard]] cm_status cm_write_file_atomic_mode(const char *path,
                                                  const uint8_t *data, size_t len,
                                                  unsigned mode) {
    if (!path || (!data && len)) return CM_ERR_INVALID_ARG;

    char tmp[4096];
    if (!cm_make_temp_name(path, tmp, sizeof tmp)) return CM_ERR_IO;

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, (mode_t)mode);
    if (fd < 0) return CM_ERR_IO;
    // open() honours umask, so force the exact bits we asked for (matters for
    // the +x bits on a linked executable under a restrictive umask).
    (void)fchmod(fd, (mode_t)mode);

    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd);
            (void)unlink(tmp);
            return CM_ERR_IO;
        }
        off += (size_t)w;
    }
    if (fsync(fd) != 0) {
        // fsync may legitimately fail on some FS types; treat as IO error to be
        // safe rather than risk a torn artifact.
        close(fd);
        (void)unlink(tmp);
        return CM_ERR_IO;
    }
    if (close(fd) != 0) { (void)unlink(tmp); return CM_ERR_IO; }

    if (rename(tmp, path) != 0) {
        (void)unlink(tmp);
        return CM_ERR_IO;
    }
    return CM_OK;
}

[[nodiscard]] cm_status cm_write_file_atomic(const char *path,
                                             const uint8_t *data, size_t len) {
    return cm_write_file_atomic_mode(path, data, len, 0644);
}
