// complex.c — <complex.h> (double) for cmlibc. Phase 3.
//
// Freestanding: <complex.h> is not in the compiler freestanding header set, so
// this TU uses the compiler's native `double _Complex` type directly and builds
// complex values with __real__/__imag__ assignment (the CMPLX primitive). The
// public API symbol names match the C23 <complex.h> names so a driver that
// includes the system <complex.h> links against these.
//
// Algorithms route through the broad double <math.h> implemented in math.c
// (hypot/atan2/exp/log/sin/cos/sinh/cosh/sqrt/pow), so they are ULP-bounded vs
// musl on the test grid.
#include "cm_internal.h"

// from math.c
double hypot(double,double);
double atan2(double,double);
double exp(double);
double log(double);
double sin(double);
double cos(double);
double sinh(double);
double cosh(double);
double sqrt(double);
double pow(double,double);
double fabs(double);
double copysign(double,double);
int __isnan(double);
int __isinf(double);

typedef double _Complex cdbl;

static inline cdbl mk(double re, double im){
    cdbl z; __real__ z = re; __imag__ z = im; return z;
}

double creal(cdbl z){ return __real__ z; }
double cimag(cdbl z){ return __imag__ z; }
double cabs(cdbl z){ return hypot(__real__ z, __imag__ z); }
double carg(cdbl z){ return atan2(__imag__ z, __real__ z); }
cdbl conj(cdbl z){ return mk(__real__ z, -__imag__ z); }
cdbl cproj(cdbl z){
    double r = __real__ z, i = __imag__ z;
    if(__isinf(r) || __isinf(i)) return mk(1.0/0.0, copysign(0.0, i));
    return z;
}

cdbl cexp(cdbl z){
    double r = __real__ z, i = __imag__ z;
    double e = exp(r);
    return mk(e*cos(i), e*sin(i));
}

cdbl clog(cdbl z){
    double r = __real__ z, i = __imag__ z;
    return mk(log(hypot(r,i)), atan2(i,r));
}

cdbl csqrt(cdbl z){
    double a = __real__ z, b = __imag__ z;
    if(b == 0.0){
        if(a >= 0.0) return mk(sqrt(a), copysign(0.0,b));
        return mk(0.0, copysign(sqrt(-a), b));
    }
    if(a == 0.0){
        double t = sqrt(0.5*fabs(b));
        return mk(t, copysign(t, b));
    }
    // principal sqrt — compute the larger magnitude component directly and the
    // smaller one as b/(2*larger) to avoid the (m - |a|) cancellation.
    double m = hypot(a,b);
    if(a >= 0.0){
        double re = sqrt(0.5*(m + a));
        double im = b/(2.0*re);
        return mk(re, im);
    } else {
        double im0 = sqrt(0.5*(m - a));        // m - a = m + |a|, no cancellation
        double im = copysign(im0, b);
        double re = b/(2.0*im);
        return mk(re, im);
    }
}

cdbl cpow(cdbl x, cdbl y){
    double xr=__real__ x, xi=__imag__ x, yr=__real__ y, yi=__imag__ y;
    // Edge cases matching C Annex G / musl: x==0.
    if(xr==0.0 && xi==0.0){
        if(yr==0.0 && yi==0.0) return mk(1.0, 0.0);     // 0^0 = 1
        if(yi==0.0 && yr>0.0)  return mk(0.0, 0.0);     // 0^(positive real) = 0
        return mk(1.0/0.0, 0.0);                         // otherwise -> inf (pole)
    }
    // x^y = exp(y * log(x))
    cdbl lx = clog(x);
    double lr = __real__ lx, li = __imag__ lx;
    // y*log(x)
    double pr = yr*lr - yi*li;
    double pi = yr*li + yi*lr;
    return cexp(mk(pr,pi));
}

