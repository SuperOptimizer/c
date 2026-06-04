#!/bin/sh
# run_deep_nesting.sh — regression gate: cmcc must NEVER crash on deep nesting.
#
# THE DISCIPLINE: on ANY input, valid or invalid, cmcc emits a diagnostic or
# compiles — it never segfaults / overflows the native C stack. Deeply-nested
# constructs used to overflow the recursive-descent parser AND the recursive
# sema expression walker (rc=139 SIGSEGV). They are now bounded by depth guards:
#   * parser:  CM_PARSE_MAX_DEPTH = 2000  (src/parse/cm_parser_internal.h)
#              fires for nested parens / declarators / blocks / brace-inits well
#              below the ~2500-level native parser-stack overflow floor.
#   * sema:    CM_SEMA_MAX_EXPR_DEPTH = 400 (src/sema/cm_sema.h)
#              fires for a left-leaning chained '1+1+...+1' AST (which the Pratt
#              parser builds iteratively, so the parser guard never sees it) well
#              below the ~650-level native sema-walker overflow floor.
# Both limits are >4x the deepest real nesting anywhere in src/+tests/ (depth 88),
# so real code is unaffected; self-host stays byte-identical and the torture
# ratchet is untouched.
#
# This gate feeds pathological deep inputs and asserts each exits with a CLEAN
# error (a normal exit code, NOT a signal: not 139, not 134, etc.) within a
# timeout. It then asserts a MODERATELY-nested VALID program still compiles, and
# — if a VM is reachable — that it still RUNS and returns the correct value.
#
# ABSOLUTE RULE: every cmcc invocation is arena-capped AND timeout-wrapped.
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CMCC="${CMCC_BIN:-$ROOT/out/cmcc}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

ARENA="${CM_ARENA_MAX_MB:-1500}"
TIMEOUT="${CM_DEEP_TIMEOUT:-30}"
fail=0

# is_clean_error <rc>: true iff rc is a normal error exit (1..124), i.e. NOT a
# success (0 — these inputs are pathological and must be rejected), NOT a signal
# death (128+sig, e.g. 139=SIGSEGV / 134=SIGABRT), and NOT a timeout (124).
is_clean_error() {
  rc="$1"
  if [ "$rc" -eq 0 ];   then return 1; fi   # must NOT silently accept
  if [ "$rc" -ge 124 ]; then return 1; fi   # 124=timeout, 128+=signal death
  return 0
}

# check_deep <name> <generator-python> : generate a pathological source, compile
# it, and assert a clean diagnostic (no crash, no hang, rejected not accepted).
check_deep() {
  name="$1"; gen="$2"
  src="$WORK/$name.c"
  python3 -c "$gen" > "$src" || { echo "FAIL: $name: generator failed"; fail=1; return; }
  CM_ARENA_MAX_MB="$ARENA" timeout "$TIMEOUT" "$CMCC" -O0 -c "$src" -o "$WORK/$name.o" 2>"$WORK/$name.err"
  rc=$?
  if is_clean_error "$rc"; then
    echo "PASS: $name -> clean diagnostic (rc=$rc, no crash): $(head -1 "$WORK/$name.err")"
  else
    echo "FAIL: $name -> rc=$rc (expected a clean 1..123 error code; 139=SIGSEGV/134=SIGABRT/124=timeout/0=wrongly-accepted):"
    head -3 "$WORK/$name.err"
    fail=1
  fi
}

echo "== deep pathological inputs: cmcc must reject cleanly, never crash =="

# 1) deeply nested parentheses (parser expression recursion)
check_deep deep_paren \
  "print('int f(void){return '+'('*20000+'1'+')'*20000+';}')"

# 2) 5000 nested parens — the lower historical crash point
check_deep deep_paren5k \
  "print('int f(void){return '+'('*5000+'1'+')'*5000+';}')"

