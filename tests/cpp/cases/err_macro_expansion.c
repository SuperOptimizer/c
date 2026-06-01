#define INNER(a) +## a
#define OUTER(x) INNER(x)
int OUTER(y);
