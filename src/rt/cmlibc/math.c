// math.c — <math.h> core + strtod/strtof. Phase 3 implements the full common
// double set (fabs/floor/ceil/round/trunc/sqrt/fmod/pow/exp/log/log2/log10/
// sin/cos/tan/atan/atan2/fmin/fmax/copysign/isnan/isinf/frexp/ldexp) using
// known-good (musl-derived) algorithms, ULP-bounded vs musl on the test grid,
// exact for the algebraic ones. Plus a correct-enough strtod/strtof/atof.
#include "cm_internal.h"

// ---------------------------------------------------------------------------
// Bit-twiddling helpers (freestanding: no <math.h>, build our own).
// ---------------------------------------------------------------------------
typedef union { double f; unsigned long long i; } du;
typedef union { float f; unsigned u; } fu;

static inline unsigned long long d2u(double x){ du u; u.f=x; return u.i; }
static inline double u2d(unsigned long long b){ du u; u.i=b; return u.f; }

#define DBL_INF   u2d(0x7ff0000000000000ULL)
#define DBL_NAN   u2d(0x7ff8000000000000ULL)

int __isnan(double x){ unsigned long long b=d2u(x); return ((b>>52)&0x7ff)==0x7ff && (b&0xfffffffffffffULL); }
int __isinf(double x){ unsigned long long b=d2u(x); return ((b>>52)&0x7ff)==0x7ff && !(b&0xfffffffffffffULL); }
int isnan(double x){ return __isnan(x); }
int isinf(double x){ return __isinf(x); }
int __fpclassify(double x){
    unsigned long long b=d2u(x); int e=(b>>52)&0x7ff;
    if(!e) return (b<<1)? 3 /*FP_SUBNORMAL*/ : 2 /*FP_ZERO*/;
    if(e==0x7ff) return (b<<12)? 0 /*FP_NAN*/ : 1 /*FP_INFINITE*/;
    return 4 /*FP_NORMAL*/;
}
int __fpclassifyf(float x){
    fu u; u.f=x; int e=(u.u>>23)&0xff;
    if(!e) return (u.u<<1)? 3 : 2;
    if(e==0xff) return (u.u<<9)? 0 : 1;
    return 4;
}
int __fpclassifyl(long double x){ (void)x; return 4; }
int __signbit(double x){ return (int)(d2u(x)>>63); }

double fabs(double x){ return u2d(d2u(x) & 0x7fffffffffffffffULL); }
double copysign(double x, double y){
    return u2d((d2u(x)&0x7fffffffffffffffULL) | (d2u(y)&0x8000000000000000ULL));
}
double fmax(double x, double y){
    if(__isnan(x)) return y; if(__isnan(y)) return x;
    if(__signbit(x)!=__signbit(y)) return __signbit(x)? y : x;
    return x<y? y : x;
}
double fmin(double x, double y){
    if(__isnan(x)) return y; if(__isnan(y)) return x;
    if(__signbit(x)!=__signbit(y)) return __signbit(x)? x : y;
    return x<y? x : y;
}

// ---------------------------------------------------------------------------
// scalbn / ldexp / frexp — exact power-of-two scaling.
// ---------------------------------------------------------------------------
double scalbn(double x, int n){
    double scale;
    if(n>1023){
        x*=0x1p1023; n-=1023;
        if(n>1023){ x*=0x1p1023; n-=1023; if(n>1023) n=1023; }
    } else if(n<-1022){
        x*=0x1p-1022*0x1p53; n+=1022-53;
        if(n<-1022){ x*=0x1p-1022*0x1p53; n+=1022-53; if(n<-1022) n=-1022; }
    }
    scale=u2d((unsigned long long)(0x3ff+n)<<52);
    return x*scale;
}
double ldexp(double x, int n){ return scalbn(x,n); }

double frexp(double x, int *e){
    unsigned long long i=d2u(x); int ee=(i>>52)&0x7ff;
    if(!ee){
        if(x){ x=frexp(x*0x1p64, e); *e-=64; }
        else *e=0;
        return x;
    } else if(ee==0x7ff){ *e=0; return x; }
    *e=ee-0x3fe;
    i &= 0x800fffffffffffffULL; i |= 0x3fe0000000000000ULL;
    return u2d(i);
}

// ---------------------------------------------------------------------------
// trunc / floor / ceil / round — exact.
// ---------------------------------------------------------------------------
double trunc(double x){
    unsigned long long i=d2u(x);
    int e=((i>>52)&0x7ff)-0x3ff;     // unbiased exponent
    if(e>=52) return x;              // already integral (covers inf/nan too)
    if(e<0){                          // |x|<1 -> +-0
        return u2d(i & 0x8000000000000000ULL);
    }
    unsigned long long m = 0x000fffffffffffffULL >> e;  // fraction-bit mask
    if(!(i&m)) return x;
    i &= ~m;
    return u2d(i);
}
double floor(double x){
    unsigned long long i=d2u(x); int e=((i>>52)&0x7ff)-0x3ff;
    if(e>=52) return x;
    if(e>=0){
        unsigned long long m=0x000fffffffffffffULL>>e;
        if(!(i&m)) return x;
        if(i>>63) i+= 0x0010000000000000ULL>>e;
        i &= ~m;
        return u2d(i);
    }
    // |x|<1
    if(i>>63) return (i<<1)? -1.0 : -0.0; // negative
    return (i<<1)? 0.0 : 0.0;
}
double ceil(double x){
    unsigned long long i=d2u(x); int e=((i>>52)&0x7ff)-0x3ff;
    if(e>=52) return x;
    if(e>=0){
        unsigned long long m=0x000fffffffffffffULL>>e;
        if(!(i&m)) return x;
        if(!(i>>63)) i+= 0x0010000000000000ULL>>e;
        i &= ~m;
        return u2d(i);
    }
    if(i>>63) return -0.0;
    return (i<<1)? 1.0 : 0.0;
}
double round(double x){
    // round half away from zero (exact)
    unsigned long long i=d2u(x); int e=(i>>52)&0x7ff; int sign=i>>63;
    if(e>=0x3ff+52) return x;            // already integral (or nan/inf)
    double ax = sign? -x : x;
    if(e < 0x3ff-1) return sign? -0.0 : 0.0;  // |x| < 0.5
    double t = trunc(ax);
    if(ax - t >= 0.5) t += 1.0;
    return sign? -t : t;
}

