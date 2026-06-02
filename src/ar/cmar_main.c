// cmar_main.c — the cmar binary: ar + ranlib (docs/08 §7.4). Operations:
//   r insert/replace, q quick-append, d delete, t list, x extract, p print,
//   s write symbol index (ranlib), c create quietly, T thin, v verbose,
//   D deterministic (our default, always on).
// Also invokable as `cmranlib ARCHIVE` (alias for `cmar s ARCHIVE`).
//
// Deterministic always: mtime/uid/gid = 0, mode 0100644, members in command
// order, symbol index sorted by name (docs/08 §7.1, §7.3). No timestamps.

#if defined(__APPLE__)
#  define _DARWIN_C_SOURCE 1
#else
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cm_archive.h"
#include "cm_arena.h"
#include "cm_io.h"
#include "cm_vector.h"

static void usage(FILE *f) {
    fputs("cmar — cm archiver + ranlib (docs/08 §7)\n"
          "usage: cmar [-]{dpqrstxT}[cvsD] archive [member ...]\n"
          "  r insert/replace   q append   d delete   t list   x extract\n"
          "  p print to stdout  s ranlib symbol index   c create quietly\n"
          "  T thin archive     v verbose  D deterministic (always on)\n"
          "  cmranlib ARCHIVE   == cmar s ARCHIVE\n",
          f);
}

