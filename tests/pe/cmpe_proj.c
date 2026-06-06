/* cmpe_proj.c — DEMONSTRATE & MEASURE the 1st Futamura projection.
 *
 * interp = the CMsub stack-machine VM. We specialize it to its (statically
 * built) bytecode program:   target = mix(interp, {})   (input is dynamic),
 * and show, for TWO different object programs sharing the SAME interpreter:
 *   (a) target(input) == interp(input) over many inputs (correctness);
 *   (b) the residual has NO interpreter dispatch (no `while`, no opcode `==`
 *       compare, no pc) — just the program's own arithmetic;
 *   (c) it is SMALLER and runs in FEWER eval-steps (interpretive overhead gone).
 *
 * (b)+(two programs) shows the dispatch is specialized away PER program — the
 * defining property of the 1st projection (interp specialized to source = a
 * compiled program).
 */
#include "cmpe.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The VM dispatch CORE — IDENTICAL for every object program. Only the bytecode
 * differs. Adjacent string literals concatenate at compile time. */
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

/* program A: ((input+3) * (input+input)) - 5 */
static const char *PROG_A =
"(def main (input) (do"
" (anew code 22 0)"
" (aset code 0 0)(aset code 1 3)"      /* PUSH 3 */
" (aset code 2 1)(aset code 3 0)"      /* LOAD   */
" (aset code 4 2)(aset code 5 0)"      /* ADD    -> input+3 */
" (aset code 6 1)(aset code 7 0)"      /* LOAD   */
" (aset code 8 1)(aset code 9 0)"      /* LOAD   */
" (aset code 10 2)(aset code 11 0)"    /* ADD    -> input+input */
" (aset code 12 3)(aset code 13 0)"    /* MUL    */
" (aset code 14 0)(aset code 15 5)"    /* PUSH 5 */
" (aset code 16 4)(aset code 17 0)"    /* SUB    */
" (aset code 18 5)(aset code 19 0)";   /* HALT   */

/* program B: (input * input) + (input + 7)   (a different object program) */
static const char *PROG_B =
"(def main (input) (do"
" (anew code 22 0)"
" (aset code 0 1)(aset code 1 0)"      /* LOAD   */
" (aset code 2 1)(aset code 3 0)"      /* LOAD   */
" (aset code 4 3)(aset code 5 0)"      /* MUL    -> input*input */
" (aset code 6 1)(aset code 7 0)"      /* LOAD   */
" (aset code 8 0)(aset code 9 7)"      /* PUSH 7 */
" (aset code 10 2)(aset code 11 0)"    /* ADD    -> input+7 */
" (aset code 12 2)(aset code 13 0)"    /* ADD    -> sum */
" (aset code 14 5)(aset code 15 0)";   /* HALT   */

static char *concat3(const char *a, const char *b, const char *c) {
    size_t n = strlen(a)+strlen(b)+strlen(c)+1;
    char *r = malloc(n);
    snprintf(r, n, "%s%s%s", a, b, c);
    return r;
}

/* does the residual contain interpreter dispatch? (while / opcode-compare / pc) */
static bool contains_dispatch(const char *src) {
    return strstr(src, "while") != NULL ||
           strstr(src, " pc")   != NULL || strstr(src, "(pc") != NULL ||
           strstr(src, "op")    != NULL;
}

static bool demo(const char *label, const char *prog_prologue, const char *fdesc) {
    char *src = concat3(prog_prologue, VM_CORE, "");
    Program *interp = parse_program(src);
    Program *target = mix(interp, NULL, 0, 0);
    char *tgt = print_program_str(target);

    printf("=== %s : mix(VM, bytecode) ============================\n", label);
    printf("object program computes  f(input) = %s\n\n", fdesc);

    int npass=0, ntot=0; long isum=0, tsum=0; bool ok=true;
    static const int64_t in[] = {-100,-50,-10,-3,-1,0,1,2,3,5,7,10,42,99,100,128,-128,777,-999,12345};
    int ni=(int)(sizeof in/sizeof in[0]);
    for (int i=0;i<ni;i++) {
        int64_t a=in[i];
        RunResult ri=interp_program(interp,&a,1,0);
        RunResult rt=interp_program(target,&a,1,0);
        ntot++; if (ri.ret==rt.ret && ri.trace.n==rt.trace.n) npass++; else ok=false;
        isum+=ri.steps; tsum+=rt.steps;
        free(ri.trace.vals); free(rt.trace.vals);
    }
    bool disp = contains_dispatch(tgt);
    long in_n=program_node_count(interp), tg_n=program_node_count(target);
    printf("(a) CORRECTNESS : target == interp on %d/%d inputs        -> %s\n",
           npass,ntot, ok?"PASS":"FAIL");
    printf("(b) NO DISPATCH : residual has %s loop/opcode-decode/pc -> %s\n",
           disp?"a REMAINING":"NO", disp?"FAIL":"PASS");
    printf("(c) OVERHEAD    : nodes %ld->%ld (%.2fx smaller), eval-steps %ld->%ld (%.2fx fewer)\n",
           in_n,tg_n,(double)in_n/(double)(tg_n?tg_n:1),
           isum,tsum,(double)isum/(double)(tsum?tsum:1));
    printf("\n    residual 'compiled' target:\n    %s\n\n", tgt);

    free(tgt); free(src); free_program(target); free_program(interp);
    return ok && !disp;
}

int main(void) {
    bool a = demo("PROGRAM A", PROG_A, "((input+3) * (input+input)) - 5");
    bool b = demo("PROGRAM B", PROG_B, "(input*input) + (input+7)");
    printf("==========================================================\n");
    printf("1st projection: %s  (same VM, two object programs, both compiled)\n",
           (a&&b)?"DEMONSTRATED — both PASS":"FAILED");
    return (a&&b)?0:1;
}