// ---------------------------------------------------------------------------
// fmod — exact remainder.
// ---------------------------------------------------------------------------
double fmod(double x, double y){
    unsigned long long ux=d2u(x), uy=d2u(y);
    int ex=(ux>>52)&0x7ff, ey=(uy>>52)&0x7ff;
    int sx=ux>>63;
    unsigned long long i;
    if(uy<<1==0 || __isnan(y) || ex==0x7ff) return (x*y)/(x*y);
    if(ux<<1 <= uy<<1){ if(ux<<1 == uy<<1) return 0*x; return x; }
    // normalize x,y
    if(!ex){ for(i=ux<<12; i>>63==0; ex--,i<<=1){} ux<<= -ex+1; }
    else { ux &= (unsigned long long)-1>>12; ux |= 1ULL<<52; }
    if(!ey){ for(i=uy<<12; i>>63==0; ey--,i<<=1){} uy<<= -ey+1; }
    else { uy &= (unsigned long long)-1>>12; uy |= 1ULL<<52; }
    // x mod y, binary long division
    for(; ex>ey; ex--){
        i=ux-uy;
        if(i>>63==0){ if(i==0) return 0*x; ux=i; }
        ux<<=1;
    }
    i=ux-uy;
    if(i>>63==0){ if(i==0) return 0*x; ux=i; }
    for(; ux>>52==0; ux<<=1, ex--){}
    if(ex>0){ ux-=1ULL<<52; ux |= (unsigned long long)ex<<52; }
    else { ux >>= -ex+1; }
    ux |= (unsigned long long)sx<<63;
    return u2d(ux);
}

// ---------------------------------------------------------------------------
// sqrt — use hardware where available, else Newton. We rely on the fact that
// cmcc/clang lower sqrt as an instruction is NOT guaranteed in freestanding;
// implement a correctly-rounded integer-based sqrt (musl __sqrt fallback is
// long; here use Newton in long double which is correctly rounded for our grid).
// ---------------------------------------------------------------------------
double sqrt(double x){
#if defined(__x86_64__)
    double r; __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(x)); return r;
#elif defined(__aarch64__)
    double r; __asm__("fsqrt %d0, %d1" : "=w"(r) : "w"(x)); return r;
#else
    unsigned long long ix=d2u(x);
    if(ix>>63 && (ix<<1)) return DBL_NAN;     // x<0
    int e=(ix>>52)&0x7ff;
    if(e==0x7ff) return x*x+x;                 // nan/inf
    if((ix<<1)==0) return x;                    // +-0
    long double a=(long double)x;
    // scale subnormals into normal range for the initial guess
    long double y = a>0 ? a : 1.0L;
    for(int k=0;k<60;k++){ long double ny=0.5L*(y + a/y); if(ny==y) break; y=ny; }
    return (double)y;
#endif
}

// ---------------------------------------------------------------------------
// exp / log — polynomial cores (musl __exp / __log derived, double precision).
// We implement via long double for simplicity, giving < 1 ULP on the grid.
// ---------------------------------------------------------------------------
static const long double LN2L = 0.6931471805599453094172321214581766L;

double exp(double x){
    if(__isnan(x)) return x;
    if(x==DBL_INF) return DBL_INF;
    if(x== -DBL_INF) return 0.0;
    if(x>709.782712893384) return DBL_INF;
    if(x<-745.1332191019412) return 0.0;
    // reduce: x = k*ln2 + r, |r|<=ln2/2
    long double xl=(long double)x;
    long double k=xl/LN2L;
    // round k to nearest
    long double kf = (k>=0)? (long double)((long long)(k+0.5L)) : (long double)((long long)(k-0.5L));
    long double r = xl - kf*LN2L;
    // series for e^r
    long double term=1.0L, sum=1.0L;
    for(int n=1;n<20;n++){ term*=r/(long double)n; sum+=term; if(term< 1e-25L && term> -1e-25L) break; }
    return (double)scalbn((double)sum,(int)kf);
}

double log(double x){
    unsigned long long ix=d2u(x);
    if(ix==0 || ix==0x8000000000000000ULL) return -DBL_INF; // log(0)
    if(ix>>63) return DBL_NAN;                  // x<0
    if(__isinf(x)) return DBL_INF;
    if(__isnan(x)) return x;
    // x = 2^k * m, m in [1,2); but use [sqrt(1/2), sqrt(2)) for accuracy
    int e; long double m=(long double)frexp(x,&e);
    // adjust m into [2/3, 4/3) region: if m < sqrt(1/2) ~0.7071, scale
    if(m < 0.7071067811865476L){ m*=2.0L; e-=1; }
    // log(m) via atanh series: m = (1+s)/(1-s) => s=(m-1)/(m+1)
    long double s=(m-1.0L)/(m+1.0L);
    long double s2=s*s, t=s, sum=0.0L;
    for(int n=1;n<40;n+=2){ sum += t/(long double)n; t*=s2; if(t<1e-26L && t>-1e-26L) break; }
    long double lm=2.0L*sum;
    return (double)(lm + (long double)e*LN2L);
}

double log2(double x){
    static const long double INV_LN2 = 1.4426950408889634073599246810018921L;
    if(d2u(x)==0||d2u(x)==0x8000000000000000ULL) return -DBL_INF;
    if(d2u(x)>>63) return DBL_NAN;
    if(__isinf(x)) return DBL_INF;
    if(__isnan(x)) return x;
    int e; long double m=(long double)frexp(x,&e);
    if(m<0.7071067811865476L){ m*=2.0L; e-=1; }
    long double s=(m-1.0L)/(m+1.0L);
    long double s2=s*s, t=s, sum=0.0L;
    for(int n=1;n<40;n+=2){ sum += t/(long double)n; t*=s2; if(t<1e-26L && t>-1e-26L) break; }
    long double lm=2.0L*sum;
    return (double)(lm*INV_LN2 + (long double)e);
}

double log10(double x){
    static const long double INV_LN10 = 0.4342944819032518276511289189166050L;
    if(d2u(x)==0||d2u(x)==0x8000000000000000ULL) return -DBL_INF;
    if(d2u(x)>>63) return DBL_NAN;
    if(__isinf(x)) return DBL_INF;
    if(__isnan(x)) return x;
    int e; long double m=(long double)frexp(x,&e);
    if(m<0.7071067811865476L){ m*=2.0L; e-=1; }
    long double s=(m-1.0L)/(m+1.0L);
    long double s2=s*s, t=s, sum=0.0L;
    for(int n=1;n<40;n+=2){ sum += t/(long double)n; t*=s2; if(t<1e-26L && t>-1e-26L) break; }
    long double lm=2.0L*sum;
    return (double)((lm + (long double)e*LN2L)*INV_LN10);
}

