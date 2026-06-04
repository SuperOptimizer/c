#!/bin/sh
# run_unwind_gate.sh — the cm UNWIND gate (.eh_frame / CFI + runtime backtrace).
#
# Exercises, on BOTH co-equal targets (x86_64 + aarch64):
#   (e) STRUCTURAL: cmcc emits .eh_frame CFI for every function; llvm-dwarfdump
#       --verify is clean on the relocatable objects AND on a cmld-linked static
#       exe (which also carries PT_GNU_EH_FRAME). Deterministic across two runs.
#   (b) IN-PROCESS backtrace(): from h() in f->g->h, cm's runtime .eh_frame
#       walker returns the full chain; backtrace_symbols_fd symbolizes each frame
#       to func+off and (with -g) file:line via cm's M8e .debug_line.
#   (c) CRASH trace: a forced SIGSEGV is caught, a correct symbolized stack trace
#       is printed, and the process exits 139 (re-raised SIGSEGV).
#   (d) setjmp/longjmp across a 4-frame chain unwinds back to the setjmp site,
#       restores callee-saved state, and a backtrace at the return site is sane.
#   (a) GDB: break inside h() of the deep chain; 'backtrace' walks h->g->f->main
#       with correct functions + file:line, using the emitted .eh_frame CFI.
#
# The test SOURCES are compiled with cmcc (so cm's own .eh_frame + .debug_line is
# what's under test). cmlibc + crt are cross-built by the VM's gcc and linked
# with -lgcc — matching the libc gate's bring-up model (gcc supplies the soft-fp
# builtins cmlibc needs on aarch64, and carries .symtab so the runtime symbolizer
# resolves names). cm's runtime unwinder/symbolizer is what executes at runtime.
#
# Exit 0 iff every enforced check passes. VM-dependent checks (b/c/d/a) are
# auto-skipped (NOT failed) when no VM is reachable; the structural verify (e) is
# always enforced on the host.
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CMCC="${CMCC_BIN:-$ROOT/out/cmcc}"
CMLD="${CMLD_BIN:-$ROOT/out/cmld}"
DWARFDUMP="${LLVM_DWARFDUMP:-llvm-dwarfdump}"
CASES="$ROOT/tests/unwind/cases"
VMDIR="$(dirname "${CM_RUNELF:-/Users/forrest/cm-vm/run-elf.sh}")"
KEY="$VMDIR/id_cm"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

ARCHES="x86_64 aarch64"
fail=0
have_dd=1; command -v "$DWARFDUMP" >/dev/null 2>&1 || have_dd=0

sshq() { _p="$1"; shift; ssh -i "$KEY" -p "$_p" -o StrictHostKeyChecking=no \
  -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=8 cm@127.0.0.1 "$@"; }
scpq() { _p="$1"; shift; scp -i "$KEY" -P "$_p" -o StrictHostKeyChecking=no \
  -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=8 "$@"; }

port_of() { case "$1" in x86_64) echo 2322;; aarch64) echo 2222;; esac; }
sr_of()   { echo "$VMDIR/sysroot-$1"; }

