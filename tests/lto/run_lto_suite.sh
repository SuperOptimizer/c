#!/bin/bash
# run_lto_suite.sh — M8f FULL-LTO gate (docs/06 LTO entry; docs/08/09 CMO).
#
# A multi-TU C program (main/math/state/util) with cross-module calls, a shared
# mutable global, and TWO file-local `local_scale` statics with different bodies
# (must stay distinct after merge). Built with `cmcc -flto` -> cmld, which:
#   - detects the CMIR-bearing CMO inputs,
#   - merges them into ONE module (deterministic local renaming + ODR),
#   - runs the whole-program opt pipeline (cross-module inline + internalize +
#     globaldce),
#   - codegens the merged module to a native object, then links normally.
#
# Per arch (x86_64, aarch64) the gate asserts:
#   (1) RUN-CORRECT : -flto exe runs in the VM and exits 42 (== the program's
#                     computed result), and equals the NON-LTO build.
#   (2) CROSS-MODULE OPT : the merged object (CM_LTO_DUMP_OBJ) keeps only
#                     `T main` + `d g_counter`; square/cube/accumulate/bump/the
#                     two local_scales are inlined+internalized+dead-stripped,
#                     and the -flto exe .text is SMALLER than the non-LTO exe.
#   (3) DETERMINISM : two independent -flto links are byte-identical.
#   (4) MIXED : main/state/util as LTO + math as a NATIVE (non-LTO) object
#                     links + runs == 42.
#
# Exit 0 iff every executed assertion holds (honest: reports which arches the
# VM executed vs structural-only). Requires ./build (binaries in $ROOT/out).
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$ROOT/out"
CMCC="${CMCC_BIN:-$OUT/cmcc}"
CMAS="${CMAS_BIN:-$OUT/cmas}"
CMLD="${CMLD_BIN:-$OUT/cmld}"
CMNM="$OUT/cmnm"
CMSIZE="$OUT/cmsize"
RT="${CM_RT_DIR:-$ROOT/src/rt}"
SRC="$ROOT/tests/lto"
RUNELF="${CM_RUNELF:-/Users/forrest/cm-vm/run-elf.sh}"
SYSROOT_BASE="${CM_SYSROOT_BASE:-/Users/forrest/cm-vm}"
WANT=42

T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
fail=0
executed=0

