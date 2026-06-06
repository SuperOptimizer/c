/* cmpe.h — CMsub partial evaluator: AST, parser, interpreter, specializer.
 *
 * CMsub is the s-expression object language defined in docs/pe/CMsub.md.
 * This header declares the AST and the four subsystems:
 *   - parse_program  : s-expr reader -> AST          (deterministic)
 *   - interp_program : reference tree-walking evaluator
 *   - mix            : the ONLINE specializer
 *   - print_program  : re-emit an AST as CMsub source (residual output)
 *
 * Everything is int64 (two's-complement wrap). See CMsub.md for totality rules.
 */
#ifndef CMPE_H
#define CMPE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* ---- AST ---------------------------------------------------------------- */

typedef enum {
    E_INT,        /* ival                                 */
    E_VAR,        /* name                                 */
    E_BINOP,      /* bop, a, b                            */
    E_IF,         /* a=cond, b=then, c=else               */
    E_LET,        /* name=var, a=init, b=body             */
    E_DO,         /* kids[0..nkids) sequence              */
    E_WHILE,      /* a=cond, b=body                       */
    E_SET,        /* name, a=value                        */
    E_ANEW,       /* name, a=len, b=init                  */
    E_AREF,       /* name, a=idx                          */
    E_ASET,       /* name, a=idx, b=value                 */
    E_PRINT,      /* a=value                              */
    E_CALL,       /* name=fn, kids[0..nkids) args         */
    E_ADDR,       /* name=x : (addr x) -> &x (loc-id)     */
    E_DEREF,      /* a=ptr  : (deref p) -> *p             */
    E_SETP,       /* a=ptr, b=val : (setp p e) -> *p = e  */
    /* STRUCTS (fixed-shape, per-field binding times). A struct is an array
     * accessed by an ALWAYS-STATIC field literal — no dynamic-index hazard. */
    E_SNEW,       /* name=s, ival=NF (static field count), a=init  */
    E_SGET,       /* name=s, ival=f (STATIC field literal index)   */
    E_SSET,       /* name=s, ival=f (STATIC field literal), a=val  */
    /* HEAP / RECURSIVE DATA (the wall): a 2-field cons cell allocated at a
     * STATIC allocation site. The interp is CONCRETE (a real heap record with a
     * real address); summary-ness (one abstract cell per cons SITE, k=0) is a
     * spec-time/BTA property, exactly as multi-target-ness was in rung 3. */
    E_CONS,       /* a=car, b=cdr : (cons a b) -> pointer to new cell  */
    E_CAR,        /* a=ptr        : (car p)  -> read car field         */
    E_CDR,        /* a=ptr        : (cdr p)  -> read cdr field         */
    E_SETCAR,     /* a=ptr, b=val : (setcar p v) -> p.car = v          */
    E_SETCDR      /* a=ptr, b=val : (setcdr p v) -> p.cdr = v          */
} ExprKind;

typedef enum {
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD,
    OP_LT, OP_LE, OP_GT, OP_GE, OP_EQ, OP_NE,
    OP_AND, OP_OR
} BinOp;

typedef struct Expr Expr;
struct Expr {
    ExprKind kind;
    BinOp    bop;       /* E_BINOP                              */
    int64_t  ival;      /* E_INT                                */
    char    *name;      /* E_VAR/LET/SET/ANEW/AREF/ASET/CALL    */
    Expr    *a, *b, *c; /* fixed children                       */
    Expr   **kids;      /* E_DO / E_CALL variadic children      */
    int      nkids;
};

typedef struct {
    char  *name;
    char **params;
    int    nparams;
    Expr  *body;
} Func;

typedef struct {
    Func **funcs;
    int    nfuncs;
} Program;

/* ---- parser ------------------------------------------------------------- */
Program *parse_program(const char *src);

/* ---- printer (re-emit residual as CMsub source) ------------------------- */
char *print_program_str(Program *p);   /* malloc'd, caller frees */

/* ---- interpreter -------------------------------------------------------- */
typedef struct {
    int64_t *vals;
    int      n, cap;
} Trace;

typedef struct {
    int64_t ret;
    Trace   trace;
    bool    timed_out;   /* step budget exhausted */
    long    steps;       /* eval() invocations: a proxy for run cost */
} RunResult;

RunResult interp_program(Program *p, const int64_t *args, int nargs,
                         long step_budget);

/* ---- specializer (mix) -------------------------------------------------- */
typedef struct {
    const char *name;
    int64_t     val;
} Binding;

Program *mix(Program *p, const Binding *binds, int nbinds, int unfold_budget);

/* ---- node counting (for the measurement of interpretive overhead) ------- */
long program_node_count(Program *p);

/* ---- free --------------------------------------------------------------- */
void free_program(Program *p);

#endif
