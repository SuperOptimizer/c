/* cmpe_parse.c — CMsub s-expression reader -> AST, printer, node-count, free. */
#include "cmpe.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* ---- fatal diagnostic --------------------------------------------------- */
static _Noreturn void die(const char *msg) {
    fprintf(stderr, "cmpe: parse error: %s\n", msg);
    exit(2);
}

/* ---- allocation helpers ------------------------------------------------- */
static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) die("out of memory");
    return p;
}
static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *r = xmalloc(n);
    memcpy(r, s, n);
    return r;
}
static Expr *new_expr(ExprKind k) {
    Expr *e = xmalloc(sizeof *e);
    memset(e, 0, sizeof *e);
    e->kind = k;
    return e;
}

/* ---- tokenizer ---------------------------------------------------------- */
typedef struct {
    const char *p;
} Lex;

static void skip_ws(Lex *l) {
    for (;;) {
        while (*l->p && isspace((unsigned char)*l->p)) l->p++;
        if (*l->p == ';') {                 /* line comment */
            while (*l->p && *l->p != '\n') l->p++;
            continue;
        }
        break;
    }
}

/* token kinds: '(' ')' or an atom (returned in buf) or end '\0'. */
static char peek_tok(Lex *l) {
    skip_ws(l);
    return *l->p;
}

/* read one atom token into buf (NUL-terminated). caller guarantees not paren. */
static void read_atom(Lex *l, char *buf, size_t cap) {
    skip_ws(l);
    size_t i = 0;
    while (*l->p && !isspace((unsigned char)*l->p) &&
           *l->p != '(' && *l->p != ')' && *l->p != ';') {
        if (i + 1 >= cap) die("atom too long");
        buf[i++] = *l->p++;
    }
    buf[i] = '\0';
    if (i == 0) die("expected atom");
}

static bool is_int_atom(const char *s) {
    if (*s == '-') s++;
    if (!*s) return false;
    for (const char *q = s; *q; q++)
        if (!isdigit((unsigned char)*q)) return false;
    return true;
}

/* ---- binop table -------------------------------------------------------- */
static bool parse_binop(const char *s, BinOp *out) {
    static const struct { const char *s; BinOp op; } tbl[] = {
        {"+",OP_ADD},{"-",OP_SUB},{"*",OP_MUL},{"/",OP_DIV},{"%",OP_MOD},
        {"<",OP_LT},{"<=",OP_LE},{">",OP_GT},{">=",OP_GE},
        {"==",OP_EQ},{"!=",OP_NE},{"&",OP_AND},{"|",OP_OR},
    };
    for (size_t i = 0; i < sizeof tbl / sizeof tbl[0]; i++)
        if (strcmp(s, tbl[i].s) == 0) { *out = tbl[i].op; return true; }
    return false;
}

/* ---- expression parser -------------------------------------------------- */
static Expr *parse_expr(Lex *l);

static void expect_open(Lex *l) {
    if (peek_tok(l) != '(') die("expected '('");
    l->p++;
}
static void expect_close(Lex *l) {
    if (peek_tok(l) != ')') die("expected ')'");
    l->p++;
}

/* parse a name atom (must not be int / paren). */
static char *parse_name(Lex *l) {
    char buf[256];
    read_atom(l, buf, sizeof buf);
    if (is_int_atom(buf)) die("expected name, got integer");
    return xstrdup(buf);
}

/* parse a STATIC integer literal (a struct field count / field index — always a
 * compile-time constant, never a computed value: that is what makes structs
 * easier than arrays — there is no dynamic-index case). */
static int64_t parse_static_lit(Lex *l) {
    char buf[256];
    read_atom(l, buf, sizeof buf);
    if (!is_int_atom(buf)) die("expected a static integer literal (struct field)");
    return (int64_t)strtoll(buf, NULL, 10);
}