# 3) deep chained binary '+' (left-leaning AST; crashed the SEMA walker, not the
#    parser — the Pratt loop builds the chain iteratively)
check_deep deep_add \
  "print('int f(void){return '+'+'.join(['1']*20000)+';}')"

# 4) deep chained mixed binary ops (precedence climbing on the RHS)
check_deep deep_mix \
  "print('int f(void){return '+'-'.join(['1']*20000)+';}')"

# 5) deep declarator nesting (int ***...***x)
check_deep deep_decl \
  "print('int '+'*'*20000+'x;')"

# 6) deep nested brace initializer
check_deep deep_brace \
  "print('int x = '+'{'*8000+'0'+'}'*8000+';')"

# 7) deep nested compound statements / blocks
check_deep deep_block \
  "print('int f(void){'+'{'*8000+'return 0;'+'}'*8000+'}')"

# 8) deep nested array subscripts (postfix recursion path)
check_deep deep_index \
  "print('int g(int*p){return '+'p'+'[0]'*20000+';}')"

echo "== moderately-nested VALID program: must still compile (and run) =="

# A moderately-nested but perfectly legal program: nested parens + a chained sum
# whose value is known. 88 is the deepest real nesting in the whole corpus; we
# use ~150, comfortably under both guards, to prove no false positive.
VSRC="$WORK/valid.c"
python3 -c "
parens = '('*150 + '0' + ')'*150
chain  = '+'.join(['1']*120)          # == 120
print('int main(void){ int a = %s; int b = %s; return a + b; }' % (parens, chain))
" > "$VSRC"

CM_ARENA_MAX_MB="$ARENA" timeout "$TIMEOUT" "$CMCC" -O0 -c "$VSRC" -o "$WORK/valid.o" 2>"$WORK/valid.err"
rc=$?
if [ "$rc" -eq 0 ]; then
  echo "PASS: moderate valid program compiles (rc=0)"
else
  echo "FAIL: moderate valid program did NOT compile (rc=$rc):"
  head -3 "$WORK/valid.err"
  fail=1
fi

# Best-effort EXECUTION proof: if a VM is reachable, link the moderate valid
# program for the VM's arch and assert it returns the expected value (120).
# Expected: a=0 (the nested-paren constant), b=120 (the chain) -> exit 120.
VMRUN="/Users/forrest/cm-vm/run-elf.sh"
if [ "$rc" -eq 0 ] && [ -x "$VMRUN" ] && [ "${CM_DEEP_RUN:-1}" -eq 1 ]; then
  ARCH="${CM_DEEP_ARCH:-x86_64}"
  EXE="$WORK/valid.elf"
  if CM_ARENA_MAX_MB="$ARENA" timeout "$TIMEOUT" "$CMCC" -O0 -target "$ARCH-linux" -o "$EXE" "$VSRC" 2>"$WORK/link.err"; then
    timeout 120 "$VMRUN" "$ARCH" "$EXE" </dev/null >"$WORK/run.out" 2>"$WORK/run.err"
    erc=$?
    if [ "$erc" -eq 125 ]; then
      echo "SKIP: VM unreachable; execution check skipped (compile already PASSed)"
    elif [ "$erc" -eq 120 ]; then
      echo "PASS: moderate valid program RUNS correctly in $ARCH VM (exit=120 as expected)"
    else
      echo "FAIL: moderate valid program ran but returned $erc (expected 120):"
      head -3 "$WORK/run.err"
      fail=1
    fi
  else
    echo "SKIP: could not link static exe for VM run (compile-to-.o already PASSed): $(head -1 "$WORK/link.err")"
  fi
else
  echo "SKIP: VM execution check disabled / VM helper absent (compile check already PASSed)"
fi

echo "----"
if [ "$fail" -eq 0 ]; then
  echo "deep-nesting robustness: ALL PASS (cmcc never crashed)"
  exit 0
fi
echo "deep-nesting robustness: FAILURES"
exit 1
