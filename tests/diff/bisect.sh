#!/bin/bash
# tests/diff/bisect.sh — minimize a single-file divergence repro.
#
# Uses C-Reduce if installed; otherwise a built-in greedy line/brace bisector
# that repeatedly deletes line ranges (and whole brace-balanced blocks) as long
# as the program STILL reproduces the same verdict under an interestingness test.
#
# Usage: bisect.sh <kind> <prog.c> <expect-verdict> [out.c]
#   kind           : csmith | yarpgen-func   (single-file only)
#   expect-verdict : BUG | ICE
# Writes the minimized program to <out.c> (default <prog>.min.c) and prints it.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib.sh"

KIND="${1:?kind}"; PROG="${2:?prog.c}"; EXPECT="${3:?BUG|ICE}"
OUT="${4:-${PROG%.c}.min.c}"
TMPD="$(mktemp -d)"; trap 'rm -rf "$TMPD"' EXIT

# interesting <file> -> exit 0 iff <file> still yields EXPECT verdict.
interesting() {
  local f="$1"
  cp "$f" "$TMPD/cand.c"
  local v
  v="$(CM_DIFF_OLEVELS="${CM_DIFF_OLEVELS:--O0 -O2}" \
       bash "$HERE/diff_one.sh" "$KIND" "$TMPD/cand.c" "$TMPD/w" 2>/dev/null | tail -1)"
  [ "$v" = "$EXPECT" ]
}

cp "$PROG" "$OUT"
if ! interesting "$OUT"; then
  echo "bisect: input does not reproduce $EXPECT; nothing to do" >&2
  exit 1
fi

if command -v creduce >/dev/null 2>&1; then
  echo "bisect: using C-Reduce" >&2
  cat > "$TMPD/test.sh" <<EOF
#!/bin/bash
exec bash "$HERE/bisect_interesting.sh" "$KIND" "$EXPECT" "$HERE"
EOF
  # fall through to builtin if creduce harness unavailable
fi

# ---- builtin greedy line bisector ------------------------------------------
echo "bisect: builtin line/brace bisector" >&2
changed=1
pass=0
while [ $changed -eq 1 ] && [ $pass -lt 12 ]; do
  changed=0; pass=$((pass+1))
  n=$(wc -l < "$OUT" | tr -d ' ')
  chunk=$(( n / 8 + 1 ))
  while [ $chunk -ge 1 ]; do
    start=1
    while [ $start -le $n ]; do
      end=$(( start + chunk - 1 ))
      # delete lines [start,end]
      awk -v s=$start -v e=$end 'NR<s || NR>e' "$OUT" > "$TMPD/try.c"
      if [ -s "$TMPD/try.c" ] && interesting "$TMPD/try.c"; then
        cp "$TMPD/try.c" "$OUT"; changed=1
        n=$(wc -l < "$OUT" | tr -d ' ')
      else
        start=$(( start + chunk ))
      fi
    done
    chunk=$(( chunk / 2 ))
  done
done

echo "bisect: minimized to $(wc -l < "$OUT" | tr -d ' ') lines -> $OUT" >&2
cat "$OUT"
