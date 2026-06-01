// cm_ast_dump.h — deterministic textual AST dumper (docs/03 §7, docs/04 §9).
//
// Produces a BYTE-STABLE indented tree from a parsed AST. No addresses, no
// timestamps, no host printf, no hash-order iteration (docs/02 §7, docs/13
// §00-OQ4). Locations are OFF by default (they shift during development and
// would make goldens brittle, docs/03 §7.1); `show_locs` turns on a compact
// loc annotation for deep debugging. The output is the substrate of the M2
// parse-conformance goldens.
#ifndef CM_PARSE_CM_AST_DUMP_H
#define CM_PARSE_CM_AST_DUMP_H

#include <stdbool.h>

#include "cm_status.h"
#include "cm_ast.h"
#include "cm_bytesink.h"

typedef struct {
    bool show_locs;   // annotate each node with its cm_range (default: off)
} cm_ast_dump_opts;

// Append a deterministic textual dump of `root` (the whole tree) to `out`.
// `in` resolves interned names/spellings; `std`/`target` go into the header
// line so a golden records exactly what produced it. `root` may be null.
void cm_ast_dump(cm_bytes *out, const cm_ast_node *root, const cm_interner *in,
                 const char *std, const char *target,
                 const cm_ast_dump_opts *opts);

#endif // CM_PARSE_CM_AST_DUMP_H
