# tests/diff — dual-oracle differential correctness harness

Hardens cm so every `-O` level is as correct as `-O0`. For each generated C
program the harness compiles+runs it three ways and compares **stdout**:

| build  | compiler              | runs on        |
|--------|-----------------------|----------------|
| cm     | `out/cmcc -c` + `out/cmld` + cmlibc | VM (`run-elf.sh`) |
| gcc    | host `/usr/bin/gcc`   | host           |
| clang  | host llvm `clang`     | host           |

csmith and yarpgen programs print a platform-independent checksum/hash, so the
host-native oracles and the VM-run cm binary are directly comparable.

## Oracle-agreement filter (the load-bearing mechanism)

* **gcc == clang and cm differs** → real **cm bug** (BUG, a value miscompile).
* **gcc != clang** → presumed **UB** → **QUARANTINE** (cm is *not* blamed).
* cm binary crashes / traps / hangs / empty output → **ICE** (cm-runtime), kept
  distinct from a value miscompile for honesty.
* cmcc itself crashes / arena-cap / timeout → **ICE** (compiler crash).

All three compilers run in a **defined-behavior mode** (`-fwrapv
-fno-strict-aliasing`) so legitimate UB-exploitation differences are not
mistaken for cm bugs.

## Files

* `lib.sh`        — config (toolchain/generator paths, shim/flags) + cmlibc build.
* `diff_one.sh`   — run ONE program through the filter at every `-O` level.
* `bisect.sh`     — minimize a single-file repro (C-Reduce if present, else a
                    built-in greedy line/brace bisector).
* `run.sh`        — the ratchet: N csmith + M yarpgen + optional AFL soak.
* `afl_soak.sh`   — fuzz cmcc itself (input = C source) for crashes/hangs.
* `shim/`         — tiny headers so the generators compile without a sysroot:
  * `float.h`, `stdio.h` (printf/size_t), `cmdiff_predecl.h` (fabs/fabsf — an
    oracle-only `-include`, since gcc/clang reject csmith's implicit decls).

## Usage

```sh
# RAM rule: lib.sh exports CM_ARENA_MAX_MB=1500 and every cmcc call is timeout-wrapped.
tests/diff/run.sh --quick                       # 20 csmith + 20 yarpgen, -O0/-O2
tests/diff/run.sh --csmith 300 --yarpgen 200    # full batch, all -O levels
tests/diff/run.sh --csmith 500 --afl 300        # + 5-min cmcc fuzz soak
```

Exit 0 iff **0 miscompiles** and **0 new cmcc crashes**. BUG repros land in
`work/repros/` (auto-reduced to `*.min.c`).

## csmith configuration

We pass `--no-pointers --no-volatiles --no-unions --no-bitfields
--no-packed-struct` and run in `CSMITH_MINIMAL` mode. This keeps rich
arithmetic / loop / struct / array coverage (the optimizer-relevant surface)
while avoiding constraint-violations (distinct-pointer comparisons,
const-assignment) that cm correctly rejects but csmith emits relying on `-w`.
Programs cm *rejects* are an "acceptance-gap" class, separate from miscompiles.

## Known baseline findings (pre-existing, see milestone notes)

* yarpgen **driver.c** balloons cm's arena (`init()` over huge multi-dim
  globals) → ICE on a large fraction of seeds; the generated `func.c` itself
  compiles cleanly. yarpgen full-program diff is blocked until this is fixed.
* Some csmith programs miscompile at `-O2` only, manifesting as a **runtime
  hang/trap** (correct at `-O0`) — optimizer correctness bugs (ICE cm-runtime).
