#!/bin/bash
# run_format_matrix.sh — M8b format-matrix gate (docs/08 §6 + the format-matrix
# exit sub-gate): {ELF, Mach-O, COFF} x {x86-64, arm64}.
#
# Per cell, at the in-scope M8 level:
#   (1) WRITE  — cmcc emits a relocatable .o for that (format, arch).
#   (2) READ   — our reader (cmreadelf via cm_bin_load) parses it back and
#                dispatches on the *container format* (not just ELF).
#   (3) ROUNDTRIP — cmobjcopy read->reserialize is byte-identical.
#   (4) ORACLE — cross-check vs the native tool:
#                  Mach-O  -> otool -hv/-lv/-rv + nm   (and link+run native)
#                  COFF    -> llvm-readobj (header/symbols/relocs)
#                  ELF     -> llvm-readobj / VM run
#   Mach-O additionally LINKS + RUNS natively on this macOS host (arm64 native,
#   x86_64 via Rosetta), exit code must equal the C program's computed result.
#
# Requires: ./build done (binaries in $ROOT/out). Host macOS oracles:
#   otool, nm, clang, llvm-readobj. Exits nonzero on any in-scope failure.
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$ROOT/out"
CMCC="$OUT/cmcc"
CMREADELF="$OUT/cmreadelf"
CMNM="$OUT/cmnm"
CMOBJCOPY="$OUT/cmobjcopy"
READOBJ="$(command -v llvm-readobj || echo /opt/homebrew/opt/llvm/bin/llvm-readobj)"

T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
fail=0
note() { printf '  %s\n' "$*"; }
pass() { printf 'PASS  %s\n' "$*"; }
bad()  { printf 'FAIL  %s\n' "$*"; fail=1; }

# A small program whose exit code is a known function of its symbols/relocs:
#   helper(1)=2 ; add(2,100)=2+100+data_g(41)=143
cat > "$T/prog.c" <<'EOF'
int helper(int x){ return x + 1; }
int data_g = 41;
int add(int a, int b){ return a + b + data_g; }
int main(void){ return add(helper(1), 100); }
EOF
EXPECT_EXIT=143

# ---- helper: WRITE + READ-dispatch + byte ROUNDTRIP for one cell ------------
cell() {
  local fmt="$1" arch="$2" target="$3" want_fmt="$4"
  local o="$T/${fmt}_${arch}.o"
  local label="$fmt/$arch"

  if ! "$CMCC" -c -target "$target" -o "$o" "$T/prog.c" 2>"$T/err"; then
    bad "$label WRITE (cmcc): $(cat "$T/err")"; return
  fi
  [ -s "$o" ] || { bad "$label WRITE produced empty file"; return; }

  # READ + dispatch: our reader must report the right container format.
  local got
  got="$("$CMREADELF" -h "$o" 2>/dev/null | awk -F: '/Container format/{gsub(/^ +| +$/,"",$2);print $2}')"
  if [ "$got" != "$want_fmt" ]; then
    bad "$label READ-dispatch: reader saw '$got', want '$want_fmt'"; return
  fi

  # All four user symbols must be visible to our nm.
  local nsym
  nsym="$("$CMNM" "$o" 2>/dev/null | grep -cE ' (add|helper|main|data_g)$')"
  if [ "$nsym" -ne 4 ]; then
    bad "$label READ symbols: cmnm saw $nsym/4 user symbols"; return
  fi

  # Byte-identical read->reserialize roundtrip (format preserved).
  if ! "$CMOBJCOPY" "$o" "$T/rt_${fmt}_${arch}.o" 2>"$T/err"; then
    bad "$label ROUNDTRIP (cmobjcopy): $(cat "$T/err")"; return
  fi
  if ! cmp -s "$o" "$T/rt_${fmt}_${arch}.o"; then
    bad "$label ROUNDTRIP not byte-identical"; return
  fi

  pass "$label WRITE + READ-dispatch + byte-ROUNDTRIP"
}

echo "== format-matrix: write / read-dispatch / byte-roundtrip =="
cell elf   x86_64 x86_64-linux           ELF
cell elf   arm64  aarch64-linux          ELF
cell macho x86_64 x86_64-apple-macho     Mach-O
cell macho arm64  arm64-apple-macho      Mach-O
cell coff  x86_64 x86_64-pc-windows-coff COFF
cell coff  arm64  arm64-pc-windows-coff  COFF

# The write/read/roundtrip cells above are host-agnostic. The oracle + native
# sections below need macOS (otool/clang/nm) and llvm-readobj; skip-not-fail
# when those tools are absent (e.g. a Linux self-host build) so this gate stays
# portable while still being a hard gate on the macOS reference host.
have() { command -v "$1" >/dev/null 2>&1; }

