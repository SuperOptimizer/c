#!/bin/sh
# binutils_conformance.sh — the M6 binutils-conformance gate (docs/12 M6,
# docs/08 §11). Three independent checks, each reported separately:
#
#  (A) EXTERNAL COMPAT, both directions:
#       A1  our cmcc -c object links with a clang-produced object, via OUR cmld,
#           into a static exe that RUNS (exit 42) in the VM.
#       A2  a clang/lld static link consumes OUR cmcc -c object and RUNS (exit 7).
#       A3  cmld consumes a SYSTEM archive (built with llvm-ar) and links it.
#  (B) READER AGREEMENT: cmreadelf -h/-S/-s and cmnm agree with llvm-readelf /
#      llvm-nm on an object corpus (our objects + clang objects).
#  (C) DETERMINISM: re-emitting the same .o / .a / exe is byte-identical.
#
# clang/lld/llvm-* appear ONLY as the foreign producer / reference reader here —
# never to build cm's own object on the cm path. Exit 0 iff all checks pass.
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$ROOT/out"
CMCC="$OUT/cmcc"; CMLD="$OUT/cmld"; CMAR="$OUT/cmar"
CMNM="$OUT/cmnm"; CMREADELF="$OUT/cmreadelf"
LLVM="/opt/homebrew/opt/llvm/bin"
CLANG="${CLANG:-$LLVM/clang}"
LD_LLD="${LD_LLD:-$(command -v ld.lld 2>/dev/null || echo /opt/homebrew/bin/ld.lld)}"
LLVM_AR="${LLVM_AR:-$LLVM/llvm-ar}"
READELF="${LLVM_READELF:-$LLVM/llvm-readelf}"
NM="${LLVM_NM:-$LLVM/llvm-nm}"
RUNELF="${CM_RUNELF:-/Users/forrest/cm-vm/run-elf.sh}"
W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
fail=0

have_clang=0; [ -x "$CLANG" ] && have_clang=1
can_x86=0
if [ -x "$RUNELF" ]; then
  printf 'int main(void){return 42;}\n' > "$W/p.c"
  "$CMCC" -target x86_64-linux -o "$W/p" "$W/p.c" 2>/dev/null \
    && [ "$("$RUNELF" x86_64 "$W/p" </dev/null >/dev/null 2>&1; echo $?)" = 42 ] && can_x86=1
fi
echo "[probe] clang=$have_clang vm_x86=$can_x86"

# --- (A) EXTERNAL COMPAT --------------------------------------------------
# Two TUs: main (cm) calls add (foreign), and a variant where foreign main calls
# cm add. Use the SysV C ABI so the cross-toolchain ABIs line up.
cat > "$W/maincall.c" <<'EOF'
int add(int,int);
int main(void){ return add(40,2); }
EOF
cat > "$W/addlib.c" <<'EOF'
int add(int a,int b){ return a+b; }
EOF
cat > "$W/main7.c" <<'EOF'
int seven(void);
int main(void){ return seven(); }
EOF
cat > "$W/seven.c" <<'EOF'
int seven(void){ return 7; }
EOF

if [ "$have_clang" = 1 ]; then
  # A1: cm main.o + clang add.o  -> cmld -> run (42)
  "$CMCC" -c -target x86_64-linux -o "$W/main_cm.o" "$W/maincall.c" 2>/dev/null
  "$CLANG" --target=x86_64-linux-gnu -c -o "$W/add_clang.o" "$W/addlib.c" 2>/dev/null
  "$CMCC" -c -target x86_64-linux -o "$W/crt.o" /dev/null 2>/dev/null || true
  # Assemble crt0 with cmas the same way cmcc does, then cmld-link all three.
  "$OUT/cmas" -target x86_64 "$ROOT/src/rt/crt0_x86_64.s" -o "$W/crt0.o" 2>/dev/null
  if "$CMLD" -static -e _start -o "$W/a1" "$W/crt0.o" "$W/main_cm.o" "$W/add_clang.o" 2>"$W/a1.err"; then
    if [ "$can_x86" = 1 ]; then
      got=$("$RUNELF" x86_64 "$W/a1" </dev/null >/dev/null 2>&1; echo $?)
      [ "$got" = 42 ] && echo "A1 PASS (cmld: cm.o + clang.o -> exe -> $got)" \
                       || { echo "A1 FAIL (got $got want 42)"; fail=1; }
    else echo "A1 LINK-OK (cmld linked cm.o+clang.o; VM unavailable)"; fi
  else echo "A1 FAIL (cmld link error)"; sed 's/^/    /' "$W/a1.err"; fail=1; fi

  # A2: clang/lld consumes OUR object. cm seven.o + clang main7.o -> lld -> run (7)
  "$CMCC" -c -target x86_64-linux -o "$W/seven_cm.o" "$W/seven.c" 2>/dev/null
  "$CLANG" --target=x86_64-linux-gnu -c -o "$W/main7_clang.o" "$W/main7.c" 2>/dev/null
  if [ -x "$LD_LLD" ]; then
    # Foreign static link: lld + a trivial _start that calls main and exits.
    cat > "$W/start.s" <<'EOF'
