/* cmpe_cogen_ts.c — THE LITERAL 3RD FUTAMURA PROJECTION via THE TRICK +
 * ARITY RAISING (mix_ts.cm).
 *
 * mix_sl.cm self-applies to a COMPILER (2nd projection, GATE B in cmpe_cogen.c)
 * but the LITERAL mix(mix,mix) blows up: with the subject `prog` DYNAMIC the
 * monovariant BTA marks the whole prog array D, so tag=(aref prog off) is D and
 * the dispatch residualizes (the universal-encoding blowup).
 *
 * mix_ts.cm applies THE TRICK (Danvy/Malmkjaer/Palsberg) + ARITY RAISING
 * (Romanenko/Unmix): it SPLITS the subject array into
 *    prog  — STATIC program STRUCTURE (tags 0..12, child offsets, ids, ...)
 *    pval  — DYNAMIC leaf INT VALUES (the subject's data)
 * so the finite node-tag set is bounded static variation: the dispatch stays
 * STATIC (cnode/cst/sp STATIC) even when the subject's VALUES are dynamic. The
 * leaf values flow only into the value stack `vval` (D), never into control.
 *
 * GATES:
 *   TS-A : mix_ts.cm correctness — interpreted mix_ts (prog+pval+sv concrete)
 *          produces a residual whose [[.]] == [[S]](sv, d) AND == the C
 *          reference mix specialization. (The split must not change semantics.)
 *   TS-3 : the LITERAL 3rd projection. cogen = mix_offline(mix_ts,
 *          {prog=S STATIC structure, pval=DYNAMIC, sv=DYNAMIC}). Gate:
 *            (1) cogen LANDS finite + DISPATCH-FREE (no prog/cnode/cst/while in
 *                the residual) — the blowup is GONE; report node counts; AND
 *            (2) cogen is CORRECT: running cogen on concrete (pval-shift, sv)
 *                reproduces a residual equal to [[S]](sv, d) over a corpus, i.e.
 *                cogen extensionally == the 2nd-projection comp.
 *
 * CORRECTNESS IS ABSOLUTE: the host mix_offline + interp are the ORACLE.
 */
#include "cmpe_bta.h"
#include "cmpe_encode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---------- string utilities --------------------------------------------- */
static char *slurp(const char *path){
    FILE *f=fopen(path,"rb"); if(!f){ fprintf(stderr,"cannot open %s\n",path); exit(7);}
    fseek(f,0,SEEK_END); long n=ftell(f); fseek(f,0,SEEK_SET);
    char *b=malloc((size_t)n+1); size_t r=fread(b,1,(size_t)n,f); b[r]='\0'; fclose(f); return b;
}
static char *replace_all(const char *s, const char *pat, const char *rep){
    size_t lp=strlen(pat), lr=strlen(rep), cap=strlen(s)+1, n=0;
    char *out=malloc(cap);
    for (const char *q=s; *q; ){
        if (strncmp(q,pat,lp)==0){
            if (n+lr+1>cap){ while(n+lr+1>cap) cap*=2; out=realloc(out,cap);}
            memcpy(out+n,rep,lr); n+=lr; q+=lp;
        } else { if (n+2>cap){ cap*=2; out=realloc(out,cap);} out[n++]=*q++; }
    }
    out[n]='\0'; return out;
}
typedef struct { char *b; size_t n, cap; } SB;
static void sbs(SB *s,const char *t){ size_t L=strlen(t);
    if(s->n+L+1>s->cap){ while(s->n+L+1>s->cap) s->cap=s->cap?s->cap*2:1024; s->b=realloc(s->b,s->cap);}
    memcpy(s->b+s->n,t,L); s->n+=L; s->b[s->n]='\0'; }
static void sbi(SB *s,int64_t v){ char t[32]; snprintf(t,sizeof t,"%lld",(long long)v); sbs(s,t); }
static char *dupz(const char *s){ size_t L=strlen(s)+1; char *r=malloc(L); memcpy(r,s,L); return r; }

