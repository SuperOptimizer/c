// pgo.c — instrumentation-based PGO runtime for cm (-fprofile-generate / X7).
//
// A program built with CM_PGO_GEN / -fprofile-generate has, per translation
// unit, a counter array and a call at the top of main to __cm_pgo_register(),
// which records the unit's table. The FIRST registration installs an atexit hook
// (__cm_pgo_dump) that, at normal program exit, writes every registered unit's
// per-block counts to the profile file named by CM_PGO_PROFILE (default
// "cmpgo.profile") in the deterministic text format the compiler's -fprofile-use
// reader consumes (see src/opt/cm_pgo.c):
//
//     cmpgo 1
//     M <module-name>
//     F <function-name> <entry-count> <nblocks>
//     B <block-id> <count>
//     ...
//
// Freestanding: talks to the kernel through open/write only, uses getenv +
// atexit from stdlib. OPT-IN — nothing here runs unless the program was built
// with instrumentation, so the default (non-PGO) program is untouched. The whole
// unit links in only when the instrumented object references __cm_pgo_register.
#include "cm_internal.h"

extern char *getenv(const char *);
extern int   atexit(void (*)(void));
extern int   close(int);

// O_WRONLY|O_CREAT|O_TRUNC, mode 0644 (same constants stdio.c/syscall.c use).
#define PGO_O_FLAGS (0x01 | 0x40 | 0x200)

// One registered translation unit.
typedef struct {
    const char    *module;     // module anchor name
    const long    *counters;   // base of the i64 counter array
    long           nslots;     // number of counter slots
    const char    *names;      // "<fn> <base> <nblocks>\n" blob (NUL-terminated)
} pgo_unit;

#define PGO_MAX_UNITS 256
static pgo_unit  g_units[PGO_MAX_UNITS];
static int       g_nunits;
static int       g_hook_installed;

// --- tiny formatting helpers (no stdio dependency) -------------------------
static int pgo_write_all(int fd, const char *p, long n) {
    while (n > 0) {
        ssize_t_ w = write(fd, p, (size_t_)n);
        if (w <= 0) return -1;
        p += w; n -= (long)w;
    }
    return 0;
}
static int pgo_puts(int fd, const char *s) {
    long n = 0; while (s[n]) n++;
    return pgo_write_all(fd, s, n);
}
// Append an unsigned decimal of `v` to buffer `b` (returning new length).
static int pgo_u64(char *b, int at, unsigned long v) {
    char tmp[24]; int t = 0;
    if (v == 0) tmp[t++] = '0';
    while (v) { tmp[t++] = (char)('0' + (v % 10)); v /= 10; }
    while (t) b[at++] = tmp[--t];
    return at;
}

// Parse the next "<fn> <base> <nblocks>\n" record from *pp. Returns 1 on success,
// 0 at end. On success fills fn/fnlen, base, nblocks and advances *pp.
static int pgo_next_fn(const char **pp, const char **fn, int *fnlen,
                       unsigned long *base, unsigned long *nblocks) {
    const char *p = *pp;
    while (*p == '\n') p++;
    if (!*p) return 0;
    const char *name = p;
    while (*p && *p != ' ') p++;
    *fn = name; *fnlen = (int)(p - name);
    while (*p == ' ') p++;
    unsigned long b = 0; while (*p >= '0' && *p <= '9') b = b*10 + (unsigned long)(*p++ - '0');
    while (*p == ' ') p++;
    unsigned long nb = 0; while (*p >= '0' && *p <= '9') nb = nb*10 + (unsigned long)(*p++ - '0');
    while (*p && *p != '\n') p++;
    *base = b; *nblocks = nb;
    *pp = p;
    return 1;
}

// atexit hook: write all registered units to the profile file.
static void __cm_pgo_dump(void) {
    if (g_nunits == 0) return;
    const char *path = getenv("CM_PGO_PROFILE");
    if (!path || !path[0]) path = "cmpgo.profile";

    int fd = open(path, PGO_O_FLAGS, 0644);
    if (fd < 0) return;

    pgo_puts(fd, "cmpgo 1\n");
    char line[256];
    for (int u = 0; u < g_nunits; u++) {
        pgo_unit *un = &g_units[u];
        pgo_puts(fd, "M ");
        pgo_puts(fd, un->module ? un->module : "module");
        pgo_puts(fd, "\n");
        const char *blob = un->names ? un->names : "";
        const char *fn; int fnlen; unsigned long base, nblocks;
        while (pgo_next_fn(&blob, &fn, &fnlen, &base, &nblocks)) {
            // F <name> <entry-count> <nblocks>
            unsigned long entry = (base < (unsigned long)un->nslots)
                                      ? (unsigned long)un->counters[base] : 0;
            int n = 0;
            line[n++] = 'F'; line[n++] = ' ';
            for (int k = 0; k < fnlen && n < 200; k++) line[n++] = fn[k];
            line[n++] = ' '; n = pgo_u64(line, n, entry);
            line[n++] = ' '; n = pgo_u64(line, n, nblocks);
            line[n++] = '\n';
            pgo_write_all(fd, line, n);
            // B <block-id> <count> for each block in this function.
            for (unsigned long bi = 0; bi < nblocks; bi++) {
                unsigned long slot = base + bi;
                unsigned long c = (slot < (unsigned long)un->nslots)
                                      ? (unsigned long)un->counters[slot] : 0;
                int m = 0;
                line[m++] = 'B'; line[m++] = ' ';
                m = pgo_u64(line, m, bi);
                line[m++] = ' '; m = pgo_u64(line, m, c);
                line[m++] = '\n';
                pgo_write_all(fd, line, m);
            }
        }
    }
    close(fd);
}

// Registration entry point, called at the top of main in instrumented programs.
// Records the unit and installs the atexit dump hook on first call.
void __cm_pgo_register(const char *module, const long *counters,
                       long nslots, const char *names) {
    if (g_nunits >= PGO_MAX_UNITS) return;
    g_units[g_nunits].module   = module;
    g_units[g_nunits].counters = counters;
    g_units[g_nunits].nslots   = nslots;
    g_units[g_nunits].names    = names;
    g_nunits++;
    if (!g_hook_installed) { g_hook_installed = 1; atexit(__cm_pgo_dump); }
}
