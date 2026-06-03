// complex.c driver — exercises cmlibc/musl <complex.h> (double) over a grid and
// prints, for each (function, input), the function name and the result's real &
// imaginary parts as raw IEEE-754 u64. The runner ULP-compares (cmp_math.py).
// Output: "<fn> <re-hex> <im-hex>"  (single-output fns print one or two hexes).
#include <stdio.h>
#include <complex.h>
#include <math.h>

typedef union { double f; unsigned long long u; } du;
static unsigned long long B(double x){ du t; t.f=x; return t.u; }

static double _Complex MK(double r, double i){ return r + i*I; }

static void pc(const char *nm, double _Complex (*f)(double _Complex),
               const double _Complex *zs, int n){
    for(int i=0;i<n;i++){
        double _Complex r = f(zs[i]);
        printf("%s %016llx %016llx\n", nm, B(creal(r)), B(cimag(r)));
    }
}
static void pr(const char *nm, double (*f)(double _Complex),
               const double _Complex *zs, int n){
    for(int i=0;i<n;i++) printf("%s %016llx\n", nm, B(f(zs[i])));
}

int main(void){
    double re[] = { 0.0, 1.0, -1.0, 0.5, -0.5, 2.0, -2.0, 3.0,
                    0.3, -0.7, 1.5, -1.5, 0.1, 4.0, -3.0, 0.25 };
    double im[] = { 0.0, 1.0, -1.0, 0.5, 2.0, -0.5, 0.3, -2.0,
                    1.5, -1.0, 0.7, 3.0, -0.1, 0.2, -1.5, 0.9 };
    int n = (int)(sizeof(re)/sizeof(re[0]));
    double _Complex z[64]; int nz=0;
    for(int i=0;i<n;i++) z[nz++] = MK(re[i], im[i]);
    // a few cross-combos
    z[nz++] = MK(0.7, 0.2);
    z[nz++] = MK(-0.3, 1.1);
    z[nz++] = MK(2.5, -1.7);

    // scalar-returning
    pr("cabs", cabs, z, nz);
    pr("carg", carg, z, nz);
    pr("creal", creal, z, nz);
    pr("cimag", cimag, z, nz);

    // complex-returning
    pc("conj",  conj,  z, nz);
    pc("cproj", cproj, z, nz);
    pc("cexp",  cexp,  z, nz);
    pc("clog",  clog,  z, nz);
    pc("csqrt", csqrt, z, nz);
    pc("csin",  csin,  z, nz);
    pc("ccos",  ccos,  z, nz);
    pc("ctan",  ctan,  z, nz);
    pc("csinh", csinh, z, nz);
    pc("ccosh", ccosh, z, nz);
    pc("ctanh", ctanh, z, nz);
    pc("casin", casin, z, nz);
    pc("cacos", cacos, z, nz);
    pc("catan", catan, z, nz);
    pc("casinh",casinh,z, nz);
    pc("cacosh",cacosh,z, nz);
    pc("catanh",catanh,z, nz);

    // cpow grid (subset) — skip z[0] (pure 0+0i) whose powers are Annex-G
    // implementation-defined corner cases that implementations disagree on.
    for(int i=1;i<9;i++) for(int j=1;j<9;j++){
        double _Complex r = cpow(z[i], z[j]);
        printf("cpow %016llx %016llx\n", B(creal(r)), B(cimag(r)));
    }
    return 0;
}