static bool traces_eq(const Trace *a, const Trace *b){
    if (a->n!=b->n) return false;
    for (int i=0;i<a->n;i++) if (a->vals[i]!=b->vals[i]) return false;
    return true;
}

/* ---- residual-stream decoder (shared shape with cmpe_cogen.c) ----------- */
static Expr *mk_e(ExprKind k){ Expr *e=calloc(1,sizeof *e); e->kind=k; return e; }
static char *id_name(const Encoded *e, int id){
    if (id>=0 && id<e->nnames){ size_t L=strlen(e->names[id])+1; char *r=malloc(L); memcpy(r,e->names[id],L); return r; }
    char b[32]; snprintf(b,sizeof b,"_v%d",id); size_t L=strlen(b)+1; char *r=malloc(L); memcpy(r,b,L); return r;
}
static Expr *decode_expr(const int64_t *out, int64_t o, const Encoded *e){
    int64_t tag=out[o];
    switch (tag){
    case 0: { Expr *x=mk_e(E_INT); x->ival=out[o+1]; return x; }
    case 1: { Expr *x=mk_e(E_VAR); x->name=id_name(e,(int)out[o+1]); return x; }
    case 2: { Expr *x=mk_e(E_BINOP); x->bop=(BinOp)out[o+1];
              x->a=decode_expr(out,out[o+2],e); x->b=decode_expr(out,out[o+3],e); return x; }
    case 3: { Expr *x=mk_e(E_IF); x->a=decode_expr(out,out[o+1],e);
              x->b=decode_expr(out,out[o+2],e); x->c=decode_expr(out,out[o+3],e); return x; }
    case 5: { Expr *x=mk_e(E_DO); int nk=(int)out[o+1];
              x->nkids=nk; x->kids=malloc(sizeof(Expr*)*(size_t)(nk?nk:1));
              for (int i=0;i<nk;i++) x->kids[i]=decode_expr(out,out[o+2+i],e); return x; }
    case 7: { Expr *x=mk_e(E_SET); x->name=id_name(e,(int)out[o+1]);
              x->a=decode_expr(out,out[o+2],e); return x; }
    case 11:{ Expr *x=mk_e(E_PRINT); x->a=decode_expr(out,out[o+1],e); return x; }
    default: fprintf(stderr,"decode: bad residual tag %lld\n",(long long)tag); exit(8);
    }
}
static Program *assemble_residual(const int64_t *trace, int tn, const Encoded *e,
                                  Program *subject, const char *static_name){
    if (tn<3){ fprintf(stderr,"short residual stream\n"); exit(9); }
    int64_t opc=trace[0], rs=trace[1], rv=trace[2];
    const int64_t *out=&trace[3];
    if (tn-3 < opc){ fprintf(stderr,"residual stream truncated\n"); exit(9); }
    Expr *body;
    if (rs){ body=mk_e(E_INT); body->ival=rv; }
    else    body=decode_expr(out,rv,e);
    Func *mainf=NULL; for(int i=0;i<subject->nfuncs;i++) if(!strcmp(subject->funcs[i]->name,"main")) mainf=subject->funcs[i];
    Func *rf=calloc(1,sizeof *rf); rf->name=dupz("main");
    rf->params=malloc(sizeof(char*)*(size_t)(mainf->nparams?mainf->nparams:1));
    int npd=0;
    for(int i=0;i<mainf->nparams;i++)
        if(strcmp(mainf->params[i],static_name)!=0) rf->params[npd++]=dupz(mainf->params[i]);
    rf->nparams=npd; rf->body=body;
    Program *res=calloc(1,sizeof *res);
    res->funcs=malloc(sizeof(Func*)); res->funcs[0]=rf; res->nfuncs=1;
    return res;
}

/* ---- leaf-value mask: slot i is a leaf INT payload (prog[o+1] where
 * prog[o]==T_INT). Same structural walk the decoder uses. ----------------- */
