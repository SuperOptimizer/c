#!/bin/sh
# self_compile_count.sh [x86_64|aarch64] — how many toolchain TUs cmcc compiles.
# Prints "N/M" and, with -v, a first-error histogram of the failures.
set -eu
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SR="/Users/forrest/cm-vm/sysroot-$(. /dev/null; echo "${1:-x86_64}")"
ARCH="${1:-x86_64}"
SR="/Users/forrest/cm-vm/sysroot-$ARCH"
INC="-Isrc/support -Isrc/diag -Isrc/cpp -Isrc/parse -Isrc/sema -Isrc/ir -Isrc/codegen -Isrc/object -Isrc/as -Isrc/ld -Isrc/ar -Isrc/binutils -Isrc/opt"
SYS="-isystem $SR/gcc-include -isystem $SR/include"
cd "$ROOT"
ok=0; tot=0
for f in $(find src -name '*.c' | sort); do
  tot=$((tot+1))
  ./out/cmcc -c -O0 -target "$ARCH-linux" $INC $SYS -o /tmp/cm_sc_o.o "$f" 2>/tmp/cm_sc_e.txt \
    && ok=$((ok+1)) \
    || { [ "${2:-}" = "-v" ] && echo "FAIL $f :: $(grep -m1 'error:' /tmp/cm_sc_e.txt | sed -E 's#^[^ ]+:[0-9]+:[0-9]+: ##')"; }
done
echo "$ok/$tot"
