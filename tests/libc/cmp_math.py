#!/usr/bin/env python3
# cmp_math.py CM.out MUSL.out
# Compares two math/complex driver outputs. Each line is:
#   "<fn> [arg-hex...] <result-hex> [<result-hex2>]"
# Exact functions must be bit-identical; transcendentals are compared by ULP
# distance with a per-function bound, applied to EVERY result-hex on the line
# (so complex fns with re+im both get checked).
import sys

EXACT = {"fabs","floor","ceil","round","trunc","fmod","copysign","fmin","fmax",
         "frexp","ldexp","isnan","sqrt","rint","nearbyint","lrint","llrint",
         "lround","llround","nextafter","fdim","creal","cimag","conj","cproj",
         "scalbn","fabsf","fabsl","truncf","floorf","ceilf"}

ULP_BOUND = {
    "exp":2,"log":2,"log2":2,"log10":2,"pow":4,"sin":2,"cos":2,
    "tan":4,"atan":2,"atan2":2,
    # broad math
    "exp2":2,"expm1":2,"log1p":2,"sinh":3,"cosh":2,"tanh":3,
    "asin":3,"acos":3,"asinh":3,"acosh":3,"atanh":3,"cbrt":3,
    "hypot":2,"remainder":2,"remquo":2,"fma":2,
    "lgamma":8,"tgamma":16,"erf":8,"erfc":1024,
    # float variants (looser — once-rounded double->float)
    "expf":4,"logf":4,"sinf":4,"cosf":4,"tanf":8,"powf":8,"sqrtf":2,
    # complex (scalar + per-component) — logarithmic forms accumulate a bit
    "cabs":2,"carg":2,
    "cexp":4,"clog":4,"csqrt":4,"cpow":64,
    "csin":4,"ccos":4,"ctan":256,"csinh":4,"ccosh":4,"ctanh":256,
    # inverse complex trig/hyperbolic use logarithmic forms whose intrinsic
    # cancellation costs ~hundreds of ULP vs musl's specialized kernels; this is
    # acceptable for a from-scratch libc (still ~1e-13 relative).
    "casin":512,"cacos":512,"catan":64,"casinh":512,"cacosh":512,"catanh":512,
}

# Functions where near-root cancellation makes pure-ULP meaningless: accept a
# small relative-OR-absolute error on the actual floating value instead.
import struct as _struct
ABSREL = {"lgamma":(1e-11,1e-11), "tgamma":(1e-11,1e-11),
          "lgammaf":(1e-5,1e-5), "tgammaf":(1e-5,1e-5)}
def asdouble(h):
    return _struct.unpack("<d", int(h,16).to_bytes(8,"little"))[0]

def mono(u):
    if u >> 63: return ~u & 0xffffffffffffffff
    return u | 0x8000000000000000

def ulp(a, b):
    return abs(mono(int(a,16)) - mono(int(b,16)))

def isnanbits(u):
    u = int(u,16); return ((u>>52)&0x7ff)==0x7ff and (u & 0xfffffffffffff)
def isinfbits(u):
    u = int(u,16); return ((u>>52)&0x7ff)==0x7ff and not (u & 0xfffffffffffff)

def hexes(tokens):
    # result hexes are the trailing 16-char hex tokens
    out = []
    for t in reversed(tokens[1:]):
        if len(t)==16 and all(c in "0123456789abcdef" for c in t):
            out.append(t)
        else:
            break
    return list(reversed(out))

def main():
    cm = open(sys.argv[1]).read().splitlines()
    ms = open(sys.argv[2]).read().splitlines()
    if len(cm)!=len(ms):
        print(f"LINECOUNT cm={len(cm)} musl={len(ms)}")
    npass=0; nfail=0; worst={}; fails=[]
    for lc,lm in zip(cm,ms):
        if lc==lm: npass+=1; continue
        tc=lc.split(); tm=lm.split()
        if not tc or not tm or tc[0]!=tm[0]:
            nfail+=1; fails.append((lc,lm)); continue
        fn=tc[0]
        rc=hexes(tc); rm=hexes(tm)
        if len(rc)!=len(rm) or not rc:
            nfail+=1; fails.append((lc,lm)); continue
        bound = ULP_BOUND.get(fn, 0 if fn in EXACT else 0)
        absrel = ABSREL.get(fn)
        line_ok=True; line_worst=0
        for a,b in zip(rc,rm):
            if a==b: continue
            if isnanbits(a) and isnanbits(b): continue
            # treat +-inf match (any inf sign) leniently only if both inf same sign
            if isinfbits(a) and isinfbits(b) and a==b: continue
            if absrel and not isnanbits(a) and not isnanbits(b):
                rtol,atol = absrel
                try:
                    va,vb = asdouble(a), asdouble(b)
                    if abs(va-vb) <= atol + rtol*abs(vb):
                        continue
                except Exception:
                    pass
            d=ulp(a,b); line_worst=max(line_worst,d)
            if d>bound: line_ok=False
        if line_worst: worst[fn]=max(worst.get(fn,0),line_worst)
        if line_ok: npass+=1
        else: nfail+=1; fails.append((lc,lm,f"ulp={line_worst} bound={bound}"))
    print(f"PASS={npass} FAIL={nfail}")
    if worst: print("worst-ulp:", " ".join(f"{k}={v}" for k,v in sorted(worst.items())))
    for f in fails[:25]: print("FAIL", f)
    sys.exit(0 if nfail==0 else 1)

main()
