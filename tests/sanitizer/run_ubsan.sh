#!/bin/sh
# run_ubsan.sh — UBSan (-fsanitize=undefined) detection gate (x86_64).
#
# For each tests/sanitizer/cases/*.c: compile with cmcc -fsanitize=undefined -c
# (host), link in the VM against cmlibc (which ships __ubsan_handle_*), run, and
# assert the expected diagnostic kind appears on stderr (or, for the `clean`
# case, that NO "runtime error:" line appears == zero false positives).
#
# Usage: tests/sanitizer/run_ubsan.sh           (recover mode, all cases)
#        SAN='-fsanitize=undefined -fsanitize-trap' tests/sanitizer/run_ubsan.sh
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CC="$ROOT/out/cmcc"
VMDIR="${CM_VM:-/Users/forrest/cm-vm}"
SR="$VMDIR/sysroot-x86_64"
KEY="$VMDIR/id_cm"; PORT=2322
SSH="ssh -i $KEY -p $PORT -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=10 cm@127.0.0.1"
SCP="scp -i $KEY -P $PORT -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR"
SAN="${SAN:--fsanitize=undefined}"
WORK="$ROOT/out/sanitizer"; mkdir -p "$WORK"

sh "$VMDIR/boot-vm.sh" x86_64 >/dev/null 2>&1 || true
clang -target x86_64-linux-gnu -ffreestanding -nostdinc -isystem "$SR/gcc-include" \
      -std=c23 -O1 -w -c "$ROOT/src/rt/cmlibc/cmlibc.c" -o "$WORK/_cmlibc.o" || exit 1
clang -target x86_64-linux-gnu -c "$ROOT/src/rt/cmlibc/crt_x86_64.s" -o "$WORK/_cmcrt.o" || exit 1
$SSH 'mkdir -p ~/ubsan' || { echo "VM unreachable"; exit 125; }
$SCP "$WORK/_cmlibc.o" "$WORK/_cmcrt.o" cm@127.0.0.1:ubsan/ >/dev/null 2>&1

# case -> substring expected in the report ("" => expect NO report).
expect() { case "$1" in
  sio_add) echo "overflow in addition";;        sub) echo "overflow in subtraction";;
  mul) echo "overflow in multiplication";;       neg) echo "overflow in negation";;
  divzero) echo "division by zero";;             divovf) echo "INT_MIN / -1";;
  shift) echo "shift exponent";;                 nullderef) echo "null pointer";;
  align) echo "misaligned";;                     oob) echo "out of bounds";;
  unreach) echo "__builtin_unreachable";;        clean) echo "";;
  *) echo "runtime error:";; esac; }

fail=0
for c in "$ROOT"/tests/sanitizer/cases/*.c; do
  nm=$(basename "$c" .c)
  case "$nm" in a_*) continue;; esac   # a_*.c are ASan cases (run_asan.sh)
  if ! "$CC" $SAN -c "$c" -o "$WORK/$nm.o" 2>"$WORK/$nm.cerr"; then
    echo "FAIL $nm (compile)"; fail=1; continue; fi
  $SCP "$WORK/$nm.o" cm@127.0.0.1:ubsan/ >/dev/null 2>&1
  out=$($SSH "cd ~/ubsan && gcc -nostdlib -static $nm.o _cmcrt.o _cmlibc.o -o $nm 2>l.err && ./$nm 2>&1; true")
  exp=$(expect "$nm")
  if [ -z "$exp" ]; then
    if echo "$out" | grep -q "runtime error:"; then echo "FAIL $nm (false positive)"; fail=1
    else echo "PASS $nm (no false positive)"; fi
  else
    if echo "$out" | grep -q "$exp"; then echo "PASS $nm ($exp)"
    else echo "FAIL $nm (expected '$exp')"; echo "$out" | head -2; fail=1; fi
  fi
done
[ "$fail" = 0 ] && echo "ubsan-conformance: OK" || echo "ubsan-conformance: FAIL"
exit $fail
