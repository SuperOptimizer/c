#!/bin/bash
# build_cmldso.sh — build cmld.so, the cm runtime dynamic loader (docs/09 §8).
#
# cmld.so is a freestanding runtime artifact (like cmlibc/crt), NOT a host tool
# TU, so it is excluded from the self-host source set and from ./build. It is
# built with the cm toolchain:
#   - the C loader body (cmrt_dl.c) via cmcc -c -ffreestanding   (our compiler)
#   - the bootstrap/syscall asm stub via the scaffold assembler (clang -c),
#     because cmas does not yet accept hand-written %fs:/RIP-relative/SIB asm
#     (the integrated emitter does; cmas parity for hand-asm is a later item)
#   - linked with `cmld -shared` into an ET_DYN with e_entry=_start.
#
# Usage: tests/dynlink/build_cmldso.sh [out_path]   (default out/cmld.so)
set -eu
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:-$ROOT/out/cmld.so}"
CMCC="$ROOT/out/cmcc"
CMLD="$ROOT/out/cmld"
SRC="$ROOT/src/rt/cmldso"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

ARCH="${ARCH:-x86_64}"
"$CMCC" -c -ffreestanding "$SRC/cmrt_dl.c" -o "$TMP/cmrt_dl.o"
clang -target "${ARCH}-linux-gnu" -c "$SRC/cmrt_dlstart_${ARCH}.s" -o "$TMP/cmrt_dlstart.o"
"$CMLD" -shared -soname cmld.so.1 "$TMP/cmrt_dlstart.o" "$TMP/cmrt_dl.o" -o "$OUT"
echo "built $OUT"
