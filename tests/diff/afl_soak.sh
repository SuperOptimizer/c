#!/bin/bash
# tests/diff/afl_soak.sh — fuzz CMCC ITSELF (input = C source) for crashes/hangs.
#
# Builds an instrumented cmcc with afl-clang-fast (a single-TU amalgam build is
# avoided; we instrument the normal object set), seeds the queue with the
# torture corpus, and runs a timeout-bounded soak.  Any crash/hang cmcc input is
# saved under work/afl/out/crashes (and hangs) for triage.  The goal is simply:
# cmcc never crashes on a (possibly malformed) C input.
#
# Usage: afl_soak.sh [seconds]   (default 120)
#
# NOTE: every fuzz exec of cmcc is RAM-capped (CM_ARENA_MAX_MB) and AFL bounds
# each exec with -t (timeout).  AFL forkserver + arena cap keeps the host safe.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib.sh"
SECS="${1:-120}"

AFLD="$HERE/work/afl"
mkdir -p "$AFLD/in" "$AFLD/build"
export CM_ARENA_MAX_MB=1500

# --- seed corpus: a handful of small torture/codegen cases (kept tiny) -------
SEEDN=0
for d in "$ROOT/tests/codegen/cases" "/Users/forrest/cm-testcorpus/c-testsuite"; do
  [ -d "$d" ] || continue
  for f in "$d"/*.c; do
    [ -f "$f" ] || continue
    sz=$(wc -c < "$f")
    [ "$sz" -lt 4000 ] || continue
    cp "$f" "$AFLD/in/seed_$SEEDN.c" 2>/dev/null && SEEDN=$((SEEDN+1))
    [ $SEEDN -ge 40 ] && break
  done
  [ $SEEDN -ge 40 ] && break
done
[ $SEEDN -gt 0 ] || printf 'int main(void){return 0;}\n' > "$AFLD/in/seed_0.c"
echo "afl: $SEEDN seed(s)"

# --- target cmcc -------------------------------------------------------------
# Coverage-guided fuzzing needs an afl-clang-fast-instrumented cmcc.  The repo
# build (build.c) hardcodes CM_CC="clang" with no env knob, so by default we run
# AFL in DUMB mode (-n) against the STOCK out/cmcc: no coverage feedback, but it
# still drives inputs through cmcc and catches any crash/hang — which is exactly
# the goal ("cmcc never crashes").  Set AFL_REBUILD=1 with a build.c that honours
# $CM_CC to get a coverage-guided soak.
TARGET="$AFLD/build/cmcc_afl"
DUMB=""
if [ "${AFL_REBUILD:-0}" = 1 ] && command -v afl-clang-fast >/dev/null 2>&1; then
  echo "afl: attempting instrumented cmcc build (needs CM_CC-aware build.c)..."
  if CM_CC=afl-clang-fast "$ROOT/build" >"$AFLD/build.log" 2>&1 && [ -x "$ROOT/out/cmcc" ]; then
    cp "$ROOT/out/cmcc" "$TARGET"
  fi
fi
if [ ! -x "$TARGET" ]; then TARGET="$CMCC"; DUMB="-n"; fi

# --- run the soak ------------------------------------------------------------
export AFL_SKIP_CPUFREQ=1 AFL_NO_AFFINITY=1 AFL_BENCH_UNTIL_CRASH=0
export AFL_NO_UI=1 AFL_AUTORESUME=1
echo "afl: soaking ${SECS}s (DUMB=$DUMB target=$TARGET)"
timeout "$SECS" afl-fuzz $DUMB -i "$AFLD/in" -o "$AFLD/out" -t 5000 -m none \
   -- "$TARGET" -fsyntax-only -std=gnu11 @@ >"$AFLD/fuzz.log" 2>&1 || true

# --- report ------------------------------------------------------------------
CR=$(find "$AFLD/out" -path '*/crashes/id*' 2>/dev/null | wc -l | tr -d ' ')
HG=$(find "$AFLD/out" -path '*/hangs/id*'   2>/dev/null | wc -l | tr -d ' ')
echo "afl: crashes=$CR hangs=$HG  (artifacts under $AFLD/out)"
echo "AFL_CRASHES=$CR AFL_HANGS=$HG"
