/* cmpe_proj_offline.c — the 1st Futamura projection through the OFFLINE pipeline.
 *
 * Same VM + two object programs as cmpe_proj.c, but specialized via:
 *     bta = bta_run(interp, {input dynamic})    (program=static, input=dynamic)
 *     target = mix_offline(interp, bta, {})
 *
 * Demonstrates: (a) the congruent BTA tags the dispatch (pc/op/code/stack)
 * STATIC and only `input`-derived values DYNAMIC; (b) the offline target equals
 * the interpreter on many inputs; (c) the residual has NO dispatch (the whole
 * decode loop is gone); and compares residual QUALITY (node count, eval-steps)
 * to the ONLINE specializer over the same program.
 */
#include "cmpe_bta.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* mix (online) — declared in cmpe.h via the shared header. */

static const char *VM_CORE =
"  (anew stk 32 0)"
"  (let (sp 0) (let (pc 0) (let (running 1)"
"   (do"
"    (while running"
"     (let (op (aref code pc)) (let (arg (aref code (+ pc 1)))"
"      (do"
"       (if (== op 0) (do (aset stk sp arg) (set sp (+ sp 1))) 0)"
"       (if (== op 1) (do (aset stk sp input) (set sp (+ sp 1))) 0)"
"       (if (== op 2) (let (b (aref stk (- sp 1))) (let (a (aref stk (- sp 2)))"
"            (do (set sp (- sp 1)) (aset stk (- sp 1) (+ a b))))) 0)"
"       (if (== op 3) (let (b (aref stk (- sp 1))) (let (a (aref stk (- sp 2)))"
"            (do (set sp (- sp 1)) (aset stk (- sp 1) (* a b))))) 0)"
"       (if (== op 4) (let (b (aref stk (- sp 1))) (let (a (aref stk (- sp 2)))"
"            (do (set sp (- sp 1)) (aset stk (- sp 1) (- a b))))) 0)"
"       (if (== op 5) (set running 0) 0)"
"       (set pc (+ pc 2))))))"
"    (aref stk (- sp 1))))))))";

static const char *PROG_A =
"(def main (input) (do"
" (anew code 22 0)"
" (aset code 0 0)(aset code 1 3)"
" (aset code 2 1)(aset code 3 0)"
" (aset code 4 2)(aset code 5 0)"
" (aset code 6 1)(aset code 7 0)"
" (aset code 8 1)(aset code 9 0)"
" (aset code 10 2)(aset code 11 0)"
" (aset code 12 3)(aset code 13 0)"
" (aset code 14 0)(aset code 15 5)"
" (aset code 16 4)(aset code 17 0)"
" (aset code 18 5)(aset code 19 0)";

static const char *PROG_B =
"(def main (input) (do"
" (anew code 22 0)"
" (aset code 0 1)(aset code 1 0)"
" (aset code 2 1)(aset code 3 0)"
" (aset code 4 3)(aset code 5 0)"
" (aset code 6 1)(aset code 7 0)"
" (aset code 8 0)(aset code 9 7)"
" (aset code 10 2)(aset code 11 0)"
" (aset code 12 2)(aset code 13 0)"
" (aset code 14 5)(aset code 15 0)";

static char *concat3(const char *a,const char *b,const char *c){
    size_t n=strlen(a)+strlen(b)+strlen(c)+1; char *r=malloc(n); snprintf(r,n,"%s%s%s",a,b,c); return r;
}
static bool contains_dispatch(const char *src){
    return strstr(src,"while")!=NULL || strstr(src," pc")!=NULL || strstr(src,"(pc")!=NULL || strstr(src,"op")!=NULL;
}

static bool demo(const char *label,const char *prologue,const char *fdesc){
    char *src=concat3(prologue,VM_CORE,"");
    Program *interp=parse_program(src);

    /* OFFLINE: division = no static params (input is dynamic; the program/code
     * is built from constants inside main, so it is static by the BTA). */
    BTDivision div={NULL,0};
    BTA *bta=bta_run(interp,&div);
    bool cong=bta_check_congruent(bta,interp);
    Program *target=mix_offline(interp,bta,NULL,0,0);
    char *tgt=print_program_str(target);

    /* ONLINE: for the quality comparison. */
    Program *target_on=mix(interp,NULL,0,0);

    printf("=== %s : mix_offline(VM, bytecode) ====================\n",label);
    printf("object program computes  f(input) = %s\n\n",fdesc);

    int npass=0,ntot=0; long isum=0,tsum=0; bool ok=true;
    static const int64_t in[]={-100,-50,-10,-3,-1,0,1,2,3,5,7,10,42,99,100,128,-128,777,-999,12345};
    int ni=(int)(sizeof in/sizeof in[0]);
    for(int i=0;i<ni;i++){
        int64_t a=in[i];
        RunResult ri=interp_program(interp,&a,1,0);
        RunResult rt=interp_program(target,&a,1,0);
        ntot++; if(ri.ret==rt.ret&&ri.trace.n==rt.trace.n) npass++; else ok=false;
        isum+=ri.steps; tsum+=rt.steps;
        free(ri.trace.vals); free(rt.trace.vals);
    }
    bool disp=contains_dispatch(tgt);
    long in_n=program_node_count(interp), tg_n=program_node_count(target), on_n=program_node_count(target_on);
    printf("(0) CONGRUENT   : BTA congruence-checker                  -> %s\n", cong?"PASS":"FAIL");
    printf("(a) CORRECTNESS : target == interp on %d/%d inputs        -> %s\n",npass,ntot,ok?"PASS":"FAIL");
    printf("(b) NO DISPATCH : residual has %s loop/opcode/pc          -> %s\n",disp?"a REMAINING":"NO",disp?"FAIL":"PASS");
    printf("(c) OVERHEAD    : nodes %ld->%ld (%.2fx smaller), eval-steps %ld->%ld (%.2fx fewer)\n",
           in_n,tg_n,(double)in_n/(double)(tg_n?tg_n:1),isum,tsum,(double)isum/(double)(tsum?tsum:1));
    printf("(d) VS ONLINE   : offline residual %ld nodes vs online %ld nodes (parity=%s)\n",
           tg_n,on_n, tg_n==on_n?"identical":"differs");
    printf("\n    residual 'compiled' target:\n    %s\n\n",tgt);

    free(tgt); free(src); free_program(target); free_program(target_on); bta_free(bta); free_program(interp);
    return ok && !disp && cong;
}

int main(void){
    bool a=demo("PROGRAM A",PROG_A,"((input+3) * (input+input)) - 5");
    bool b=demo("PROGRAM B",PROG_B,"(input*input) + (input+7)");
    printf("==========================================================\n");
    printf("1st projection (OFFLINE): %s\n",(a&&b)?"DEMONSTRATED — both PASS":"FAILED");
    return (a&&b)?0:1;
}