static void mark_leaf(const Encoded *e, char *isv){
    int base=ENC_FUNC_BASE;
    int *work=malloc(sizeof(int)*(size_t)(e->n+1)); int wn=0;
    for(int f=0; f<e->nfuncs; f++) work[wn++]=(int)e->data[base+f*ENC_FW+1];
    char *seen=calloc((size_t)e->n,1);
    while(wn){
        int o=work[--wn];
        if(o<0||o>=e->n||seen[o]) continue; seen[o]=1;
        int64_t tag=e->data[o];
        switch(tag){
        case T_INT: isv[o+1]=1; break;
        case T_VAR: break;
        case T_BINOP: work[wn++]=(int)e->data[o+2]; work[wn++]=(int)e->data[o+3]; break;
        case T_IF: work[wn++]=(int)e->data[o+1]; work[wn++]=(int)e->data[o+2]; work[wn++]=(int)e->data[o+3]; break;
        case T_LET: work[wn++]=(int)e->data[o+2]; work[wn++]=(int)e->data[o+3]; break;
        case T_DO: { int nk=(int)e->data[o+1]; for(int i=0;i<nk;i++) work[wn++]=(int)e->data[o+2+i]; break; }
        case T_WHILE: work[wn++]=(int)e->data[o+1]; work[wn++]=(int)e->data[o+2]; break;
        case T_SET: work[wn++]=(int)e->data[o+2]; break;
        case T_ANEW: work[wn++]=(int)e->data[o+2]; work[wn++]=(int)e->data[o+3]; break;
        case T_AREF: work[wn++]=(int)e->data[o+2]; break;
        case T_ASET: work[wn++]=(int)e->data[o+2]; work[wn++]=(int)e->data[o+3]; break;
        case T_PRINT: work[wn++]=(int)e->data[o+1]; break;
        case T_CALL: { int nk=(int)e->data[o+2]; for(int i=0;i<nk;i++) work[wn++]=(int)e->data[o+3+i]; break; }
        default: break;
        }
    }
    free(work); free(seen);
}

/* ---- template builders for mix_ts (PROG static, PVAL slot) --------------- */
static char *senv_fixed(const Encoded *e, const char *sname, int64_t v, int nids){
    int sid=-1; for(int i=0;i<e->nnames;i++) if(!strcmp(e->names[i],sname)) sid=i;
    SB s={0}; sbs(&s,"(anew sstat "); sbi(&s,nids); sbs(&s," 0)\n");
    sbs(&s,"(anew sv "); sbi(&s,nids); sbs(&s," 0)\n");
    if(sid>=0){ sbs(&s,"(aset sstat "); sbi(&s,sid); sbs(&s," 1)\n");
                sbs(&s,"(aset sv "); sbi(&s,sid); sbs(&s," "); sbi(&s,v); sbs(&s,")\n"); }
    return s.b?s.b:dupz("");
}
static char *senv_dyn(const Encoded *e, const char *sname, int nids){
    int sid=-1; for(int i=0;i<e->nnames;i++) if(!strcmp(e->names[i],sname)) sid=i;
    SB s={0}; sbs(&s,"(anew sstat "); sbi(&s,nids); sbs(&s," 0)\n");
    sbs(&s,"(anew sv "); sbi(&s,nids); sbs(&s," 0)\n");
    if(sid>=0){ sbs(&s,"(aset sstat "); sbi(&s,sid); sbs(&s," 1)\n");
                sbs(&s,"(aset sv "); sbi(&s,sid); sbs(&s," a0)\n"); }
    return s.b?s.b:dupz("");
}
/* PVAL prelude: leaf slots get the TRUE leaf value PLUS a dynamic shift `dyn`
 * (a string like "0" for the fixed/oracle case, "a1" for the dynamic case). */
