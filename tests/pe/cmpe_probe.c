/* cmpe_probe.c — EXPLORATORY probe (not a gate). Measures BTA binding-times of
 * the mix_sl dispatch control vars under several `prog` binding-time models, to
 * localize EXACTLY what makes cnode go dynamic in the literal 3rd projection and
 * whether The Trick (tag enumeration / static-structure) keeps it static. */
#include "cmpe_bta.h"
#include "cmpe_encode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static const char *SUBJ = "(def main (x k) (+ (* k 10) (+ x 7)))";

/* prog model 0: fully STATIC structure (2nd-projection). */
static char *prog_static(const Encoded *e){ return emit_prog_prelude(e,"prog"); }
/* prog model 1: fully DYNAMIC (GATE C's prog_dyn_prelude). */
static char *prog_dyn(const Encoded *e){
    SB s={0}; sbs(&s,"(anew prog "); sbi(&s,e->n); sbs(&s," 0)\n");
    for(int i=0;i<e->n;i++){ sbs(&s,"(aset prog "); sbi(&s,i); sbs(&s," (+ a1 "); sbi(&s,e->data[i]); sbs(&s,"))\n"); }
    return s.b?s.b:dupz("");
}
/* Compute a per-slot mask: is_leaf_value[i]=1 for slots that are INT-literal
 * payloads (the slot AFTER a T_INT tag). Everything else (tags, offsets,
 * name-ids, nparams, opcodes) is STRUCTURE. This walks the encoding the same
 * way the decoder does. */
