// cm_determinism_check.c — the determinism harness (docs/02 §9, docs/11 §9).
//
// Runs a target binary TWICE, captures each run's stdout, and asserts the two
// byte streams are IDENTICAL (a FNV-1a content hash plus a length+byte compare).
// This is the same-host repeat check of docs/02 §8.1: it catches in-run
// nondeterminism (hash-order leaks, uninitialized padding, timestamps) in any
// artifact a tool prints to stdout.
//
// Usage: cm_determinism_check <binary> [args...]
// Exit:  0 = byte-identical across both runs; 1 = divergence; 2 = harness error.
//
// Pure C23 + minimal POSIX (fork/exec/pipe/wait), matching build.c's surface so
// it self-hosts under cmcc later (docs/11 §B3). No external deps.
#if defined(__APPLE__)
#  define _DARWIN_C_SOURCE 1
#else
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

// FNV-1a 64-bit (same constants as build.c) — a stable, host-independent hash.
static constexpr uint64_t CM_FNV_OFFSET = 1469598103934665603u;
static constexpr uint64_t CM_FNV_PRIME  = 1099511628211u;

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} cm_buf;

static void cm_buf_push(cm_buf *b, const uint8_t *p, size_t n) {
    if (b->len + n > b->cap) {
        size_t nc = b->cap ? b->cap : 4096;
        while (nc < b->len + n) nc *= 2;
        uint8_t *nd = (uint8_t *)realloc(b->data, nc);
        if (!nd) { fprintf(stderr, "determinism: oom\n"); exit(2); }
        b->data = nd;
        b->cap  = nc;
    }
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

static uint64_t cm_fnv1a(const uint8_t *p, size_t n) {
    uint64_t h = CM_FNV_OFFSET;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= CM_FNV_PRIME; }
    return h;
}

// Run argv, capturing its stdout into *out. Returns the child's exit code, or
// -1 on a harness/spawn failure.
static int cm_run_capture(char **argv, cm_buf *out) {
    int fds[2];
    if (pipe(fds) != 0) { perror("determinism: pipe"); return -1; }

    pid_t pid = fork();
    if (pid < 0) { perror("determinism: fork"); return -1; }
    if (pid == 0) {
        // Child: stdout -> pipe write end.
        (void)close(fds[0]);
        if (dup2(fds[1], STDOUT_FILENO) < 0) { perror("dup2"); _exit(127); }
        (void)close(fds[1]);
        execvp(argv[0], argv);
        perror("determinism: execvp");
        _exit(127);
    }

    // Parent: drain the read end fully (avoids pipe-buffer deadlock).
    (void)close(fds[1]);
    uint8_t chunk[1u << 16];
    for (;;) {
        ssize_t r = read(fds[0], chunk, sizeof chunk);
        if (r > 0) { cm_buf_push(out, chunk, (size_t)r); continue; }
        if (r == 0) break;
        if (r < 0) { perror("determinism: read"); (void)close(fds[0]); return -1; }
    }
    (void)close(fds[0]);

    int st = 0;
    if (waitpid(pid, &st, 0) < 0) { perror("determinism: waitpid"); return -1; }
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    return -1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <binary> [args...]\n", argv[0]);
        return 2;
    }
    char **child_argv = &argv[1];

    cm_buf a = {0}, b = {0};
    int ea = cm_run_capture(child_argv, &a);
    int eb = cm_run_capture(child_argv, &b);

    if (ea < 0 || eb < 0) return 2;
    if (ea != eb) {
        fprintf(stderr, "determinism: FAIL: exit codes differ (%d vs %d)\n", ea, eb);
        return 1;
    }

    uint64_t ha = cm_fnv1a(a.data, a.len);
    uint64_t hb = cm_fnv1a(b.data, b.len);
    bool identical = (a.len == b.len) &&
                     (a.len == 0 || memcmp(a.data, b.data, a.len) == 0);

    if (!identical) {
        fprintf(stderr,
                "determinism: FAIL: stdout differs across runs\n"
                "  run1: %zu bytes, hash %016llx\n"
                "  run2: %zu bytes, hash %016llx\n",
                a.len, (unsigned long long)ha,
                b.len, (unsigned long long)hb);
        // Locate first divergent byte for a precise report (docs/11 §9).
        size_t n = a.len < b.len ? a.len : b.len;
        size_t i = 0;
        while (i < n && a.data[i] == b.data[i]) i++;
        fprintf(stderr, "  first divergence at byte %zu\n", i);
        free(a.data); free(b.data);
        return 1;
    }

    printf("determinism: OK: 2 runs byte-identical (%zu bytes, hash %016llx)\n",
           a.len, (unsigned long long)ha);
    free(a.data);
    free(b.data);
    return 0;
}
