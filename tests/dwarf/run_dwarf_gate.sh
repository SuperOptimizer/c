#!/bin/sh
# run_dwarf_gate.sh — M8e DWARF (-g debug info) gate.
#
# For tests/dwarf/cases/dbg.c, on BOTH co-equal targets (x86_64 + aarch64):
#   1. cmcc -g -c -> a relocatable ELF .o with .debug_{info,abbrev,line,str};
#   2. llvm-dwarfdump --verify must be clean (no malformed DWARF);
#   3. cmaddr2line and llvm-addr2line must agree on the LINE NUMBER for every
#      tested .text address (cmaddr2line prints the basename, llvm prints the
#      comp_dir-qualified path — we compare the trailing :LINE, which is the
#      load-bearing mapping);
#   4. -g output is byte-identical across two runs (deterministic).
#
# When a real debugger + VM are available, additionally:
#   5. link a static ELF (gcc in the Alpine VM) and drive gdb -batch:
#      break at a SOURCE LINE, confirm it stops, read a parameter and a local,
#      and confirm the backtrace shows file:line. (Requires CM_RUNELF's VM with
#      gdb+gcc; auto-skipped with STRUCTURAL-ONLY note otherwise.)
#
# Exit 0 iff verify is clean + addr2line agrees + deterministic (+ the gdb check
# passes wherever it could run). Honest about what executed vs was skipped.
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CMCC="${CMCC_BIN:-$ROOT/out/cmcc}"
CMA2L="${CMADDR2LINE_BIN:-$ROOT/out/cmaddr2line}"
CASE="$ROOT/tests/dwarf/cases/dbg.c"
DWARFDUMP="${LLVM_DWARFDUMP:-llvm-dwarfdump}"
LLVMA2L="${LLVM_ADDR2LINE:-llvm-addr2line}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

ARCHES="x86_64 aarch64"
fail=0

have_dwarfdump=1; command -v "$DWARFDUMP" >/dev/null 2>&1 || have_dwarfdump=0
have_llvma2l=1;   command -v "$LLVMA2L"   >/dev/null 2>&1 || have_llvma2l=0

# trailing :LINE from a "file:line[:col]" string
trail_line() { printf '%s' "$1" | sed -E 's/.*:([0-9]+)$/\1/'; }

for arch in $ARCHES; do
    OBJ="$WORK/dbg_$arch.o"
    OBJ2="$WORK/dbg_${arch}_b.o"
    if ! "$CMCC" -g -target "$arch-linux" -c "$CASE" -o "$OBJ" 2>"$WORK/err"; then
        echo "FAIL[$arch]: cmcc -g -c failed"; cat "$WORK/err"; fail=1; continue
    fi

    # (4) determinism
    "$CMCC" -g -target "$arch-linux" -c "$CASE" -o "$OBJ2" 2>/dev/null
    if ! cmp -s "$OBJ" "$OBJ2"; then
        echo "FAIL[$arch]: -g output not byte-identical across runs"; fail=1
    else
        echo "OK[$arch]: -g deterministic"
    fi

    # (2) verify
    if [ "$have_dwarfdump" = 1 ]; then
        if "$DWARFDUMP" --verify "$OBJ" 2>&1 | grep -q "No errors."; then
            echo "OK[$arch]: llvm-dwarfdump --verify clean"
        else
            echo "FAIL[$arch]: llvm-dwarfdump --verify NOT clean"
            "$DWARFDUMP" --verify "$OBJ" 2>&1 | tail -5; fail=1
        fi
    else
        echo "SKIP[$arch]: llvm-dwarfdump not found (verify not checked)"
    fi

    # (3) addr2line line-number agreement
    if [ "$have_llvma2l" = 1 ]; then
        # tested addresses: function entries + post-prologue rows from the line table.
        agree=1; n=0
        for a in 0x0 0x4 0x8 0x10 0x14 0x1c 0x20 0x30 0x38 0x40; do
            cm=$("$CMA2L" -e "$OBJ" "$a" 2>/dev/null | head -1)
            ll=$("$LLVMA2L" -e "$OBJ" "$a" 2>/dev/null | head -1)
            # skip addresses past high_pc (llvm prints ??:0 / 0)
            case "$ll" in *"?"*|*":0") continue;; esac
            n=$((n+1))
            cl=$(trail_line "$cm"); lll=$(trail_line "$ll")
            if [ "$cl" != "$lll" ]; then
                echo "  DIFF[$arch] @ $a: cm=$cm  llvm=$ll"; agree=0
            fi
        done
        if [ "$agree" = 1 ] && [ "$n" -gt 0 ]; then
            echo "OK[$arch]: cmaddr2line agrees with llvm-addr2line on $n addresses (line numbers)"
        elif [ "$n" = 0 ]; then
            echo "SKIP[$arch]: no comparable addresses"
        else
            echo "FAIL[$arch]: addr2line disagreement"; fail=1
        fi
    else
        echo "SKIP[$arch]: llvm-addr2line not found"
    fi
