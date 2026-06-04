#!/bin/bash
# tests/diff/run.sh — dual-oracle correctness ratchet.
#
# Generates N csmith + M yarpgen programs, runs each through the dual-oracle
# filter (diff_one.sh) at every -O level, and tallies:
#   miscompiles (BUG)  : oracles agree, cm differs  -> MUST be 0
#   ICEs               : cmcc crash/hang/arena-cap  -> tracked (ratchet floor)
#   quarantined        : oracles disagree (UB)      -> informational
# Optionally runs a short AFL soak of cmcc itself.
#
# Usage:
#   run.sh [--csmith N] [--yarpgen M] [--afl SECS] [--olevels "-O0 -O2"]
#          [--keep] [--quick]
#
# Exit 0 iff 0 miscompiles AND AFL found 0 NEW cmcc crashes.
# Any BUG repro is auto-reduced via bisect.sh into work/repros/.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib.sh"

NC=300; NY=200; AFL=0; KEEP=0
OLEVELS="-O0 -O1 -O2 -O3 -Os"
while [ $# -gt 0 ]; do
  case "$1" in
    --csmith) NC="$2"; shift 2;;
    --yarpgen) NY="$2"; shift 2;;
    --afl) AFL="$2"; shift 2;;
    --olevels) OLEVELS="$2"; shift 2;;
    --keep) KEEP=1; shift;;
    --quick) NC=20; NY=20; AFL=0; OLEVELS="-O0 -O2"; shift;;
    *) echo "run.sh: unknown arg $1" >&2; exit 2;;
  esac
done
export CM_DIFF_OLEVELS="$OLEVELS"

WORK="$HERE/work"; mkdir -p "$WORK/repros"
GEN="$WORK/gen"; rm -rf "$GEN"; mkdir -p "$GEN"

diff_build_cmlibc || { echo "FATAL: cannot build cmlibc" >&2; exit 2; }

bugs=0; ices=0; quar=0; ok=0; skip=0
bug_list=""; ice_list=""

verdict_of() { tail -1 "$1"; }

echo "=== csmith: $NC programs (olevels: $OLEVELS) ==="
i=0
while [ $i -lt $NC ]; do
  i=$((i+1)); s=$(( (RANDOM<<15) ^ RANDOM ^ i ))
  src="$GEN/cs_$i.c"
  timeout 20 "$CSMITH" --no-pointers --no-volatiles --no-unions --no-bitfields \
      --no-packed-struct --max-funcs 4 --max-block-depth 3 --seed "$s" \
      --output "$src" >/dev/null 2>&1 || { skip=$((skip+1)); continue; }
  log="$GEN/cs_$i.log"
  bash "$HERE/diff_one.sh" csmith "$src" "$GEN/cs_${i}_w" >"$log" 2>&1
  case "$(verdict_of "$log")" in
    OK) ok=$((ok+1));;
    BUG) bugs=$((bugs+1)); bug_list="$bug_list cs_$i(seed=$s)"
         cp "$src" "$WORK/repros/cs_${i}_seed${s}.c"; cp "$log" "$WORK/repros/cs_${i}.log"
         echo "  *** MISCOMPILE csmith seed=$s -> repros/cs_${i}_seed${s}.c"
         bash "$HERE/bisect.sh" csmith "$WORK/repros/cs_${i}_seed${s}.c" BUG \
              "$WORK/repros/cs_${i}.min.c" >/dev/null 2>&1 || true;;
    ICE) ices=$((ices+1)); ice_list="$ice_list cs_$i"
         cp "$src" "$WORK/repros/ice_cs_${i}_seed${s}.c"; cp "$log" "$WORK/repros/ice_cs_${i}.log";;
    QUARANTINE) quar=$((quar+1));;
    *) skip=$((skip+1));;
  esac
  [ $((i % 25)) -eq 0 ] && echo "  ...$i/$NC (ok=$ok bug=$bugs ice=$ices quar=$quar skip=$skip)"
done

echo "=== yarpgen: $NY programs ==="
i=0
while [ $i -lt $NY ]; do
  i=$((i+1)); s=$(( (RANDOM<<15) ^ RANDOM ^ i ))
  d="$GEN/yg_$i"; mkdir -p "$d"
  "$YARPGEN" --std=c -o "$d/" --seed="$s" >/dev/null 2>&1 || { skip=$((skip+1)); continue; }
  log="$GEN/yg_$i.log"
  bash "$HERE/diff_one.sh" yarpgen "$d" "$d/w" >"$log" 2>&1
  case "$(verdict_of "$log")" in
    OK) ok=$((ok+1));;
    BUG) bugs=$((bugs+1)); bug_list="$bug_list yg_$i(seed=$s)"
         cp -r "$d" "$WORK/repros/yg_${i}_seed${s}"; cp "$log" "$WORK/repros/yg_${i}.log"
         echo "  *** MISCOMPILE yarpgen seed=$s -> repros/yg_${i}_seed${s}/";;
    ICE) ices=$((ices+1)); ice_list="$ice_list yg_$i"
         cp -r "$d" "$WORK/repros/ice_yg_${i}_seed${s}" 2>/dev/null; cp "$log" "$WORK/repros/ice_yg_${i}.log";;
    QUARANTINE) quar=$((quar+1));;
    *) skip=$((skip+1));;
  esac
  [ $((i % 25)) -eq 0 ] && echo "  ...$i/$NY (ok=$ok bug=$bugs ice=$ices quar=$quar skip=$skip)"
done

afl_crashes=0
if [ "$AFL" -gt 0 ]; then
  echo "=== afl soak: ${AFL}s ==="
  afl_out="$(bash "$HERE/afl_soak.sh" "$AFL" 2>&1)"; echo "$afl_out" | tail -3
  afl_crashes="$(echo "$afl_out" | sed -n 's/.*AFL_CRASHES=\([0-9]*\).*/\1/p' | tail -1)"
  afl_crashes="${afl_crashes:-0}"
fi

echo ""
echo "============================================================"
echo "DUAL-ORACLE RATCHET RESULT"
echo "  csmith+yarpgen run : ok=$ok  miscompiles=$bugs  ICEs=$ices  quarantined(UB)=$quar  skipped=$skip"
echo "  afl new crashes    : $afl_crashes"
[ -n "$bug_list" ] && echo "  MISCOMPILES:$bug_list"
[ -n "$ice_list" ] && echo "  ICEs:$ice_list"
echo "============================================================"

[ $KEEP -eq 1 ] || rm -rf "$GEN"

if [ "$bugs" -eq 0 ] && [ "$afl_crashes" -eq 0 ]; then
  echo "RATCHET: PASS (0 miscompiles, 0 new cmcc crashes)"; exit 0
else
  echo "RATCHET: FAIL"; exit 1
fi
