#!/bin/bash
# tests/torture/run.sh — RATCHETING torture gate for cm.
#
# Runs the external adversarial gcc.c-torture/execute corpus through the
# hardened sweep harness (compile in the host cmcc, link+run in the VM, compare
# the exit code to the gcc oracle), then asserts the OK count is >= a recorded
# FLOOR. The floor only ever moves UP: a change that drops the pass count below
# the floor fails this gate, so torture-conformance can never silently regress.
#
# Usage:
#   tests/torture/run.sh                 # gate: assert OK >= floor
#   tests/torture/run.sh --update        # re-bless: raise the floor to the new
#                                        #   OK count (use only after verifying
#                                        #   the gain is real and self-host green)
#   FLOOR=NNN tests/torture/run.sh       # override the floor for one run
#
# Hygiene: the underlying sweep.sh is timeout-safe and stops the VM on exit.
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SWEEP="${CM_SWEEP:-/Users/forrest/cm-testcorpus/sweep.sh}"
CORPUS="${CM_TORTURE_CORPUS:-/Users/forrest/cm-testcorpus/gcc-tests/gcc/testsuite/gcc.c-torture/execute}"
STD="${CM_TORTURE_STD:-gnu89}"
FLOORFILE="$ROOT/tests/torture/FLOOR"

# Recorded floor (override via env or the file).
floor="${FLOOR:-}"
[ -z "$floor" ] && [ -f "$FLOORFILE" ] && floor="$(cat "$FLOORFILE" 2>/dev/null)"
[ -z "$floor" ] && floor=0

if [ ! -f "$SWEEP" ]; then
  echo "torture-gate: SKIP (sweep harness not found at $SWEEP)"
  exit 0
fi
if [ ! -d "$CORPUS" ]; then
  echo "torture-gate: SKIP (corpus not found at $CORPUS)"
  exit 0
fi

echo "torture-gate: running execute sweep (std=$STD) ..."
out="$(bash "$SWEEP" execute "$CORPUS" 100000 "$STD" 2>&1)"
echo "$out" | tail -3

# Parse "OK=NNN ..." from the sweep summary line.
ok="$(printf '%s\n' "$out" | sed -n 's/.*OK=\([0-9][0-9]*\).*/\1/p' | tail -1)"
if [ -z "$ok" ]; then
  echo "torture-gate: FAIL (could not parse OK count from sweep output)"
  exit 1
fi

if [ "${1:-}" = "--update" ]; then
  if [ "$ok" -gt "$floor" ]; then
    printf '%s\n' "$ok" > "$FLOORFILE"
    echo "torture-gate: floor raised $floor -> $ok"
  else
    echo "torture-gate: floor unchanged ($floor; this run OK=$ok)"
  fi
  exit 0
fi

echo "torture-gate: OK=$ok floor=$floor"
if [ "$ok" -lt "$floor" ]; then
  echo "torture-gate: FAIL — pass count $ok dropped below recorded floor $floor (REGRESSION)"
  exit 1
fi
echo "torture-gate: PASS (>= floor)"
exit 0