.text
.globl _start
_start:
  call main
  mov %eax, %edi
  mov $60, %eax
  syscall
EOF
    "$CLANG" --target=x86_64-linux-gnu -c -o "$W/start.o" "$W/start.s" 2>/dev/null
    if "$LD_LLD" -static -e _start -o "$W/a2" "$W/start.o" "$W/main7_clang.o" "$W/seven_cm.o" 2>"$W/a2.err"; then
      if [ "$can_x86" = 1 ]; then
        got=$("$RUNELF" x86_64 "$W/a2" </dev/null >/dev/null 2>&1; echo $?)
        [ "$got" = 7 ] && echo "A2 PASS (lld consumed OUR .o -> exe -> $got)" \
                        || { echo "A2 FAIL (got $got want 7)"; fail=1; }
      else echo "A2 LINK-OK (lld consumed OUR .o; VM unavailable)"; fi
    else echo "A2 FAIL (lld rejected our object)"; sed 's/^/    /' "$W/a2.err"; fail=1; fi
  else echo "A2 SKIP (ld.lld not found)"; fi

  # A3: cmld consumes a SYSTEM archive (llvm-ar) providing add().
  "$LLVM_AR" rcs "$W/libadd_sys.a" "$W/add_clang.o" 2>/dev/null
  if "$CMLD" -static -e _start -o "$W/a3" "$W/crt0.o" "$W/main_cm.o" "$W/libadd_sys.a" 2>"$W/a3.err"; then
    if [ "$can_x86" = 1 ]; then
      got=$("$RUNELF" x86_64 "$W/a3" </dev/null >/dev/null 2>&1; echo $?)
      [ "$got" = 42 ] && echo "A3 PASS (cmld pulled member from system .a -> $got)" \
                       || { echo "A3 FAIL (got $got want 42)"; fail=1; }
    else echo "A3 LINK-OK (cmld consumed system .a; VM unavailable)"; fi
  else echo "A3 FAIL (cmld could not use system .a)"; sed 's/^/    /' "$W/a3.err"; fail=1; fi

  # A4: GOTPCREL[X] regression. Several globals accessed through the GOT (clang
  # -fPIC emits R_X86_64_REX_GOTPCRELX for each). cmld must build a real .got
  # section holding each symbol's final address and patch the disp32 to reach
  # the slot — WITHOUT rewriting the load instruction — so the program reads the
  # correct global values. Guards the self-host linker bug where only MOV 0x8B
  # was relaxed and every other GOTPCRELX form (cmp/add/test/call) was corrupted.
  cat > "$W/greg.c" <<'EOF'
extern int helper(void);
int g_a = 5, g_b = 7, g_c = 11, g_d = 13;
int *g_p = &g_b;
int g_arr[3] = {1,2,3};
int main(void){ return (g_a+g_b+g_c+g_d+*g_p+g_arr[0]+g_arr[2]+helper()) & 0x7f; }
EOF
  cat > "$W/ghelp.c" <<'EOF'
int helper(void){ return 1; }
EOF
  cat > "$W/gstart.s" <<'EOF'
.text
.globl _start
_start:
  call main
  mov %eax, %edi
  mov $60, %eax
  syscall
EOF
  "$CLANG" --target=x86_64-linux-gnu -c -O1 -fPIC -o "$W/greg.o"  "$W/greg.c"  2>/dev/null
  "$CLANG" --target=x86_64-linux-gnu -c -O1 -fPIC -o "$W/ghelp.o" "$W/ghelp.c" 2>/dev/null
  "$CLANG" --target=x86_64-linux-gnu -c -o "$W/gstart.o" "$W/gstart.s" 2>/dev/null
  ngot=$("$READELF" -r "$W/greg.o" 2>/dev/null | grep -c GOTPCREL)
  if "$CMLD" -static -e _start -o "$W/a4" "$W/gstart.o" "$W/greg.o" "$W/ghelp.o" 2>"$W/a4.err"; then
    has_got=$("$READELF" -S "$W/a4" 2>/dev/null | grep -c '\.got')
    if [ "$ngot" -gt 0 ] && [ "$has_got" -lt 1 ]; then
      echo "A4 FAIL (had $ngot GOTPCRELX relocs but cmld emitted no .got)"; fail=1
    elif [ "$can_x86" = 1 ]; then
      got=$("$RUNELF" x86_64 "$W/a4" </dev/null >/dev/null 2>&1; echo $?)
      [ "$got" = 48 ] && echo "A4 PASS (cmld GOTPCRELX via real .got: $ngot relocs -> exe -> $got)" \
                       || { echo "A4 FAIL (got $got want 48)"; fail=1; }
    else echo "A4 LINK-OK (cmld built .got for $ngot GOTPCRELX relocs; VM unavailable)"; fi
  else echo "A4 FAIL (cmld link error)"; sed 's/^/    /' "$W/a4.err"; fail=1; fi
