// math.c driver — exercises cmlibc/musl <math.h> over a grid and prints, for
// each (function,input), the function name, the input bits, and the result
// bits (raw IEEE-754 u64). The runner builds this twice (cm vs musl), diffs:
//   - exact functions (fabs/floor/ceil/round/trunc/fmod/copysign/frexp/ldexp/
//     fmin/fmax/sqrt) must be bit-identical;
//   - transcendentals (exp/log/log2/log10/pow/sin/cos/tan/atan/atan2) are
//     ULP-compared with a small bound.
// Output is line-oriented: "<fn> <arg-hex...> <result-hex>".
#include <stdio.h>
#include <math.h>

typedef union { double f; unsigned long long u; } du;
static unsigned long long B(double x){ du t; t.f=x; return t.u; }

static void p1(const char *nm, double (*f)(double), const double *xs, int n){
    for(int i=0;i<n;i++) printf("%s %016llx %016llx\n", nm, B(xs[i]), B(f(xs[i])));
}
static void p2(const char *nm, double (*f)(double,double),
               const double *xs, int nx, const double *ys, int ny){
    for(int i=0;i<nx;i++) for(int j=0;j<ny;j++)
        printf("%s %016llx %016llx %016llx\n", nm, B(xs[i]), B(ys[j]), B(f(xs[i],ys[j])));
}

int main(void){
    double inf = 1.0/0.0, ninf = -1.0/0.0, nan = 0.0/0.0;
    double grid[] = {
        0.0, -0.0, 1.0, -1.0, 0.5, -0.5, 2.0, -2.0, 3.0, -3.0,
        0.1, -0.1, 1.5, 2.5, 3.5, -2.5, 100.0, -100.0, 1e10, 1e-10,
        0.3333333333333333, 1.7320508075688772, 2.718281828459045,
        3.141592653589793, 6.283185307179586, 0.7853981633974483,
        123.456, -987.654, 1e300, 1e-300, 4.9e-324, 2.2250738585072014e-308,
        1024.0, 0.25, 0.75, 1.25, -1.25, 9.999999999999998, 0.9999999999999999,
    };
    int n = sizeof(grid)/sizeof(grid[0]);
    double withspec[64]; int ns=0;
    for(int i=0;i<n;i++) withspec[ns++]=grid[i];
    withspec[ns++]=inf; withspec[ns++]=ninf; withspec[ns++]=nan;

    // exact
    p1("fabs", fabs, withspec, ns);
    p1("floor", floor, withspec, ns);
    p1("ceil", ceil, withspec, ns);
    p1("round", round, withspec, ns);
    p1("trunc", trunc, withspec, ns);
    p1("sqrt", sqrt, withspec, ns);
    // transcendental (single arg)
    double pos[48]; int np=0;
    for(int i=0;i<n;i++) if(grid[i]>0) pos[np++]=grid[i];
    p1("exp", exp, withspec, ns);
    p1("log", log, pos, np);
    p1("log2", log2, pos, np);
    p1("log10", log10, pos, np);
    p1("sin", sin, withspec, ns);
    p1("cos", cos, withspec, ns);
    p1("tan", tan, withspec, ns);
    p1("atan", atan, withspec, ns);
    // two-arg
    p2("fmod", fmod, withspec, ns, grid, n);
    p2("pow", pow, grid, n, grid, n);
    p2("atan2", atan2, withspec, ns, withspec, ns);
    p2("fmin", fmin, withspec, ns, withspec, ns);
    p2("fmax", fmax, withspec, ns, withspec, ns);
    p2("copysign", copysign, withspec, ns, withspec, ns);

    // frexp / ldexp
    for(int i=0;i<ns;i++){ int e; double m=frexp(withspec[i],&e);
        printf("frexp %016llx %016llx %d\n", B(withspec[i]), B(m), e); }
    for(int i=0;i<ns;i++) for(int e=-40;e<=40;e+=8)
        printf("ldexp %016llx %d %016llx\n", B(withspec[i]), e, B(ldexp(withspec[i],e)));

    // isnan/isinf
    for(int i=0;i<ns;i++) printf("isnan %016llx %d %d\n", B(withspec[i]), isnan(withspec[i]), isinf(withspec[i]));

    // ===== Phase 3 broad math =====
    // hyperbolic / inverse trig / inverse hyperbolic over the full grid
    p1("sinh", sinh, withspec, ns);
    p1("cosh", cosh, withspec, ns);
    p1("tanh", tanh, withspec, ns);
    p1("asin", asin, withspec, ns);   // NaN outside [-1,1] tolerated by cmp
    p1("acos", acos, withspec, ns);
    p1("asinh", asinh, withspec, ns);
    p1("acosh", acosh, withspec, ns);
    p1("atanh", atanh, withspec, ns);
    p1("cbrt", cbrt, withspec, ns);
    p1("exp2", exp2, withspec, ns);
    p1("expm1", expm1, withspec, ns);
    p1("log1p", log1p, withspec, ns);
    // gamma / erf over positive + mixed grid
    p1("lgamma", lgamma, pos, np);
    {
        double tg[64]; int ntg=0;
        for(int i=0;i<np;i++) if(pos[i] < 50.0) tg[ntg++]=pos[i];
        p1("tgamma", tgamma, tg, ntg);
    }
    p1("erf", erf, withspec, ns);
    p1("erfc", erfc, withspec, ns);
    // rounding-to-int family (exact)
    p1("rint", rint, withspec, ns);
    p1("nearbyint", nearbyint, withspec, ns);
    // hypot (two-arg)
    p2("hypot", hypot, withspec, ns, grid, n);
    // remainder (two-arg)
    p2("remainder", remainder, withspec, ns, grid, n);
    // fma (three-arg over a small grid)
    for(int i=0;i<n;i++) for(int j=0;j<6;j++) for(int k=0;k<6;k++)
        printf("fma %016llx\n", B(fma(grid[i], grid[j], grid[k])));
    // nextafter
    for(int i=0;i<ns;i++) for(int j=0;j<6;j++)
        printf("nextafter %016llx\n", B(nextafter(withspec[i], grid[j])));
    // float variants (sample) — once-rounded narrow
    for(int i=0;i<n;i++) if(grid[i]>0){
        printf("logf %016llx\n", B((double)logf((float)grid[i])));
        printf("sqrtf %016llx\n", B((double)sqrtf((float)grid[i])));
    }
    for(int i=0;i<n;i++){
        printf("sinf %016llx\n", B((double)sinf((float)grid[i])));
        printf("cosf %016llx\n", B((double)cosf((float)grid[i])));
        printf("expf %016llx\n", B((double)expf((float)grid[i])));
    }
    return 0;
}