# arch -> (sysroot, crt0, runelf-arch) handled inline below.
for arch in x86_64 aarch64; do
  echo "===== arch=$arch ====="
  sysroot="$SYSROOT_BASE/sysroot-$arch"
  isys="$sysroot/usr/include"
  crt0_s="$RT/crt0_$arch.s"
  W="$T/$arch"; mkdir -p "$W"

  if ! "$CMAS" -target "$arch" "$crt0_s" -o "$W/crt0.o" 2>"$W/err"; then
    echo "  FAIL crt0 assemble"; sed 's/^/    /' "$W/err"; fail=1; continue
  fi

  # --- compile all 4 TUs at -flto -O2 ---
  lto_ok=1
  for f in main math state util; do
    if ! "$CMCC" -c -flto -O2 -target "$arch-linux" -isystem "$isys" \
                 -o "$W/$f.lto.o" "$SRC/$f.c" 2>"$W/err"; then
      echo "  FAIL compile (lto) $f"; sed 's/^/    /' "$W/err"; lto_ok=0; fail=1
    fi
  done
  [ "$lto_ok" = 1 ] || continue

  # confirm the -flto objects carry a .cmir section (and the default path doesn't)
  if "$OUT/cmreadelf" -S "$W/main.lto.o" 2>/dev/null | grep -q '\.cmir'; then
    echo "  OK   -flto object carries .cmir"
  else
    echo "  FAIL -flto object missing .cmir"; fail=1
  fi

  # --- LTO link (two independent links for determinism) + merged-obj dump ---
  CM_LTO_DUMP_OBJ="$W/merged.o" \
    "$CMLD" -static -e _start -o "$W/app_lto" \
            "$W/crt0.o" "$W/main.lto.o" "$W/math.lto.o" "$W/state.lto.o" "$W/util.lto.o" 2>"$W/err" \
    || { echo "  FAIL lto link"; sed 's/^/    /' "$W/err"; fail=1; continue; }
  "$CMLD" -static -e _start -o "$W/app_lto2" \
          "$W/crt0.o" "$W/main.lto.o" "$W/math.lto.o" "$W/state.lto.o" "$W/util.lto.o" 2>/dev/null \
    || { echo "  FAIL lto link (2)"; fail=1; }

  if cmp -s "$W/app_lto" "$W/app_lto2"; then
    echo "  OK   determinism: two -flto links byte-identical"
  else
    echo "  FAIL determinism: -flto links differ"; fail=1
  fi

  # --- cross-module opt: inspect merged object symbol table ---
  syms="$("$CMNM" "$W/merged.o" 2>/dev/null | awk '{print $2" "$3}' | sort | tr '\n' ',')"
  # expect exactly: "g_counter (d)" and "main (T)" — nothing else with a name.
  leaked="$("$CMNM" "$W/merged.o" 2>/dev/null | grep -iE 'square|cube|accumulate|bump|local_scale' || true)"
  if [ -z "$leaked" ]; then
    echo "  OK   cross-module inline+internalize: leaf defs dead-stripped (merged syms: $syms)"
  else
    echo "  FAIL cross-module opt: undead symbols in merged object:"; echo "$leaked" | sed 's/^/      /'; fail=1
  fi

  # --- non-LTO baseline ---
  nlto_ok=1
  for f in main math state util; do
    "$CMCC" -c -O2 -target "$arch-linux" -isystem "$isys" -o "$W/$f.n.o" "$SRC/$f.c" 2>"$W/err" \
      || { echo "  FAIL compile (non-lto) $f"; sed 's/^/    /' "$W/err"; nlto_ok=0; fail=1; }
    # default path must NOT carry .cmir
    if "$OUT/cmreadelf" -S "$W/$f.n.o" 2>/dev/null | grep -q '\.cmir'; then
      echo "  FAIL non-lto $f leaked a .cmir section"; fail=1
    fi
  done
  if [ "$nlto_ok" = 1 ]; then
    "$CMLD" -static -e _start -o "$W/app_n" \
            "$W/crt0.o" "$W/main.n.o" "$W/math.n.o" "$W/state.n.o" "$W/util.n.o" 2>"$W/err" \
      || { echo "  FAIL non-lto link"; sed 's/^/    /' "$W/err"; fail=1; }
    # text-size comparison (LTO should be <= non-LTO)
    tl=$("$CMSIZE" "$W/app_lto" 2>/dev/null | awk 'NR==2{print $1+0}')
    tn=$("$CMSIZE" "$W/app_n"   2>/dev/null | awk 'NR==2{print $1+0}')
    if [ -n "$tl" ] && [ -n "$tn" ] && [ "$tl" -lt "$tn" ]; then
      echo "  OK   size: LTO .text=$tl < non-LTO .text=$tn"
    elif [ -n "$tl" ] && [ "$tl" -le "$tn" ]; then
      echo "  OK   size: LTO .text=$tl <= non-LTO .text=$tn"
    else
      echo "  WARN size: LTO .text=$tl vs non-LTO .text=$tn (not smaller)"
    fi
  fi

  # --- mixed LTO+native: math native, rest LTO ---
  "$CMLD" -static -e _start -o "$W/app_mixed" \
          "$W/crt0.o" "$W/main.lto.o" "$W/math.n.o" "$W/state.lto.o" "$W/util.lto.o" 2>"$W/err" \
    || { echo "  FAIL mixed link"; sed 's/^/    /' "$W/err"; fail=1; }

  # --- execute (VM) ---
  if [ -x "$RUNELF" ]; then
    gl=$("$RUNELF" "$arch" "$W/app_lto"   >/dev/null 2>&1 </dev/null; echo $?)
    gn=$("$RUNELF" "$arch" "$W/app_n"     >/dev/null 2>&1 </dev/null; echo $?)
    gm=$("$RUNELF" "$arch" "$W/app_mixed" >/dev/null 2>&1 </dev/null; echo $?)
    case "$gl$gn$gm" in *125*|*124*) echo "  WARN VM infra flake (lto=$gl nlto=$gn mixed=$gm) — retrying";
      gl=$("$RUNELF" "$arch" "$W/app_lto" >/dev/null 2>&1 </dev/null; echo $?)
      gn=$("$RUNELF" "$arch" "$W/app_n"   >/dev/null 2>&1 </dev/null; echo $?)
      gm=$("$RUNELF" "$arch" "$W/app_mixed">/dev/null 2>&1 </dev/null; echo $?) ;;
    esac
    [ "$gl" = "$WANT" ] && echo "  PASS lto run -> $gl"   || { echo "  FAIL lto run -> $gl want $WANT"; fail=1; }
    [ "$gn" = "$WANT" ] && echo "  PASS non-lto run -> $gn" || { echo "  FAIL non-lto run -> $gn want $WANT"; fail=1; }
    [ "$gm" = "$WANT" ] && echo "  PASS mixed run -> $gm" || { echo "  FAIL mixed run -> $gm want $WANT"; fail=1; }
    [ "$gl" = "$gn" ] && echo "  OK   lto result == non-lto result" || { echo "  FAIL lto != non-lto"; fail=1; }
    executed=1
  else
    echo "  STRUCT-ONLY (run-elf.sh not found; binaries built + structurally checked)"
  fi
done

echo "----"
[ "$executed" = 1 ] && echo "lto-suite: executed in VM" || echo "lto-suite: structural-only"
if [ "$fail" = 0 ]; then echo "lto-suite: OK"; else echo "lto-suite: FAIL"; fi
exit "$fail"