else
  echo "A* SKIP (clang not available as foreign producer)"
fi

# --- (B) READER AGREEMENT --------------------------------------------------
# Build a small object corpus: our objects + clang objects, then compare the
# defined-global symbol NAME SETS that cmnm and llvm-nm report, and confirm
# cmreadelf -h reports the same class/machine as llvm-readelf.
mk_corpus() {
  "$CMCC" -c -target x86_64-linux -o "$W/c_add.o"   "$W/addlib.c" 2>/dev/null
  "$CMCC" -c -target x86_64-linux -o "$W/c_main.o"  "$W/maincall.c" 2>/dev/null
  if [ "$have_clang" = 1 ]; then
    "$CLANG" --target=x86_64-linux-gnu -c -o "$W/k_add.o"  "$W/addlib.c" 2>/dev/null
    "$CLANG" --target=x86_64-linux-gnu -c -o "$W/k_main.o" "$W/maincall.c" 2>/dev/null
  fi
}
mk_corpus
norm_nm() { awk '$2 ~ /^[A-Za-z]$/ && $2 !~ /[Uu]/ {print $3}' | sort -u; }

for o in "$W/c_add.o" "$W/c_main.o" "$W/k_add.o" "$W/k_main.o"; do
  [ -f "$o" ] || continue
  base=$(basename "$o")
  a=$("$CMNM" "$o" 2>/dev/null | norm_nm)
  b=$("$NM" "$o" 2>/dev/null | norm_nm)
  if [ "$a" = "$b" ]; then echo "B-nm PASS $base (defined-global set agrees)"
  else echo "B-nm FAIL $base"; printf 'cmnm:\n%s\nllvm-nm:\n%s\n' "$a" "$b" | sed 's/^/    /'; fail=1; fi
  # readelf -h: compare Class + Machine fields.
  ch=$("$CMREADELF" -h "$o" 2>/dev/null | awk -F: '/Class|Machine/{gsub(/^ +| +$/,"",$2);print $2}')
  lh=$("$READELF" -h "$o" 2>/dev/null | awk -F: '/Class|Machine/{gsub(/^ +| +$/,"",$2);print $2}')
  if [ "$ch" = "$lh" ]; then echo "B-readelf PASS $base (Class+Machine agree)"
  else echo "B-readelf FAIL $base"; printf 'cm:\n%s\nllvm:\n%s\n' "$ch" "$lh" | sed 's/^/    /'; fail=1; fi
done

# --- (C) DETERMINISM -------------------------------------------------------
# Re-emit the same object / archive / executable twice; bytes must match.
"$CMCC" -c -target x86_64-linux -o "$W/d1.o" "$W/maincall.c" 2>/dev/null
"$CMCC" -c -target x86_64-linux -o "$W/d2.o" "$W/maincall.c" 2>/dev/null
if cmp -s "$W/d1.o" "$W/d2.o"; then echo "C-obj PASS (object byte-identical)"; else echo "C-obj FAIL"; fail=1; fi

"$CMAR" rcs "$W/r1.a" "$W/c_add.o" "$W/c_main.o" 2>/dev/null
"$CMAR" rcs "$W/r2.a" "$W/c_add.o" "$W/c_main.o" 2>/dev/null
if cmp -s "$W/r1.a" "$W/r2.a"; then echo "C-ar PASS (archive byte-identical)"; else echo "C-ar FAIL"; fail=1; fi

"$CMCC" -target x86_64-linux -o "$W/e1" "$W/p.c" 2>/dev/null
"$CMCC" -target x86_64-linux -o "$W/e2" "$W/p.c" 2>/dev/null
if cmp -s "$W/e1" "$W/e2"; then echo "C-exe PASS (executable byte-identical)"; else echo "C-exe FAIL"; fail=1; fi

echo "----"
[ "$fail" = 0 ] && echo "binutils-conformance: OK" || echo "binutils-conformance: FAIL"
exit "$fail"
