#!/bin/bash
# tests/diff/diff_one.sh — run ONE program through the dual-oracle filter.
#
# Usage:
#   diff_one.sh csmith  <prog.c>          [workdir]
#   diff_one.sh yarpgen <dir-with func.c+driver.c+init.h> [workdir]
#
# Verdict (printed on the LAST line, also the exit code):
#   OK         all -O levels: cm == gcc == clang (or oracles disagreed=quarantine)
#   BUG        oracles agree, cm differs at some -O level   -> real miscompile
#   ICE        cmcc crashed / timed out / hit the arena cap -> compiler crash
#   QUARANTINE gcc != clang (presumed UB)                   -> not a cm bug
#   SKIP       could not build an oracle / harness problem
#
# Details (per -O level) are printed before the verdict line.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/lib.sh"

KIND="${1:?kind: csmith|yarpgen}"
SRC="${2:?source}"
WORK="${3:-$(mktemp -d)}"
mkdir -p "$WORK"

OLEVELS="${CM_DIFF_OLEVELS:--O0 -O1 -O2 -O3 -Os}"

run_host() {            # run_host <exe>  -> echoes stdout, returns rc
  timeout "$RUN_TIMEOUT" "$1" 2>/dev/null
}
run_vm() {              # run_vm <elf>    -> echoes stdout, returns rc
  timeout "$VM_TIMEOUT" sh "$RUNELF" "$ARCH" "$1" 2>/dev/null
}

# -- assemble the per-kind compile inputs ------------------------------------
case "$KIND" in
  csmith)
    CM_SRCS=("$SRC"); ORC_SRCS=("$SRC")
    CCF="$CSMITH_CC"; ORCF="$CSMITH_ORC"
    ;;
  yarpgen)
    CM_SRCS=("$SRC/driver.c" "$SRC/func.c")
    ORC_SRCS=("$SRC/driver.c" "$SRC/func.c")
    CCF="$YARP_CC -I$SRC"; ORCF="$YARP_ORC"
    ;;
  *) echo "diff_one: unknown kind $KIND" >&2; echo SKIP; exit 4 ;;
esac

diff_build_cmlibc || { echo "SKIP (no cmlibc)"; exit 4; }

verdict=OK
rc_verdict=0

for OPT in $OLEVELS; do
  # ---- oracle: gcc (host) ----
  if ! "$GCC" $CCF $ORCF $DEFB $OPT -w -o "$WORK/o.gcc" "${ORC_SRCS[@]}" 2>/dev/null; then
    echo "[$OPT] SKIP gcc-build-fail"; continue
  fi
  # ---- oracle: clang (host) ----
  if ! "$CLANG" $CCF $ORCF $DEFB $OPT -w -o "$WORK/o.clang" "${ORC_SRCS[@]}" 2>/dev/null; then
    echo "[$OPT] SKIP clang-build-fail"; continue
  fi
  out_gcc="$(run_host "$WORK/o.gcc")";   rc_gcc=$?
  out_clang="$(run_host "$WORK/o.clang")"; rc_clang=$?

  if [ $rc_gcc -ne 0 ] || [ $rc_clang -ne 0 ]; then
    echo "[$OPT] QUARANTINE oracle-runtime (gcc=$rc_gcc clang=$rc_clang)"; continue
  fi
  if [ "$out_gcc" != "$out_clang" ]; then
    echo "[$OPT] QUARANTINE oracles-disagree (presumed UB)"
    [ "$verdict" = OK ] && { verdict=QUARANTINE; rc_verdict=3; }
    continue
  fi

  # ---- candidate: cm (compile -> link cmlibc -> run in VM) ----
  cm_objs=(); cmfail=""
  i=0
  for s in "${CM_SRCS[@]}"; do
    o="$WORK/cm_$i.o"; i=$((i+1))
    timeout "$CM_TIMEOUT" "$CMCC" $CCF $OPT -target "$ARCH-linux" -c -o "$o" "$s" 2>"$WORK/cm.err"
    r=$?
    if [ $r -ne 0 ] || [ ! -s "$o" ]; then
      if grep -q 'arena memory limit' "$WORK/cm.err" 2>/dev/null; then cmfail="ICE-arena"
      elif [ $r -ge 128 ]; then cmfail="ICE-signal$((r-128))"
      elif [ $r -eq 124 ]; then cmfail="ICE-timeout"
      else cmfail="ICE-exit$r"; fi
      break
    fi
    cm_objs+=("$o")
  done
  if [ -n "$cmfail" ]; then
    echo "[$OPT] ICE cm $cmfail :: $(grep -iE 'fatal|error' "$WORK/cm.err" | head -1)"
    verdict=ICE; rc_verdict=2; continue
  fi

  if ! timeout 30 "$CMLD" "$LIBC_DIR/_cmcrt.o" "${cm_objs[@]}" "$LIBC_DIR/libcmlibc.a" -o "$WORK/cm.exe" 2>"$WORK/ld.err"; then
    echo "[$OPT] ICE cm-link :: $(head -1 "$WORK/ld.err")"; verdict=ICE; rc_verdict=2; continue
  fi
  out_cm="$(run_vm "$WORK/cm.exe")"; rc_cm=$?
  if [ $rc_cm -eq 125 ]; then echo "[$OPT] SKIP vm-unavailable"; continue; fi

  # The oracles ran to completion (rc 0) and agreed.  If cm's binary crashed,
  # trapped, or timed out (nonzero rc / no output) that is a cm RUNTIME failure
  # (codegen produced a bad binary) — report it as ICE-class, NOT a value
  # miscompile, so the two failure modes stay distinguishable and honest.
  if [ $rc_cm -ne 0 ] || [ -z "$out_cm" ]; then
    echo "[$OPT] ICE cm-runtime (vm-rc=$rc_cm, empty=$([ -z "$out_cm" ] && echo yes || echo no))"
    verdict=ICE; rc_verdict=2; continue
  fi

  if [ "$out_cm" = "$out_gcc" ]; then
    echo "[$OPT] OK ($out_cm)"
  else
    echo "[$OPT] BUG cm='$out_cm' oracle='$out_gcc' (gcc==clang)"
    verdict=BUG; rc_verdict=1
  fi
done

echo "$verdict"
exit $rc_verdict
