// chain.c — deep call chain for gdb backtrace verification.
//
// main -> f -> g -> h, with a breakpoint sentinel inside h(). cmcc compiles this
// with -g (DWARF line tables) AND the always-on .eh_frame CFI; gdb must unwind
// the chain from inside h() and show every frame's function + file:line. This
// exercises the CFI (gdb prefers .eh_frame for unwinding) independent of the
// frame pointer.
volatile int sink;

__attribute__((noinline)) int h(int x){
    int a = x + 1;
    sink += a;          // line 11: breakpoint target
    return a * 2;
}
__attribute__((noinline)) int g(int x){
    int b = x + 3;
    return h(b) + b;
}
__attribute__((noinline)) int f(int x){
    int c = x + 5;
    return g(c) + c;
}
int main(void){
    int r = f(7);
    sink += r;
    return sink & 0x7f;
}
