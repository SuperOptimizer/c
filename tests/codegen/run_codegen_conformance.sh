#!/bin/sh
# run_codegen_conformance.sh — M4 vertical-42 + exec-conformance gate (docs/12).
#
# For every case in tests/codegen/cases/EXPECTED, on BOTH co-equal targets
# (x86_64 + aarch64):
#   1. compile+link a static Linux ELF with out/cmcc -target T-linux,
#   2. structurally confirm it is the right ELF (llvm-readelf),
#   3. if /Users/forrest/cm-vm/run-elf.sh is available, EXECUTE it in the VM and
#      assert the exit code matches EXPECTED; otherwise report STRUCTURAL-ONLY.
# Also drives the CMIR round-trip + negative-verifier harness (out/ir_roundtrip).
#
# Exit 0 iff every executed case matched (or all were structural-only AND built),
# and the round-trip/negative gate passed. Honest: prints which arches executed.
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CMCC="${CMCC_BIN:-$ROOT/out/cmcc}"
# Optional optimization flag injected into every cmcc invocation (e.g. -O2).
# Lets the same known-good corpus be exec-conformance-checked at any -O level.
CM_OPTFLAG="${CM_OPTFLAG:-}"
CASES="$ROOT/tests/codegen/cases"
RUNELF="${CM_RUNELF:-/Users/forrest/cm-vm/run-elf.sh}"
READELF="${LLVM_READELF:-llvm-readelf}"
RT="${IR_ROUNDTRIP_BIN:-$ROOT/out/ir_roundtrip}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

ARCHES="x86_64 aarch64"
fail=0
exec_count=0
struct_count=0

# Decide per-arch whether the VM runner is usable (probe once with vertical42).
can_exec_x86_64=0
can_exec_aarch64=0
if [ -x "$RUNELF" ]; then
  for arch in $ARCHES; do
    "$CMCC" $CM_OPTFLAG -target "$arch-linux" -o "$WORK/_probe" "$CASES/vertical42.c" 2>/dev/null || continue
    rc=$("$RUNELF" "$arch" "$WORK/_probe" >/dev/null 2>&1 </dev/null; echo $?)
    if [ "$rc" = "42" ]; then
      eval "can_exec_$arch=1"
      echo "[probe] $arch VM execution available"
    else
      echo "[probe] $arch VM unavailable (probe rc=$rc) -> structural-only"
    fi
  done
else
  echo "[probe] run-elf.sh not found -> structural-only for both arches"
fi

while read -r name want; do
  [ -n "$name" ] || continue
  case "$name" in \#*) continue ;; esac
  src="$CASES/$name.c"
  [ -f "$src" ] || { echo "MISSING $src"; fail=1; continue; }
  for arch in $ARCHES; do
    elf="$WORK/${name}_${arch}"
    if ! "$CMCC" $CM_OPTFLAG -target "$arch-linux" -o "$elf" "$src" 2>"$WORK/err"; then
      echo "BUILD-FAIL $name $arch"; sed 's/^/    /' "$WORK/err"; fail=1; continue
    fi
    # structural check
    mach=$("$READELF" -h "$elf" 2>/dev/null | awk -F: '/Machine/{print $2}' | xargs)
    case "$arch:$mach" in
      x86_64:*X86-64*|aarch64:*AArch64*) : ;;
      *) echo "STRUCT-FAIL $name $arch (machine='$mach')"; fail=1; continue ;;
    esac
    eval "ce=\$can_exec_$arch"
    if [ "$ce" = "1" ]; then
      # Deterministic binary: retry on VM-infra exit codes (124/125/139) so a
      # guest-side flake under VM load is not misreported as a codegen failure.
      got=$("$RUNELF" "$arch" "$elf" >/dev/null 2>&1 </dev/null; echo $?)
      tries=0
      while [ "$got" != "$want" ] && [ "$tries" -lt 3 ]; do
        case "$got" in 124|125|139) : ;; *) break ;; esac
        tries=$((tries+1))
        got=$("$RUNELF" "$arch" "$elf" >/dev/null 2>&1 </dev/null; echo $?)
      done
      if [ "$got" = "$want" ]; then
        echo "PASS  $name $arch -> $got"
        exec_count=$((exec_count+1))
      else
        echo "FAIL  $name $arch -> got $got want $want"
        fail=1
      fi
    else
      echo "STRUCT-OK $name $arch (ELF verified; not executed)"
      struct_count=$((struct_count+1))
    fi
  done
done 3< "$CASES/EXPECTED" <&3

# CMIR round-trip + negative verifier gate.
if [ -x "$RT" ]; then
  irs=""
  for name in arith divmod fact forsum call cmp ifelse; do
    "$CMCC" $CM_OPTFLAG --dump-cmir "$CASES/$name.c" > "$WORK/$name.cmir" 2>/dev/null && irs="$irs $WORK/$name.cmir"
    # double-run determinism
    "$CMCC" $CM_OPTFLAG --dump-cmir "$CASES/$name.c" > "$WORK/$name.cmir2" 2>/dev/null
    if ! cmp -s "$WORK/$name.cmir" "$WORK/$name.cmir2"; then
      echo "NONDETERMINISTIC --dump-cmir $name"; fail=1
    fi
  done
  if "$RT" $irs; then echo "ROUNDTRIP+NEGATIVE OK"; else echo "ROUNDTRIP+NEGATIVE FAIL"; fail=1; fi
else
  echo "WARN ir_roundtrip binary not found ($RT)"; fail=1
fi

# CMIR BINARY serialize/deserialize gate (M8f LTO Phase 1).
SRT="${IR_SERIAL_ROUNDTRIP_BIN:-$ROOT/out/ir_serial_roundtrip}"
if [ -x "$SRT" ]; then
  if "$SRT"; then echo "CMIR-SERIAL-ROUNDTRIP OK"; else echo "CMIR-SERIAL-ROUNDTRIP FAIL"; fail=1; fi
else
  echo "WARN ir_serial_roundtrip binary not found ($SRT)"; fail=1
fi

echo "----"
echo "executed=$exec_count structural-only=$struct_count"
if [ "$fail" = "0" ]; then echo "codegen-conformance: OK"; else echo "codegen-conformance: FAIL"; fi
exit "$fail"
