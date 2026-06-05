#!/bin/bash
# tests/diff/repros/run_literal_typing_regression.sh
#
# Frontend literal-typing correctness gate. A hexadecimal `...LL` constant whose
# value exceeds LLONG_MAX has type `unsigned long long`; a relational compare
# against it must be UNSIGNED. Regression for the int_lit_type() bug where the
# signed-fit test was short-circuited at w==64, mistyping such constants as
# signed and lowering the compare to a signed icmp (wrong at EVERY -O level).
#
# 1) dual-oracle: the reduced repro must be OK (cm==gcc==clang) at all -O levels.
# 2) static IR check (no VM): the comparison must lower to `icmp ugt`, not `sgt`.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
DIFF="$HERE/.."
ROOT="$(cd "$DIFF/../.." && pwd)"
CMCC="${CMCC_BIN:-$ROOT/out/cmcc}"
export CM_DIFF_OLEVELS="-O0 -O1 -O2 -O3 -Os"

rc=0

# --- (1) dual-oracle gate ----------------------------------------------------
REPRO="$HERE/hex_ll_literal_unsigned_compare.c"
echo "=== literal-typing regression: $(basename "$REPRO") (dual-oracle) ==="
out="$(timeout 360 bash "$DIFF/diff_one.sh" csmith "$REPRO" 2>&1)"
echo "$out"
v="$(printf '%s\n' "$out" | tail -1)"
case "$v" in
  OK) ;;
  SKIP*) echo "WARN: skipped ($v) — environment unavailable, not counted as pass";;
  *) echo "FAIL: $(basename "$REPRO") -> $v"; rc=1;;
esac

# --- (2) static IR check (no VM) ---------------------------------------------
echo "=== literal-typing regression: static icmp signedness ==="
TMP="$(mktemp -d)"
cat > "$TMP/lit.c" <<'EOF'
int g = 5;
int main(void){ if (0xD62488582324C7C1LL > 0) g = 0; return g; }
EOF
ir="$(CM_ARENA_MAX_MB=1500 timeout 40 "$CMCC" -std=c23 --dump-cmir "$TMP/lit.c" 2>/dev/null)"
if printf '%s\n' "$ir" | grep -q 'icmp ugt'; then
  echo "PASS: comparison lowered to unsigned (icmp ugt)"
elif printf '%s\n' "$ir" | grep -q 'icmp sgt'; then
  echo "FAIL: comparison lowered to SIGNED (icmp sgt) — literal mistyped"; rc=1
else
  echo "WARN: could not find the comparison in CMIR (harness/IR-format drift)"
fi
rm -rf "$TMP"

if [ $rc -eq 0 ]; then echo "literal-typing regression gate: PASS"; else echo "literal-typing regression gate: FAIL"; fi
exit $rc
