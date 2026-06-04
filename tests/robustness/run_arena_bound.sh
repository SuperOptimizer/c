#!/bin/sh
# run_arena_bound.sh — regression gate for the dense-switch RAM balloon.
#
# A single function with a large number of DENSE integer `case k: return k;`
# arms once ballooned a single cmcc compile to ~60GB and OOM'd the host. The
# balloon came from three O(cases^2) allocations that the arena never frees:
#   1) the SSA verifier's dense n*maxedges successor matrix (cm_irverify.c),
#   2) the regalloc liveness bitsets sized blocks*vregs (cm_regalloc.c),
#   3) cm_mir_add_succ reallocating a fresh nsuccs+1 array per edge (cm_mir.c).
# All three are now bounded (CSR/compact-global/geometric-growth respectively).
#
# This gate compiles a 16,000-case dense switch under a TIGHT arena cap and
# asserts it SUCCEEDS (proving bounded memory, well under the historical >1GB).
# It then forces a tiny cap and asserts the safety net still aborts cleanly.
#
# ABSOLUTE RULE: every cmcc invocation here is arena-capped AND timeout-wrapped.
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CMCC="${CMCC_BIN:-$ROOT/out/cmcc}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

SRC="$WORK/dense_switch.c"
N=16000
{
  printf 'int f(int x){switch(x){\n'
  i=0
  while [ "$i" -lt "$N" ]; do printf 'case %d:return %d;\n' "$i" "$i"; i=$((i+1)); done
  printf '}return 0;}\n'
} > "$SRC"

fail=0

# 1) BOUNDED: 16k dense cases must compile under a 400 MB cap (pre-fix this
#    needed >1GB and tripped the cap; post-fix it peaks ~115 MB).
if CM_ARENA_MAX_MB=400 timeout 60 "$CMCC" -O0 -c "$SRC" -o "$WORK/a.o" 2>"$WORK/err1"; then
  echo "PASS: 16000-case dense switch compiles under 400MB arena cap (bounded)"
else
  echo "FAIL: 16000-case dense switch did NOT compile under 400MB cap:"
  cat "$WORK/err1"
  fail=1
fi

# 2) SAFETY NET: a forced-tiny cap must still abort cleanly (not OOM the host).
CM_ARENA_MAX_MB=8 timeout 60 "$CMCC" -O0 -c "$SRC" -o "$WORK/b.o" 2>"$WORK/err2"
rc=$?
if grep -q "arena memory limit exceeded" "$WORK/err2"; then
  echo "PASS: tiny 8MB cap aborts cleanly with the documented diagnostic (rc=$rc)"
else
  echo "FAIL: tiny 8MB cap did not produce the clean arena-limit abort (rc=$rc):"
  cat "$WORK/err2"
  fail=1
fi

if [ "$fail" -eq 0 ]; then
  echo "arena-bound regression: ALL PASS"
  exit 0
fi
echo "arena-bound regression: FAILURES"
exit 1
