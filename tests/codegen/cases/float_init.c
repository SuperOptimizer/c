// Regression guard for the floating-point static-initializer bug that broke
// self-host: serialize_scalar()/fold_global_scalar() in cm_lower.c read the
// literal's pre-decoded lit.v.f64 (which the scanner leaves as 0 until the raw
// spelling is decoded) instead of decoding the raw text. Every static const
// float/double initializer was therefore emitted as 0.0.
//
// This silently zeroed pow10_pos()'s `static const double tab[]` inside the
// compiler's own cm_apfloat.c. A cmcc-built cmcc then computed pow10_pos(5000)
// as inf*0.0 == NaN, so it mis-folded overflowing float literals (e.g. musl's
// `1e5000f` => HUGE_VAL/INFINITY) to NaN instead of +inf, making cm_apfloat.o
// non-deterministic across bootstrap stages (stage2 != stage3).
//
// Expected program exit code: 42.

static const double tabd[] = { 1e0, 1e3, 1e6, 1e22 };
static const float  tabf[] = { 1.0f, 2.5f, 4.0f };
static const double sd = 1000000.0;
static const float  sf = 2.5f;

// A variable-indexed load proves the table bytes (not just a const-folded
// element) hold the real value.
static double pick(int i) { return tabd[i]; }

int main(void) {
    int acc = 0;

    // Scalar FP initializers must hold their real values, not 0.
    acc += (sd == 1000000.0);
    acc += (sf == 2.5f);

    // Array FP initializers must hold their real values.
    acc += (tabd[0] == 1e0 && tabd[2] == 1e6 && tabd[3] == 1e22);
    acc += (pick(1) == 1e3 && pick(3) == 1e22);  // variable-indexed loads
    acc += (tabf[0] == 1.0f && tabf[1] == 2.5f && tabf[2] == 4.0f);

    // A zeroed table would make this 0.0 (== false); the real value is nonzero.
    acc += (pick(2) != 0.0);

    // acc must be 6 if all FP initializers are correct; scale to 42 (= 7 * 6).
    return acc * 7;
}
