# tests/diff/lib.sh — shared configuration for the dual-oracle correctness harness.
#
# The harness compiles+runs a C program three ways and compares OUTPUT:
#   cm    : out/cmcc -c  (cm codegen)  ->  out/cmld + cmlibc  ->  run in the VM
#   gcc   : host gcc -O? ->  run on the host (defined-behavior flags)
#   clang : host clang -O? -> run on the host (defined-behavior flags)
#
# Oracle-agreement filter (the load-bearing mechanism):
#   gcc==clang and cm differs  ->  REAL cm bug
#   gcc!=clang                 ->  presumed UB  ->  QUARANTINE (do not flag cm)
#
# All three are run in a DEFINED-BEHAVIOR mode (-fwrapv -fno-strict-aliasing)
# so legitimate UB-exploitation differences are not mistaken for cm bugs.  We
# compare program *stdout* (csmith/yarpgen both print a checksum/hash that is
# platform-independent for well-defined programs), so the host-native oracles
# and the VM-run cm binary are directly comparable even across ISA.
#
# This file is sourced; it defines paths/functions but runs nothing.

set -u

DIFF_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
ROOT="$(cd "$DIFF_ROOT/../.." && pwd)"

# ---- toolchain binaries -----------------------------------------------------
CMCC="${CMCC_BIN:-$ROOT/out/cmcc}"
CMLD="${CMLD_BIN:-$ROOT/out/cmld}"
CMAR="${CMAR_BIN:-$ROOT/out/cmar}"
GCC="${GCC_BIN:-/usr/bin/gcc}"
CLANG="${CLANG_BIN:-/opt/homebrew/opt/llvm/bin/clang}"

# ---- generators -------------------------------------------------------------
CSMITH="${CSMITH_BIN:-/opt/homebrew/bin/csmith}"
CSMITH_INC="${CSMITH_INC:-/opt/homebrew/include/csmith-2.3.0}"
YARPGEN="${YARPGEN_BIN:-/Users/forrest/cm-testcorpus/tools/yarpgen/build/yarpgen}"

# ---- VM ---------------------------------------------------------------------
RUNELF="${CM_RUNELF:-/Users/forrest/cm-vm/run-elf.sh}"
ARCH="${CM_DIFF_ARCH:-x86_64}"

# ---- shims & flags ----------------------------------------------------------
SHIM="$DIFF_ROOT/shim"
PREDECL="$SHIM/cmdiff_predecl.h"
# Defined-behavior flags applied to EVERY compiler so the agreement filter is
# not fooled by UB exploitation (signed overflow / strict aliasing).
DEFB="-fwrapv -fno-strict-aliasing"
# csmith minimal-runtime mode: self-contained, no system headers needed.
# Flags common to all three compilers:
CSMITH_CC="-std=gnu11 -DCSMITH_MINIMAL -I$CSMITH_INC -I$SHIM"
# Oracle-only: gcc/clang reject csmith's implicit fabs/fabsf decls; predeclare
# them via -include (cm accepts the implicit decls under gnu11, and rejects the
# -include flag, so this must NOT be passed to cmcc).
CSMITH_ORC="-include $PREDECL"
# yarpgen: needs the stdio shim (printf/size_t) + its own init.h (-I added per-case).
YARP_CC="-std=gnu11 -I$SHIM"
YARP_ORC=""

# RAM rule: every cmcc invocation on generator output is capped + timeout-wrapped.
export CM_ARENA_MAX_MB="${CM_ARENA_MAX_MB:-1500}"
CM_TIMEOUT="${CM_TIMEOUT:-40}"
RUN_TIMEOUT="${RUN_TIMEOUT:-20}"
VM_TIMEOUT="${VM_TIMEOUT:-90}"

# ---- prebuilt cmlibc (cross-built by host clang, identical to tests/libc) ----
LIBC_DIR="$DIFF_ROOT/work/libc"

# diff_build_cmlibc: build _cmcrt.o + libcmlibc.a once (idempotent).
diff_build_cmlibc() {
  local sr="/Users/forrest/cm-vm/sysroot-$ARCH"
  mkdir -p "$LIBC_DIR"
  if [ -f "$LIBC_DIR/libcmlibc.a" ] && [ -f "$LIBC_DIR/_cmcrt.o" ]; then return 0; fi
  "$CLANG" -target "$ARCH-linux-gnu" -ffreestanding -nostdinc \
     -isystem "$sr/gcc-include" -std=c23 -O1 -w \
     -c "$ROOT/src/rt/cmlibc/cmlibc.c" -o "$LIBC_DIR/_cmlibc.o" || return 1
  "$CLANG" -target "$ARCH-linux-gnu" \
     -c "$ROOT/src/rt/cmlibc/crt_$ARCH.s" -o "$LIBC_DIR/_cmcrt.o" || return 1
  "$CMAR" rcs "$LIBC_DIR/libcmlibc.a" "$LIBC_DIR/_cmlibc.o" || return 1
}

# diff_oracle_out <tag> <out.exe> <srcs...> <cc-flags...>  via env CCFLAGS / COMP
#   compile with $COMP at -O level $OPT and run; echoes stdout, sets _orc.
# (helper kept inline in diff_one.sh; lib.sh only holds config + cmlibc build.)
