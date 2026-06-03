// Regression: an unreachable basic block after an infinite loop that references
// a parameter (the dead `return d;` after `for(;;){}`) must not crash codegen.
// At -O0 no DCE runs, so the lowerer must drop unreachable blocks itself — else
// the dead block reaches isel/encode referencing a value with no reaching
// definition, faulting in enc_mov. (gcc.c-torture/execute/20020529-1.c,
// pr17078-1.c ICE'd here.) This function never returns; main just confirms the
// program links and the dead tail compiled. Returns 42.
int loops(int d){ for(;;){} return d; }   // dead `return d`
int main(void){ return 42; }