static void mark_leaf(const Encoded *e, char *isv){
    /* scan node area: header [0,1] + func table, then nodes. We can't easily
     * know node boundaries linearly, so re-derive by following the structure
     * from each function body. Simpler: a value slot is prog[o+1] where
     * prog[o]==T_INT. We detect T_INT tags by replaying enc layout: walk all
     * offsets reachable. Use a worklist from func bodies. */
    int base=ENC_FUNC_BASE;
    int *work=malloc(sizeof(int)*(size_t)(e->n+1)); int wn=0;
    for(int f=0; f<e->nfuncs; f++){
        int bodyoff=(int)e->data[base+f*ENC_FW+1];
        work[wn++]=bodyoff;
    }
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
/* prog model 2: STATIC structure, DYNAMIC leaf INT values (the faithful
 * static-structure / dynamic-value self-application division). */
static char *prog_leafdyn(const Encoded *e){
    char *isv=calloc((size_t)e->n,1); mark_leaf(e,isv);
    SB s={0}; sbs(&s,"(anew prog "); sbi(&s,e->n); sbs(&s," 0)\n");
    for(int i=0;i<e->n;i++){
        if(isv[i]){ sbs(&s,"(aset prog "); sbi(&s,i); sbs(&s," (+ a1 "); sbi(&s,e->data[i]); sbs(&s,"))\n"); }
        else if(e->data[i]!=0){ sbs(&s,"(aset prog "); sbi(&s,i); sbs(&s," "); sbi(&s,e->data[i]); sbs(&s,")\n"); }
    }
    free(isv);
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

static char *build_pv(const char *tmpl, const char *prog, const char *pval,
                      const char *senv, int nids, int outsz, int stk);
static char *build(const char *tmpl, const char *prog, const char *senv,
                   int nids, int outsz, int stk){
    return build_pv(tmpl,prog,"",senv,nids,outsz,stk);
}
static char *build_pv(const char *tmpl, const char *prog, const char *pval,
                      const char *senv, int nids, int outsz, int stk){
    char nb[32],ob[32],sb[32],fwb[32];
    snprintf(nb,sizeof nb,"%d",nids); snprintf(ob,sizeof ob,"%d",outsz);
    snprintf(sb,sizeof sb,"%d",stk);  snprintf(fwb,sizeof fwb,"%d",ENC_FW);
    char *s1=replace_all(tmpl,"@PROG@",prog);
    char *sp=replace_all(s1,"@PVAL@",pval);
    char *s2=replace_all(sp,"@SENV@",senv);
    char *s3=replace_all(s2,"NIDS",nb); char *s4=replace_all(s3,"OUTSZ",ob);
    char *s5=replace_all(s4,"STK",sb);  char *s6=replace_all(s5,"FW",fwb);
    free(s1); free(sp); free(s2); free(s3); free(s4); free(s5);
    return s6;
}
/* the dynamic leaf-value array for mix_ts: prog STATIC + pval (leaf slots a1). */
static char *pval_leafdyn(const Encoded *e){
    char *isv=calloc((size_t)e->n,1); mark_leaf(e,isv);
    SB s={0}; sbs(&s,"(anew pval "); sbi(&s,e->n); sbs(&s," 0)\n");
    for(int i=0;i<e->n;i++) if(isv[i]){ sbs(&s,"(aset pval "); sbi(&s,i); sbs(&s," (+ a1 "); sbi(&s,e->data[i]); sbs(&s,"))\n"); }
    free(isv);
    return s.b?s.b:dupz("");
}

static void report(const char *label, const char *tmpl, char *prog,
                   const Encoded *e, int nids){
    char *senv=senv_dyn(e,"k",nids);
    char *mP=build(tmpl,prog,senv,nids,4096,1024);
    Program *mixp=parse_program(mP);
    BTDivision div={NULL,0};
    BTA *bta=bta_run(mixp,&div);
    bool cong=bta_check_congruent(bta,mixp);
    BT prog_bt=bta_of_var(bta,"main","prog");
    BT tag=bta_of_var(bta,"main","tag");
    BT off=bta_of_var(bta,"main","off");
    BT cnode=bta_of_var(bta,"main","cnode");
    BT cst=bta_of_var(bta,"main","cst");
    BT sp=bta_of_var(bta,"main","sp");
    BT vp=bta_of_var(bta,"main","vp");
    BT op=bta_of_var(bta,"main","op");
    printf("%-28s cong=%s prog=%s tag=%s off=%s cnode=%s cst=%s sp=%s vp=%s op=%s\n",
        label, cong?"y":"N",
        prog_bt==BT_S?"S":"D", tag==BT_S?"S":"D", off==BT_S?"S":"D",
        cnode==BT_S?"S":"D", cst==BT_S?"S":"D", sp==BT_S?"S":"D",
        vp==BT_S?"S":"D", op==BT_S?"S":"D");
    bta_free(bta); free_program(mixp); free(mP); free(senv); free(prog);
}

static void report_pv(const char *label, const char *tmpl, char *prog, char *pval,
                      const Encoded *e, int nids){
    char *senv=senv_dyn(e,"k",nids);
    char *mP=build_pv(tmpl,prog,pval,senv,nids,4096,1024);
    Program *mixp=parse_program(mP);
    BTDivision div={NULL,0};
    BTA *bta=bta_run(mixp,&div);
    bool cong=bta_check_congruent(bta,mixp);
    BT prog_bt=bta_of_var(bta,"main","prog");
    BT pval_bt=bta_of_var(bta,"main","pval");
    BT tag=bta_of_var(bta,"main","tag");
    BT cnode=bta_of_var(bta,"main","cnode");
    BT cst=bta_of_var(bta,"main","cst");
    BT sp=bta_of_var(bta,"main","sp");
    BT vval=bta_of_var(bta,"main","vval");
    printf("%-28s cong=%s prog=%s pval=%s tag=%s cnode=%s cst=%s sp=%s vval=%s\n",
        label, cong?"y":"N",
        prog_bt==BT_S?"S":"D", pval_bt==BT_S?"S":"D", tag==BT_S?"S":"D",
        cnode==BT_S?"S":"D", cst==BT_S?"S":"D", sp==BT_S?"S":"D", vval==BT_S?"S":"D");
    bta_free(bta); free_program(mixp); free(mP); free(senv); free(prog); free(pval);
}

int main(int argc,char**argv){
    const char *path=argc>1?argv[1]:"mix_sl.cm";
    char *tmpl=slurp(path);
    Program *S=parse_program(SUBJ);
    Encoded *e=encode_program(S);
    int nids=e->nids<1?1:e->nids;
    printf("Probe: dispatch-control binding-times under prog models (subject=%s)\n",SUBJ);
    printf("------------------------------------------------------------------------\n");
    if(strstr(tmpl,"@PVAL@")){
        report_pv("[3] mix_ts STRUCT-S/PVAL-D", tmpl, prog_static(e), pval_leafdyn(e), e, nids);
    } else {
        report("[0] prog STATIC (2nd proj)", tmpl, prog_static(e), e, nids);
        report("[1] prog DYNAMIC (gateC)",   tmpl, prog_dyn(e),    e, nids);
        report("[2] prog STRUCT-S LEAF-D",   tmpl, prog_leafdyn(e),e, nids);
    }
    free_encoded(e); free_program(S); free(tmpl);
    return 0;
}
