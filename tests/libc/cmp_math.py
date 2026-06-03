#!/usr/bin/env python3
# cmp_math.py CM.out MUSL.out
# Compares two math-driver outputs. Exact functions must be bit-identical;
# transcendentals are compared by ULP distance with a per-function bound.
import sys, struct

EXACT = {"fabs","floor","ceil","round","trunc","fmod","copysign","fmin","fmax",
         "frexp","ldexp","isnan","sqrt"}
ULP_BOUND = {"exp":2,"log":2,"log2":2,"log10":2,"pow":4,"sin":2,"cos":2,
             "tan":4,"atan":2,"atan2":2}

def ulp(a, b):
    # a,b are u64 hex strings of IEEE doubles; return signed-magnitude ULP dist
    ua = int(a,16); ub = int(b,16)
    def order(u):
        return u if not (u>>63) else (0x8000000000000000 - (u & 0x7fffffffffffffff)) - (u>>63)*0
    # map to monotone integer ordering
    def mono(u):
        if u>>63: return ~u & 0xffffffffffffffff
        return u | 0x8000000000000000
    return abs(mono(ua)-mono(ub))

def isnanbits(u):
    u=int(u,16); return ((u>>52)&0x7ff)==0x7ff and (u & 0xfffffffffffff)

def main():
    cm = open(sys.argv[1]).read().splitlines()
    ms = open(sys.argv[2]).read().splitlines()
    if len(cm)!=len(ms):
        print(f"LINECOUNT cm={len(cm)} musl={len(ms)}");
    npass=0; nfail=0; worst={}
    fails=[]
    for i,(lc,lm) in enumerate(zip(cm,ms)):
        if lc==lm: npass+=1; continue
        tc=lc.split(); tm=lm.split()
        if not tc or tc[0]!=tm[0]:
            nfail+=1; fails.append((lc,lm)); continue
        fn=tc[0]
        if fn in EXACT or fn not in ULP_BOUND:
            # must be exact; allow NaN-bit variance (any nan == any nan)
            rc=tc[-1]; rm=tm[-1]
            if isnanbits(rc) and isnanbits(rm): npass+=1; continue
            nfail+=1; fails.append((lc,lm)); continue
        rc=tc[-1]; rm=tm[-1]
        if isnanbits(rc) and isnanbits(rm): npass+=1; continue
        d=ulp(rc,rm)
        worst[fn]=max(worst.get(fn,0),d)
        if d<=ULP_BOUND[fn]: npass+=1
        else: nfail+=1; fails.append((lc,lm,f"ulp={d}"))
    print(f"PASS={npass} FAIL={nfail}")
    if worst: print("worst-ulp:", " ".join(f"{k}={v}" for k,v in sorted(worst.items())))
    for f in fails[:20]: print("FAIL", f)
    sys.exit(0 if nfail==0 else 1)

main()