static char *pval_prelude(const Encoded *e, const char *dyn){
    char *isv=calloc((size_t)e->n,1); mark_leaf(e,isv);
    SB s={0}; sbs(&s,"(anew pval "); sbi(&s,e->n); sbs(&s," 0)\n");
    for(int i=0;i<e->n;i++) if(isv[i]){
        sbs(&s,"(aset pval "); sbi(&s,i); sbs(&s," (+ "); sbs(&s,dyn); sbs(&s," "); sbi(&s,e->data[i]); sbs(&s,"))\n");
    }
    free(isv);
    return s.b?s.b:dupz("");
}
static char *build_mix_ts(const char *tmpl, const Encoded *e, const char *pval,
                          const char *senv, int nids, int outsz, int stk){
    char *prelude=emit_prog_prelude(e,"prog");
    char nb[32],ob[32],sb[32],fwb[32];
    snprintf(nb,sizeof nb,"%d",nids); snprintf(ob,sizeof ob,"%d",outsz);
    snprintf(sb,sizeof sb,"%d",stk);  snprintf(fwb,sizeof fwb,"%d",ENC_FW);
    char *s1=replace_all(tmpl,"@PROG@",prelude);
    char *sp=replace_all(s1,"@PVAL@",pval);
    char *s2=replace_all(sp,"@SENV@",senv);
    char *s3=replace_all(s2,"NIDS",nb); char *s4=replace_all(s3,"OUTSZ",ob);
    char *s5=replace_all(s4,"STK",sb);  char *s6=replace_all(s5,"FW",fwb);
    free(prelude); free(s1); free(sp); free(s2); free(s3); free(s4); free(s5);
    return s6;
}

/* ======================================================================== */
/* corpus — straight-line subjects, NOW INCLUDING INT LITERALS (the leaf     */
/* values that the arity-raising split makes dynamic).                       */
/* ======================================================================== */
typedef struct { const char *name; const char *src; const char *stat; int ndyn; } SLCase;
static const SLCase corpus[] = {
  { "sfold",  "(def main (x k) (+ (* k k) x))",                         "k", 1 },
  { "saffine","(def main (x k) (+ (* k x) k))",                         "k", 1 },
  { "slit",   "(def main (x k) (+ (* k 10) (+ x 7)))",                  "k", 1 },
  { "slet",   "(def main (x k) (let (t (* k 3)) (+ t (+ x k))))",       "k", 1 },
  { "sprint", "(def main (x k) (do (print (* k 10)) (+ x (+ k 1))))",   "k", 1 },
  { "sbig",   "(def main (x k) (+ (* (+ k 1) (+ k 2)) (* x k)))",       "k", 1 },
};
#define NC ((int)(sizeof corpus/sizeof corpus[0]))
static const int64_t edges[] = {0,1,-1,2,-2,3,5,7,-5,9,11,4,8,6,-3,10};
#define NED ((int)(sizeof edges/sizeof edges[0]))
static const int64_t svals[] = {0,1,2,3,5,-1,-2,7,4};
#define NSV ((int)(sizeof svals/sizeof svals[0]))
static int g_outsz=4096, g_stk=1024;

/* run interpreted mix_ts with sv FIXED to v and pval leaves shifted by `shift`
 * (shift = the dynamic-leaf perturbation; 0 = the true encoding). Decode the
 * residual the run emits. */
static Program *run_mixts(const char *tmpl, Program *S, Encoded *e,
                          const char *sname, int64_t v, int64_t shift){
    int nids=e->nids<1?1:e->nids;
    char *senv=senv_fixed(e,sname,v,nids);
    char shbuf[32]; snprintf(shbuf,sizeof shbuf,"%lld",(long long)shift);
    char *pval=pval_prelude(e,shbuf);
    char *mP=build_mix_ts(tmpl,e,pval,senv,nids,g_outsz,g_stk);
    Program *mix_ts=parse_program(mP);
    int64_t z[4]={0,0,0,0};
    RunResult r=interp_program(mix_ts,z,4,200000000L);
    if(r.timed_out){ fprintf(stderr,"mix_ts.cm timed out\n"); exit(9); }
    Program *res=assemble_residual(r.trace.vals,r.trace.n,e,S,sname);
    free(r.trace.vals); free_program(mix_ts); free(mP); free(senv); free(pval);
    return res;
}