// The basename of a path (member names in an archive carry no directory).
static const char *base_name(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

typedef struct {
    bool op_r, op_q, op_d, op_t, op_x, op_p, op_s;
    bool thin, verbose, create;
} cmar_mode;

// Read an existing archive (if present) into a list of writable members.
static cm_status load_existing(const char *path, cm_arena *arena,
                               cm_vec *members /*cm_ar_input*/) {
    cm_span sp;
    if (cm_read_file(arena, path, &sp) != CM_OK) return CM_ERR_IO;  // not present
    if (!cm_archive_sniff(sp.data, sp.len)) return CM_ERR_PARSE;
    cm_archive ar;
    CM_TRY(cm_archive_read(sp.data, sp.len, ".", arena, &ar));
    for (size_t i = 0; i < ar.nmember; i++) {
        cm_ar_input m = { .name = ar.members[i].name,
                          .data = ar.members[i].data,
                          .size = ar.members[i].size,
                          .path = ar.members[i].path };
        cm_vec_push_value(members, &m);
    }
    return CM_OK;
}

// Find a member by name; returns index or SIZE_MAX.
static size_t find_member(const cm_vec *members, const char *name) {
    for (size_t i = 0; i < members->len; i++)
        if (strcmp(((cm_ar_input *)cm_vec_at((cm_vec *)members, i))->name, name) == 0)
            return i;
    return SIZE_MAX;
}

static cm_status write_archive(const char *path, cm_vec *members, bool thin,
                               bool with_index, cm_arena *arena) {
    const uint8_t *out; size_t outlen;
    CM_TRY(cm_archive_write((const cm_ar_input *)members->data, members->len,
                            thin, with_index, arena, &out, &outlen));
    return cm_write_file_atomic(path, out, outlen);
}

int main(int argc, char **argv) {
    cm_arena *arena = cm_arena_create(0);
    if (!arena) { fprintf(stderr, "cmar: out of memory\n"); return 1; }

    int argi = 1;
    cmar_mode mode = { 0 };

    // cmranlib alias: argv[0] basename ends with "ranlib".
    const char *self = base_name(argv[0]);
    if (strstr(self, "ranlib")) {
        mode.op_s = true;
        // remaining args are archives.
    } else {
        if (argc < 2) { usage(stderr); return 2; }
        // The first non-archive token is the operation string (GNU allows a
        // leading '-'). Parse it.
        const char *ops = argv[argi++];
        if (ops[0] == '-') ops++;
        for (const char *p = ops; *p; p++) {
            switch (*p) {
                case 'r': mode.op_r = true; break;
                case 'q': mode.op_q = true; break;
                case 'd': mode.op_d = true; break;
                case 't': mode.op_t = true; break;
                case 'x': mode.op_x = true; break;
                case 'p': mode.op_p = true; break;
                case 's': mode.op_s = true; break;
                case 'c': mode.create = true; break;
                case 'T': mode.thin = true; break;
                case 'v': mode.verbose = true; break;
                case 'D': /* deterministic: always on */ break;
                case 'U': /* non-deterministic: refused, stay deterministic */ break;
                default:
                    fprintf(stderr, "cmar: unknown operation '%c'\n", *p);
                    return 2;
            }
        }
    }

    if (argi >= argc) { fprintf(stderr, "cmar: no archive named\n"); usage(stderr); return 2; }
    const char *archive = argv[argi++];

    // Remaining argv are member files / names.
    cm_vec args; cm_vec_init(&args, sizeof(const char *), arena);
    for (int i = argi; i < argc; i++) {
        const char *a = argv[i]; cm_vec_push_value(&args, &a);
    }

    // ranlib-only: regenerate the index of an existing archive.
    if (mode.op_s && !mode.op_r && !mode.op_q && !mode.op_d && !mode.op_x &&
        !mode.op_t && !mode.op_p) {
        cm_vec members; cm_vec_init(&members, sizeof(cm_ar_input), arena);
        if (load_existing(archive, arena, &members) != CM_OK) {
            fprintf(stderr, "cmar: cannot read archive '%s'\n", archive);
            return 1;
        }
        cm_status st = write_archive(archive, &members, false, true, arena);
        cm_arena_destroy(arena);
        return st == CM_OK ? 0 : 1;
    }

    // List / print / extract operate on the existing archive.
    if (mode.op_t || mode.op_p || mode.op_x) {
        cm_span sp;
        if (cm_read_file(arena, archive, &sp) != CM_OK ||
            !cm_archive_sniff(sp.data, sp.len)) {
            fprintf(stderr, "cmar: cannot read archive '%s'\n", archive);
            return 1;
        }
        cm_archive ar;
        if (cm_archive_read(sp.data, sp.len, ".", arena, &ar) != CM_OK) {
            fprintf(stderr, "cmar: malformed archive '%s'\n", archive);
            return 1;
        }
        for (size_t m = 0; m < ar.nmember; m++) {
            const cm_ar_member *mem = &ar.members[m];
            bool want = (args.len == 0);
            for (size_t k = 0; k < args.len && !want; k++)
                if (strcmp(base_name(CM_VEC_AT(&args, const char *, k)), mem->name) == 0)
                    want = true;
            if (!want) continue;
            if (mode.op_t) {
                if (mode.verbose) printf("rw-r--r-- 0/0 %10zu %s\n", mem->size, mem->name);
                else printf("%s\n", mem->name);
            } else if (mode.op_p) {
                if (mem->data) fwrite(mem->data, 1, mem->size, stdout);
            } else if (mode.op_x) {
                if (mem->data &&
                    cm_write_file_atomic(mem->name, mem->data, mem->size) != CM_OK) {
                    fprintf(stderr, "cmar: cannot extract '%s'\n", mem->name);
                    return 1;
                }
                if (mode.verbose) printf("x - %s\n", mem->name);
            }
        }
        cm_arena_destroy(arena);
        return 0;
    }

    // r / q / d / c: build the member set, then write.
    cm_vec members; cm_vec_init(&members, sizeof(cm_ar_input), arena);
    if (!mode.create) (void)load_existing(archive, arena, &members);  // ok if absent

    if (mode.op_d) {
        // Delete the named members.
        for (size_t k = 0; k < args.len; k++) {
            const char *nm = base_name(CM_VEC_AT(&args, const char *, k));
            size_t idx = find_member(&members, nm);
            if (idx != SIZE_MAX) {
                // shift down
                for (size_t j = idx + 1; j < members.len; j++)
                    *(cm_ar_input *)cm_vec_at(&members, j - 1) =
                        *(cm_ar_input *)cm_vec_at(&members, j);
                members.len--;
                if (mode.verbose) printf("d - %s\n", nm);
            }
        }
    } else {
        // r (replace/insert) or q (append). Read each file and add.
        for (size_t k = 0; k < args.len; k++) {
            const char *fpath = CM_VEC_AT(&args, const char *, k);
            const char *nm = base_name(fpath);
            cm_span fsp;
            if (cm_read_file(arena, fpath, &fsp) != CM_OK) {
                fprintf(stderr, "cmar: cannot read '%s'\n", fpath);
                return 1;
            }
            cm_ar_input m = { .name = nm, .data = fsp.data, .size = fsp.len,
                              .path = mode.thin ? fpath : nullptr };
            size_t idx = (mode.op_q) ? SIZE_MAX : find_member(&members, nm);
            if (idx != SIZE_MAX) {
                *(cm_ar_input *)cm_vec_at(&members, idx) = m;  // replace in place
                if (mode.verbose) printf("r - %s\n", nm);
            } else {
                cm_vec_push_value(&members, &m);
                if (mode.verbose) printf("a - %s\n", nm);
            }
        }
    }

    // Symbol index: written when 's' was requested OR always (GNU `ar` writes it
    // for r/q by default; we follow that and keep it deterministic).
    bool with_index = true;
    cm_status st = write_archive(archive, &members, mode.thin, with_index, arena);
    if (st != CM_OK) fprintf(stderr, "cmar: cannot write '%s'\n", archive);
    cm_arena_destroy(arena);
    return st == CM_OK ? 0 : 1;
}
