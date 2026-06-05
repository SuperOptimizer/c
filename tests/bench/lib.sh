# tests/bench/lib.sh — measurement substrate for the -Omax offline tier.
#
# This is the load-bearing primitive for X4 (exhaustive autotuning), X7
# (profiling) and X3 (extraction-by-measurement): "given a source + a set of cm
# flags, compile it, RUN it, and return measured runtime + code size."  An
# -Omax search loop calls bench_measure_cm in its inner loop, compiles many
# candidate variants, and keeps the empirically fastest.
#
# Sourced, not executed.  TEST-ONLY: no src/ is touched, self-host unaffected.
#
# ---------------------------------------------------------------------------
# MEASUREMENT MODEL (and its honesty caveats)
# ---------------------------------------------------------------------------
# cm targets x86_64-linux and runs in the QEMU VM (TCG software emulation).
# gcc/clang here are the host toolchain (Apple, arm64 macOS) and run natively.
# Cross-ISA + native-vs-emulated wall-clock is NOT directly comparable, so we
# do NOT compare cm-VM seconds to gcc-host seconds as if they were the same
# clock.  Two metrics are reported, each fair within its own column:
#
#   1. CODE SIZE (.text bytes) — fully cross-comparable (static property of the
#      emitted binary, ISA-independent enough to be a real quality signal, and
#      the primary apples-to-apples scoreboard here).
#   2. RUNTIME — measured as CPU seconds (user+sys) via the platform's own
#      `time`, best-of-N (min).  Within a column (cm-O0 vs cm-O2 vs cm-O3) this
#      is a TRUE measurement: same ISA, same VM, so it ranks cm's own variants
#      correctly — which is exactly what the -Omax autotuner needs.  Across
#      columns (cm-VM vs gcc-host) treat runtime as INDICATIVE only; the .text
#      column is the rigorous cross-toolchain comparison.
#
# The autotuner only ever needs the WITHIN-cm ranking, which this measures
# correctly.  The cross-toolchain table is the "scoreboard" framing.
# ---------------------------------------------------------------------------

set -u

BENCH_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
ROOT="$(cd "$BENCH_ROOT/../.." && pwd)"

# ---- toolchain ------------------------------------------------------------
CMCC="${CMCC_BIN:-$ROOT/out/cmcc}"
CMLD="${CMLD_BIN:-$ROOT/out/cmld}"
CMAR="${CMAR_BIN:-$ROOT/out/cmar}"
CMSIZE="${CMSIZE_BIN:-$ROOT/out/cmsize}"
GCC="${GCC_BIN:-/usr/bin/gcc}"
CLANG="${CLANG_BIN:-/opt/homebrew/opt/llvm/bin/clang}"

# ---- VM -------------------------------------------------------------------
RUNELF="${CM_RUNELF:-/Users/forrest/cm-vm/run-elf.sh}"
ARCH="${CM_BENCH_ARCH:-x86_64}"
VM_PORT="${CM_VM_PORT:-2322}"
VM_KEY="${CM_VM_KEY:-/Users/forrest/cm-vm/id_cm}"
SSH_OPTS="-i $VM_KEY -p $VM_PORT -o StrictHostKeyChecking=no \
  -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=8"

# ---- knobs ----------------------------------------------------------------
export CM_ARENA_MAX_MB="${CM_ARENA_MAX_MB:-1500}"
CM_TIMEOUT="${CM_TIMEOUT:-120}"        # cmcc compile cap
RUN_TIMEOUT="${RUN_TIMEOUT:-120}"      # one execution cap
BEST_OF="${BEST_OF:-3}"                # repeats; report the MIN (noise floor)

# ---- prebuilt cmlibc (cross-built by host clang; same as tests/diff) ------
LIBC_DIR="$BENCH_ROOT/work/libc"

# Checksum handoff.  The timing helpers run inside `$(...)` command
# substitution, so a plain global variable they assign is lost in the parent
# shell.  Instead the captured program stdout (the checksum) is written to this
# file, which the measure* primitives read back after the subshell returns.
mkdir -p "$BENCH_ROOT/work"
BENCH_CHK_FILE="$BENCH_ROOT/work/.chk"

