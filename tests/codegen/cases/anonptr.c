// Regression: an anonymous (tagless) struct reached only THROUGH A POINTER must
// have its members laid out, so `.block`/`.b` resolves to its real offset (8),
// not 0. Previously the record-layout pass skipped records reachable through a
// pointer/array, leaving members at CM_SIZE_UNKNOWN -> offset 0 -> miscompile.
// Also exercises a forward goto+label (the CFG shape whose lowering depended on
// this layout). Returns 42 iff the member offset is correct.
typedef struct node node;
typedef struct {
    struct { unsigned name; node *b; } *labels;  // anon struct via pointer
    unsigned n;
} ctx;

static node *get_b(ctx *c, unsigned i) { return c->labels[i].b; }

int main(void) {
    node *marker = (node *)0x2a;              // 42
    struct { unsigned name; node *b; } slot;
    slot.name = 7;
    slot.b = marker;
    ctx c;
    c.labels = &slot;
    c.n = 1;
    node *got = get_b(&c, 0);
    if (got != marker) goto bad;
    return (int)(unsigned long)got;           // 42

bad:
    return 1;
}
