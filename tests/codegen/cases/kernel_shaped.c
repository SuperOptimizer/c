// kernel_shaped.c — a single program exercising the GNU-C surface the Linux
// kernel leans on, the way the kernel combines it: packed+aligned layout,
// likely()/unlikely() via __builtin_expect, a computed-goto dispatch table,
// an inline-asm compiler barrier, container_of via offsetof (&((T*)0)->m),
// and __builtin_constant_p / __builtin_expect. Must exit 42 on both arches.

#define likely(x)   __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)

#define offsetof(T, m)      ((unsigned long)&(((T *)0)->m))
#define container_of(p, T, m) ((T *)((char *)(p) - offsetof(T, m)))

struct __attribute__((packed)) hdr {
    char    tag;        // offset 0
    int     len;        // offset 1 (packed: no padding)
};

struct node {
    int          key;
    struct hdr   h __attribute__((aligned(8)));
};

static void barrier(void) {
    __asm__ __volatile__("" ::: "memory");
}

// Computed-goto dispatch (kernel per-cpu / interpreter style).
static int dispatch(int op, int a, int b) {
    void *tab[3];
    tab[0] = &&L_add; tab[1] = &&L_sub; tab[2] = &&L_mul;
    if (op < 0 || op > 2) return -1;
    goto *tab[op];
L_add: return a + b;
L_sub: return a - b;
L_mul: return a * b;
}

int main(void) {
    // packed layout: sizeof(hdr) == 5 (1 + 4, no padding).
    int score = 0;
    if (sizeof(struct hdr) == 5) score += 10;

    struct node n;
    n.key = 7;
    n.h.tag = 'k';
    n.h.len = 99;

    // container_of: recover &n from &n.h.
    struct node *back = container_of(&n.h, struct node, h);
    if (back == &n && back->key == 7) score += 10;

    // computed-goto dispatch.
    int s = dispatch(0, 8, 5) + dispatch(1, 8, 5) + dispatch(2, 2, 2);
    // 13 + 3 + 4 == 20
    if (likely(s == 20)) score += 20;

    barrier();

    if (unlikely(score != 40)) return 1;
    // 40 + 2 == 42
    return score + 2;
}
