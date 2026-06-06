/* cmpe_encode.h — encode a CMsub Program into the flat int-array "CMsub-as-data"
 * representation (see docs/pe/ENCODING.md), and emit the matching CMsub prelude
 * that materialises that array into a local `prog` variable.
 *
 * This is the bridge that lets sint.cm / mix.cm (CMsub programs that walk an
 * encoded AST) be fed a real program: the C harness encodes p, bakes the array
 * in as (anew prog N 0)(aset ...) text, concatenates the generic sint/mix core,
 * and runs the result with the existing CMsub interpreter.
 */
#ifndef CMPE_ENCODE_H
#define CMPE_ENCODE_H

#include "cmpe.h"

#define ENC_MAXP   8      /* max params per function (must match sint.cm) */
#define ENC_FUNC_BASE 2
#define ENC_FW (2 + ENC_MAXP)

/* Tags — must match T_* in sint.cm / mix.cm and ENCODING.md. */
enum {
    T_INT=0, T_VAR=1, T_BINOP=2, T_IF=3, T_LET=4, T_DO=5, T_WHILE=6,
    T_SET=7, T_ANEW=8, T_AREF=9, T_ASET=10, T_PRINT=11, T_CALL=12,
    T_ADDR=13, T_DEREF=14,   /* pointers (rung 1): &local-scalar / *p read */
    T_SETP=15,               /* pointers (rung 2): *p = e store (strong update) */
    /* STRUCTS: a fixed-shape struct is an array with an ALWAYS-STATIC field
     * literal index. [16,nameid,NF,initoff] / [17,nameid,f] / [18,nameid,f,valoff]. */
    T_SNEW=16, T_SGET=17, T_SSET=18,
    /* HEAP (the wall): a 2-field cons cell at a static allocation site. k=0
     * summary => reads residualize, writes weak-update. [19,caroff,cdroff] /
     * [20,ptroff] / [21,ptroff] / [22,ptroff,valoff] / [23,ptroff,valoff]. */
    T_CONS=19, T_CAR=20, T_CDR=21, T_SETCAR=22, T_SETCDR=23
};

typedef struct {
    int64_t *data;     /* the flat encoded program (owned)   */
    int      n;        /* number of int slots used           */
    int      nfuncs;
    int      entry_fid;
    int      nids;     /* number of distinct name-ids used   */
    /* name table: id -> source name (owned), for residual decoding */
    char   **names;
    int      nnames;
} Encoded;

/* Encode a Program; aborts (exit 6) if it exceeds the caps (param/arity). */
Encoded *encode_program(Program *p);
void     free_encoded(Encoded *e);

/* Emit the CMsub prelude that builds the encoded array into local `prog`:
 *   (anew prog N 0) (aset prog 0 v0) (aset prog 1 v1) ...
 * Returned string is malloc'd (caller frees). `arrname` is the array var. */
char *emit_prog_prelude(const Encoded *e, const char *arrname);

#endif
