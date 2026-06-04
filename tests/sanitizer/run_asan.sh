#!/bin/sh
# run_asan.sh — ASan (-fsanitize=address) detection gate (x86_64).
#
# For each tests/sanitizer/cases/a_*.c: compile with cmcc -fsanitize=address -c
# (host), link in the VM against cmlibc (which ships the __asan_* runtime), run,
# and assert the expected AddressSanitizer report appears on stderr (or, for the
# a_clean case, that NO report appears == zero false positives).
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CC="$ROOT/out/cmcc"
VMDIR="${CM_VM:-/Users/forrest/cm-vm}"
SR="$VMDIR/sysroot-x86_64"
KEY="$VMDIR/id_cm"; PORT=2322
SSH="ssh -i $KEY -p $PORT -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=10 cm@127.0.0.1"
SCP="scp -i $KEY -P $PORT -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR"
SAN="${SAN:--fsanitize=address}"
WORK="$ROOT/out/asan"; mkdir -p "$WORK"

sh "$VMDIR/boot-vm.sh" x86_64 >/dev/null 2>&1 || true
clang -target x86_64-linux-gnu -ffreestanding -nostdinc -isystem "$SR/gcc-include" \
      -std=c23 -O1 -w -c "$ROOT/src/rt/cmlibc/cmlibc.c" -o "$WORK/_cmlibc.o" || exit 1
clang -target x86_64-linux-gnu -c "$ROOT/src/rt/cmlibc/crt_x86_64.s" -o "$WORK/_cmcrt.o" || exit 1
$SSH 'mkdir -p ~/asan' || { echo "VM unreachable"; exit 125; }
$SCP "$WORK/_cmlibc.o" "$WORK/_cmcrt.o" cm@127.0.0.1:asan/ >/dev/null 2>&1

# case -> substring expected ("" => expect NO report).
expect() { case "$1" in
  a_heap_oob)    echo "heap-buffer-overflow";;
  a_uaf)         echo "use-after-free";;
  a_double_free) echo "double-free";;
  a_stack_oob)   echo "stack-buffer-overflow";;
  a_global_oob)  echo "global-buffer-overflow";;
  a_clean)       echo "";;
  *) echo "AddressSanitizer";; esac; }

fail=0
for c in "$ROOT"/tests/sanitizer/cases/a_*.c; do
  nm=$(basename "$c" .c)
  if ! "$CC" $SAN -c "$c" -o "$WORK/$nm.o" 2>"$WORK/$nm.cerr"; then
    echo "FAIL $nm (compile)"; cat "$WORK/$nm.cerr" | head -3; fail=1; continue; fi
  $SCP "$WORK/$nm.o" cm@127.0.0.1:asan/ >/dev/null 2>&1
  out=$($SSH "cd ~/asan && gcc -nostdlib -static $nm.o _cmcrt.o _cmlibc.o -o $nm 2>l.err && ./$nm 2>&1; true")
  exp=$(expect "$nm")
  if [ -z "$exp" ]; then
    if echo "$out" | grep -q "AddressSanitizer"; then echo "FAIL $nm (false positive)"; echo "$out"|head -2; fail=1
    else echo "PASS $nm (no false positive)"; fi
  else
    if echo "$out" | grep -q "$exp"; then echo "PASS $nm ($exp)"
    else echo "FAIL $nm (expected '$exp')"; echo "$out" | head -3; fail=1; fi
  fi
done
[ "$fail" = 0 ] && echo "asan-conformance: OK" || echo "asan-conformance: FAIL"
exit $fail
