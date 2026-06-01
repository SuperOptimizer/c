#define CAT(a, b) a ## b
#define EMPTY
#define J(a, b) a ## b
CAT(foo, bar)
CAT(, tail)
CAT(head, )
J(x, 1)
