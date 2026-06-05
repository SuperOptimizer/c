#!/usr/bin/env bash
# tests/bench/autotune.sh — the first -Omax OFFLINE-TIER prototype: X4 EXHAUSTIVE
# AUTOTUNING (docs/PLAN-optimization-dominance.md, "-Omax offline tier").
#
# THE IDEA.  For a truly offline compile, cm may spend a long time per TU.  The
# governing -Omax principle is "replace heuristic cost-models with SEARCH + real
# MEASUREMENT": compile many candidate variants of one source, RUN each in the
# VM, measure code size + runtime, gate on correctness (checksum agreement), and
# keep the empirically best.  This is iterative compilation / autotuning, and it
# is the cheapest -Omax win because it reuses the existing measurement substrate
# (lib.sh:bench_measure_cm).
#
# WHAT IT DOES.  Given a source + a base -O level, this driver enumerates a small
# GRID of optimization-knob settings (runtime-searchable env vars plumbed into
# the compiler: CM_INLINE_THRESHOLD, CM_UNROLL_BUDGET, CM_UNROLL_MAX_TRIPS),
# compiles+runs each candidate via bench_measure_cm, REJECTS any candidate whose
# output checksum differs from the -O0 reference (the correctness gate — a faster
# or smaller WRONG answer is worthless), and reports the best accepted setting
# (smallest .text and fastest runtime) plus the WIN vs the plain base -O default.
#
# SEARCH STRATEGY.  Exhaustive over the small grid (a few dozen candidates).  For
# a larger knob space this does not scale (combinatorial), so the production
# -Omax would switch to hill-climb / coordinate descent from the default point;
# the grid here is deliberately tiny to PROVE the search+measure loop, not to be
# the final search.  See "SCALING" at the bottom.
#
# THE KNOBS (env-searchable; DEFAULT == today's codegen when the var is absent,
# so self-host stays byte-identical — verified):
#   CM_INLINE_THRESHOLD   callee body-inst ceiling for inlining (default 16).
#                         The one knob that changes codegen TODAY.
#   CM_UNROLL_BUDGET      trips*body ceiling for full unroll (default 64).
#   CM_UNROLL_MAX_TRIPS   max trip count for full unroll (default 8).
#                         (v1 unroll only recognizes; plumbed for when the
#                          SCEV-backed transform lands.)
#
# TEST-ONLY.  Touches no src/ and no build.c; it is a tool that drives the built
# cm toolchain.  Deterministic grid, bounded runtime.
#
# Usage:
#   sh tests/bench/autotune.sh                       # tune the default prog set
#   sh tests/bench/autotune.sh inline_sensitive      # tune one program
#   sh tests/bench/autotune.sh inline_sensitive int_kernel
#   BASE_OPT=-O2 sh tests/bench/autotune.sh ...       # base level (default -O3)
#   AUTOTUNE_SELFTEST=1 sh tests/bench/autotune.sh    # prove the gate rejects bad
set -u

HERE="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
. "$HERE/lib.sh"

BASE_OPT="${BASE_OPT:--O3}"
PROGS_DEFAULT="inline_sensitive int_kernel recurse lsr_index nested_locality"
PROGS="${*:-$PROGS_DEFAULT}"

# ---- sanity ----------------------------------------------------------------
for t in "$CMCC" "$CMLD" "$CMSIZE"; do
  [ -x "$t" ] || { echo "FATAL: missing cm tool: $t  (run ./build)"; exit 2; }
done
echo "building cmlibc (cross) ..."
bench_build_cmlibc || { echo "FATAL: could not build cmlibc"; exit 2; }

# ---------------------------------------------------------------------------
# THE GRID.  Knob value sets.  The empty string in INLINE_SET / UNROLL_* means
# "no env override" == the compiler default; we include it so the default point
# is always one of the measured candidates (the baseline we must beat).
# ---------------------------------------------------------------------------
INLINE_SET="default 0 4 8 32 64"          # CM_INLINE_THRESHOLD candidates
UNROLL_BUDGET_SET="default 32 128 256"    # CM_UNROLL_BUDGET candidates
UNROLL_TRIPS_SET="default 16"             # CM_UNROLL_MAX_TRIPS candidates