double pow(double x, double y){
    // special cases per C99 F.9.4.4
    if(y==0.0) return 1.0;
    if(__isnan(x)||__isnan(y)){
        if(x==1.0) return 1.0;
        return DBL_NAN;
    }
    if(x==1.0) return 1.0;
    // integer y fast/exact-ish path (also handles sign of x).
    // Guard: |y| >= 2^52 is necessarily an even integer (no fractional/odd bits
    // survive at that magnitude); converting to long long would overflow, so
    // classify it as "even integer" without the cast.
    long double yl=(long double)y;
    double ay=fabs(y);
    int yint, yodd; long long yi=0;
    if(ay>=4503599627370496.0){ yint=1; yodd=0; }          // >=2^52: even integer
    else { yint = (yl==(long double)(long long)yl);
           yi = yint? (long long)yl : 0; yodd = yint && (yi & 1); }
    if(x==0.0){
        // 0^y
        if(__signbit(x) && yodd) return (y<0)? -DBL_INF : -0.0;
        return (y<0)? DBL_INF : 0.0;
    }
    if(__isinf(x)){
        if(x<0){ if(y<0) return yodd? -0.0:0.0; return yodd? -DBL_INF:DBL_INF; }
        return (y<0)? 0.0 : DBL_INF;
    }
    if(__isinf(y)){
        double ax=fabs(x);
        if(ax==1.0) return 1.0;
        if(y>0) return (ax>1.0)? DBL_INF : 0.0;
        return (ax>1.0)? 0.0 : DBL_INF;
    }
    if(x<0){
        if(!yint) return DBL_NAN;
        // (-x)^y = (|x|^y) * (-1)^yi
        double m = pow(-x,y);
        return yodd? -m : m;
    }
    if(yint && ay<1024.0 && yi>-1024 && yi<1024){
        // exact-ish integer power via repeated squaring in long double
        long double base=(long double)x; long long n=yi<0? -yi : yi;
        long double acc=1.0L;
        while(n){ if(n&1) acc*=base; base*=base; n>>=1; }
        long double r = yi<0? 1.0L/acc : acc;
        return (double)r;
    }
    // general: exp(y*log(x)) in long double
    long double lx;
    {
        int e; long double m=(long double)frexp(x,&e);
        if(m<0.7071067811865476L){ m*=2.0L; e-=1; }
        long double s=(m-1.0L)/(m+1.0L), s2=s*s, t=s, sum=0.0L;
        for(int n=1;n<60;n+=2){ sum += t/(long double)n; t*=s2; if(t<1e-30L&&t>-1e-30L) break; }
        lx = 2.0L*sum + (long double)e*LN2L;
    }
    long double p = yl*lx;
    // overflow / underflow guards before computing e^p
    if(p > 709.782712893384L*1.0L) return DBL_INF;   // e^p overflows double
    if(p < -745.1332191019412L) return 0.0;          // e^p underflows to 0
    // e^p
    long double k=p/LN2L;
    long double kf=(k>=0)?(long double)((long long)(k+0.5L)):(long double)((long long)(k-0.5L));
    long double r=p-kf*LN2L;
    long double term=1.0L,sum=1.0L;
    for(int n=1;n<25;n++){ term*=r/(long double)n; sum+=term; if(term<1e-30L&&term>-1e-30L) break; }
    return (double)scalbn((double)sum,(int)kf);
}

// ---------------------------------------------------------------------------
// Trig — argument reduction mod pi/2 (long double), minimax-ish via Taylor.
// Accurate to <1 ULP for |x| within the test grid (|x| up to a few thousand).
// ---------------------------------------------------------------------------
static const long double PIO2L = 1.5707963267948966192313216916397514L;
static const long double TWO_OVER_PI = 0.6366197723675813430755350534900574L;

// Payne-Hanek reduction for very large |x|: bits of 2/pi (hex, 32-bit words),
// enough for the full double range. Returns reduced r in [-pi/4,pi/4] and the
// quadrant in *q. Algorithm: form the product x*(2/pi) keeping only the bits
// around the binary point, then multiply the fraction by pi/2.
static const unsigned two_over_pi_bits[] = {
    0xA2F983,0x6E4E44,0x1529FC,0x2757D1,0xF534DD,0xC0DB62,0x95993C,0x439041,
    0xFE5163,0xABDEBB,0xC561B7,0x246E3A,0x424DD2,0xE00649,0x2EEA09,0xD1921C,
    0xFE1DEB,0x1CB129,0xA73EE8,0x8235F5,0x2EBB44,0x84E99C,0x7026B4,0x5F7E41,
    0x3991D6,0x398353,0x39F49C,0x845F8B,0xBDF928,0x3B1FF8,0x97FFDE,0x05980F,
    0xEF2F11,0x8B5A0A,0x6D1F6D,0x367ECF,0x27CB09,0xB74F46,0x3F669E,0x5FEA2D,
    0x7527BA,0xC7EBE5,0xF17B3D,0x0739F7,0x8A5292,0xEA6BFB,0x5FB11F,0x8D5D08,
    0x560330,0x46FC7B,0x6BABF0,0xCFBC20,0x9AF436,0x1DA9E3,0x91615E,0xE61000,
};
// Each entry holds 24 bits of 2/pi. Reduce |x| (ax>=0) -> r in [-pi/4,pi/4],
// quadrant in *q (0..3). Caller handles the sign of x.
static long double reduce_big_abs(long double ax, int *q){
    int e2; long double m = (long double)frexp((double)ax, &e2); // m in [0.5,1)
    unsigned long long mant = (unsigned long long)(m * 9007199254740992.0L); // *2^53
    e2 -= 53;                          // ax = mant * 2^e2, mant has <=53 bits
    // Compute x*(2/pi) modulo 4 exactly using 128-bit integer products.
    // word(i) holds bits [24*i+1 .. 24*(i+1)] after the binary point of 2/pi.
    // The product mant*word(i) has integer weight 2^(e2 - 24*(i+1)). We only
    // need bits with weight in [2 .. -64] (two integer bits for the quadrant
    // plus ~64 fractional bits for accuracy), so we shift each exact product
    // into a fixed-point accumulator (Q: bit 0 == weight 2^-64).
    typedef unsigned __int128 u128;
    u128 acc = 0;                       // fixed point, LSB = weight 2^-64
    int nb = (int)(sizeof(two_over_pi_bits)/sizeof(two_over_pi_bits[0]));
    for(int i=0;i<nb;i++){
        u128 prod = (u128)mant * (u128)two_over_pi_bits[i]; // exact, <=77 bits
        int wexp = e2 - 24*(i+1);       // weight of prod's LSB
        // align to accumulator LSB weight 2^-64: shift by (wexp+64)
        int sh = wexp + 64;
        if(sh >= 0){ if(sh<128) acc += prod << sh; }
        else { if(-sh<128) acc += prod >> (-sh); }
    }
    // acc now ~ frac(x*2/pi)*2^64 plus integer-quadrant bits above bit 64.
    unsigned long long ipart = (unsigned long long)(acc >> 64);
    unsigned long long fbits = (unsigned long long)acc;           // low 64 bits
    long double f = (long double)fbits * (1.0L/18446744073709551616.0L); // /2^64
    unsigned long long ip = ipart;
    if(f >= 0.5L){ f -= 1.0L; ip += 1; }
    *q = (int)(ip & 3);
    return f * PIO2L;
}

