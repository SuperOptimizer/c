#!/usr/bin/env bash
# tests/bench/run.sh — the cm-vs-gcc-vs-clang scoreboard.
#
# For every program in progs/, compile it with:
#     cm    : -O0 -O1 -O2 -O3 -Os
#     gcc   : -O2 -O3        (host, Apple clang via /usr/bin/gcc)
#     clang : -O2 -O3        (host, Homebrew LLVM)
# and measure, via the shared bench library (lib.sh):
#     * .text bytes  — for ALL of the above (cmsize on both ELF and Mach-O, so
#                      the same tool measures the same section everywhere; this
#                      is the honest cross-toolchain scoreboard).
#     * runtime      — cm variants in the VM (TRUE within-cm ranking), and the
#                      host oracles on the host (indicative only).
#
# Output:
#   1. Per-program CODE-SIZE table (.text bytes) across all toolchains, plus a
#      "cm-as-%-of-gcc" column (cm's best -O size vs gcc -O2).
#   2. A within-cm RUNTIME table (cm -O2 vs cm -O3 in the VM) — fair, same ISA.
#   3. A correctness gate: every toolchain MUST print the SAME checksum for a
#      program, else the row is flagged (a size win on a miscompile is worthless).
#
# TEST-ONLY.  Does not touch src/ or build.c.  Deterministic, bounded runtime.
#
# Usage:
#   sh tests/bench/run.sh                 # full scoreboard (boots VM if needed)
#   BENCH_NO_VM=1 sh tests/bench/run.sh   # code-size only, skip all VM runtime
#   BEST_OF=1 sh tests/bench/run.sh       # faster, noisier runtime
set -u

HERE="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
. "$HERE/lib.sh"

PROGS="branchy int_kernel mem_loop recurse lsr_index redundant_loads loop_invariant nested_locality"
NO_VM="${BENCH_NO_VM:-0}"

mkdir -p "$BENCH_ROOT/work/cand"

# ---- sanity: toolchain present ---------------------------------------------
for t in "$CMCC" "$CMLD" "$CMAR" "$CMSIZE"; do
  [ -x "$t" ] || { echo "FATAL: missing cm tool: $t  (run ./build)"; exit 2; }
done
echo "building cmlibc (cross) ..."
bench_build_cmlibc || { echo "FATAL: could not build cmlibc"; exit 2; }

HAVE_GCC=0;   [ -x "$GCC" ]   && HAVE_GCC=1
HAVE_CLANG=0; [ -x "$CLANG" ] && HAVE_CLANG=1

# Each measurement record is "status text secs chk".  Accessors:
rec_status() { set -- $1; echo "$1"; }
rec_text()   { set -- $1; echo "$2"; }
rec_secs()   { set -- $1; echo "$3"; }
rec_chk()    { set -- $1; echo "$4"; }

# Associative-free storage: TEXT_<prog>_<tag>, SECS_..., CHK_..., ST_...
store() { eval "$1_$2_$3=\"\$4\""; }
load()  { eval "echo \"\${$1_$2_$3:-}\""; }

# Tags we measure, in column order.
CM_TAGS="O0 O1 O2 O3 Os"
ORC_TAGS=""
[ "$HAVE_GCC"   = 1 ] && ORC_TAGS="$ORC_TAGS gccO2 gccO3"
[ "$HAVE_CLANG" = 1 ] && ORC_TAGS="$ORC_TAGS clangO2 clangO3"

