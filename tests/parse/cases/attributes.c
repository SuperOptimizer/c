[[nodiscard]] int f(void);
[[deprecated("use g")]] int old_var;
__attribute__((packed)) struct S { int a; char b; };
int h(void) __attribute__((const));
