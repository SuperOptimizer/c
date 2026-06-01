// cm_platform_posix.c — the POSIX OS-abstraction backend for libcm_support.
//
// Implements the seam declared in cm_platform.h for the two hosts cm supports
// (docs/13 §03-OQ3, docs/03 §6.1/§8.4): macOS/arm64 (the dev box) and
// Linux/musl (the CI/QEMU target, docs/13 §P3). The two diverge in exactly two
// spots — both behind small #if blocks:
//
//   * raw allocation: mmap(MAP_ANON) on both, but the anon-flag spelling differs;
//   * fatal-signal backtrace: <execinfo.h> on both, present on macOS and on
//     glibc; on musl/Alpine execinfo may be absent, so the symbolizing path is
//     compiled out when CM_HAVE_EXECINFO is 0 (still installs a deterministic
//     banner + re-raise so the signal disposition is correct).
//
// Determinism (docs/02 §7): nothing here reaches an emitted artifact. The ICE
// banner and any backtrace go to fd 2 (stderr), which §7.7 classifies as
// diagnostic chatter excluded from the reproducibility hash set. We still keep
// the banner address-free in its first line so test goldens over stderr remain
// stable; raw frames (which carry addresses) follow a clearly marked separator.

// Feature-test macros must precede any system header. -std=c23 -pedantic-errors
// hides the POSIX surface (mmap, sigaction, isatty) unless we ask for it.
#if defined(__APPLE__)
#  define _DARWIN_C_SOURCE 1
#else
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include "cm_platform.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>   // getenv
#include <string.h>

#include <sys/mman.h>
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>

// execinfo (backtrace/backtrace_symbols_fd) exists on macOS and glibc, but not
// on musl. Detect it; fall back to a banner-only handler when absent.
#if defined(__APPLE__) || defined(__GLIBC__)
#  define CM_HAVE_EXECINFO 1
#  include <execinfo.h>
#else
#  define CM_HAVE_EXECINFO 0
#endif

// MAP_ANONYMOUS is the portable spelling; older macOS SDKs spell it MAP_ANON.
#if !defined(MAP_ANONYMOUS) && defined(MAP_ANON)
#  define MAP_ANONYMOUS MAP_ANON
#endif

// --- Raw OS memory ----------------------------------------------------------
// We back coarse allocations with anonymous mmap on both hosts: it hands back
// page-aligned, zero-filled memory and lets cm_os_free release by length
// (arenas know their block size). Returns nullptr on failure; the arena layer
// decides whether that is fatal (docs/02 §2.6).
void *cm_os_alloc(size_t bytes) {
    if (bytes == 0) return nullptr;
    void *p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return nullptr;
    return p;
}

void cm_os_free(void *p, size_t bytes) {
    if (p == nullptr || bytes == 0) return;
    (void)munmap(p, bytes);
}

// --- Terminal / color detection ---------------------------------------------
bool cm_os_isatty(int fd) {
    return isatty(fd) == 1;
}

// docs/03 §6.1 "auto" rule: color iff the fd is a TTY, $TERM is not "dumb", and
// $NO_COLOR is unset (no-color.org). getenv is permitted here because this is
// the centralized startup-time detection point (docs/02 §6.2): callers evaluate
// it once and cache the result in their options object, never re-reading env.
bool cm_os_want_color(int fd) {
    if (!cm_os_isatty(fd)) return false;
    const char *no_color = getenv("NO_COLOR");
    if (no_color != nullptr && no_color[0] != '\0') return false;
    const char *term = getenv("TERM");
    if (term != nullptr && strcmp(term, "dumb") == 0) return false;
    return true;
}

// --- ICE / crash backtrace --------------------------------------------------
// async-signal-safe banner emit: only write(2) of constant strings. We avoid
// printf/snprintf entirely inside the handler (not async-signal-safe).
static void cm_sig_write(int fd, const char *s) {
    size_t n = strlen(s);
    while (n > 0) {
        ssize_t w = write(fd, s, n);
        if (w <= 0) break;
        s += (size_t)w;
        n -= (size_t)w;
    }
}

static const char *cm_sig_name(int sig) {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV";
        case SIGABRT: return "SIGABRT";
        case SIGBUS:  return "SIGBUS";
        case SIGILL:  return "SIGILL";
        case SIGFPE:  return "SIGFPE";
        default:      return "signal";
    }
}

// The handler: print a deterministic, address-free first line (golden-stable),
// then the raw backtrace (addresses, after a marked separator), then restore
// the default disposition and re-raise so the process dies with the right code
// and a core/debugger sees the original fault (docs/03 §8.4).
static void cm_ice_signal_handler(int sig) {
    cm_sig_write(STDERR_FILENO,
                 "cm: internal error: fatal signal received [ICE]\n");
    cm_sig_write(STDERR_FILENO, "cm: signal: ");
    cm_sig_write(STDERR_FILENO, cm_sig_name(sig));
    cm_sig_write(STDERR_FILENO, "\n");

#if CM_HAVE_EXECINFO
    cm_sig_write(STDERR_FILENO, "cm: --- backtrace (addresses; not hashed) ---\n");
    void *frames[64];
    int n = backtrace(frames, (int)(sizeof frames / sizeof frames[0]));
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
    cm_sig_write(STDERR_FILENO, "cm: --- end backtrace ---\n");
#else
    cm_sig_write(STDERR_FILENO,
                 "cm: (no backtrace facility on this host)\n");
#endif

    // Restore default and re-raise so the kernel produces the canonical
    // disposition (core dump / correct exit status).
    struct sigaction dfl;
    memset(&dfl, 0, sizeof dfl);
    dfl.sa_handler = SIG_DFL;
    (void)sigemptyset(&dfl.sa_mask);
    (void)sigaction(sig, &dfl, nullptr);
    (void)raise(sig);
}

cm_status cm_os_install_ice_handler(void) {
    static const int sigs[] = { SIGSEGV, SIGABRT, SIGBUS, SIGILL, SIGFPE };
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = cm_ice_signal_handler;
    (void)sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_NODEFER;   // allow the re-raise inside the handler

    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++) {
        if (sigaction(sigs[i], &sa, nullptr) != 0) {
            return CM_ERR_INTERNAL;
        }
    }
    return CM_OK;
}
