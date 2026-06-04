#!/bin/bash
# tests/opt/run_licm_regression.sh — O2+ correctness regression gate.
#
# Runs the dual-oracle harness on the known LICM load-hoist miscompile repros at
# EVERY optimization level. Any non-OK verdict (BUG/ICE/QUARANTINE) fails the
# gate. These programs have defined behavior and gcc==clang==cm@-O0; a regression
# in loop-invariant code motion (or any -O2+ transform) that miscompiles them
# must never re-enter the tree.
#
# Repros:
#   tests/diff/repros/o2_miscompile_cs36.c       (authoritative csmith reduction)
#   tests/diff/repros/licm_load_hoist_alias.c    (minimal: load hoisted past store)
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
DIFF="$HERE/../diff"
REPROS="$DIFF/repros"
export CM_DIFF_OLEVELS="-O0 -O1 -O2 -O3 -Os"

CASES=(
  "$REPROS/o2_miscompile_cs36.c"
  "$REPROS/licm_load_hoist_alias.c"
)

rc=0
for c in "${CASES[@]}"; do
  echo "=== LICM regression: $(basename "$c") ==="
  out="$(timeout 360 bash "$DIFF/diff_one.sh" csmith "$c" 2>&1)"
  echo "$out"
  v="$(printf '%s\n' "$out" | tail -1)"
  case "$v" in
    OK) ;;
    SKIP*) echo "WARN: skipped ($v) — environment unavailable, not counted as pass";;
    *) echo "FAIL: $(basename "$c") -> $v"; rc=1;;
  esac
done

if [ $rc -eq 0 ]; then echo "LICM regression gate: PASS"; else echo "LICM regression gate: FAIL"; fi
exit $rc
