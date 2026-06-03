export const meta = {
  name: 'cm-m7j-arena-miscompile',
  description: 'Fix the self-host blocker: cmcc miscompiles cm_arena_alloc (only when cmcc-built), breaking cmcc2. Find the wrong codegen, fix it, complete stage2==stage3.',
  phases: [
    { title: 'Pin', detail: 'find the exact wrong instruction/decision in cmcc1-built cm_arena_alloc vs stage0-built; minimal repro' },
    { title: 'Fix', detail: 'fix the codegen root cause; verify cm_arena.o from cmcc1 == correct; gates green' },
    { title: 'Gate', detail: 'run the bootstrap to stage2->stage3->stage2==stage3 byte-identical (self-host)' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'

const COMMON = `
You are fixing THE self-host blocker of the **cm** C toolchain (pure C23), working dir ${ROOT}. cmcc self-compiles 102/102; the 3-stage bootstrap builds stage1 tools that run, stage2 compiles all 102 TUs, reaches stage3, but cmcc2 (built by cmcc1) SEGFAULTS on trivial input.

PRECISELY ISOLATED (do NOT restart): the bug is a 2nd-order miscompile of ONE function — cm_arena_alloc in src/support/cm_arena.c. STAGE0 cmcc (clang-built) compiles cm_arena_alloc CORRECTLY; cmcc1 (itself cmcc-compiled) compiles cm_arena_alloc WRONG, so cmcc2's arena allocator is broken and every cmcc2 invocation crashes (the arena underlies all allocation). Isolation method (host-side, reproducible, NO VM-gdb): build all 102 TUs with stage0 cmcc (/tmp/s1fresh) and with cmcc1 (the bootstrap's stage2 objects, /tmp/o2fresh/o2); 27 differ; binary search (/tmp/o2bisect.sh <list-of-basenames>; links cmcc using o2 objects for listed names + stage0 for the rest, runs trivial compile in VM, prints OK/CRASH) -> ONLY cm_arena.o from cmcc1 causes the crash. Within cm_arena.o the differing function is cm_arena_alloc (cm_arena_block_header_size only shifts). objdump -d of the two cm_arena.o shows a large divergence in cm_arena_alloc starting ~offset 0x4cd, cascading from one early different reg-alloc/spill/isel choice.

So the real defect is in cmcc's OWN codegen: when cmcc compiles cm_arena_alloc, it (only in the cmcc-built cmcc1, i.e. under whatever differs between a clang-built and cmcc-built cmcc) produces wrong machine code. Likely a register-allocation / spill / instruction-selection bug that is value- or pressure-sensitive (cm_arena_alloc has alignment bit-math: '(x + a - 1) & ~(a-1)', a block-list search loop, and an mmap call — heavy register pressure + 64-bit AND/XOR/NOT for the alignment mask).

HOW TO PIN IT:
- Compare cmcc1-built vs stage0-built cm_arena_alloc instruction by instruction (objdump -d /tmp/s1fresh/cm_arena.o vs /tmp/o2fresh/o2/cm_arena.o, strip addresses) to find the FIRST semantically-wrong instruction (not just a shifted address) — e.g. a wrong register, a missing spill reload, a clobbered live value, a wrong displacement.
- OR rebuild cmcc1 fresh: stage0 cmcc -c every TU (the bootstrap/tests/bootstrap/run_selfhost.sh stage1 does this), so you have a current cmcc1; then run cm_arena_alloc through it in isolation. To get a CORRECT reference, compile cm_arena.c with clang -> Linux ELF and diff behavior.
- The bug only manifests in cmcc1's *output*, so you need to (a) understand what cmcc1 does differently from stage0 cmcc when compiling cm_arena_alloc, which means finding the cmcc codegen path that is itself miscompiled in cmcc1. Reduce cm_arena_alloc to the smallest function that, when compiled by cmcc1, differs from stage0 and crashes — then that reduction reveals the codegen construct cmcc mishandles.
- Build a minimal C function (alignment mask math + a loop + a call, mirroring cm_arena_alloc) and check: does cmcc1 compile IT wrong too? If so you have a clean repro of the underlying codegen bug.

BUILD: ./build (host clang = stage0). 'rm -rf out && ./build' before measuring (no header-dep tracking). Warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). Host shell is ZSH (no word-split of unquoted vars; pass flags explicitly or use bash scripts). VM: ${VM} <x86_64|aarch64> <elf>; retry infra 124/125/139. Self-compile per-TU uses EXPLICIT -I/-isystem (13 -I dirs + -isystem SR/gcc-include -isystem SR/include, SR=/Users/forrest/cm-vm/sysroot-x86_64). DO NOT regress the 4 gates (cpp 20/20, sema 28/28, parse 20/20 [./out/parse_conformance out/cmparse tests/parse], codegen both arches) or self-compile 102/102 — verify on a CLEAN rebuild. Determinism is the gate (stage2==stage3).
`

phase('Pin')
const pin = await agent(`${COMMON}

PHASE 1 — PIN THE WRONG CODEGEN. Find the exact defect in how cmcc compiles cm_arena_alloc that makes cmcc1's output wrong. Compare cmcc1-built vs stage0-built cm_arena_alloc; find the first wrong instruction (wrong reg / dropped spill / clobbered live value / wrong mask). Reduce to a minimal C function that cmcc1 compiles incorrectly (mirroring the alignment-mask math + loop + call pressure of cm_arena_alloc). Identify the cmcc codegen pass at fault (regalloc spill/reload, isel of 64-bit AND/NOT for the align mask, live-range across the mmap call, etc.).
Return JSON: first_wrong_instruction, codegen_pass_at_fault, root_cause, minimal_repro, fix_plan.`,
  { label: 'pin', phase: 'Pin', schema: {
    type: 'object', required: ['first_wrong_instruction', 'codegen_pass_at_fault', 'root_cause', 'minimal_repro', 'fix_plan'],
    properties: { first_wrong_instruction: { type: 'string' }, codegen_pass_at_fault: { type: 'string' }, root_cause: { type: 'string' },
      minimal_repro: { type: 'string' }, fix_plan: { type: 'string' } } } })
log(`Pin: ${pin ? pin.codegen_pass_at_fault : 'n/a'} — ${pin ? pin.root_cause : ''}`)

phase('Fix')
const fix = await agent(`${COMMON}

Diagnosis: ${pin ? JSON.stringify(pin) : 'unknown — re-pin'}.
PHASE 2 — FIX the codegen root cause. Add a regression test (the minimal repro, run both arches vs gcc/clang). Rebuild stage0 clean. Verify: cmcc1 (rebuilt) now compiles cm_arena_alloc identically-in-behavior to stage0 (the cm_arena.o it produces no longer breaks cmcc2 — test via /tmp/o2bisect.sh after refreshing /tmp/o2fresh, or just run the bootstrap stage2 and check cmcc2 runs trivial input). Do NOT regress the 4 gates or self-compile 102/102 (clean rebuild).
Return JSON: fixed (bool), files_changed, what_fixed, cmcc2_runs (bool), gates, self_compile_102 (bool).`,
  { label: 'fix', phase: 'Fix', schema: {
    type: 'object', required: ['fixed', 'files_changed', 'what_fixed', 'cmcc2_runs', 'gates', 'self_compile_102'],
    properties: { fixed: { type: 'boolean' }, files_changed: { type: 'array', items: { type: 'string' } }, what_fixed: { type: 'string' },
      cmcc2_runs: { type: 'boolean' }, gates: { type: 'string' }, self_compile_102: { type: 'boolean' } } } })
log(`Fix: cmcc2_runs=${fix && fix.cmcc2_runs}`)

phase('Gate')
const gate = await agent(`${COMMON}

Fix status: ${fix ? JSON.stringify(fix) : 'unknown'}.
PHASE 3 — THE SELF-HOST GATE. Run tests/bootstrap/run_selfhost.sh to completion:
- stage2: cmcc1 -> cmcc2/cmas2/cmld2/cmar2 (now cmcc2 must run). stage3: cmcc2 -> cmcc3/...
- Any further TU that cmcc2 miscompiles/crashes on = another 2nd-order bug; isolate via the same bisection (which o3-vs-o2 object differs/breaks) + fix. Loop until stage3 completes.
- GATE: sha256/cmp every stage2 object vs stage3 + each tool binary. BYTE-IDENTICAL => SELF-HOST ACHIEVED. Any diff = nondeterminism: root-cause (hash-order to output, uninit padding, address/time/path leakage, unsorted tables, SOURCE_DATE_EPOCH) + fix, re-run.
Report honestly: stage2==stage3 achieved, or the exact remaining diff/blocker. Keep gates green (clean rebuild).
Return JSON: stage2_built, stage3_built, stage2_eq_stage3, artifacts_compared, diffs_and_fixes, self_host_achieved, gates_green, summary.`,
  { label: 'gate', phase: 'Gate', schema: {
    type: 'object', required: ['stage2_built', 'stage3_built', 'stage2_eq_stage3', 'artifacts_compared', 'diffs_and_fixes', 'self_host_achieved', 'gates_green', 'summary'],
    properties: { stage2_built: { type: 'boolean' }, stage3_built: { type: 'boolean' }, stage2_eq_stage3: { type: 'boolean' },
      artifacts_compared: { type: 'number' }, diffs_and_fixes: { type: 'string' }, self_host_achieved: { type: 'boolean' },
      gates_green: { type: 'boolean' }, summary: { type: 'string' } } } })

return { pin, fix, gate }