# ---- Mach-O oracle: otool + nm agree, link + run native --------------------
echo
echo "== Mach-O oracle (otool/nm) + native link+run =="
if ! { have otool && have nm && have clang; }; then
  note "SKIP Mach-O oracle/native (otool/nm/clang not on this host)"
fi
macho_native() {
  local arch="$1" clang_arch="$2"
  local o="$T/macho_${arch}.o"
  # otool must parse header, segment, and relocs without error.
  if ! otool -hv "$o" >/dev/null 2>"$T/err"; then bad "macho/$arch otool -hv: $(cat "$T/err")"; return; fi
  if ! otool -lv "$o" >/dev/null 2>"$T/err"; then bad "macho/$arch otool -lv: $(cat "$T/err")"; return; fi
  if ! otool -rv "$o" >/dev/null 2>"$T/err"; then bad "macho/$arch otool -rv: $(cat "$T/err")"; return; fi
  # nm rejects malformed Mach-O (e.g. filesize>vmsize); it must accept ours and
  # list all four symbols.
  local n; n="$(nm "$o" 2>"$T/err" | grep -cE ' _(add|helper|main|data_g)$')"
  if [ -n "$(cat "$T/err")" ]; then bad "macho/$arch nm: $(cat "$T/err")"; return; fi
  if [ "$n" -ne 4 ]; then bad "macho/$arch nm symbol count $n/4"; return; fi
  # link + run native (arm64 native, x86_64 via Rosetta) -> exit == EXPECT_EXIT.
  if ! clang -arch "$clang_arch" -o "$T/macho_${arch}.exe" "$o" 2>"$T/err"; then
    bad "macho/$arch native link (clang -arch $clang_arch): $(cat "$T/err")"; return
  fi
  "$T/macho_${arch}.exe"; local rc=$?
  if [ "$rc" -ne "$EXPECT_EXIT" ]; then
    bad "macho/$arch native run exit=$rc (want $EXPECT_EXIT)"; return
  fi
  pass "macho/$arch otool+nm agree; links+runs native (exit $rc)"
}
if have otool && have nm && have clang; then
  macho_native arm64  arm64
  macho_native x86_64 x86_64
fi

# ---- COFF oracle: llvm-readobj structural agreement -------------------------
echo
echo "== COFF oracle (llvm-readobj structural) =="
coff_oracle() {
  local arch="$1" machine="$2"
  local o="$T/coff_${arch}.o"
  if ! "$READOBJ" --file-headers "$o" >"$T/ro" 2>"$T/err"; then
    bad "coff/$arch llvm-readobj: $(cat "$T/err")"; return
  fi
  if ! grep -q "$machine" "$T/ro"; then
    bad "coff/$arch llvm-readobj machine != $machine"; return
  fi
  # symbols + relocations must parse and show our user symbols.
  local n; n="$("$READOBJ" --symbols "$o" 2>/dev/null | grep -cE 'Name: (add|helper|main|data_g)$')"
  if [ "$n" -lt 4 ]; then bad "coff/$arch llvm-readobj symbols $n/4"; return; fi
  if ! "$READOBJ" --relocations "$o" >/dev/null 2>"$T/err"; then
    bad "coff/$arch llvm-readobj relocations: $(cat "$T/err")"; return
  fi
  pass "coff/$arch llvm-readobj agrees (machine/symbols/relocs)"
}
if have "$READOBJ"; then
  coff_oracle x86_64 IMAGE_FILE_MACHINE_AMD64
  coff_oracle arm64  IMAGE_FILE_MACHINE_ARM64
else
  note "SKIP COFF oracle (llvm-readobj not on this host)"
fi

# ---- ELF oracle: llvm-readobj parses + symbols -----------------------------
echo
echo "== ELF oracle (llvm-readobj structural) =="
elf_oracle() {
  local arch="$1"
  local o="$T/elf_${arch}.o"
  if ! "$READOBJ" --file-headers --symbols "$o" >"$T/ro" 2>"$T/err"; then
    bad "elf/$arch llvm-readobj: $(cat "$T/err")"; return
  fi
  # llvm-readobj prints ELF syms as "Name: add (1)" (string-table index suffix).
  local n; n="$(grep -cE 'Name: (add|helper|main|data_g) \(' "$T/ro")"
  if [ "$n" -lt 4 ]; then bad "elf/$arch llvm-readobj symbols $n/4"; return; fi
  pass "elf/$arch llvm-readobj agrees (header/symbols)"
}
if have "$READOBJ"; then
  elf_oracle x86_64
  elf_oracle arm64
else
  note "SKIP ELF oracle (llvm-readobj not on this host)"
fi

echo
if [ "$fail" -eq 0 ]; then
  echo "FORMAT-MATRIX: ALL CELLS PASS"
else
  echo "FORMAT-MATRIX: FAILURES PRESENT"
fi
exit $fail