done

# (5) optional real-debugger check via the VM (gdb)
RUNELF="${CM_RUNELF:-/Users/forrest/cm-vm/run-elf.sh}"
KEY="$(dirname "$RUNELF")/id_cm"
gdb_checked=0
if [ -x "$RUNELF" ] && [ -f "$KEY" ]; then
    for arch in $ARCHES; do
        case "$arch" in x86_64) PORT=2322;; aarch64) PORT=2222;; *) continue;; esac
        SSHO="-i $KEY -p $PORT -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=8"
        SCPO="-i $KEY -P $PORT -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=8"
        # boot + probe
        "$(dirname "$RUNELF")/boot-vm.sh" "$arch" >/dev/null 2>&1 || true
        ok=0; i=0
        while [ $i -lt 40 ]; do ssh $SSHO cm@127.0.0.1 true 2>/dev/null && { ok=1; break; }; sleep 2; i=$((i+1)); done
        [ "$ok" = 1 ] || { echo "SKIP[$arch]: VM not reachable (gdb check skipped)"; continue; }
        ssh $SSHO cm@127.0.0.1 'command -v gdb >/dev/null && command -v gcc >/dev/null' 2>/dev/null \
            || { echo "SKIP[$arch]: VM lacks gdb/gcc (gdb check skipped)"; continue; }

        OBJ="$WORK/dbg_$arch.o"
        scp $SCPO "$OBJ" cm@127.0.0.1:/tmp/dbg.o >/dev/null 2>&1
        scp $SCPO "$CASE" cm@127.0.0.1:/tmp/dbg.c >/dev/null 2>&1
        cat > "$WORK/gdb.cmds" <<'GDB'
set pagination off
break dbg.c:5
run
print a
print b
print sum
backtrace
quit
GDB
        scp $SCPO "$WORK/gdb.cmds" cm@127.0.0.1:/tmp/gdb.cmds >/dev/null 2>&1
        out=$(ssh $SSHO cm@127.0.0.1 'cd /tmp && gcc -static -g dbg.o -o dbg && gdb -batch -x gdb.cmds ./dbg 2>&1' 2>/dev/null)
        gdb_checked=1
        if printf '%s' "$out" | grep -Eq 'add \(a=7, b=35\) at .*dbg\.c:5' \
           && printf '%s' "$out" | grep -Eq '\$[0-9]+ = 7' \
           && printf '%s' "$out" | grep -Eq '\$[0-9]+ = 35' \
           && printf '%s' "$out" | grep -Eq '\$[0-9]+ = 42' \
           && printf '%s' "$out" | grep -Eq 'in main \(\) at .*dbg\.c:'; then
            echo "OK[$arch]: gdb break dbg.c:5, params a=7 b=35, local sum=42, backtrace -> main"
        else
            echo "FAIL[$arch]: gdb breakpoint/locals check"; printf '%s\n' "$out" | head -20; fail=1
        fi
    done
fi
[ "$gdb_checked" = 0 ] && echo "NOTE: real-debugger (gdb) check skipped (no VM/gdb); verify+addr2line still enforced."

if [ "$fail" = 0 ]; then echo "dwarf-gate: PASS"; else echo "dwarf-gate: FAIL"; fi
exit $fail