bench_build_cmlibc() {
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

# ---------------------------------------------------------------------------
# Low-level helpers.
# ---------------------------------------------------------------------------

# bench_text_size <elf>  ->  echoes .text size in bytes (decimal), or "-1".
bench_text_size() {
  local sz
  sz="$("$CMSIZE" "$1" 2>/dev/null | tail -1 | awk '{print $1+0}')"
  [ -n "$sz" ] && [ "$sz" -gt 0 ] 2>/dev/null && echo "$sz" || echo "-1"
}

# _min <a> <b> -> smaller, treating <0 as "no sample yet".
_min() {
  local a="$1" b="$2"
  if [ "$a" = "-1" ]; then echo "$b"; return; fi
  awk -v a="$a" -v b="$b" 'BEGIN{print (a<b)?a:b}'
}

# bench_time_host <exe>  ->  echoes best-of-N CPU seconds.
# Runs the host binary BEST_OF times under /usr/bin/time -p, capturing
# user+sys; reports the minimum.  The program's stdout (its checksum) from the
# last run is written to $BENCH_CHK_FILE for the caller to read back.
bench_time_host() {
  local exe="$1" best="-1" n t
  : > "$BENCH_CHK_FILE"
  for n in $(seq 1 "$BEST_OF"); do
    # /usr/bin/time -p prints "real/user/sys" to stderr in seconds.
    t="$( { /usr/bin/time -p timeout "$RUN_TIMEOUT" "$exe" >"$BENCH_CHK_FILE" ; } 2>&1 \
          | awk '/^user/{u=$2} /^sys/{s=$2} END{printf "%.3f", u+s}' )"
    [ -z "$t" ] && t="-1"
    best="$(_min "$best" "$t")"
  done
  echo "$best"
}

# bench_time_vm <elf>  ->  echoes best-of-N guest CPU seconds (user+sys).
# Copies the ELF into the VM ONCE, then runs it BEST_OF times under busybox
# `time` in a single SSH session (amortising copy + connection overhead so the
# measured number is dominated by guest compute).  The program checksum is
# written to $BENCH_CHK_FILE.  Returns "-1" (and empties the file) on VM failure.
#
# busybox `time` writes three lines to stderr in the form:
#     real\t0m 2.48s
#     user\t0m 2.45s
#     sys\t0m 0.03s
# i.e. "<label>\t<MIN>m <SEC>s".  We parse user+sys = MIN*60 + SEC per run and
# report the MIN over BEST_OF runs (the noise floor).  Each run is delimited by
# a "RUN" marker so a run that prints nothing (crash) is simply skipped.
# _vm_time_attempt <elf>  ->  one scp+ssh+parse cycle; echoes secs (or "-1") and
#   writes the program checksum to $BENCH_CHK_FILE.  Helper for bench_time_vm.
_vm_time_attempt() {
  local elf="$1"
  : > "$BENCH_CHK_FILE"
  local remote="/tmp/cmbench-$$-$(basename "$elf")"
  scp -i "$VM_KEY" -P "$VM_PORT" -o StrictHostKeyChecking=no \
      -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=8 \
      "$elf" "cm@127.0.0.1:$remote" >/dev/null 2>&1 \
    || { echo "-1"; return; }
  # Remote script: chmod, capture stdout once for the checksum, then time it
  # BEST_OF times.  "RUN" delimits each timing block; "CHK:" precedes stdout.
  local script="chmod +x $remote;
    $remote > /tmp/cmbench.out 2>/dev/null;
    for i in \$(seq 1 $BEST_OF); do
      echo RUN;
      { busybox time $remote >/dev/null; } 2>&1;
    done;
    echo CHK:; cat /tmp/cmbench.out;
    rm -f $remote /tmp/cmbench.out"
  local raw
  raw="$(timeout "$((RUN_TIMEOUT * (BEST_OF + 2)))" \
         ssh -i "$VM_KEY" -p "$VM_PORT" -o StrictHostKeyChecking=no \
             -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR \
             -o ConnectTimeout=8 -o ServerAliveInterval=5 \
             -o ServerAliveCountMax=3 cm@127.0.0.1 "$script" 2>/dev/null)"
  printf '%s\n' "$raw" | sed -n '/^CHK:/,$p' | tail -n +2 > "$BENCH_CHK_FILE"
  # Parse "<label>\t<MIN>m <SEC>s" lines; sum user+sys per RUN; take the min.
  printf '%s\n' "$raw" | awk '
    function secs(min, sec) { return min*60 + sec }
    /^RUN/   { if(have){ t=u+s; if(best=="" || t<best) best=t } u=0; s=0; have=0 }
    /^user[ \t]/ { gsub(/[ms]/,"",$2); m=$2; gsub(/[ms]/,"",$3); u=secs(m,$3); have=1 }
    /^sys[ \t]/  { gsub(/[ms]/,"",$2); m=$2; gsub(/[ms]/,"",$3); s=secs(m,$3); have=1 }
    END {
      if(have){ t=u+s; if(best=="" || t<best) best=t }
      if(best=="") print "-1"; else printf "%.3f", best
    }'
}

bench_time_vm() {
  local elf="$1"
  : > "$BENCH_CHK_FILE"
  [ -f "$elf" ] || { echo "-1"; return; }
  # Make sure the VM is up (boot on demand, reuse the diff harness' VM).
  sh "$RUNELF" "$ARCH" /dev/null >/dev/null 2>&1 || true
  # The shared VM is single-vCPU and occasionally contended; a single ssh
  # session can transiently return empty.  Attempt up to twice before giving up
  # so the autotuner's inner loop is not derailed by a one-off VM hiccup.
  local secs chk attempt
  for attempt in 1 2; do
    secs="$(_vm_time_attempt "$elf")"
    chk="$(tr -d ' \t\r\n' < "$BENCH_CHK_FILE" 2>/dev/null)"
    if [ "$secs" != "-1" ] && [ -n "$chk" ]; then break; fi
  done
  echo "$secs"
}

# ---------------------------------------------------------------------------
# THE -Omax CANDIDATE-MEASUREMENT PRIMITIVE.
# ---------------------------------------------------------------------------
# bench_measure_cm <src.c> <cm-flags...>
#
#   Compiles <src.c> with cm using the given flags, links it against cmlibc,
#   runs it in the VM, and returns a measurement record on stdout:
#
#       <status> <text_bytes> <vm_seconds> <checksum>
#
#   status   = ok | compile-fail | link-fail | run-fail
#   text_bytes = .text size in bytes of the COMPILED OBJECT (the program's own
#                emitted code, BEFORE linking cmlibc) — measured with cmsize so
#                the exact same tool/section is read for cm (ELF .o) and for the
#                gcc/clang oracles (Mach-O .o).  We deliberately do NOT size the
#                linked executable: cm static-links the whole cmlibc into .text
#                (~100KB of printf/etc.) while the host oracles dynamic-link
#                libc, so executable .text would compare program+libc to program
#                alone.  The object's .text is the honest apples-to-apples code
#                metric.  (-1 on failure)
#   vm_seconds = best-of-BEST_OF guest CPU seconds (-1 on failure)
#   checksum   = program stdout, whitespace-trimmed (for correctness gating:
#                a search loop MUST reject any candidate whose checksum changed)
#
#   This is the single primitive an -Omax search loop calls per candidate:
#     rec=$(bench_measure_cm prog.c -O3 -funroll-loops=8)
#     set -- $rec; status=$1; size=$2; secs=$3; chk=$4
#     # keep the variant with the smallest $secs whose $chk == golden checksum
#
#   Caller is responsible for golden-checksum comparison (the harness reports
#   the checksum but does not assume one).  WORK dir is reused; thread-unsafe
#   w.r.t. the shared VM — run one search at a time (VM is single-vCPU).
# ---------------------------------------------------------------------------
bench_measure_cm() {
  local src="$1"; shift
  local flags="$*"
  local w="$BENCH_ROOT/work/cand"
  mkdir -p "$w"
  local obj="$w/cand.o" exe="$w/cand.exe"
  rm -f "$obj" "$exe"

  if ! timeout "$CM_TIMEOUT" "$CMCC" $flags -target "$ARCH-linux" \
        -c -o "$obj" "$src" >"$w/cc.err" 2>&1 || [ ! -s "$obj" ]; then
    echo "compile-fail -1 -1 -"
    return 1
  fi
  # Code-size metric is the OBJECT's .text (program code only, no libc) — see
  # the header note.  Captured before linking so it is reported even if a later
  # link/run step fails.
  local size; size="$(bench_text_size "$obj")"
  if ! timeout 60 "$CMLD" "$LIBC_DIR/_cmcrt.o" "$obj" "$LIBC_DIR/libcmlibc.a" \
        -o "$exe" >"$w/ld.err" 2>&1; then
    echo "link-fail $size -1 -"
    return 1
  fi
  local secs; secs="$(bench_time_vm "$exe")"
  local chk; chk="$(tr -d ' \t\r\n' < "$BENCH_CHK_FILE" 2>/dev/null)"
  if [ -z "$chk" ] || [ "$secs" = "-1" ]; then
    echo "run-fail $size -1 ${chk:--}"
    return 1
  fi
  echo "ok $size $secs $chk"
}

# bench_measure_oracle <comp> <opt> <src.c> <extra-cc-flags...>
#   Compiles+runs a host oracle (gcc/clang) at -O<opt>, returns the same record
#   shape (status text_bytes host_seconds checksum).  text_bytes is the OBJECT's
#   .text (compiled with -c, same metric as bench_measure_cm — see its header),
#   so it is directly comparable to cm's object .text.  host_seconds is host-CPU
#   of the fully-linked executable.
bench_measure_oracle() {
  local comp="$1" opt="$2" src="$3"; shift 3
  local extra="$*"
  local w="$BENCH_ROOT/work/cand"; mkdir -p "$w"
  local exe="$w/orc.exe" obj="$w/orc.o"; rm -f "$exe" "$obj"
  if ! "$comp" $opt -w $extra -c -o "$obj" "$src" >"$w/orc.err" 2>&1; then
    echo "compile-fail -1 -1 -"; return 1
  fi
  local size; size="$(bench_text_size "$obj")"
  if ! "$comp" $opt -w $extra -o "$exe" "$src" >>"$w/orc.err" 2>&1; then
    echo "link-fail $size -1 -"; return 1
  fi
  local secs; secs="$(bench_time_host "$exe")"
  local chk; chk="$(tr -d ' \t\r\n' < "$BENCH_CHK_FILE" 2>/dev/null)"
  echo "ok $size $secs ${chk:--}"
}
