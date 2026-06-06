/* cmpe_encode.c — Program -> flat int-array encoding (see docs/pe/ENCODING.md). */
#include "cmpe_encode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static _Noreturn void en_die(const char *m){ fprintf(stderr,"cmpe: encode error: %s\n",m); exit(6); }
static void *xe(size_t n){ void*p=malloc(n?n:1); if(!p) en_die("oom"); return p; }

/* ---- a growable int buffer for the encoded array ------------------------ */
typedef struct { int64_t *v; int n, cap; } IBuf;
static int ib_put(IBuf *b, int64_t x){
    if (b->n==b->cap){ b->cap=b->cap?b->cap*2:256; b->v=realloc(b->v,sizeof(int64_t)*(size_t)b->cap); if(!b->v) en_die("oom"); }
    int at=b->n; b->v[b->n++]=x; return at;
}
static void ib_set(IBuf *b, int at, int64_t x){ b->v[at]=x; }

/* ---- name/function interning ------------------------------------------- */
typedef struct { char **v; int n, cap; } SymTab;
static int intern(SymTab *t, const char *s){
    for (int i=0;i<t->n;i++) if (strcmp(t->v[i],s)==0) return i;
    if (t->n==t->cap){ t->cap=t->cap?t->cap*2:16; t->v=realloc(t->v,sizeof(char*)*(size_t)t->cap); if(!t->v) en_die("oom"); }
    size_t L=strlen(s)+1; char *d=xe(L); memcpy(d,s,L);
    t->v[t->n]=d; return t->n++;
}

typedef struct {
    IBuf    *buf;
    SymTab  *names;   /* variable + param names */
    SymTab  *funcs;   /* function names */
    Program *prog;
} EncCtx;

static int func_id(EncCtx *c, const char *name){
    for (int i=0;i<c->funcs->n;i++) if (strcmp(c->funcs->v[i],name)==0) return i;
    en_die("call of unknown function in encode");
}

/* Encoding strategy: emit the node header slots with placeholder child-offsets,
 * then recursively emit each child (which appends to the buffer), capturing the
 * child's offset, then patch the placeholder slot. */
static int enc(EncCtx *c, Expr *e);
static int enc_child_slot(EncCtx *c, int slot, Expr *child){
    int off = enc(c, child);
    ib_set(c->buf, slot, off);
    return off;
}

