#include "math_ops.h"
#include "config.h"

int small_sum(void);

/* Exit code = BASE_VALUE + (1+2) - 1 = 40 + 3 - 1 = 42 by default. */
int main(void) {
    int s = small_sum();          /* 3, from util.c -> math_ops.c */
    int v = add(BASE_VALUE, s);   /* 40 + 3 = 43 */
    v = mul(v, 1);                /* 43 */
    return v - 1;                 /* 42 */
}