echo
echo "=== measuring (BEST_OF=$BEST_OF, VM=$([ "$NO_VM" = 1 ] && echo off || echo on)) ==="
for p in $PROGS; do
  src="$HERE/progs/$p.c"
  [ -f "$src" ] || { echo "  ! missing $src"; continue; }
  printf '  %-12s' "$p"

  # --- cm variants ---
  for o in $CM_TAGS; do
    if [ "$NO_VM" = 1 ]; then
      # code-size only: compile+link, skip VM run.
      w="$BENCH_ROOT/work/cand"; obj="$w/cand.o"; exe="$w/cand.exe"
      rm -f "$obj" "$exe"
      if timeout "$CM_TIMEOUT" "$CMCC" "-$o" -target "$ARCH-linux" \
            -c -o "$obj" "$src" >"$w/cc.err" 2>&1 && [ -s "$obj" ]; then
        # Size the OBJECT's .text (program code only) — see lib.sh header.
        rec="ok $(bench_text_size "$obj") -1 -"
      else
        rec="compile-fail -1 -1 -"
      fi
    else
      rec="$(bench_measure_cm "$src" "-$o")"
    fi
    store ST   "$p" "cm$o" "$(rec_status "$rec")"
    store TEXT "$p" "cm$o" "$(rec_text   "$rec")"
    store SECS "$p" "cm$o" "$(rec_secs   "$rec")"
    store CHK  "$p" "cm$o" "$(rec_chk    "$rec")"
    printf ' cm-%s' "$o"
  done

  # --- host oracles (size always; runtime indicative) ---
  for tag in $ORC_TAGS; do
    case "$tag" in
      gccO2)   comp="$GCC";   opt="-O2" ;;
      gccO3)   comp="$GCC";   opt="-O3" ;;
      clangO2) comp="$CLANG"; opt="-O2" ;;
      clangO3) comp="$CLANG"; opt="-O3" ;;
    esac
    rec="$(bench_measure_oracle "$comp" "$opt" "$src")"
    store ST   "$p" "$tag" "$(rec_status "$rec")"
    store TEXT "$p" "$tag" "$(rec_text   "$rec")"
    store SECS "$p" "$tag" "$(rec_secs   "$rec")"
    store CHK  "$p" "$tag" "$(rec_chk    "$rec")"
    printf ' %s' "$tag"
  done
  printf '\n'
done

# ---------------------------------------------------------------------------
# Correctness gate: all toolchains that produced a checksum must agree.
# (cm runtime is skipped with BENCH_NO_VM, so cm checksums are only present in
# VM mode; the oracle checksums always agree among themselves on the host.)
# ---------------------------------------------------------------------------
echo
echo "=== correctness (checksum agreement) ==="
ALL_OK=1
for p in $PROGS; do
  golden=""; mismatch=""
  for tag in $CM_TAGS; do tag="cm$tag"; chk="$(load CHK "$p" "$tag")"
    [ -z "$chk" ] || [ "$chk" = "-" ] && continue
    [ -z "$golden" ] && golden="$chk"
    [ "$chk" != "$golden" ] && mismatch="$mismatch $tag=$chk"
  done
  for tag in $ORC_TAGS; do chk="$(load CHK "$p" "$tag")"
    [ -z "$chk" ] || [ "$chk" = "-" ] && continue
    [ -z "$golden" ] && golden="$chk"
    [ "$chk" != "$golden" ] && mismatch="$mismatch $tag=$chk"
  done
  if [ -n "$mismatch" ]; then
    printf '  %-12s MISMATCH (golden=%s):%s\n' "$p" "$golden" "$mismatch"
    ALL_OK=0
  else
    printf '  %-12s OK  (checksum=%s)\n' "$p" "${golden:-<none>}"
  fi
done

# ---------------------------------------------------------------------------
# CODE SIZE table (.text bytes) — the cross-toolchain scoreboard.
# ---------------------------------------------------------------------------
echo
echo "=== CODE SIZE  (.text bytes, via cmsize on every binary) ==="
# header
printf '  %-12s' "program"
for o in $CM_TAGS; do printf ' %8s' "cm-$o"; done
for tag in $ORC_TAGS; do printf ' %8s' "$tag"; done
printf ' %8s %10s\n' "cm-best" "%ofgcc"
printf '  %-12s' "-------"
for o in $CM_TAGS; do printf ' %8s' "--------"; done
for tag in $ORC_TAGS; do printf ' %8s' "--------"; done
printf ' %8s %10s\n' "--------" "----------"