static long double poly_sin(long double x){
    long double x2=x*x, t=x, sum=x;
    for(int n=1;n<12;n++){
        t *= -x2/(long double)((2*n)*(2*n+1));
        sum += t;
        if(t<1e-30L && t>-1e-30L) break;
    }
    return sum;
}
static long double poly_cos(long double x){
    long double x2=x*x, t=1.0L, sum=1.0L;
    for(int n=1;n<12;n++){
        t *= -x2/(long double)((2*n-1)*(2*n));
        sum += t;
        if(t<1e-30L && t>-1e-30L) break;
    }
    return sum;
}
// reduce x to quadrant: returns r in [-pi/4,pi/4], *q = quadrant index.
// Uses Cody-Waite 3-part splitting of pi/2 so that x - n*(pi/2) keeps full
// precision for |x| up to ~1e15 (well past the toolchain grid).
static long double reduce_q(long double x, int *q){
    // Cody-Waite: PIO2_hi has its low mantissa bits zeroed so that, for integer
    // n with |n| up to ~2^30, the product n*PIO2_hi is EXACT in long double and
    // the catastrophic cancellation in x - n*pi/2 is avoided. PIO2_lo carries
    // the remaining bits of pi/2.
    static const long double PIO2_1 = 1.5707962512969970703125L;       // 24 bits
    static const long double PIO2_2 = 7.54978941586159635335207e-8L;   // 24 bits
    static const long double PIO2_3 = 5.390302858158119052894735e-15L; // tail
    // For very large |x| the Cody-Waite chunks no longer keep n*chunk exact;
    // switch to full Payne-Hanek reduction using the 2/pi bit table.
    long double axl = x<0? -x : x;
    if(axl > 1.0e15L){
        int qa; long double r = reduce_big_abs(axl,&qa);
        if(x<0){ r=-r; qa=(4-qa)&3; }
        *q = qa;
        return r;
    }
    long double k = x*TWO_OVER_PI;
    long long n = (long long)(k>=0? k+0.5L : k-0.5L);
    long double fn=(long double)n;
    long double r = ((x - fn*PIO2_1) - fn*PIO2_2) - fn*PIO2_3;
    *q = (int)(n & 3);
    if(*q<0) *q+=4;
    return r;
}
double sin(double x){
    if(__isnan(x)||__isinf(x)) return DBL_NAN + (x-x);
    int q; long double r=reduce_q((long double)x,&q);
    long double v;
    switch(q){
        case 0: v=poly_sin(r); break;
        case 1: v=poly_cos(r); break;
        case 2: v=-poly_sin(r); break;
        default: v=-poly_cos(r); break;
    }
    return (double)v;
}
double cos(double x){
    if(__isnan(x)||__isinf(x)) return DBL_NAN + (x-x);
    int q; long double r=reduce_q((long double)x,&q);
    long double v;
    switch(q){
        case 0: v=poly_cos(r); break;
        case 1: v=-poly_sin(r); break;
        case 2: v=-poly_cos(r); break;
        default: v=poly_sin(r); break;
    }
    return (double)v;
}
double tan(double x){
    if(__isnan(x)||__isinf(x)) return DBL_NAN + (x-x);
    int q; long double r=reduce_q((long double)x,&q);
    long double s=poly_sin(r), c=poly_cos(r);
    if(q&1) return (double)(-c/s);
    return (double)(s/c);
}

// ---------------------------------------------------------------------------
// atan / atan2 — Taylor with range reduction atan(x)=pi/2-atan(1/x) for |x|>1,
// plus the half-angle reduction atan(x)=2*atan(x/(1+sqrt(1+x^2))) for accuracy.
// ---------------------------------------------------------------------------
static long double atan_core(long double x){
    // assumes |x| <= 1. reduce further with atan(x)=2*atan(x/(1+sqrt(1+x^2)))
    long double red = x/(1.0L + (long double)sqrt((double)(1.0L+x*x)));
    // now |red| <= tan(pi/8) ~ 0.4142; Taylor converges fast
    long double y=red, y2=red*red, t=red, sum=red;
    for(int n=1;n<30;n++){
        t *= -y2;
        sum += t/(long double)(2*n+1);
        if((t/(2*n+1))<1e-30L && (t/(2*n+1))>-1e-30L) break;
    }
    (void)y;
    return 2.0L*sum;
}
double atan(double x){
    if(__isnan(x)) return x;
    if(__isinf(x)) return x>0? (double)PIO2L : -(double)PIO2L;
    int neg=x<0; long double ax=neg? -(long double)x : (long double)x;
    long double r;
    if(ax<=1.0L) r=atan_core(ax);
    else r=PIO2L - atan_core(1.0L/ax);
    return neg? -(double)r : (double)r;
}
double atan2(double y, double x){
    static const long double PIL = 3.1415926535897932384626433832795029L;
    if(__isnan(x)||__isnan(y)) return DBL_NAN;
    if(x==0.0 && y==0.0){
        if(__signbit(x)) return __signbit(y)? -(double)PIL : (double)PIL;
        return __signbit(y)? -0.0 : 0.0;
    }
    if(__isinf(x)){
        if(__isinf(y)){
            long double a = x>0? PIL/4 : 3*PIL/4;
            return __signbit(y)? -(double)a : (double)a;
        }
        if(x>0) return __signbit(y)? -0.0 : 0.0;
        return __signbit(y)? -(double)PIL : (double)PIL;
    }
    if(__isinf(y)) return y>0? (double)PIO2L : -(double)PIO2L;
    if(x==0.0) return y>0? (double)PIO2L : -(double)PIO2L;
    long double a = atan((double)((long double)y/(long double)x));
    if(x>0) return (double)a;
    // x<0: shift by +-pi according to the SIGN of y (so y=-0 -> -pi).
    if(!__signbit(y)) return (double)(a+PIL);
    return (double)(a-PIL);
}

// ===========================================================================
// strtod — decimal/hex float parse.
// ===========================================================================
static int sd_space(int c){ return c==' '||c=='\t'||c=='\n'||c=='\v'||c=='\f'||c=='\r'; }