/* The AST-walk DISPATCH markers — the universal-encoding interpreter loop. NOTE:
 * `pval` is the ARITY-RAISED dynamic VALUE array (the analog of vval), NOT
 * dispatch — a residual `(aref pval i)` is the legitimate compiled read of a
 * dynamic subject leaf value, exactly what must survive. The dispatch is GONE
 * iff none of the control machinery (the prog structure walk, the cnode/cst
 * control stacks, the dispatch `while`, the `tag`/`off` cursors) remains. */
static bool has_walk_dispatch(Program *p){
    char *s=print_program_str(p);
    bool d = strstr(s,"prog")!=NULL || strstr(s,"cnode")!=NULL ||
             strstr(s,"cst")!=NULL  || strstr(s,"while")!=NULL ||
             strstr(s," tag")!=NULL || strstr(s," off")!=NULL;
    free(s);
    return d;
}

/* ======================================================================== */
/* GATE TS-A — mix_ts.cm correctness (the split preserves semantics).        */
/*   For the ORACLE we set the pval shift to 0 (true encoding); the residual  */
/*   must equal [[S]](sv,d) AND the C reference mix specialization.           */
/* ======================================================================== */
static bool gateTSA(const char *tmpl){
    int pass=0;
    printf("GATE TS-A — mix_ts.cm correctness (arity-raised split == reference)\n");
    printf("--------------------------------------------------------------------\n");
    for(int ci=0;ci<NC;ci++){
        const SLCase *c=&corpus[ci];
        Program *S=parse_program(c->src);
        Encoded *e=encode_program(S);
        Func *mf=NULL; for(int i=0;i<S->nfuncs;i++) if(!strcmp(S->funcs[i]->name,"main")) mf=S->funcs[i];
        bool ok=true;
        for(int si=0; si<NSV && ok; si++){
            int64_t v=svals[si];
            Program *res=run_mixts(tmpl,S,e,c->stat,v,0);
            Binding b={c->stat,v}; Program *cref=mix(S,&b,1,0);
            for(int vi=0; vi<NED && ok; vi++){
                int64_t dyn[4]; for(int k=0;k<c->ndyn;k++) dyn[k]=edges[(vi+k)%NED];
                int64_t full[8]; int di=0;
                for(int i=0;i<mf->nparams;i++)
                    full[i]= (!strcmp(mf->params[i],c->stat))? v : dyn[di++];
                RunResult ro=interp_program(S,full,mf->nparams,50000000L);
                if(ro.timed_out){ free(ro.trace.vals); continue; }
                RunResult rr=interp_program(res,dyn,c->ndyn,50000000L);
                RunResult rc=interp_program(cref,dyn,c->ndyn,50000000L);
                if(ro.ret!=rr.ret || !traces_eq(&ro.trace,&rr.trace) ||
                   rr.ret!=rc.ret || !traces_eq(&rr.trace,&rc.trace)){
                    printf("  [FAIL] %-8s v=%lld dyn0=%lld  S=%lld mix_ts=%lld cref=%lld\n",
                           c->name,(long long)v,(long long)dyn[0],
                           (long long)ro.ret,(long long)rr.ret,(long long)rc.ret);
                    ok=false;
                }
                free(ro.trace.vals); free(rr.trace.vals); free(rc.trace.vals);
            }
            free_program(res); free_program(cref);
        }
        printf("  %-8s %s\n", c->name, ok?"PASS":"FAIL");
        if(ok) pass++;
        free_encoded(e); free_program(S);
    }
    printf("--------------------------------------------------------------------\n");
    printf("GATE TS-A RESULT: %d/%d mix_ts.cm subjects correct (== reference)\n\n",pass,NC);
    return pass==NC;
}

/* Build cogen = mix_offline(mix_ts, {prog=S STATIC, pval=DYN(a1), sv=DYN(a0)}).
 * cogen takes a0 (the now-dynamic static-input value) and a1 (a dynamic leaf
 * perturbation) and emits the residual stream. Returns NULL + *cong on failure.*/