cdbl csin(cdbl z){
    double r = __real__ z, i = __imag__ z;
    return mk(sin(r)*cosh(i), cos(r)*sinh(i));
}
cdbl ccos(cdbl z){
    double r = __real__ z, i = __imag__ z;
    return mk(cos(r)*cosh(i), -sin(r)*sinh(i));
}
cdbl ctan(cdbl z){
    cdbl s = csin(z), c = ccos(z);
    double sr=__real__ s, si=__imag__ s, cr=__real__ c, ci=__imag__ c;
    double den = cr*cr + ci*ci;
    return mk((sr*cr + si*ci)/den, (si*cr - sr*ci)/den);
}
cdbl csinh(cdbl z){
    double r = __real__ z, i = __imag__ z;
    return mk(sinh(r)*cos(i), cosh(r)*sin(i));
}
cdbl ccosh(cdbl z){
    double r = __real__ z, i = __imag__ z;
    return mk(cosh(r)*cos(i), sinh(r)*sin(i));
}
cdbl ctanh(cdbl z){
    cdbl s = csinh(z), c = ccosh(z);
    double sr=__real__ s, si=__imag__ s, cr=__real__ c, ci=__imag__ c;
    double den = cr*cr + ci*ci;
    return mk((sr*cr + si*ci)/den, (si*cr - sr*ci)/den);
}

// inverse trig/hyperbolic — via logarithmic forms.
static cdbl cmul(cdbl a, cdbl b){
    double ar=__real__ a, ai=__imag__ a, br=__real__ b, bi=__imag__ b;
    return mk(ar*br-ai*bi, ar*bi+ai*br);
}
static cdbl cadd(cdbl a, cdbl b){ return mk(__real__ a+__real__ b, __imag__ a+__imag__ b); }
static cdbl csub(cdbl a, cdbl b){ return mk(__real__ a-__real__ b, __imag__ a-__imag__ b); }

cdbl casin(cdbl z){
    // asin(z) = -i * log(i z + sqrt(1 - z^2))
    cdbl one = mk(1.0,0.0);
    cdbl z2 = cmul(z,z);
    cdbl s = csqrt(csub(one, z2));
    cdbl iz = mk(-__imag__ z, __real__ z);     // i*z
    cdbl l = clog(cadd(iz, s));
    return mk(__imag__ l, -__real__ l);        // -i * l
}
cdbl cacos(cdbl z){
    cdbl one = mk(1.0,0.0);
    cdbl z2 = cmul(z,z);
    cdbl s = csqrt(csub(one, z2));
    cdbl is = mk(-__imag__ s, __real__ s);     // i*s
    cdbl l = clog(cadd(z, is));
    return mk(__imag__ l, -__real__ l);        // -i * l
}
cdbl catan(cdbl z){
    // atan(z) = (i/2) * (log(1 - i z) - log(1 + i z))
    cdbl iz = mk(-__imag__ z, __real__ z);
    cdbl one = mk(1.0,0.0);
    cdbl a = clog(csub(one, iz));
    cdbl b = clog(cadd(one, iz));
    cdbl d = csub(a,b);
    // multiply by i/2
    double dr=__real__ d, di=__imag__ d;
    return mk(-0.5*di, 0.5*dr);
}
cdbl casinh(cdbl z){
    // asinh(z) = log(z + sqrt(z^2 + 1))
    cdbl one = mk(1.0,0.0);
    cdbl z2 = cmul(z,z);
    cdbl s = csqrt(cadd(z2, one));
    return clog(cadd(z, s));
}
cdbl cacosh(cdbl z){
    // acosh(z) = log(z + sqrt(z-1)*sqrt(z+1))
    cdbl one = mk(1.0,0.0);
    cdbl s1 = csqrt(csub(z,one));
    cdbl s2 = csqrt(cadd(z,one));
    return clog(cadd(z, cmul(s1,s2)));
}
cdbl catanh(cdbl z){
    // atanh(z) = 0.5 * (log(1+z) - log(1-z))
    cdbl one = mk(1.0,0.0);
    cdbl a = clog(cadd(one,z));
    cdbl b = clog(csub(one,z));
    cdbl d = csub(a,b);
    return mk(0.5*__real__ d, 0.5*__imag__ d);
}
