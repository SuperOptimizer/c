/* cmpe_main.c — CLI driver for the CMsub partial evaluator.
 *
 * Usage:
 *   cmpe run    PROG.cm  a b c ...        # interpret main(a,b,c,...)
 *   cmpe spec   PROG.cm  name=val ...     # print residual mix(p, {name=val})
 *   cmpe count  PROG.cm                   # AST node count
 */
#include "cmpe.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cmpe: cannot open %s\n", path); exit(1); }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)n + 1);
    if (!buf) { exit(1); }
    size_t r = fread(buf, 1, (size_t)n, f);
    buf[r] = '\0';
    fclose(f);
    return buf;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: cmpe <run|spec|count> PROG.cm ...\n");
        return 1;
    }
    const char *cmd = argv[1];
    char *src = read_file(argv[2]);
    Program *p = parse_program(src);

    if (strcmp(cmd, "run") == 0) {
        int nargs = argc - 3;
        int64_t *args = malloc(sizeof(int64_t) * (size_t)(nargs ? nargs : 1));
        for (int i = 0; i < nargs; i++) args[i] = (int64_t)strtoll(argv[3+i], NULL, 10);
        RunResult r = interp_program(p, args, nargs, 0);
        for (int i = 0; i < r.trace.n; i++) printf("%lld\n", (long long)r.trace.vals[i]);
        printf("=> %lld   [%ld eval-steps]%s\n", (long long)r.ret, r.steps,
               r.timed_out ? " (TIMEOUT)" : "");
        free(args); free(r.trace.vals);
    } else if (strcmp(cmd, "spec") == 0) {
        int nb = argc - 3;
        Binding *b = malloc(sizeof(Binding) * (size_t)(nb ? nb : 1));
        for (int i = 0; i < nb; i++) {
            char *eq = strchr(argv[3+i], '=');
            if (!eq) { fprintf(stderr, "bad binding %s\n", argv[3+i]); return 1; }
            *eq = '\0';
            b[i].name = argv[3+i];
            b[i].val = (int64_t)strtoll(eq+1, NULL, 10);
        }
        Program *ps = mix(p, b, nb, 0);
        char *out = print_program_str(ps);
        fputs(out, stdout);
        free(out); free(b); free_program(ps);
    } else if (strcmp(cmd, "count") == 0) {
        printf("%ld\n", program_node_count(p));
    } else {
        fprintf(stderr, "unknown command %s\n", cmd);
        return 1;
    }
    free_program(p);
    free(src);
    return 0;
}