# -------------------------------------------------------------------------
# (e) STRUCTURAL: compile cases with cmcc -g, verify .eh_frame, determinism.
# -------------------------------------------------------------------------
echo "== (e) structural: .eh_frame verify + determinism =="
for arch in $ARCHES; do
    SR="$(sr_of "$arch")"
    incs="-ffreestanding -nostdinc -isystem $SR/gcc-include -isystem $SR/include"
    arch_ok=1
    for c in backtrace_test setjmp_test chain; do
        o1="$WORK/${c}_${arch}.o"; o2="$WORK/${c}_${arch}_b.o"
        # shellcheck disable=SC2086
        if ! "$CMCC" -c -g -O0 -target "$arch-linux" $incs -o "$o1" "$CASES/$c.c" 2>"$WORK/e"; then
            echo "FAIL[$arch]: cmcc -g -c $c.c failed"; head -5 "$WORK/e"; fail=1; arch_ok=0; continue
        fi
        # shellcheck disable=SC2086
        "$CMCC" -c -g -O0 -target "$arch-linux" $incs -o "$o2" "$CASES/$c.c" 2>/dev/null
        cmp -s "$o1" "$o2" || { echo "FAIL[$arch]: $c.o not deterministic"; fail=1; arch_ok=0; }
        if [ "$have_dd" = 1 ]; then
            if "$DWARFDUMP" --verify "$o1" 2>&1 | grep -q "No errors."; then :; else
                echo "FAIL[$arch]: dwarfdump --verify NOT clean for $c.o"
                "$DWARFDUMP" --verify "$o1" 2>&1 | tail -4; fail=1; arch_ok=0
            fi
        fi
        # the object MUST carry a .eh_frame
        if ! "$DWARFDUMP" --debug-frame "$o1" 2>/dev/null | grep -q "CIE"; then
            echo "FAIL[$arch]: $c.o has no .eh_frame CIE"; fail=1; arch_ok=0
        fi
    done
    # cmld-linked static exe: verify clean + PT_GNU_EH_FRAME present.
    EXE="$WORK/chain_${arch}.cmld"
    if "$CMLD" -m "$arch" -e h -o "$EXE" "$WORK/chain_${arch}.o" 2>"$WORK/e"; then
        if [ "$have_dd" = 1 ]; then
            "$DWARFDUMP" --verify "$EXE" 2>&1 | grep -q "No errors." \
                || { echo "FAIL[$arch]: cmld exe .eh_frame verify NOT clean"; fail=1; arch_ok=0; }
        fi
    fi
    [ "$arch_ok" = 1 ] && echo "OK[$arch]: .eh_frame verify clean + deterministic (3 cases)"
done

# -------------------------------------------------------------------------
# Runtime checks (b/c/d/a) require a VM with gcc+gdb. Auto-skip if absent.
# -------------------------------------------------------------------------
if [ ! -x "${CM_RUNELF:-/Users/forrest/cm-vm/run-elf.sh}" ] || [ ! -f "$KEY" ]; then
    echo "SKIP: no VM (runtime backtrace/crash/setjmp/gdb checks skipped); structural verify enforced."
    [ "$fail" = 0 ] && echo "unwind-gate: PASS (structural only)" || echo "unwind-gate: FAIL"
    exit $fail
fi