static Program *build_cogen(const char *tmpl, Encoded *e, const char *sname,
                            bool *cong, long *nodes, bool *disp_gone){
    int nids=e->nids<1?1:e->nids;
    char *senv=senv_dyn(e,sname,nids);
    char *pval=pval_prelude(e,"a1");            /* leaves DYNAMIC via a1        */
    char *mP=build_mix_ts(tmpl,e,pval,senv,nids,g_outsz,g_stk);
    Program *mixp=parse_program(mP);
    BTDivision div={NULL,0};
    BTA *bta=bta_run(mixp,&div);
    *cong=bta_check_congruent(bta,mixp);
    Program *cogen = *cong ? mix_offline(mixp,bta,NULL,0,0) : NULL;
    if(cogen){ *nodes=program_node_count(cogen); *disp_gone=!has_walk_dispatch(cogen); }
    else { *nodes=-1; *disp_gone=false; }
    bta_free(bta); free_program(mixp); free(mP); free(senv); free(pval);
    return cogen;
}
/* run cogen on (sv=v, shift=sh): emits the residual stream for subject
 * specialized to sv=v with leaves shifted by sh. */
static Program *run_cogen(Program *cogen, int64_t v, int64_t sh, Encoded *e,
                          Program *S, const char *sname){
    int64_t a[4]={v,sh,0,0};
    RunResult r=interp_program(cogen,a,4,200000000L);
    if(r.timed_out){ fprintf(stderr,"cogen timed out\n"); exit(9); }
    Program *res=assemble_residual(r.trace.vals,r.trace.n,e,S,sname);
    free(r.trace.vals);
    return res;
}

