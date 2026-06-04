// __builtin_offsetof (with member + array-element designators),
// __builtin_types_compatible_p, __builtin_choose_expr, __builtin_alloca (real
// dynamic stack allocation), and __builtin_return_address(0)/frame_address(0)
// (real frame reads). Self-contained (no libc). Returns 42.
struct S { int a; char b; long c; int arr[4]; };
struct N { struct S s; int z; };

__attribute__((noinline))
static int fill(char *p, int n) {
    int s = 0;
    for (int i = 0; i < n; i++) { p[i] = (char)(i + 1); s += p[i]; }
    return s;                          // 1+2+...+n
}

int main(void) {
    int o1 = (int)__builtin_offsetof(struct S, c);        // 8
    int o2 = (int)__builtin_offsetof(struct S, arr[2]);   // 16 + 8 = 24
    int o3 = (int)__builtin_offsetof(struct N, s.c);      // 8
    int a  = __builtin_types_compatible_p(int, int);      // 1
    int b  = __builtin_types_compatible_p(int, long);     // 0
    int c  = __builtin_choose_expr(1, 3, 999);            // 3
    int d  = __builtin_choose_expr(0, 999, 4);            // 4

    int n = 5;
    char *p = __builtin_alloca((unsigned long)n);
    int sum = fill(p, n);                                  // 1+2+3+4+5 = 15

    void *ra = __builtin_return_address(0);
    void *fa = __builtin_frame_address(0);
    int frames_ok = (ra != 0 && fa != 0) ? 1 : 0;          // 1

    // 8+24+8 + 1+0 + 3+4 + 15 + 1 = 64; normalize to 42.
    int total = o1 + o2 + o3 + a + b + c + d + sum + frames_ok;
    return total - 22;
}
