/* nested_locality.c — nested-loop target with a strength-reducible row-major
 * index (i*COLS + j).  The address arithmetic for mat[i*COLS+j] is the classic
 * LSR case: the i*COLS product is loop-invariant w.r.t. the inner loop and the
 * full subscript is affine, so a good optimizer keeps a single running pointer/
 * index instead of recomputing the multiply.  Also exercises load reuse across
 * the j-loop.  Deterministic checksum, unsigned math, self-contained. */
int printf(const char *, ...);

#define ROWS 96
#define COLS 96
static unsigned mat[ROWS * COLS];

int main(void) {
    for (int i = 0; i < ROWS * COLS; i++) mat[i] = (unsigned)i * 2654435761u;

    unsigned long sum = 0;
    for (long r = 0; r < 4000; r++) {
        for (int i = 0; i < ROWS; i++) {
            unsigned rowacc = 0;
            for (int j = 0; j < COLS; j++) {
                /* row-major affine subscript i*COLS + j: strength-reducible */
                rowacc += mat[i * COLS + j];
                mat[i * COLS + j] = rowacc ^ ((unsigned)(i * COLS + j) << 1);
            }
            sum += rowacc;
        }
    }
    printf("%lu\n", sum);
    return 0;
}
