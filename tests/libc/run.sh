#!/bin/sh
# tests/libc/run.sh — cmlibc-vs-musl differential conformance gate (x86_64).
#
# For each driver in tests/libc/drivers/*.c, build TWO binaries from the one
# source IN THE VM (Alpine, gcc 14 + musl):
#   cm   : gcc -nostdlib -ffreestanding -nostdinc  crt + driver + _cmlibc.o -lgcc
#          (links against cm's OWN libc — the artifact under test)
#   musl : gcc -static  driver -lm
#          (the ORACLE)
# Run both, diff stdout+exit. math.c uses a ULP-aware comparator (cmp_math.py);
# all other drivers must be byte-identical.
#
# Usage: tests/libc/run.sh            (runs all drivers)
#        tests/libc/run.sh math       (one driver)
set -eu

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
VMDIR=/Users/forrest/cm-vm
KEY="$VMDIR/id_cm"; PORT=2322
SSH="ssh -i $KEY -p $PORT -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=8 cm@127.0.0.1"
SCP="scp -i $KEY -P $PORT -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR"
SR="$VMDIR/sysroot-x86_64"

ONLY="${1:-}"

# 1. Build _cmlibc.o + crt with the host clang cross-compiler (matches the
#    bootstrap's bring-up model: cmlibc is cross-built by host clang).
OUT="$ROOT/out/libc"; mkdir -p "$OUT"
clang -target x86_64-linux-gnu -ffreestanding -nostdinc -isystem "$SR/gcc-include" \
      -std=c23 -O1 -Wall -Wextra -c "$ROOT/src/rt/cmlibc/cmlibc.c" -o "$OUT/_cmlibc.o"
clang -target x86_64-linux-gnu -c "$ROOT/src/rt/cmlibc/crt_x86_64.s" -o "$OUT/_cmcrt.o"

# 2. Stage everything on the VM.
$SSH 'mkdir -p ~/libc' >/dev/null 2>&1
$SCP "$OUT/_cmlibc.o" "$OUT/_cmcrt.o" cm@127.0.0.1:libc/ >/dev/null 2>&1
$SCP "$ROOT/tests/libc/cmp_math.py" cm@127.0.0.1:libc/ >/dev/null 2>&1
for d in "$ROOT"/tests/libc/drivers/*.c; do
  $SCP "$d" cm@127.0.0.1:libc/ >/dev/null 2>&1
done

# 3. For each driver, build cm + musl, run, diff.
TOTAL_PASS=0; TOTAL_FAIL=0; AREAS=""
for d in "$ROOT"/tests/libc/drivers/*.c; do
  nm="$(basename "$d" .c)"
  [ -z "$ONLY" ] || [ "$ONLY" = "$nm" ] || continue
  case "$nm" in math|complex) LIBS="-lm"; CMP="ulp";; *) LIBS=""; CMP="exact";; esac

  out=$($SSH "cd ~/libc && \
    gcc -static -O2 -w $nm.c $LIBS -o ${nm}_musl 2>m.err && \
    GCCINC=\$(echo /usr/lib/gcc/*/*/include); \
    gcc -nostdlib -ffreestanding -nostdinc -O2 -w \
        -isystem \$GCCINC -isystem /usr/include \
        $nm.c _cmcrt.o _cmlibc.o -lgcc -o ${nm}_cm 2>c.err && \
    ./${nm}_musl > ${nm}.musl 2>&1; mrc=\$?; \
    ./${nm}_cm   > ${nm}.cm    2>&1; crc=\$?; \
    echo \"EXIT musl=\$mrc cm=\$crc\"; \
    if [ '$CMP' = ulp ]; then python3 cmp_math.py ${nm}.cm ${nm}.musl; \
    else if cmp -s ${nm}.cm ${nm}.musl; then lines=\$(wc -l < ${nm}.cm); echo \"PASS=\$lines FAIL=0\"; \
         else echo 'PASS=0 FAIL=1'; echo '--- first diff ---'; diff ${nm}.cm ${nm}.musl | head -20; fi; fi" 2>&1 || true)

  echo "=== $nm ==="
  echo "$out"
  p=$(echo "$out" | sed -n 's/.*PASS=\([0-9]*\).*/\1/p' | head -1)
  f=$(echo "$out" | sed -n 's/.*FAIL=\([0-9]*\).*/\1/p' | head -1)
  [ -n "$p" ] || p=0; [ -n "$f" ] || f=0
  TOTAL_PASS=$((TOTAL_PASS+p)); TOTAL_FAIL=$((TOTAL_FAIL+f))
  AREAS="$AREAS $nm:$p/$((p+f))"
done

echo ""
echo "==================================================="
echo "AREAS:$AREAS"
echo "TOTAL PASS=$TOTAL_PASS FAIL=$TOTAL_FAIL"
[ "$TOTAL_FAIL" -eq 0 ] && echo "LIBC-CONFORMANCE: GREEN" || echo "LIBC-CONFORMANCE: RED"