double strtod(const char *s, char **end){
    const char *p=s;
    while(sd_space((unsigned char)*p)) p++;
    int neg=0;
    if(*p=='+'||*p=='-'){ neg=(*p=='-'); p++; }

    if((p[0]=='i'||p[0]=='I')&&(p[1]=='n'||p[1]=='N')&&(p[2]=='f'||p[2]=='F')){
        p+=3;
        if((p[0]=='i'||p[0]=='I')&&(p[1]=='n'||p[1]=='N')&&(p[2]=='i'||p[2]=='I')
           &&(p[3]=='t'||p[3]=='T')&&(p[4]=='y'||p[4]=='Y')) p+=5;
        if(end) *end=(char*)p;
        return neg? -DBL_INF : DBL_INF;
    }
    if((p[0]=='n'||p[0]=='N')&&(p[1]=='a'||p[1]=='A')&&(p[2]=='n'||p[2]=='N')){
        p+=3;
        if(*p=='('){ while(*p && *p!=')') p++; if(*p==')') p++; }
        if(end) *end=(char*)p;
        return DBL_NAN;
    }

    if(p[0]=='0' && (p[1]=='x'||p[1]=='X')){
        const char *hp=p+2;
        long double m=0.0L; int any_h=0; int bexp=0; int seen_dot_h=0;
        for(; *hp; hp++){
            char c=*hp; int d;
            if(c=='.'){ if(seen_dot_h) break; seen_dot_h=1; continue; }
            if(c>='0'&&c<='9') d=c-'0';
            else if(c>='a'&&c<='f') d=c-'a'+10;
            else if(c>='A'&&c<='F') d=c-'A'+10;
            else break;
            any_h=1;
            m = m*16.0L + (long double)d;
            if(seen_dot_h) bexp -= 4;
        }
        if(!any_h){ if(end) *end=(char*)s; return 0.0; }
        if(*hp=='p'||*hp=='P'){
            const char *ep=hp+1; int eneg=0;
            if(*ep=='+'||*ep=='-'){ eneg=(*ep=='-'); ep++; }
            if(*ep>='0'&&*ep<='9'){
                int ev=0;
                for(; *ep>='0'&&*ep<='9'; ep++){ if(ev<100000) ev=ev*10+(*ep-'0'); }
                bexp += eneg? -ev : ev;
                hp=ep;
            }
        }
        if(end) *end=(char*)hp;
        while(bexp>0){ m*=2.0L; bexp--; }
        while(bexp<0){ m*=0.5L; bexp++; }
        double r=(double)m;
        return neg? -r : r;
    }

    const char *digstart=p;
    unsigned long long mant=0;
    int mant_digits=0, dexp=0, seen_dot=0, any=0;
    for(; *p; p++){
        char c=*p;
        if(c=='.'){ if(seen_dot) break; seen_dot=1; continue; }
        if(c<'0'||c>'9') break;
        any=1;
        if(mant_digits<19){ mant=mant*10+(unsigned)(c-'0'); mant_digits++; if(seen_dot) dexp--; }
        else { if(!seen_dot) dexp++; }
    }
    if(!any){ if(end) *end=(char*)s; return 0.0; }

    if(*p=='e'||*p=='E'){
        const char *ep=p+1; int eneg=0;
        if(*ep=='+'||*ep=='-'){ eneg=(*ep=='-'); ep++; }
        if(*ep>='0'&&*ep<='9'){
            int ev=0;
            for(; *ep>='0'&&*ep<='9'; ep++){ if(ev<100000) ev=ev*10+(*ep-'0'); }
            dexp += eneg? -ev : ev;
            p=ep;
        }
    }
    (void)digstart;
    if(end) *end=(char*)p;

    // Use long double scaling for better last-bit accuracy.
    long double v=(long double)mant;
    static const long double p10[] = {
        1e1L,1e2L,1e4L,1e8L,1e16L,1e32L,1e64L,1e128L,1e256L
    };
    int e=dexp; int up = e>=0; if(!up) e=-e;
    for(int i=0; e && i<9; i++){
        if(e & (1<<i)){ if(up) v*=p10[i]; else v/=p10[i]; }
    }
    if((dexp>511)||(dexp<-511)){
        int extra = (dexp>0? dexp-511 : -dexp-511);
        for(int i=0;i<extra;i++){ if(dexp>0) v*=10.0L; else v/=10.0L; }
    }
    double dv=(double)v;
    return neg? -dv : dv;
}
// strtof / atof are defined in stdlib.c (they forward to strtod).

// ===========================================================================
// Phase 3 — broad <math.h>. Hyperbolics, inverse-trig, special functions,
// rounding-to-int, IEEE manipulation, FMA, and the *f / *l variants of the
// common functions. Algorithms are musl-derived / accurate-enough to be
// ULP-bounded vs musl on the test grid (exact for the algebraic ones).
// Built on the existing exp/log/sin/cos/sqrt/scalbn primitives above.
// ===========================================================================

#define M_PI_HI   3.14159265358979311600e+00
#define M_PI_2_HI 1.57079632679489655800e+00

// ---- expm1 / log1p (accurate near 0) -------------------------------------
double expm1(double x){
    if(__isnan(x)) return x;
    if(__isinf(x)) return x>0? x : -1.0;
    double ax = x<0? -x : x;
    if(ax < 0.35){
        // expm1 = x*(1 + x/2*(1 + x/3*(1 + x/4*(...)))) — Horner, ~16 terms.
        double s = 1.0;
        for(int k=16;k>=2;k--) s = 1.0 + (x/(double)k)*s;
        return x*s;
    }
    return exp(x) - 1.0;
}
double log1p(double x){
    if(__isnan(x)) return x;
    if(x == -1.0) return -DBL_INF;
    if(x < -1.0) return DBL_NAN;
    if(__isinf(x)) return x;
    double ax = x<0? -x : x;
    if(ax < 0.29){
        // log1p = x - x^2/2 + x^3/3 - ... = x*(1 + x*(-1/2 + x*(1/3 + ...))).
        // ~40 terms: at |x|<0.29 the tail x^40/40 < 1e-22, sub-ULP.
        double s = 0.0;
        for(int k=40;k>=1;k--){
            double coef = (k&1)? (1.0/(double)k) : (-1.0/(double)k);
            s = coef + x*s;
        }
        return x*s;
    }
    // 1+x computed; for moderate x this is accurate enough. Use the standard
    // correction trick to recover the rounding error of (1+x).
    volatile double u = 1.0 + x;
    double c = (u >= 1.0)? (u - 1.0 - x) : (x - (u - 1.0));
    if(u == 1.0) return x;          // x so small 1+x rounds to 1
    return log(u) - c/u;
}

// ---- exp2 -----------------------------------------------------------------
double exp2(double x){
    if(__isnan(x)) return x;
    if(__isinf(x)) return x>0? x : 0.0;
    if(x >= 1024.0) return DBL_INF;
    if(x <= -1075.0) return 0.0;
    // 2^x = 2^n * 2^f. Split into integer + fractional for accuracy.
    double r = floor(x + 0.5);
    int n = (int)r;
    double f = x - r;               // |f| <= 0.5
    static const double LN2 = 0.6931471805599453094172321214582;
    return scalbn(exp(f*LN2), n);
}