static Expr *parse_list(Lex *l) {
    /* at '(' ; dispatch on head atom. */
    expect_open(l);
    char head[256];
    char c = peek_tok(l);
    if (c == '(' || c == ')' || c == '\0') die("expected operator after '('");
    read_atom(l, head, sizeof head);

    BinOp bop;
    if (parse_binop(head, &bop)) {
        Expr *e = new_expr(E_BINOP);
        e->bop = bop;
        e->a = parse_expr(l);
        e->b = parse_expr(l);
        expect_close(l);
        return e;
    }
    if (strcmp(head, "if") == 0) {
        Expr *e = new_expr(E_IF);
        e->a = parse_expr(l);
        e->b = parse_expr(l);
        e->c = parse_expr(l);
        expect_close(l);
        return e;
    }
    if (strcmp(head, "let") == 0) {
        Expr *e = new_expr(E_LET);
        expect_open(l);
        e->name = parse_name(l);
        e->a = parse_expr(l);          /* init */
        expect_close(l);
        e->b = parse_expr(l);          /* body */
        expect_close(l);
        return e;
    }
    if (strcmp(head, "do") == 0) {
        Expr *e = new_expr(E_DO);
        int cap = 4;
        e->kids = xmalloc(sizeof(Expr *) * (size_t)cap);
        while (peek_tok(l) != ')') {
            if (e->nkids == cap) {
                cap *= 2;
                e->kids = realloc(e->kids, sizeof(Expr *) * (size_t)cap);
                if (!e->kids) die("oom");
            }
            e->kids[e->nkids++] = parse_expr(l);
        }
        if (e->nkids == 0) die("(do) needs at least one expr");
        expect_close(l);
        return e;
    }
    if (strcmp(head, "while") == 0) {
        Expr *e = new_expr(E_WHILE);
        e->a = parse_expr(l);
        e->b = parse_expr(l);
        expect_close(l);
        return e;
    }
    if (strcmp(head, "set") == 0) {
        Expr *e = new_expr(E_SET);
        e->name = parse_name(l);
        e->a = parse_expr(l);
        expect_close(l);
        return e;
    }
    if (strcmp(head, "anew") == 0) {
        Expr *e = new_expr(E_ANEW);
        e->name = parse_name(l);
        e->a = parse_expr(l);          /* len  */
        e->b = parse_expr(l);          /* init */
        expect_close(l);
        return e;
    }
    if (strcmp(head, "aref") == 0) {
        Expr *e = new_expr(E_AREF);
        e->name = parse_name(l);
        e->a = parse_expr(l);          /* idx */
        expect_close(l);
        return e;
    }
    if (strcmp(head, "aset") == 0) {
        Expr *e = new_expr(E_ASET);
        e->name = parse_name(l);
        e->a = parse_expr(l);          /* idx */
        e->b = parse_expr(l);          /* val */
        expect_close(l);
        return e;
    }
    if (strcmp(head, "print") == 0) {
        Expr *e = new_expr(E_PRINT);
        e->a = parse_expr(l);
        expect_close(l);
        return e;
    }
    if (strcmp(head, "addr") == 0) {       /* (addr x) == &x : loc-id of x's cell */
        Expr *e = new_expr(E_ADDR);
        e->name = parse_name(l);
        expect_close(l);
        return e;
    }
    if (strcmp(head, "deref") == 0) {      /* (deref p) == *p : read scalar at p   */
        Expr *e = new_expr(E_DEREF);
        e->a = parse_expr(l);
        expect_close(l);
        return e;
    }
    if (strcmp(head, "setp") == 0) {       /* (setp p e) == *p = e : store thru ptr */
        Expr *e = new_expr(E_SETP);
        e->a = parse_expr(l);          /* ptr */
        e->b = parse_expr(l);          /* val */
        expect_close(l);
        return e;
    }
    if (strcmp(head, "snew") == 0) {       /* (snew s NF init) : NF static field count */
        Expr *e = new_expr(E_SNEW);
        e->name = parse_name(l);
        e->ival = parse_static_lit(l);     /* NF (static) */
        e->a = parse_expr(l);              /* init */
        expect_close(l);
        return e;
    }
    if (strcmp(head, "sget") == 0) {       /* (sget s f) : f STATIC field literal */
        Expr *e = new_expr(E_SGET);
        e->name = parse_name(l);
        e->ival = parse_static_lit(l);     /* field index (static) */
        expect_close(l);
        return e;
    }
    if (strcmp(head, "sset") == 0) {       /* (sset s f e) : f STATIC field literal */
        Expr *e = new_expr(E_SSET);
        e->name = parse_name(l);
        e->ival = parse_static_lit(l);     /* field index (static) */
        e->a = parse_expr(l);              /* val */
        expect_close(l);
        return e;
    }
    if (strcmp(head, "cons") == 0) {       /* (cons a b) : alloc 2-field cell */
        Expr *e = new_expr(E_CONS);
        e->a = parse_expr(l);              /* car */
        e->b = parse_expr(l);              /* cdr */
        expect_close(l);
        return e;
    }
    if (strcmp(head, "car") == 0) {        /* (car p) : read car field */
        Expr *e = new_expr(E_CAR);
        e->a = parse_expr(l);
        expect_close(l);
        return e;
    }
    if (strcmp(head, "cdr") == 0) {        /* (cdr p) : read cdr field */
        Expr *e = new_expr(E_CDR);
        e->a = parse_expr(l);
        expect_close(l);
        return e;
    }
    if (strcmp(head, "setcar") == 0) {     /* (setcar p v) : p.car = v */
        Expr *e = new_expr(E_SETCAR);
        e->a = parse_expr(l);          /* ptr */
        e->b = parse_expr(l);          /* val */
        expect_close(l);
        return e;
    }
    if (strcmp(head, "setcdr") == 0) {     /* (setcdr p v) : p.cdr = v */
        Expr *e = new_expr(E_SETCDR);
        e->a = parse_expr(l);          /* ptr */
        e->b = parse_expr(l);          /* val */
        expect_close(l);
        return e;
    }
    if (strcmp(head, "call") == 0) {
        Expr *e = new_expr(E_CALL);
        e->name = parse_name(l);
        int cap = 4;
        e->kids = xmalloc(sizeof(Expr *) * (size_t)cap);
        while (peek_tok(l) != ')') {
            if (e->nkids == cap) {
                cap *= 2;
                e->kids = realloc(e->kids, sizeof(Expr *) * (size_t)cap);
                if (!e->kids) die("oom");
            }
            e->kids[e->nkids++] = parse_expr(l);
        }
        expect_close(l);
        return e;
    }
    die("unknown operator in expression");
}

