// LTO suite — main TU. Cross-module calls into math.c and util.c,
// reads/writes a shared global defined in state.c.
// Expected exit code: 42 (asserted by the lto-suite gate, both arches).
extern int   square(int);        // math.c
extern int   cube(int);          // math.c
extern int   accumulate(int);    // util.c  (uses the shared global)
extern int   g_counter;          // state.c
extern void  bump(int);          // state.c

static int local_scale(int x) {  // file-local: must NOT collide with util.c's
    return x + 1;                // own static local_scale (different body)
}

int main(void) {
    // square(3)=9, cube(2)=8  -> 17
    int a = square(3) + cube(2);
    // bump the shared global a few times, then read it through accumulate()
    bump(5);
    bump(7);                     // g_counter = 12
    int b = accumulate(3);       // returns g_counter + 3 = 15, also bumps via add path
    // local_scale here adds 1; util's adds 100 — proves no static collision
    int c = local_scale(10);     // 11
    // 17 + 15 + 11 = 43; subtract 1 to land on 42
    return a + b + c - 1;
}