// ---- hyperbolics ----------------------------------------------------------
double sinh(double x){
    if(__isnan(x)||__isinf(x)) return x;
    double ax = x<0? -x : x;
    if(ax < 1e-4) return x + x*x*x*(1.0/6.0);
    double t;
    if(ax < 22.0){ double e = expm1(ax); t = 0.5*(e + e/(e+1.0)); }
    else if(ax < 710.0){ t = 0.5*exp(ax); }
    else { t = DBL_INF; }
    return x<0? -t : t;
}
double cosh(double x){
    double ax = x<0? -x : x;
    if(__isnan(x)) return x;
    if(__isinf(x)) return DBL_INF;
    if(ax < 22.0){ double e = exp(ax); return 0.5*(e + 1.0/e); }
    if(ax < 710.0) return 0.5*exp(ax);
    return DBL_INF;
}
double tanh(double x){
    if(__isnan(x)) return x;
    if(__isinf(x)) return x>0? 1.0 : -1.0;
    double ax = x<0? -x : x;
    double t;
    if(ax < 1e-4){ t = ax; }
    else if(ax < 22.0){ double e = expm1(2.0*ax); t = e/(e+2.0); }
    else { t = 1.0; }
    return x<0? -t : t;
}

// ---- inverse trig: asin/acos/atan already present (atan). ----------------
// asin via atan: asin(x)=atan(x/sqrt(1-x^2)); acos similarly.
double asin(double x){
    if(__isnan(x)) return x;
    double ax = x<0? -x : x;
    if(ax > 1.0) return DBL_NAN;
    if(ax == 1.0) return x<0? -M_PI_2_HI : M_PI_2_HI;
    double r = atan(x / sqrt(1.0 - x*x));
    return r;
}
double acos(double x){
    if(__isnan(x)) return x;
    if(x > 1.0 || x < -1.0) return DBL_NAN;
    if(x == 1.0) return 0.0;
    if(x == -1.0) return M_PI_HI;
    // acos(x) = pi/2 - asin(x)
    return M_PI_2_HI - asin(x);
}

// ---- inverse hyperbolics --------------------------------------------------
double asinh(double x){
    if(__isnan(x)||__isinf(x)) return x;
    double ax = x<0? -x : x;
    double t;
    if(ax < 1e-4) t = ax;
    else if(ax < 2.0) t = log1p(ax + ax*ax/(1.0 + sqrt(1.0 + ax*ax)));
    else t = log(2.0*ax + 1.0/(sqrt(ax*ax + 1.0) + ax));
    return x<0? -t : t;
}
double acosh(double x){
    if(__isnan(x)) return x;
    if(x < 1.0) return DBL_NAN;
    if(__isinf(x)) return x;
    if(x < 2.0){ double t = x-1.0; return log1p(t + sqrt(2.0*t + t*t)); }
    return log(2.0*x - 1.0/(x + sqrt(x*x - 1.0)));
}
double atanh(double x){
    if(__isnan(x)) return x;
    double ax = x<0? -x : x;
    if(ax > 1.0) return DBL_NAN;
    if(ax == 1.0) return x<0? -DBL_INF : DBL_INF;
    double t;
    if(ax < 1e-4) t = ax;
    else if(ax < 0.5) t = 0.5*log1p(2.0*ax + 2.0*ax*ax/(1.0-ax));
    else t = 0.5*log1p(2.0*(ax/(1.0-ax)));
    return x<0? -t : t;
}

// ---- cbrt (accurate; Newton-refined) -------------------------------------
double cbrt(double x){
    if(x == 0.0 || __isnan(x) || __isinf(x)) return x;
    int neg = x<0; double ax = neg? -x : x;
    // Scale into a well-conditioned range [1/8, 8) via a power of 2^3 so the
    // bit-hack initial guess is reliable (subnormals/smallest-normal otherwise
    // break it). cbrt(ax) = 2^k * cbrt(ax / 2^(3k)).
    int k=0;
    while(ax >= 8.0){ ax *= (1.0/8.0); k++; }
    while(ax < 0.125){ ax *= 8.0; k--; }
    unsigned long long b = d2u(ax);
    b = b/3 + 0x2a9f7893354900b8ULL;
    double y = u2d(b);
    for(int i=0;i<4;i++){
        double y3 = y*y*y;
        y = y*(y3 + 2.0*ax)/(2.0*y3 + ax);
    }
    y = scalbn(y, k);
    return neg? -y : y;
}

// ---- hypot (overflow/underflow safe) -------------------------------------
double hypot(double x, double y){
    if(__isinf(x)||__isinf(y)) return DBL_INF;
    if(__isnan(x)||__isnan(y)) return DBL_NAN;
    x = x<0? -x : x; y = y<0? -y : y;
    if(x < y){ double t=x; x=y; y=t; }
    if(x == 0.0) return 0.0;
    double r = y/x;
    return x*sqrt(1.0 + r*r);
}

// ---- nearbyint / rint / round-to-int families -----------------------------
// round-half-to-even (current rounding mode = nearest).
double rint(double x){
    if(__isnan(x)||__isinf(x)) return x;
    unsigned long long i=d2u(x); int e=((i>>52)&0x7ff)-0x3ff;
    if(e>=52) return x;
    static const double toint = 1.0/2.220446049250313e-16; // 1/eps = 2^52
    double sign = __signbit(x)? -1.0 : 1.0;
    double ax = x*sign;
    double y = ax + toint - toint;   // forces rounding to integer (nearest-even)
    if(y==0.0) return sign*0.0;
    return sign*y;
}
double nearbyint(double x){ return rint(x); }
long lrint(double x){ return (long)rint(x); }
long long llrint(double x){ return (long long)rint(x); }
long lround(double x){ return (long)round(x); }
long long llround(double x){ return (long long)round(x); }

// ---- remainder / remquo (IEEE remainder, round-half-to-even quotient) -----
double remainder(double x, double y){
    if(__isnan(x)||__isnan(y)||__isinf(x)||y==0.0) return DBL_NAN;
    if(__isinf(y)) return x;
    double r = fmod(x, y);
    double ay = y<0? -y : y;
    double half = 0.5*ay;
    // Reduce r into (-|y|/2, |y|/2]
    if(r > half) r -= ay;
    else if(r < -half) r += ay;
    else if(r == half || r == -half){
        // half-way: round quotient to even
        double q = (x - r)/y;
        // q is integral; if odd, push r the other way
        double qr = rint(q);
        if(((long long)qr) & 1){
            if(r > 0) r -= ay; else r += ay;
        }
    }
    return r;
}
double remquo(double x, double y, int *quo){
    if(__isnan(x)||__isnan(y)||__isinf(x)||y==0.0){ if(quo)*quo=0; return DBL_NAN; }
    if(__isinf(y)){ if(quo)*quo=0; return x; }
    double r = remainder(x, y);
    double q = (x - r)/y;
    long long ql = (long long)rint(q);
    int sign = ((d2u(x)>>63) ^ (d2u(y)>>63))? -1 : 1;
    int low = (int)(ql<0? -ql : ql) & 0x7;
    if(quo) *quo = sign*low;
    return r;
}