static Expr *parse_expr(Lex *l) {
    char c = peek_tok(l);
    if (c == '\0') die("unexpected end of input");
    if (c == ')') die("unexpected ')'");
    if (c == '(') return parse_list(l);
    /* atom: int or var */
    char buf[256];
    read_atom(l, buf, sizeof buf);
    if (is_int_atom(buf)) {
        Expr *e = new_expr(E_INT);
        e->ival = (int64_t)strtoll(buf, NULL, 10);
        return e;
    }
    Expr *e = new_expr(E_VAR);
    e->name = xstrdup(buf);
    return e;
}

/* ---- function / program ------------------------------------------------- */
static Func *parse_func(Lex *l) {
    expect_open(l);
    char head[256];
    read_atom(l, head, sizeof head);
    if (strcmp(head, "def") != 0) die("expected 'def'");
    Func *f = xmalloc(sizeof *f);
    memset(f, 0, sizeof *f);
    f->name = parse_name(l);
    expect_open(l);
    int cap = 4;
    f->params = xmalloc(sizeof(char *) * (size_t)cap);
    while (peek_tok(l) != ')') {
        if (f->nparams == cap) {
            cap *= 2;
            f->params = realloc(f->params, sizeof(char *) * (size_t)cap);
            if (!f->params) die("oom");
        }
        f->params[f->nparams++] = parse_name(l);
    }
    expect_close(l);                   /* close param list */
    f->body = parse_expr(l);
    expect_close(l);                   /* close def        */
    return f;
}