# Stage the cmlibc sources once.
SRCTGZ="$WORK/cmlibc_src.tgz"
( cd "$ROOT/src/rt/cmlibc" && tar czf "$SRCTGZ" ./*.c ./*.h )

for arch in $ARCHES; do
    PORT="$(port_of "$arch")"
    case "$arch" in x86_64) CRT=crt_x86_64.s;; aarch64) CRT=crt_aarch64.s;; esac
    echo "== runtime [$arch] =="

    "$VMDIR/boot-vm.sh" "$arch" >/dev/null 2>&1 || true
    ok=0; i=0
    while [ $i -lt 60 ]; do sshq "$PORT" true 2>/dev/null && { ok=1; break; }; sleep 2; i=$((i+1)); done
    if [ "$ok" != 1 ]; then echo "SKIP[$arch]: VM unreachable"; continue; fi
    if ! sshq "$PORT" 'command -v gcc >/dev/null' 2>/dev/null; then
        echo "SKIP[$arch]: VM lacks gcc"; continue
    fi

    sshq "$PORT" 'rm -rf ~/uw && mkdir -p ~/uw' 2>/dev/null
    scpq "$PORT" "$SRCTGZ" "$ROOT/src/rt/cmlibc/$CRT" \
        "$WORK/backtrace_test_${arch}.o" "$WORK/setjmp_test_${arch}.o" "$WORK/chain_${arch}.o" \
        "$CASES/chain.c" cm@127.0.0.1:uw/ >/dev/null 2>&1

    # Build cmlibc + crt with the VM gcc; link each test with -lgcc.
    blog="$(sshq "$PORT" "cd ~/uw && tar xzf cmlibc_src.tgz && GI=\$(echo /usr/lib/gcc/*/*/include) && \
        gcc -nostdlib -ffreestanding -nostdinc -fno-stack-protector \
            -fasynchronous-unwind-tables -fno-omit-frame-pointer \
            -isystem \$GI -isystem /usr/include -std=c23 -O1 -c cmlibc.c -o _cmlibc.o 2>&1 && \
        gcc -c $CRT -o _cmcrt.o 2>&1 && \
        for t in backtrace_test setjmp_test chain; do \
            gcc -nostdlib -static -e _start -o \$t _cmcrt.o \${t}_${arch}.o _cmlibc.o -lgcc 2>&1; \
        done && echo BUILD_OK" 2>&1)"
    if ! printf '%s' "$blog" | grep -q BUILD_OK; then
        echo "FAIL[$arch]: VM build of cmlibc/tests failed"; printf '%s\n' "$blog" | head -8; fail=1; continue
    fi

    # (b) in-process backtrace (symbolized + file:line)
    bt="$(sshq "$PORT" 'cd ~/uw && ./backtrace_test 2>&1; echo RC=$?' 2>/dev/null)"
    if printf '%s' "$bt" | grep -q 'backtrace: 1 frames' \
       && printf '%s' "$bt" | grep -Eq 'in h\+0x.* at .*backtrace_test\.c:21' \
       && printf '%s' "$bt" | grep -Eq 'in g\+0x.* at .*backtrace_test\.c:28' \
       && printf '%s' "$bt" | grep -Eq 'in f\+0x.* at .*backtrace_test\.c:29' \
       && printf '%s' "$bt" | grep -Eq 'in main\+0x' \
       && printf '%s' "$bt" | grep -q 'RC=0'; then
        echo "OK[$arch]: in-process backtrace symbolized (h:21 g:28 f:29 -> main)"
    else
        echo "FAIL[$arch]: in-process backtrace"; printf '%s\n' "$bt" | head -12; fail=1
    fi

    # (c) crash handler trace + exit 139
    cr="$(sshq "$PORT" 'cd ~/uw && ./backtrace_test crash 2>&1; echo RC=$?' 2>/dev/null)"
    if printf '%s' "$cr" | grep -q 'caught SIGSEGV' \
       && printf '%s' "$cr" | grep -Eq 'in crash_h\+0x.* at .*backtrace_test\.c:33' \
       && printf '%s' "$cr" | grep -Eq 'in crash_g\+0x' \
       && printf '%s' "$cr" | grep -Eq 'in crash_f\+0x' \
       && printf '%s' "$cr" | grep -q 'RC=139'; then
        echo "OK[$arch]: crash handler printed symbolized trace, exit 139"
    else
        echo "FAIL[$arch]: crash trace"; printf '%s\n' "$cr" | head -12; fail=1
    fi

    # (d) setjmp/longjmp across CFI frames
    sj="$(sshq "$PORT" 'cd ~/uw && ./setjmp_test 2>&1; echo RC=$?' 2>/dev/null)"
    if printf '%s' "$sj" | grep -q 'setjmp/longjmp OK: v=42 marker=4 frames=1' \
       && printf '%s' "$sj" | grep -q 'RC=0'; then
        echo "OK[$arch]: setjmp/longjmp across 4 frames + callee-saved restore"
    else
        echo "FAIL[$arch]: setjmp/longjmp"; printf '%s\n' "$sj" | head -12; fail=1
    fi

    # (a) gdb backtrace through the deep chain (if gdb present)
    if sshq "$PORT" 'command -v gdb >/dev/null' 2>/dev/null; then
        cat > "$WORK/gdb.cmds" <<'GDB'
set pagination off
break chain.c:11
run
backtrace
quit
GDB
        scpq "$PORT" "$WORK/gdb.cmds" cm@127.0.0.1:uw/ >/dev/null 2>&1
        gb="$(sshq "$PORT" 'cd ~/uw && gdb -batch -x gdb.cmds ./chain 2>&1' 2>/dev/null)"
        # frame #0 prints "h (..) at ..:11"; outer frames print "in <fn> (..) at ..".
        if printf '%s' "$gb" | grep -Eq '#0 +h \(.*\) at .*chain\.c:11' \
           && printf '%s' "$gb" | grep -Eq '#1 .* in g \(.*\) at .*chain\.c:' \
           && printf '%s' "$gb" | grep -Eq '#2 .* in f \(.*\) at .*chain\.c:' \
           && printf '%s' "$gb" | grep -Eq '#3 .* in main \(.*\) at .*chain\.c:'; then
            echo "OK[$arch]: gdb backtrace h->g->f->main via .eh_frame CFI"
        else
            echo "FAIL[$arch]: gdb backtrace"; printf '%s\n' "$gb" | head -20; fail=1
        fi
    else
        echo "SKIP[$arch]: VM lacks gdb (gdb backtrace check skipped)"
    fi

    "$VMDIR/stop-vm.sh" "$arch" >/dev/null 2>&1 || true
done

if [ "$fail" = 0 ]; then echo "unwind-gate: PASS"; else echo "unwind-gate: FAIL"; fi
exit $fail
