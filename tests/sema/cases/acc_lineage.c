// Full std lineage features valid in C23: _Static_assert, compound literals,
// designated init, bool, mixed declarations.
_Static_assert(sizeof(int) == 4, "int is 4 bytes on the target");
int main(void) {
    bool flag = true;
    int n = 10;
    int *q = (int[]){ 1, 2, 3 };
    if (flag) n += q[1];
    return n;
}