Program *parse_program(const char *src) {
    Lex l = { src };
    Program *p = xmalloc(sizeof *p);
    memset(p, 0, sizeof *p);
    int cap = 8;
    p->funcs = xmalloc(sizeof(Func *) * (size_t)cap);
    while (peek_tok(&l) != '\0') {
        if (p->nfuncs == cap) {
            cap *= 2;
            p->funcs = realloc(p->funcs, sizeof(Func *) * (size_t)cap);
            if (!p->funcs) die("oom");
        }
        p->funcs[p->nfuncs++] = parse_func(&l);
    }
    if (p->nfuncs == 0) die("empty program");
    return p;
}

/* ---- printer (re-emit as CMsub source) ---------------------------------- */
typedef struct { char *buf; size_t len, cap; } Sb;
static void sb_putc(Sb *s, char c) {
    if (s->len + 1 >= s->cap) {
        s->cap = s->cap ? s->cap * 2 : 256;
        s->buf = realloc(s->buf, s->cap);
        if (!s->buf) die("oom");
    }
    s->buf[s->len++] = c;
    s->buf[s->len] = '\0';
}
static void sb_puts(Sb *s, const char *str) {
    for (; *str; str++) sb_putc(s, *str);
}
static void sb_putl(Sb *s, int64_t v) {
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%lld", (long long)v);
    sb_puts(s, tmp);
}

static const char *op_str(BinOp op) {
    static const char *t[] = {"+","-","*","/","%","<","<=",">",">=",
                              "==","!=","&","|"};
    return t[op];
}

static void print_expr(Sb *s, Expr *e) {
    switch (e->kind) {
    case E_INT:  sb_putl(s, e->ival); break;
    case E_VAR:  sb_puts(s, e->name); break;
    case E_BINOP:
        sb_putc(s, '('); sb_puts(s, op_str(e->bop)); sb_putc(s, ' ');
        print_expr(s, e->a); sb_putc(s, ' '); print_expr(s, e->b);
        sb_putc(s, ')');
        break;
    case E_IF:
        sb_puts(s, "(if "); print_expr(s, e->a); sb_putc(s, ' ');
        print_expr(s, e->b); sb_putc(s, ' '); print_expr(s, e->c);
        sb_putc(s, ')');
        break;
    case E_LET:
        sb_puts(s, "(let ("); sb_puts(s, e->name); sb_putc(s, ' ');
        print_expr(s, e->a); sb_puts(s, ") "); print_expr(s, e->b);
        sb_putc(s, ')');
        break;
    case E_DO:
        sb_puts(s, "(do");
        for (int i = 0; i < e->nkids; i++) {
            sb_putc(s, ' '); print_expr(s, e->kids[i]);
        }
        sb_putc(s, ')');
        break;
    case E_WHILE:
        sb_puts(s, "(while "); print_expr(s, e->a); sb_putc(s, ' ');
        print_expr(s, e->b); sb_putc(s, ')');
        break;
    case E_SET:
        sb_puts(s, "(set "); sb_puts(s, e->name); sb_putc(s, ' ');
        print_expr(s, e->a); sb_putc(s, ')');
        break;
    case E_ANEW:
        sb_puts(s, "(anew "); sb_puts(s, e->name); sb_putc(s, ' ');
        print_expr(s, e->a); sb_putc(s, ' '); print_expr(s, e->b);
        sb_putc(s, ')');
        break;
    case E_AREF:
        sb_puts(s, "(aref "); sb_puts(s, e->name); sb_putc(s, ' ');
        print_expr(s, e->a); sb_putc(s, ')');
        break;
    case E_ASET:
        sb_puts(s, "(aset "); sb_puts(s, e->name); sb_putc(s, ' ');
        print_expr(s, e->a); sb_putc(s, ' '); print_expr(s, e->b);
        sb_putc(s, ')');
        break;
    case E_PRINT:
        sb_puts(s, "(print "); print_expr(s, e->a); sb_putc(s, ')');
        break;
    case E_ADDR:
        sb_puts(s, "(addr "); sb_puts(s, e->name); sb_putc(s, ')');
        break;
    case E_DEREF:
        sb_puts(s, "(deref "); print_expr(s, e->a); sb_putc(s, ')');
        break;
    case E_SETP:
        sb_puts(s, "(setp "); print_expr(s, e->a); sb_putc(s, ' ');
        print_expr(s, e->b); sb_putc(s, ')');
        break;
    case E_SNEW:
        sb_puts(s, "(snew "); sb_puts(s, e->name); sb_putc(s, ' ');
        sb_putl(s, e->ival); sb_putc(s, ' '); print_expr(s, e->a);
        sb_putc(s, ')');
        break;
    case E_SGET:
        sb_puts(s, "(sget "); sb_puts(s, e->name); sb_putc(s, ' ');
        sb_putl(s, e->ival); sb_putc(s, ')');
        break;
    case E_SSET:
        sb_puts(s, "(sset "); sb_puts(s, e->name); sb_putc(s, ' ');
        sb_putl(s, e->ival); sb_putc(s, ' '); print_expr(s, e->a);
        sb_putc(s, ')');
        break;
    case E_CONS:
        sb_puts(s, "(cons "); print_expr(s, e->a); sb_putc(s, ' ');
        print_expr(s, e->b); sb_putc(s, ')');
        break;
    case E_CAR:
        sb_puts(s, "(car "); print_expr(s, e->a); sb_putc(s, ')');
        break;
    case E_CDR:
        sb_puts(s, "(cdr "); print_expr(s, e->a); sb_putc(s, ')');
        break;
    case E_SETCAR:
        sb_puts(s, "(setcar "); print_expr(s, e->a); sb_putc(s, ' ');
        print_expr(s, e->b); sb_putc(s, ')');
        break;
    case E_SETCDR:
        sb_puts(s, "(setcdr "); print_expr(s, e->a); sb_putc(s, ' ');
        print_expr(s, e->b); sb_putc(s, ')');
        break;
    case E_CALL:
        sb_puts(s, "(call "); sb_puts(s, e->name);
        for (int i = 0; i < e->nkids; i++) {
            sb_putc(s, ' '); print_expr(s, e->kids[i]);
        }
        sb_putc(s, ')');
        break;
    }
}