static int enc(EncCtx *c, Expr *e){
    IBuf *b=c->buf;
    switch (e->kind){
    case E_INT: { int o=ib_put(b,T_INT); ib_put(b,e->ival); return o; }
    case E_VAR: { int o=ib_put(b,T_VAR); ib_put(b,intern(c->names,e->name)); return o; }
    case E_BINOP: {
        int o=ib_put(b,T_BINOP); ib_put(b,(int64_t)e->bop);
        int sa=ib_put(b,0), sb=ib_put(b,0);
        enc_child_slot(c,sa,e->a); enc_child_slot(c,sb,e->b); return o;
    }
    case E_IF: {
        int o=ib_put(b,T_IF);
        int sc=ib_put(b,0), st=ib_put(b,0), se=ib_put(b,0);
        enc_child_slot(c,sc,e->a); enc_child_slot(c,st,e->b); enc_child_slot(c,se,e->c); return o;
    }
    case E_LET: {
        int o=ib_put(b,T_LET); ib_put(b,intern(c->names,e->name));
        int si=ib_put(b,0), sbb=ib_put(b,0);
        enc_child_slot(c,si,e->a); enc_child_slot(c,sbb,e->b); return o;
    }
    case E_DO: {
        int o=ib_put(b,T_DO); ib_put(b,e->nkids);
        int *slots=xe(sizeof(int)*(size_t)(e->nkids?e->nkids:1));
        for (int i=0;i<e->nkids;i++) slots[i]=ib_put(b,0);
        for (int i=0;i<e->nkids;i++) enc_child_slot(c,slots[i],e->kids[i]);
        free(slots); return o;
    }
    case E_WHILE: {
        int o=ib_put(b,T_WHILE);
        int sc=ib_put(b,0), sbb=ib_put(b,0);
        enc_child_slot(c,sc,e->a); enc_child_slot(c,sbb,e->b); return o;
    }
    case E_SET: {
        int o=ib_put(b,T_SET); ib_put(b,intern(c->names,e->name));
        int sv=ib_put(b,0); enc_child_slot(c,sv,e->a); return o;
    }
    case E_ANEW: {
        int o=ib_put(b,T_ANEW); ib_put(b,intern(c->names,e->name));
        int sl=ib_put(b,0), si=ib_put(b,0);
        enc_child_slot(c,sl,e->a); enc_child_slot(c,si,e->b); return o;
    }
    case E_AREF: {
        int o=ib_put(b,T_AREF); ib_put(b,intern(c->names,e->name));
        int si=ib_put(b,0); enc_child_slot(c,si,e->a); return o;
    }
    case E_ASET: {
        int o=ib_put(b,T_ASET); ib_put(b,intern(c->names,e->name));
        int si=ib_put(b,0), sv=ib_put(b,0);
        enc_child_slot(c,si,e->a); enc_child_slot(c,sv,e->b); return o;
    }
    case E_PRINT: {
        int o=ib_put(b,T_PRINT); int sv=ib_put(b,0); enc_child_slot(c,sv,e->a); return o;
    }
    case E_ADDR: {     /* [13, nameid] : the loc-id of x's cell is STATIC structure */
        int o=ib_put(b,T_ADDR); ib_put(b,intern(c->names,e->name)); return o;
    }
    case E_DEREF: {    /* [14, ptroff] */
        int o=ib_put(b,T_DEREF); int sp=ib_put(b,0); enc_child_slot(c,sp,e->a); return o;
    }
    case E_SETP: {     /* [15, ptroff, valoff] */
        int o=ib_put(b,T_SETP);
        int sp=ib_put(b,0), sv=ib_put(b,0);
        enc_child_slot(c,sp,e->a); enc_child_slot(c,sv,e->b); return o;
    }
    case E_SNEW: {     /* [16, nameid, NF, initoff] : NF is STATIC structure */
        int o=ib_put(b,T_SNEW); ib_put(b,intern(c->names,e->name)); ib_put(b,e->ival);
        int si=ib_put(b,0); enc_child_slot(c,si,e->a); return o;
    }
    case E_SGET: {     /* [17, nameid, f] : f is a STATIC field literal */
        int o=ib_put(b,T_SGET); ib_put(b,intern(c->names,e->name)); ib_put(b,e->ival); return o;
    }
    case E_SSET: {     /* [18, nameid, f, valoff] : f STATIC, val child */
        int o=ib_put(b,T_SSET); ib_put(b,intern(c->names,e->name)); ib_put(b,e->ival);
        int sv=ib_put(b,0); enc_child_slot(c,sv,e->a); return o;
    }
    case E_CONS: {     /* [19, caroff, cdroff] : alloc 2-field cell at a site */
        int o=ib_put(b,T_CONS);
        int sa=ib_put(b,0), sd=ib_put(b,0);
        enc_child_slot(c,sa,e->a); enc_child_slot(c,sd,e->b); return o;
    }
    case E_CAR: {      /* [20, ptroff] : summary read residualizes */
        int o=ib_put(b,T_CAR); int sp=ib_put(b,0); enc_child_slot(c,sp,e->a); return o;
    }
    case E_CDR: {      /* [21, ptroff] */
        int o=ib_put(b,T_CDR); int sp=ib_put(b,0); enc_child_slot(c,sp,e->a); return o;
    }
    case E_SETCAR: {   /* [22, ptroff, valoff] : weak update */
        int o=ib_put(b,T_SETCAR);
        int sp=ib_put(b,0), sv=ib_put(b,0);
        enc_child_slot(c,sp,e->a); enc_child_slot(c,sv,e->b); return o;
    }
    case E_SETCDR: {   /* [23, ptroff, valoff] : weak update */
        int o=ib_put(b,T_SETCDR);
        int sp=ib_put(b,0), sv=ib_put(b,0);
        enc_child_slot(c,sp,e->a); enc_child_slot(c,sv,e->b); return o;
    }
    case E_CALL: {
        int o=ib_put(b,T_CALL); ib_put(b,func_id(c,e->name)); ib_put(b,e->nkids);
        int *slots=xe(sizeof(int)*(size_t)(e->nkids?e->nkids:1));
        for (int i=0;i<e->nkids;i++) slots[i]=ib_put(b,0);
        for (int i=0;i<e->nkids;i++) enc_child_slot(c,slots[i],e->kids[i]);
        free(slots); return o;
    }
    }
    en_die("enc: bad kind");
}