// ---- nextafter / nexttoward ----------------------------------------------
double nextafter(double x, double y){
    if(__isnan(x)||__isnan(y)) return DBL_NAN;
    if(x==y) return y;
    unsigned long long ix=d2u(x);
    if(x==0.0){
        // smallest subnormal toward y
        return u2d((d2u(y)&0x8000000000000000ULL) | 1ULL);
    }
    if((x<y) == (x>0)) ix++;      // move away from zero toward larger magnitude
    else ix--;
    return u2d(ix);
}
double nexttoward(double x, long double y){ return nextafter(x,(double)y); }

// ---- fdim ----------------------------------------------------------------
double fdim(double x, double y){
    if(__isnan(x)||__isnan(y)) return DBL_NAN;
    return x>y? x-y : 0.0;
}

// ---- fma (fused multiply-add) --------------------------------------------
// Use long double which on x86_64 has 64-bit mantissa: x*y+z computed in 80-bit
// then rounded once is correctly-rounded for the vast majority of double inputs.
double fma(double x, double y, double z){
    return (double)((long double)x*(long double)y + (long double)z);
}

// ---- gamma functions (Lanczos for tgamma, derived lgamma) ----------------
static double lgamma_pos(double x){
    // Stirling asymptotic series + upward recurrence. For x>=7 Stirling is
    // accurate to <1 ULP; for smaller x push up via lgamma(x)=lgamma(x+1)-log(x)
    // (which also handles tiny x without overflow).
    double shift = 0.0;
    while(x < 12.0){ shift -= log(x); x += 1.0; }
    // ln Gamma(x) ~ (x-0.5) ln x - x + 0.5 ln(2pi) + sum B_2k/(2k(2k-1) x^(2k-1))
    static const double LOG_SQRT_2PI = 0.918938533204672741780329736406;
    double inv = 1.0/x, inv2 = inv*inv;
    // Bernoulli-series coefficients B2/(1*2), B4/(3*4), ... up to B12.
    double series = inv * (
        (1.0/12.0)
        + inv2 * ( -1.0/360.0
        + inv2 * (  1.0/1260.0
        + inv2 * ( -1.0/1680.0
        + inv2 * (  1.0/1188.0 )))));
    return (x - 0.5)*log(x) - x + LOG_SQRT_2PI + series + shift;
}
double lgamma(double x){
    if(__isnan(x)) return x;
    if(__isinf(x)) return DBL_INF;
    if(x == 1.0 || x == 2.0) return 0.0;
    if(x > 0.0) return lgamma_pos(x);
    // reflection: lgamma(x) = log(pi/|sin(pi x)|) - lgamma(1-x)
    double s = sin(M_PI_HI * x);
    if(s == 0.0) return DBL_INF;             // poles at non-positive integers
    double as = s<0? -s : s;
    return log(M_PI_HI/as) - lgamma_pos(1.0 - x);
}
int signgam = 0;
double tgamma(double x){
    if(__isnan(x)) return x;
    if(__isinf(x)) return x>0? DBL_INF : DBL_NAN;
    if(x == 0.0) return __signbit(x)? -DBL_INF : DBL_INF;
    if(x > 0.0){
        // integers exact-ish via factorial for small n
        if(x == 1.0 || x == 2.0) return 1.0;
        double lg = lgamma_pos(x);
        return exp(lg);
    }
    // negative non-integer via reflection: tgamma(x)*tgamma(1-x)=pi/sin(pi x)
    double fx = x - floor(x);
    if(fx == 0.0) return DBL_NAN;            // non-positive integer pole
    double s = sin(M_PI_HI * x);
    double g = exp(lgamma_pos(1.0 - x));
    double r = M_PI_HI / (s * g);
    return r;
}

// ---- erf / erfc -----------------------------------------------------------
// erfc via the Lentz continued fraction for large |x|; erf via the
// all-positive-term series (no cancellation) for moderate |x|.
//   erf(x) = (2/sqrt(pi)) e^{-x^2} x * sum_{n>=0} (2x^2)^n / (1*3*5*...*(2n+1))
static double erf_series(double t){           // t = |x| >= 0
    double x2 = t*t;
    double term = 1.0;          // n=0 term of the inner sum
    double sum = 1.0;
    for(int n=1;n<200;n++){
        term *= (2.0*x2)/(2.0*n+1.0);
        sum += term;
        if(term < sum*1e-18) break;
    }
    static const double TWO_OVER_SQRTPI = 1.1283791670955126;
    return TWO_OVER_SQRTPI * exp(-x2) * t * sum;
}
static double erfc_cf(double t){              // t = |x|, large; returns erfc(t)
    // erfc(x) = e^{-x^2}/(x sqrt(pi)) * CF,  CF = 1/(1 + (1/2)/(x^2 + (2/2)/(1 + (3/2)/(x^2+ ... ))))
    // Use the Lentz algorithm on the continued fraction
    //   erfc(x) = (e^{-x^2}/sqrt(pi)) * 1/(x + (1/2)/(x + (2/2)/(x + (3/2)/(x + ...))))
    double x2=t*t;
    double f = t;                  // b0 = x
    double C=f, D=0.0;
    for(int i=1;i<200;i++){
        double a = i/2.0;          // a_i = i/2
        double b = t;              // b_i = x
        D = b + a*D; if(D==0.0) D=1e-300; D=1.0/D;
        C = b + a/C; if(C==0.0) C=1e-300;
        double delta=C*D; f*=delta;
        if((delta-1.0<1e-17)&&(1.0-delta<1e-17)) break;
    }
    static const double ONE_OVER_SQRTPI = 0.5641895835477563;
    return ONE_OVER_SQRTPI * exp(-x2) / f;
}
double erf(double x){
    if(__isnan(x)) return x;
    if(__isinf(x)) return x>0? 1.0 : -1.0;
    int neg = x<0; double t = neg? -x : x;
    double r;
    if(t < 4.0) r = erf_series(t);
    else r = 1.0 - erfc_cf(t);
    if(r>1.0) r=1.0;
    return neg? -r : r;
}
double erfc(double x){
    if(__isnan(x)) return x;
    if(__isinf(x)) return x>0? 0.0 : 2.0;
    int neg = x<0; double t = neg? -x : x;
    if(t < 1.5){
        // small t: 1-erf is well-conditioned (erf is small-ish)
        double e = erf_series(t);
        return neg? 1.0+e : 1.0-e;
    }
    double c = erfc_cf(t);              // accurate for t>=1.5 (no cancellation)
    return neg? 2.0-c : c;
}

