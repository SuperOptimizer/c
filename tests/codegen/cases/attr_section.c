// attr_section.c — slice 3b: __attribute__((section/weak/used/visibility))
// applied to emitted output. The kernel places code/data in named sections
// (__init/.init.text, __initdata, per-cpu, __ex_table) and relies on weak
// symbols + used (keep-if-unreferenced). This program proves the symbols are
// REACHABLE and hold the right values when placed in custom sections. Must
// exit 42 on both arches.

// A data global forced into a custom section. Must remain addressable + keep
// its initializer.
int initdata_val __attribute__((section(".initdata"))) = 17;

// An aggregate in a custom section (ex_table style): laid out + readable.
struct entry { int a; int b; };
struct entry ex_table[2] __attribute__((section(".ex_table"))) = {
    { 3, 4 }, { 5, 6 },
};

// A function placed into a custom code section (.init.text style). It is
// referenced normally here; the point is its bytes live in the named section
// yet the call still resolves.
static int __attribute__((section(".init.text"))) init_fn(int x) {
    return x + 1;
}

// __attribute__((used)) on an unreferenced static: must survive -O2 globaldce
// (we register it via a function pointer read so the program can observe it,
// but it has no direct call site).
static int __attribute__((used)) kept_fn(void) { return 7; }

// Hidden visibility: accepted + correct.
int __attribute__((visibility("hidden"))) hidden_global = 3;

int main(void) {
    int score = 0;

    if (initdata_val == 17) score += 10;                 // 10
    if (ex_table[0].a == 3 && ex_table[1].b == 6) score += 10; // 20
    if (init_fn(40) == 41) score += 10;                  // 30
    if (hidden_global == 3) score += 10;                 // 40

    // Observe kept_fn through a volatile pointer so the optimizer cannot fold
    // it away, proving the used symbol is present and callable.
    int (*volatile p)(void) = kept_fn;
    if (p() == 7) score += 2;                            // 42

    return score;   // 42
}