/* ======================================================================== */
/* GATE TS-3 — the LITERAL 3rd projection.                                   */
/* ======================================================================== */
static bool gateTS3(const char *tmpl){
    int landed=0, correct=0; long tot_mix=0, tot_cog=0;
    printf("GATE TS-3 — LITERAL 3RD PROJECTION: cogen = mix_offline(mix_ts,\n");
    printf("  {prog=S STATIC, pval=DYNAMIC, sv=DYNAMIC}). The subject's VALUES are\n");
    printf("  dynamic (cogen's run-time input); only the SHAPE is static (The Trick\n");
    printf("  on the finite tag set). Gate: dispatch GONE + cogen correct vs [[S]].\n");
    printf("--------------------------------------------------------------------\n");
    printf("  %-8s cong  cnode  landed  disp-gone  correct  mix_ts->cogen nodes\n","subject");
    for(int ci=0;ci<NC;ci++){
        const SLCase *c=&corpus[ci];
        Program *S=parse_program(c->src);
        Encoded *e=encode_program(S);

        /* mix_ts program size for context */
        int nids=e->nids<1?1:e->nids;
        char *senv0=senv_dyn(e,c->stat,nids); char *pv0=pval_prelude(e,"a1");
        char *mP0=build_mix_ts(tmpl,e,pv0,senv0,nids,g_outsz,g_stk);
        Program *mixp0=parse_program(mP0); long mix_nodes=program_node_count(mixp0);
        /* probe cnode binding-time */
        BTDivision dv0={NULL,0}; BTA *b0=bta_run(mixp0,&dv0);
        BT cnode_bt=bta_of_var(b0,"main","cnode");
        bta_free(b0); free_program(mixp0); free(mP0); free(senv0); free(pv0);

        bool cong=false, disp_gone=false; long cog_nodes=-1;
        Program *cogen=build_cogen(tmpl,e,c->stat,&cong,&cog_nodes,&disp_gone);
        bool landed_b = cogen!=NULL && disp_gone;

        bool ok=landed_b;
        /* ---- cogen(int) == comp : the 3rd-projection identity. At shift=0 the
         * leaves are the TRUE encoding, so cogen(v,0) must produce EXACTLY the
         * 2nd-projection compiler's output = the C reference specialization
         * mix(S, k=v). We compare the decoded residual programs textually. */
        for(int si=0; si<NSV && ok; si++){
            int64_t v=svals[si];
            Program *cg_res=run_cogen(cogen,v,0,e,S,c->stat);
            Binding b={c->stat,v}; Program *comp_res=mix(S,&b,1,0);
            char *a1s=print_program_str(cg_res), *b1s=print_program_str(comp_res);
            if(strcmp(a1s,b1s)!=0){
                printf("  [FAIL cogen(int)!=comp] %-8s v=%lld\n",c->name,(long long)v);
                ok=false;
            }
            free(a1s); free(b1s); free_program(cg_res); free_program(comp_res);
        }
        /* correctness: for several sv values v AND leaf-shifts sh, decode
         * cogen(v,sh) and compare to [[S_shifted]](k=v, d). When sh!=0 the
         * subject's INT literals are perturbed by sh, so the oracle is the
         * subject with its leaves shifted — we build that oracle by re-running
         * interpreted mix_ts with sv=v, shift=sh (already gated correct in TS-A
         * for sh=0; here we additionally vary sh to exercise dynamic leaves). */
        for(int si=0; si<NSV && ok; si++){
            int64_t v=svals[si];
            for(int sh_i=0; sh_i<3 && ok; sh_i++){
                int64_t sh = (int64_t[]){0,1,-2}[sh_i];
                Program *res=run_cogen(cogen,v,sh,e,S,c->stat);
                /* oracle: interpreted mix_ts (the host engine) with same v,sh */
                Program *oracle=run_mixts(tmpl,S,e,c->stat,v,sh);
                for(int vi=0; vi<NED && ok; vi++){
                    int64_t dyn[4]; for(int k=0;k<c->ndyn;k++) dyn[k]=edges[(vi+k)%NED];
                    RunResult rr=interp_program(res,dyn,c->ndyn,50000000L);
                    RunResult roc=interp_program(oracle,dyn,c->ndyn,50000000L);
                    if(rr.ret!=roc.ret || !traces_eq(&rr.trace,&roc.trace)){
                        printf("  [FAIL] %-8s v=%lld sh=%lld dyn0=%lld cogen=%lld oracle=%lld\n",
                               c->name,(long long)v,(long long)sh,(long long)dyn[0],
                               (long long)rr.ret,(long long)roc.ret);
                        ok=false;
                    }
                    free(rr.trace.vals); free(roc.trace.vals);
                }
                free_program(res); free_program(oracle);
            }
        }
        printf("  %-8s %s   %s    %s     %s        %s     %4ld -> %-4ld\n",
               c->name, cong?"yes":"NO ", cnode_bt==BT_S?"S":"D",
               landed_b?"yes":"NO ", disp_gone?"yes":"NO ", ok?"yes":"NO ",
               mix_nodes, cog_nodes);
        if(landed_b){ landed++; tot_mix+=mix_nodes; tot_cog+=cog_nodes; }
        if(ok) correct++;
        if(cogen) free_program(cogen);
        free_encoded(e); free_program(S);
    }
    printf("--------------------------------------------------------------------\n");
    printf("GATE TS-3 RESULT: %d/%d cogen LANDED dispatch-free; %d/%d CORRECT vs [[S]]\n",
           landed,NC,correct,NC);
    if(landed) printf("  aggregate: mix_ts %ld nodes -> cogen %ld nodes (%.2fx) — LITERAL mix(mix,mix), blowup GONE\n",
           tot_mix,tot_cog,(double)tot_cog/(double)(tot_mix?tot_mix:1));
    printf("\n");
    return landed==NC && correct==NC;
}

int main(int argc, char **argv){
    const char *path = argc>1?argv[1]:"mix_ts.cm";
    char *t=slurp(path);
    bool a=gateTSA(t);
    bool c=gateTS3(t);
    free(t);
    printf("====================================================================\n");
    printf("LITERAL 3RD FUTAMURA PROJECTION (mix_ts.cm — The Trick + arity raising):\n");
    printf("  GATE TS-A (mix_ts correct, == reference):                    %s\n", a?"PASS":"FAIL");
    printf("  GATE TS-3 (LITERAL mix(mix,mix) cogen lands + correct):      %s\n", c?"PASS":"FAIL");
    return (a&&c)?0:1;
}