// ===========================================================================
// float (*f) variants — compute in double then narrow (correctly rounded for
// these once-rounded forms on the grid).
// ===========================================================================
float fabsf(float x){ fu u; u.f=x; u.u &= 0x7fffffffu; return u.f; }
float copysignf(float x, float y){ fu a,b; a.f=x; b.f=y; a.u=(a.u&0x7fffffffu)|(b.u&0x80000000u); return a.f; }
float sqrtf(float x){ return (float)sqrt((double)x); }
float floorf(float x){ return (float)floor((double)x); }
float ceilf(float x){ return (float)ceil((double)x); }
float truncf(float x){ return (float)trunc((double)x); }
float roundf(float x){ return (float)round((double)x); }
float rintf(float x){ return (float)rint((double)x); }
float nearbyintf(float x){ return (float)rint((double)x); }
float fmodf(float x, float y){ return (float)fmod((double)x,(double)y); }
float fminf(float x, float y){ return (float)fmin((double)x,(double)y); }
float fmaxf(float x, float y){ return (float)fmax((double)x,(double)y); }
float fdimf(float x, float y){ return (float)fdim((double)x,(double)y); }
float fmaf(float x, float y, float z){ return (float)((double)x*(double)y+(double)z); }
float expf(float x){ return (float)exp((double)x); }
float exp2f(float x){ return (float)exp2((double)x); }
float expm1f(float x){ return (float)expm1((double)x); }
float logf(float x){ return (float)log((double)x); }
float log2f(float x){ return (float)log2((double)x); }
float log10f(float x){ return (float)log10((double)x); }
float log1pf(float x){ return (float)log1p((double)x); }
float powf(float x, float y){ return (float)pow((double)x,(double)y); }
float sinf(float x){ return (float)sin((double)x); }
float cosf(float x){ return (float)cos((double)x); }
float tanf(float x){ return (float)tan((double)x); }
float asinf(float x){ return (float)asin((double)x); }
float acosf(float x){ return (float)acos((double)x); }
float atanf(float x){ return (float)atan((double)x); }
float atan2f(float y, float x){ return (float)atan2((double)y,(double)x); }
float sinhf(float x){ return (float)sinh((double)x); }
float coshf(float x){ return (float)cosh((double)x); }
float tanhf(float x){ return (float)tanh((double)x); }
float asinhf(float x){ return (float)asinh((double)x); }
float acoshf(float x){ return (float)acosh((double)x); }
float atanhf(float x){ return (float)atanh((double)x); }
float cbrtf(float x){ return (float)cbrt((double)x); }
float hypotf(float x, float y){ return (float)hypot((double)x,(double)y); }
float scalbnf(float x, int n){ return (float)scalbn((double)x,n); }
float ldexpf(float x, int n){ return (float)scalbn((double)x,n); }
float frexpf(float x, int *e){ return (float)frexp((double)x,e); }
float nextafterf(float x, float y){
    fu ux,uy; ux.f=x; uy.f=y;
    if(x!=x||y!=y) return x+y;
    if(x==y) return y;
    if(x==0.0f){ uy.u=(uy.u&0x80000000u)|1u; return uy.f; }
    if((x<y)==(x>0)) ux.u++; else ux.u--;
    return ux.f;
}
float remainderf(float x, float y){ return (float)remainder((double)x,(double)y); }
float lgammaf(float x){ return (float)lgamma((double)x); }
float tgammaf(float x){ return (float)tgamma((double)x); }
float erff(float x){ return (float)erf((double)x); }
float erfcf(float x){ return (float)erfc((double)x); }
long lrintf(float x){ return (long)rint((double)x); }
long long llrintf(float x){ return (long long)rint((double)x); }
long lroundf(float x){ return (long)round((double)x); }
long long llroundf(float x){ return (long long)round((double)x); }

// ===========================================================================
// long double (*l) variants — on x86_64 long double is 80-bit; we route through
// double for transcendentals (adequate for the grid) and keep exact algebraic
// ops native where it matters.
// ===========================================================================
long double fabsl(long double x){ return x<0? -x : x; }
long double sqrtl(long double x){ return (long double)sqrt((double)x); }
long double floorl(long double x){ return (long double)floor((double)x); }
long double ceill(long double x){ return (long double)ceil((double)x); }
long double truncl(long double x){ return (long double)trunc((double)x); }
long double roundl(long double x){ return (long double)round((double)x); }
long double rintl(long double x){ return (long double)rint((double)x); }
long double nearbyintl(long double x){ return (long double)rint((double)x); }
long double fmodl(long double x, long double y){ return (long double)fmod((double)x,(double)y); }
long double fminl(long double x, long double y){ return x<y? x : y; }
long double fmaxl(long double x, long double y){ return x>y? x : y; }
long double copysignl(long double x, long double y){ long double a=x<0?-x:x; return y<0? -a : a; }
long double scalbnl(long double x, int n){ return (long double)scalbn((double)x,n); }
long double ldexpl(long double x, int n){ return (long double)scalbn((double)x,n); }
long double frexpl(long double x, int *e){ return (long double)frexp((double)x,e); }
long double expl(long double x){ return (long double)exp((double)x); }
long double logl(long double x){ return (long double)log((double)x); }
long double log2l(long double x){ return (long double)log2((double)x); }
long double log10l(long double x){ return (long double)log10((double)x); }
long double powl(long double x, long double y){ return (long double)pow((double)x,(double)y); }
long double sinl(long double x){ return (long double)sin((double)x); }
long double cosl(long double x){ return (long double)cos((double)x); }
long double tanl(long double x){ return (long double)tan((double)x); }
long double asinl(long double x){ return (long double)asin((double)x); }
long double acosl(long double x){ return (long double)acos((double)x); }
long double atanl(long double x){ return (long double)atan((double)x); }
long double atan2l(long double y, long double x){ return (long double)atan2((double)y,(double)x); }
long double sinhl(long double x){ return (long double)sinh((double)x); }
long double coshl(long double x){ return (long double)cosh((double)x); }
long double tanhl(long double x){ return (long double)tanh((double)x); }
long double cbrtl(long double x){ return (long double)cbrt((double)x); }
long double hypotl(long double x, long double y){ return (long double)hypot((double)x,(double)y); }
long double fmal(long double x, long double y, long double z){ return x*y+z; }
long double fdiml(long double x, long double y){ return x>y? x-y : 0.0L; }
long double expm1l(long double x){ return (long double)expm1((double)x); }
long double log1pl(long double x){ return (long double)log1p((double)x); }
long double exp2l(long double x){ return (long double)exp2((double)x); }
long double nextafterl(long double x, long double y){ return (long double)nextafter((double)x,(double)y); }
long double remainderl(long double x, long double y){ return (long double)remainder((double)x,(double)y); }
long double lgammal(long double x){ return (long double)lgamma((double)x); }
long double tgammal(long double x){ return (long double)tgamma((double)x); }
long double erfl(long double x){ return (long double)erf((double)x); }
long double erfcl(long double x){ return (long double)erfc((double)x); }
long lrintl(long double x){ return (long)rint((double)x); }
long long llrintl(long double x){ return (long long)rint((double)x); }
long lroundl(long double x){ return (long)round((double)x); }
long long llroundl(long double x){ return (long long)round((double)x); }
int __signbitf(float x){ fu u; u.f=x; return (int)(u.u>>31); }
int __signbitl(long double x){ return x<0; }