Encoded *encode_program(Program *p){
    IBuf buf; memset(&buf,0,sizeof buf);
    SymTab names; memset(&names,0,sizeof names);
    SymTab funcs; memset(&funcs,0,sizeof funcs);

    /* function ids in source order; entry = main */
    for (int i=0;i<p->nfuncs;i++) intern(&funcs, p->funcs[i]->name);
    int entry=-1;
    for (int i=0;i<funcs.n;i++) if (strcmp(funcs.v[i],"main")==0) entry=i;
    if (entry<0) en_die("no main");

    /* reserve header + function table; node area follows. */
    ib_put(&buf, p->nfuncs);   /* [0] NFUNCS */
    ib_put(&buf, entry);       /* [1] ENTRY  */
    int ftbl = buf.n;          /* = ENC_FUNC_BASE */
    for (int i=0;i<p->nfuncs;i++)
        for (int k=0;k<ENC_FW;k++) ib_put(&buf,0);

    EncCtx c = { &buf, &names, &funcs, p };

    /* pre-intern params (so their ids exist) and encode bodies */
    for (int fid=0; fid<p->nfuncs; fid++){
        Func *f=p->funcs[fid];
        if (f->nparams > ENC_MAXP) en_die("too many params (raise ENC_MAXP)");
        int base = ftbl + fid*ENC_FW;
        ib_set(&buf, base+0, f->nparams);
        for (int k=0;k<f->nparams;k++)
            ib_set(&buf, base+2+k, intern(&names, f->params[k]));
        int bodyoff = enc(&c, f->body);
        ib_set(&buf, base+1, bodyoff);
    }

    Encoded *e = xe(sizeof *e);
    e->data=buf.v; e->n=buf.n; e->nfuncs=p->nfuncs; e->entry_fid=entry;
    e->nids=names.n; e->names=names.v; e->nnames=names.n;
    /* funcs table strings not retained (ids are positional) */
    for (int i=0;i<funcs.n;i++) free(funcs.v[i]); free(funcs.v);
    return e;
}

void free_encoded(Encoded *e){
    if (!e) return;
    free(e->data);
    for (int i=0;i<e->nnames;i++) free(e->names[i]);
    free(e->names);
    free(e);
}

/* ---- prelude emitter ---------------------------------------------------- */
typedef struct { char *b; size_t n, cap; } SB;
static void sb_s(SB *s, const char *t){
    size_t L=strlen(t);
    if (s->n+L+1>s->cap){ while(s->n+L+1>s->cap) s->cap=s->cap?s->cap*2:1024;
        s->b=realloc(s->b,s->cap); if(!s->b) en_die("oom"); }
    memcpy(s->b+s->n,t,L); s->n+=L; s->b[s->n]='\0';
}
static void sb_i(SB *s, int64_t v){ char t[32]; snprintf(t,sizeof t,"%lld",(long long)v); sb_s(s,t); }

char *emit_prog_prelude(const Encoded *e, const char *arrname){
    SB s; memset(&s,0,sizeof s); sb_s(&s,"");
    sb_s(&s,"(anew "); sb_s(&s,arrname); sb_s(&s," "); sb_i(&s,e->n); sb_s(&s," 0)\n");
    for (int i=0;i<e->n;i++){
        if (e->data[i]==0) continue;   /* already zero from anew init */
        sb_s(&s,"(aset "); sb_s(&s,arrname); sb_s(&s," "); sb_i(&s,i);
        sb_s(&s," "); sb_i(&s,e->data[i]); sb_s(&s,")\n");
    }
    return s.b ? s.b : (char*)xe(1);
}