char *print_program_str(Program *p) {
    Sb s = {0};
    for (int i = 0; i < p->nfuncs; i++) {
        Func *f = p->funcs[i];
        sb_puts(&s, "(def "); sb_puts(&s, f->name); sb_puts(&s, " (");
        for (int j = 0; j < f->nparams; j++) {
            if (j) sb_putc(&s, ' ');
            sb_puts(&s, f->params[j]);
        }
        sb_puts(&s, ")\n  ");
        print_expr(&s, f->body);
        sb_puts(&s, ")\n");
    }
    return s.buf ? s.buf : xstrdup("");
}

/* ---- node count --------------------------------------------------------- */
static long count_expr(Expr *e) {
    if (!e) return 0;
    long n = 1;
    n += count_expr(e->a) + count_expr(e->b) + count_expr(e->c);
    for (int i = 0; i < e->nkids; i++) n += count_expr(e->kids[i]);
    return n;
}
long program_node_count(Program *p) {
    long n = 0;
    for (int i = 0; i < p->nfuncs; i++) n += count_expr(p->funcs[i]->body);
    return n;
}

/* ---- free --------------------------------------------------------------- */
static void free_expr(Expr *e) {
    if (!e) return;
    free_expr(e->a); free_expr(e->b); free_expr(e->c);
    for (int i = 0; i < e->nkids; i++) free_expr(e->kids[i]);
    free(e->kids);
    free(e->name);
    free(e);
}
void free_program(Program *p) {
    if (!p) return;
    for (int i = 0; i < p->nfuncs; i++) {
        Func *f = p->funcs[i];
        free_expr(f->body);
        for (int j = 0; j < f->nparams; j++) free(f->params[j]);
        free(f->params);
        free(f->name);
        free(f);
    }
    free(p->funcs);
    free(p);
}