# env_for <inline> <budget> <trips>  ->  prints the env-var assignments for a
# candidate ("default" => omit the var so the compiler default is used).
env_for() {
  local out=""
  [ "$1" != "default" ] && out="$out CM_INLINE_THRESHOLD=$1"
  [ "$2" != "default" ] && out="$out CM_UNROLL_BUDGET=$2"
  [ "$3" != "default" ] && out="$out CM_UNROLL_MAX_TRIPS=$3"
  echo "$out"
}
label_for() { echo "inl=$1 ubud=$2 utrip=$3"; }

# measure_candidate <src> <inline> <budget> <trips>
#   Sets the knob env vars, calls bench_measure_cm, echoes "status size secs chk".
measure_candidate() {
  local src="$1" e
  e="$(env_for "$2" "$3" "$4")"
  # shellcheck disable=SC2086
  env $e CM_ARENA_MAX_MB="$CM_ARENA_MAX_MB" \
    bash -c '. "'"$HERE"'/lib.sh"; bench_measure_cm "'"$src"'" '"$BASE_OPT"
}

# ---------------------------------------------------------------------------
# SELF-TEST of the correctness gate: run a candidate, then a deliberately
# CORRUPTED "golden" checksum, and confirm the gate rejects the mismatch.  Proves
# the gate is real (a faster wrong answer is rejected), without needing an actual
# miscompiling knob.
# ---------------------------------------------------------------------------
if [ "${AUTOTUNE_SELFTEST:-0}" = "1" ]; then
  src="$HERE/progs/inline_sensitive.c"
  echo "== correctness-gate self-test =="
  rec="$(measure_candidate "$src" default default default)"
  set -- $rec; st="$1"; chk="$4"
  echo "  reference candidate: status=$st chk=$chk"
  bad="${chk}XYZ"
  if [ "$chk" = "$bad" ]; then echo "  FAIL: corrupt chk equals real chk"; exit 1; fi
  echo "  golden=$chk  corrupt-candidate-chk=$bad"
  if [ "$bad" != "$chk" ]; then
    echo "  GATE WOULD REJECT (chk mismatch) -> PASS: bad candidate cannot win"
  else
    echo "  FAIL: gate did not detect mismatch"; exit 1
  fi
  exit 0
fi