# accumulate ratio for a geomean-ish summary
RATIO_SUM=0; RATIO_N=0
for p in $PROGS; do
  printf '  %-12s' "$p"
  cmbest=-1
  for o in $CM_TAGS; do
    v="$(load TEXT "$p" "cm$o")"; printf ' %8s' "$v"
    if [ "$v" != "-1" ] && [ -n "$v" ]; then
      cmbest="$(_min "$cmbest" "$v")"
    fi
  done
  for tag in $ORC_TAGS; do printf ' %8s' "$(load TEXT "$p" "$tag")"; done
  gcc2="$(load TEXT "$p" gccO2)"
  pct="-"
  if [ "$HAVE_GCC" = 1 ] && [ -n "$gcc2" ] && [ "$gcc2" != "-1" ] \
     && [ "$cmbest" != "-1" ]; then
    pct="$(awk -v c="$cmbest" -v g="$gcc2" 'BEGIN{printf "%.0f%%", 100*c/g}')"
    RATIO_SUM="$(awk -v a="$RATIO_SUM" -v c="$cmbest" -v g="$gcc2" \
                 'BEGIN{print a + c/g}')"
    RATIO_N=$((RATIO_N + 1))
  fi
  printf ' %8s %10s\n' "$cmbest" "$pct"
done
if [ "$RATIO_N" -gt 0 ]; then
  echo
  awk -v s="$RATIO_SUM" -v n="$RATIO_N" 'BEGIN{
    printf "  SUMMARY: cm-best .text averages %.0f%% of gcc-O2 across %d progs\n",
           100*s/n, n
    printf "           (>100%% = cm emits more code than gcc; <100%% = smaller)\n"
  }'
fi

# ---------------------------------------------------------------------------
# RUNTIME table — within-cm (TRUE) + indicative oracle column.
# ---------------------------------------------------------------------------
if [ "$NO_VM" != 1 ]; then
  echo
  echo "=== RUNTIME  (CPU seconds, best-of-$BEST_OF) ==="
  echo "  cm-* = guest CPU sec in the x86_64 VM (TCG) — fair WITHIN the cm column."
  echo "  gcc/clang = host CPU sec (arm64, native) — INDICATIVE only, different ISA+native."
  printf '  %-12s %8s %8s %8s %10s' "program" "cm-O2" "cm-O3" "cm-Os" "O3<O2?"
  [ "$HAVE_GCC" = 1 ]   && printf ' %8s' "gccO2"
  [ "$HAVE_CLANG" = 1 ] && printf ' %8s' "clangO2"
  printf '\n'
  for p in $PROGS; do
    o2="$(load SECS "$p" cmO2)"; o3="$(load SECS "$p" cmO3)"; os="$(load SECS "$p" cmOs)"
    cmp="-"
    if [ "$o2" != "-1" ] && [ "$o3" != "-1" ] && [ -n "$o2" ] && [ -n "$o3" ]; then
      cmp="$(awk -v a="$o2" -v b="$o3" 'BEGIN{
        if(b<a) printf "yes(-%.0f%%)", 100*(a-b)/a;
        else if(b>a) printf "no(+%.0f%%)", 100*(b-a)/a;
        else print "tie" }')"
    fi
    printf '  %-12s %8s %8s %8s %10s' "$p" "$o2" "$o3" "$os" "$cmp"
    [ "$HAVE_GCC" = 1 ]   && printf ' %8s' "$(load SECS "$p" gccO2)"
    [ "$HAVE_CLANG" = 1 ] && printf ' %8s' "$(load SECS "$p" clangO2)"
    printf '\n'
  done
fi

echo
[ "$ALL_OK" = 1 ] && echo "RESULT: all checksums agree." \
                  || echo "RESULT: CHECKSUM MISMATCH — investigate before trusting size wins."
exit 0
