#define X 1
#if defined(NOPE)
branch_nope
#elifdef X
branch_x
#elifndef Y
branch_noty
#else
branch_else
#endif