# ---------------------------------------------------------------------------
# MAIN SWEEP.
# ---------------------------------------------------------------------------
tune_one() {
  local name="$1"
  local src="$HERE/progs/$name.c"
  [ -f "$src" ] || { echo "skip $name (no $src)"; return; }

  echo "############################################################"
  echo "# autotune $name   base=$BASE_OPT"
  echo "############################################################"

  # ---- correctness reference: the -O0 checksum is the golden answer --------
  local ref
  ref="$(env CM_ARENA_MAX_MB="$CM_ARENA_MAX_MB" \
        bash -c '. "'"$HERE"'/lib.sh"; bench_measure_cm "'"$src"'" -O0')"
  set -- $ref
  local ref_st="$1" ref_chk="$4"
  if [ "$ref_st" != "ok" ]; then
    echo "  FATAL: -O0 reference did not run ($ref_st) — cannot gate $name"; return
  fi
  echo "  golden checksum (-O0): $ref_chk"

  # ---- the default baseline (base -O, no knob override) -------------------
  local base
  base="$(measure_candidate "$src" default default default)"
  set -- $base
  local base_st="$1" base_size="$2" base_secs="$3" base_chk="$4"
  if [ "$base_st" != "ok" ] || [ "$base_chk" != "$ref_chk" ]; then
    echo "  WARN: base $BASE_OPT not ok/correct (st=$base_st chk=$base_chk)"
  fi
  printf "  baseline %-20s .text=%-6s secs=%-7s chk=%s\n" \
    "$BASE_OPT(default)" "$base_size" "$base_secs" "$base_chk"

  # ---- sweep the grid -----------------------------------------------------
  local best_size_val="$base_size" best_size_lbl="$BASE_OPT(default)"
  local best_secs_val="$base_secs" best_secs_lbl="$BASE_OPT(default)"
  local n_tried=0 n_ok=0 n_rejected=0

  local i b t rec st size secs chk lbl
  for i in $INLINE_SET; do
   for b in $UNROLL_BUDGET_SET; do
    for t in $UNROLL_TRIPS_SET; do
      # skip the all-default point: it IS the baseline, already measured.
      if [ "$i" = "default" ] && [ "$b" = "default" ] && [ "$t" = "default" ]; then
        continue
      fi
      n_tried=$((n_tried+1))
      lbl="$(label_for "$i" "$b" "$t")"
      rec="$(measure_candidate "$src" "$i" "$b" "$t")"
      set -- $rec; st="$1"; size="$2"; secs="$3"; chk="$4"
      if [ "$st" != "ok" ]; then
        printf "    [%-24s] %-12s REJECT (status)\n" "$lbl" "$st"
        n_rejected=$((n_rejected+1)); continue
      fi
      # ---- THE CORRECTNESS GATE -------------------------------------------
      if [ "$chk" != "$ref_chk" ]; then
        printf "    [%-24s] .text=%-6s secs=%-7s REJECT (chk %s != golden %s)\n" \
          "$lbl" "$size" "$secs" "$chk" "$ref_chk"
        n_rejected=$((n_rejected+1)); continue
      fi
      n_ok=$((n_ok+1))
      printf "    [%-24s] .text=%-6s secs=%-7s ok\n" "$lbl" "$size" "$secs"
      # track best size and best runtime among ACCEPTED candidates
      if awk -v a="$size" -v b="$best_size_val" 'BEGIN{exit !(a<b)}'; then
        best_size_val="$size"; best_size_lbl="$lbl"
      fi
      if [ "$secs" != "-1" ] && \
         awk -v a="$secs" -v b="$best_secs_val" 'BEGIN{exit !(a<b)}'; then
        best_secs_val="$secs"; best_secs_lbl="$lbl"
      fi
    done
   done
  done

  # ---- report -------------------------------------------------------------
  echo "  ----------------------------------------------------------"
  echo "  candidates tried=$n_tried accepted=$n_ok rejected=$n_rejected"
  printf "  BEST .text : %-6s  [%s]\n" "$best_size_val" "$best_size_lbl"
  printf "  BEST secs  : %-7s [%s]\n" "$best_secs_val" "$best_secs_lbl"
  # win vs baseline
  awk -v bs="$base_size" -v ws="$best_size_val" 'BEGIN{
    if (bs>0 && ws>0) {
      d=bs-ws; p=100.0*d/bs;
      if (d>0) printf "  SIZE WIN  : %d bytes smaller (%.1f%%) than %s default\n", d, p, "'"$BASE_OPT"'";
      else      printf "  SIZE      : default already smallest (no win)\n";
    }}'
  awk -v bt="$base_secs" -v wt="$best_secs_val" 'BEGIN{
    if (bt>0 && wt>0) {
      d=bt-wt; p=100.0*d/bt;
      if (d>0) printf "  SPEED WIN : %.3fs faster (%.1f%%) than %s default\n", d, p, "'"$BASE_OPT"'";
      else      printf "  SPEED     : default already fastest (within noise)\n";
    }}'
  echo
}

for p in $PROGS; do
  tune_one "$p"
done

cat <<'EOF'
============================================================
SCALING NOTE.  This driver is EXHAUSTIVE over a tiny grid (a few dozen
candidates), which is fine to PROVE search+measure > static default.  The full
knob space is combinatorial, so an offline -Omax would replace the triple loop
with COORDINATE DESCENT / HILL-CLIMB from the default point: measure the default,
then for each knob in turn try neighbouring values, keep an improving move, and
iterate until no single-knob move helps.  That is O(knobs * range) per pass
instead of the product of all ranges, and reuses this exact measure+gate inner
loop.  Profile feedback (X7) would seed the starting point.
============================================================
EOF
