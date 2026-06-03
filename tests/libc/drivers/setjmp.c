// setjmp.c driver — <setjmp.h> control-flow + value + volatile-local survival,
// byte-identical vs musl. Verifies setjmp returns 0 first, longjmp resumes with
// the passed value (with 0 mapped to 1), and volatile locals set before the
// longjmp survive across the jump.
#include <stdio.h>
#include <setjmp.h>

static jmp_buf jb;

static void level2(int v){
    printf("level2 longjmp(%d)\n", v);
    longjmp(jb, v);
}
static void level1(int v){
    printf("level1 calling level2\n");
    level2(v);
    printf("UNREACHABLE level1\n");
}

static int recurse_depth;
static void deep(int n){
    if(n==0){ longjmp(jb, 99); }
    recurse_depth = n;
    deep(n-1);
}

int main(void){
    volatile int counter = 0;
    volatile long preserved = 0xCAFE;
    int r = setjmp(jb);
    printf("setjmp returned %d (counter=%d preserved=%lx)\n", r, counter, preserved);
    if(r == 0){
        counter = 10;
        preserved = 0xBEEF;
        level1(42);
        printf("UNREACHABLE main\n");
    } else if(r == 42){
        counter = 20;          // change before second jump
        preserved = 0xD00D;
        longjmp(jb, 0);        // 0 must come back as 1
    } else if(r == 1){
        counter = 30;
        // deep recursion then jump from depth 0
        deep(5);
        printf("UNREACHABLE after deep\n");
    } else if(r == 99){
        printf("deep jump landed, recurse_depth=%d counter=%d\n", recurse_depth, counter);
    }
    printf("done r=%d\n", r);

    // A fresh setjmp, multiple distinct longjmp values.
    int vals_seen = 0;
    int rr = setjmp(jb);
    if(rr == 0){ longjmp(jb, 7); }
    else if(rr == 7){ vals_seen++; longjmp(jb, 13); }
    else if(rr == 13){ vals_seen++; printf("chain vals_seen=%d final=%d\n", vals_seen, rr); }
    return 0;
}
