export const meta = {
  name: 'cm-m15z-balloon-hunt',
  description: 'Fix the __FLT_MAX__/<float.h> predefined-macro gap, then reproduce + root-cause + fix the cmcc memory balloon (one compile -> ~60GB), with a regression. Runs UNDER the arena cap so it can never OOM the host.',
  phases: [
    { title: 'FloatMacros', detail: 'define the GCC-compatible compiler float-limits predefined macros (__FLT_MAX__/__DBL_MAX__/__LDBL_MAX__ + the __*__ family) so gcc <float.h> + csmith compile' },
    { title: 'ReproBalloon', detail: 'with float.h fixed, run csmith/yarpgen UNDER CM_ARENA_MAX_MB=1500 + timeout; catch the program that hits the cap (or huge RAM/hang); minimize it' },
    { title: 'FixVerify', detail: 'root-cause the unbounded allocation, fix it, add a regression; confirm the cap still protects, RAM returns to OS, self-host byte-identical' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'
const CS = '/opt/homebrew/Cellar/csmith/2.3.0/include/csmith-2.3.0'

const COMMON = `
You are fixing a RAM/robustness issue in the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — DO NOT REGRESS) with M8/M9/kernel-ready/sanitizers/driver/unwinding done.

THE INCIDENT: during fuzz/correctness testing, a SINGLE cmcc compile ballooned to ~60GB and OOM'd the macOS host. cm's arena (src/support/cm_arena.c) mmaps blocks and never frees mid-compile; a pathological program makes one pass allocate unboundedly. A SAFETY CAP is now committed (9c47e94): cm_arena_grow aborts cleanly with "arena memory limit exceeded" past CM_ARENA_MAX_MB (default 3 GiB; 0=unlimited). RAM returns to the OS on cm_arena_destroy. The cap is the safety net; the BUG (which construct balloons) is not yet root-caused.

A REAL GAP blocks reproduction via csmith: gcc's <float.h> (at ${SRX}/gcc-include/float.h) uses COMPILER-PREDEFINED macros __FLT_MAX__/__DBL_MAX__/__LDBL_MAX__ (and the whole __*__ float-limits family: __FLT_MIN__/__DBL_MIN__/__FLT_EPSILON__/__DBL_DIG__/__FLT_MANT_DIG__/__DBL_MAX_EXP__/__FLT_HAS_INFINITY__/etc., plus __FLT_RADIX__, __DECIMAL_DIG__, __FLT_EVAL_METHOD__). cmcc doesn't define them, so any FLT_MAX/DBL_MAX user (incl every csmith program) errors. Fix this — it's kernel-relevant too.

ABSOLUTE RULE — NEVER OOM THE HOST: EVERY cmcc invocation in this workflow MUST set env CM_ARENA_MAX_MB=1500 AND a 'timeout' wrapper (e.g. timeout 30). Never run cmcc uncapped on fuzz input. csmith header dir: ${CS}; compile csmith programs with -I${CS} -isystem ${SRX}/gcc-include -isystem ${SRX}/include.

BUILD: ./build (host clang). 'rm -rf out && ./build' before measuring. Warning-clean. NOTE: codegen gate false-fails unless out/ir_serial_roundtrip built first.
HYGIENE: timeouts on EVERY command; CM_ARENA_MAX_MB=1500 on EVERY fuzz compile; stop VMs after a batch.
HARD RULES: DO NOT regress self-host (run_selfhost.sh -> BYTE-IDENTICAL) or the 4 gates or the torture ratchet (1468) or sanitizers/driver/unwinding. Determinism. The predefined-macro values must be CORRECT (match gcc/IEEE-754: __FLT_MAX__ = 3.40282347e+38F, __DBL_MAX__ = 1.7976931348623157e+308, etc.).
`

phase('FloatMacros')
const fm = await agent(`${COMMON}

PHASE 1 — FLOAT-LIMITS PREDEFINED MACROS. Define the GCC/clang-compatible compiler builtin macros for <float.h> + <limits.h>-float in cmcc's predefined-macro setup (where __STDC__/__SIZEOF_*__/target macros are defined — likely the cpp driver / a builtins header). Implement the full __*__ float family with CORRECT IEEE-754 values: __FLT_RADIX__=2; for float/double/long-double the __{FLT,DBL,LDBL}_{MAX,MIN,EPSILON,DIG,MANT_DIG,MAX_EXP,MIN_EXP,MAX_10_EXP,MIN_10_EXP,DECIMAL_DIG,HAS_INFINITY,HAS_QUIET_NAN,HAS_DENORM,DENORM_MIN}__ ; __DECIMAL_DIG__, __FLT_EVAL_METHOD__=0. (long double on x86-64 Linux is 80-bit extended — use the right 80-bit values; on arm64 it's 128-bit/quad — target-dependent; match gcc for each -target.) VERIFY: a program '#include <float.h>\\nint main(){return (FLT_MAX>0)&&(DBL_MAX>0)&&(DBL_EPSILON>0)?0:1;}' compiles + runs (exit 0); printf("%a",DBL_MAX) matches gcc; a csmith program now gets PAST the headers and compiles (CM_ARENA_MAX_MB=1500). Self-host BYTE-IDENTICAL.
Return JSON: files_changed, macros_defined, float_h_compiles, csmith_passes_headers, selfhost_byte_identical, gates, notes.`,
  { label: 'float-macros', phase: 'FloatMacros', schema: {
    type: 'object', required: ['files_changed', 'macros_defined', 'float_h_compiles', 'csmith_passes_headers', 'selfhost_byte_identical', 'gates', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, macros_defined: { type: 'string' }, float_h_compiles: { type: 'boolean' },
      csmith_passes_headers: { type: 'boolean' }, selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, notes: { type: 'string' } } } })
log(`FloatMacros: float_h=${fm && fm.float_h_compiles} csmith=${fm && fm.csmith_passes_headers}`)

phase('ReproBalloon')
const repro = await agent(`${COMMON}

Float macros status: ${fm ? JSON.stringify(fm) : '?'}.
PHASE 2 — REPRODUCE THE BALLOON. Now that csmith programs compile, hunt the memory balloon. Generate MANY csmith (and yarpgen if built) programs and compile each UNDER CM_ARENA_MAX_MB=1500 + timeout 30, at -O0 AND -O2, measuring peak RSS (/usr/bin/time -l). Flag any program that (a) hits the arena cap ("arena memory limit exceeded"), (b) peaks > 800 MB, or (c) times out (likely an unbounded loop also allocating). When found, SAVE it and MINIMIZE (creduce if available, else manual reduction) to the smallest program that still balloons — keeping CM_ARENA_MAX_MB=1500 so reduction never OOMs. Identify WHICH construct triggers it. If csmith doesn't trigger it in a reasonable batch, try yarpgen, deeply-nested expressions, large initializers, many-iteration constant loops (unroll!), big switch/case, deep struct nesting — the balloon is likely an unbounded per-step allocation in a PASS (unroll, inline, cse/gvn, or the lowerer expanding something).
Return JSON: balloon_reproduced, trigger_construct, minimal_repro, peak_or_cap_hit, pass_suspected, notes.`,
  { label: 'repro', phase: 'ReproBalloon', schema: {
    type: 'object', required: ['balloon_reproduced', 'trigger_construct', 'minimal_repro', 'peak_or_cap_hit', 'pass_suspected', 'notes'],
    properties: { balloon_reproduced: { type: 'boolean' }, trigger_construct: { type: 'string' }, minimal_repro: { type: 'string' },
      peak_or_cap_hit: { type: 'string' }, pass_suspected: { type: 'string' }, notes: { type: 'string' } } } })
log(`Repro: found=${repro && repro.balloon_reproduced} trigger=${repro ? repro.trigger_construct : '?'}`)

phase('FixVerify')
const fix = await agent(`${COMMON}

Repro status: ${repro ? JSON.stringify(repro) : '?'}.
PHASE 3 — FIX + VERIFY. Root-cause the unbounded allocation (the pass/loop that allocates per-step without bound — e.g. loop-unroll on a huge trip count, an inliner runaway, a worklist that re-adds, the lowerer expanding a construct quadratically) and FIX it at the source (bound the unroll factor / total emitted size; cap inline growth; fix the worklist; etc.) so the minimal repro now compiles in BOUNDED memory (well under the cap) — OR, if the program is genuinely huge-but-legitimate, ensure it's handled in reasonable memory. Add a regression test (the minimal repro compiles under a tight CM_ARENA_MAX_MB). Keep the SAFETY CAP as the backstop. CONFIRM: the repro no longer balloons; CM_ARENA_MAX_MB cap still aborts cleanly on a forced-tiny limit; RAM returns to the OS after compile (check RSS drops); self-host BYTE-IDENTICAL; 4 gates; torture ratchet 1468; sanitizers/driver/unwinding intact. Stop VMs after. If the balloon could NOT be reproduced in Phase 2, say so honestly and report the cap is the safety net + the float.h fix landed.
Return JSON: root_cause, fix, files_changed, repro_now_bounded, cap_still_works, ram_returns_to_os, regression_added, selfhost_byte_identical, gates_green, summary.`,
  { label: 'fix-verify', phase: 'FixVerify', schema: {
    type: 'object', required: ['root_cause', 'fix', 'files_changed', 'repro_now_bounded', 'cap_still_works', 'ram_returns_to_os', 'regression_added', 'selfhost_byte_identical', 'gates_green', 'summary'],
    properties: { root_cause: { type: 'string' }, fix: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } }, repro_now_bounded: { type: 'boolean' },
      cap_still_works: { type: 'boolean' }, ram_returns_to_os: { type: 'boolean' }, regression_added: { type: 'boolean' }, selfhost_byte_identical: { type: 'boolean' }, gates_green: { type: 'boolean' }, summary: { type: 'string' } } } })

return { fm, repro, fix }
