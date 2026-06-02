export const meta = {
  name: 'cm-m7g-stage2-crash',
  description: 'Root-cause + fix the stage1 self-built cmcc1 segfault on the compile path (blocks stage2), then complete stage2/stage3 and the stage2==stage3 byte-identical self-host gate',
  phases: [
    { title: 'Diagnose', detail: 'find why cmcc1 (self-built, cmlibc-linked) segfaults on `-c file.c` in the VM while --help/no-args work' },
    { title: 'Fix', detail: 'fix the root cause (self-host miscompile in a cmcc TU, or cmcc<->cmlibc ABI/libc gap)' },
    { title: 'Gate', detail: 'complete stage2 + stage3 in-VM; prove stage2==stage3 byte-identical' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'

const COMMON = `
You are finishing M7 SELF-HOST of the **cm** C toolchain (pure C23), working dir ${ROOT}. cmcc compiles all 102 of its own .c to object on both arches (VERIFIED 102/102). The 3-stage bootstrap is built and runs partway; the LAST blocker is a crash.

PRECISE REPRODUCTION (the bug to fix): run tests/bootstrap/run_selfhost.sh — stage1 succeeds (all 102 TUs cross-compiled by stage0 cmcc to Linux ELF; all 4 tools linked by cm's own cmld into ~4MB static Linux ELF; cmcc1/cmas1/cmld1/cmar1 exist in /tmp/cm_self_x86_64/). The stage1 cmcc1 binary RUNS in the VM for trivial invocations: '/tmp/cmcc1' (no args) prints "cmcc: no input file", '/tmp/cmcc1 --help' prints usage — BOTH exit cleanly. BUT '/tmp/cmcc1 -c -O0 -target x86_64-linux -o /tmp/t.o /tmp/triv.c' on even 'int main(void){return 0;}' SEGFAULTS (exit 139) in the VM. So cmlibc startup + stdio + arg parsing WORK; the crash is on the actual COMPILE path (which does big arena allocations + runs the full cpp->parse->sema->lower->emit pipeline).

TWO LEADING HYPOTHESES (determine which):
1. SELF-HOST MISCOMPILE: stage0 cmcc generated wrong code for some cmcc TU (the compile-path code), so cmcc1's own logic crashes. cmcc compiling its own source emits some warnings worth checking: "assignment from incompatible pointer type" (possible const-correctness / pointer-type codegen bug) and "macro redefined". A wrong-codegen in arena/interner/lexer/parser is the usual suspect.
2. cmcc<->cmlibc ABI/LIBC GAP: cmlibc (src/rt/cmlibc/cmlibc.c) is compiled by HOST CLANG (-target x86_64-linux-gnu) and linked with the cmcc-compiled TUs. If cmcc's ABI for struct-by-value / varargs / large args differs from clang's even slightly, calls from cmcc-compiled code INTO clang-compiled cmlibc corrupt state. OR cmlibc's malloc/mmap/realloc/calloc/memcpy/etc. is subtly wrong (returns misaligned or too-small memory) and the arena's large allocations trip it. cmlibc malloc is a coarse mmap bump allocator + freelist; check realloc/calloc/free correctness, alignment (16B), and that mmap flags/return are right.

HOW TO DEBUG (the tools): the VM is Alpine x86_64 (ssh port 2322, key /Users/forrest/cm-vm/id_cm; helpers /tmp/vmssh.sh /tmp/vmscp.sh exist; or use ${VM} x86_64 <elf>). The VM has gcc + gdb available (apk add gdb if needed via doas). Options: (a) run cmcc1 under gdb in the VM to get the faulting address + backtrace; (b) build a stage1 cmcc with frame pointers / -g and a cmlibc with asserts; (c) bisect: link cmcc1 but replace suspect cmcc TUs with clang-compiled versions to localize a miscompiled TU (if swapping a clang-built object for a cmcc-built one fixes the crash, that TU is miscompiled — then reduce to the function); (d) differentially compile the same TU with cmcc vs clang and diff the assembly for the crashing function. Pin the EXACT root cause (file:function + the wrong instruction, or the exact libc function + its bug). Fix at root; never paper over.

BUILD: ./build (host clang for stage0). 'rm -rf out && ./build' before measuring; ./build doesn't track header deps. Warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). Self-compile measure uses EXPLICIT -I/-isystem flags (the host shell is ZSH — unquoted vars DON'T word-split, a single var collapses to one bogus arg). Per-TU: ./out/cmcc -c -O0 -target x86_64-linux -Isrc/support -Isrc/diag -Isrc/cpp -Isrc/parse -Isrc/sema -Isrc/ir -Isrc/codegen -Isrc/object -Isrc/as -Isrc/ld -Isrc/ar -Isrc/binutils -Isrc/opt -isystem ${SRX}/gcc-include -isystem ${SRX}/include -o out.o <file>. DO NOT regress the 4 gates (cpp 20/20, sema 28/28, parse 20/20 [cmparse], codegen 26/26 both arches) — verify on a CLEAN rebuild.
`

phase('Diagnose')
const diag = await agent(`${COMMON}

PHASE 1 — DIAGNOSE the cmcc1 compile-path segfault. Reproduce it (run_selfhost.sh builds stage1; then run cmcc1 -c on a trivial file in the VM). Use gdb-in-VM and/or the object-swap bisection to determine: is it (1) a self-host MISCOMPILE of a specific cmcc TU by stage0 cmcc, or (2) a cmlibc bug / cmcc<->cmlibc ABI mismatch? Pin the EXACT root cause: if a miscompile, the file:function and the wrong codegen; if cmlibc/ABI, the exact function and defect. Provide a minimal reproduction (e.g. the single TU or the single libc call that crashes).
Return JSON: category (miscompile|cmlibc|abi|other), root_cause (file:function + precise defect), evidence (gdb backtrace / bisection result / asm diff), minimal_repro, fix_plan.`,
  { label: 'diagnose', phase: 'Diagnose', schema: {
    type: 'object', required: ['category', 'root_cause', 'evidence', 'minimal_repro', 'fix_plan'],
    properties: { category: { type: 'string' }, root_cause: { type: 'string' }, evidence: { type: 'string' },
      minimal_repro: { type: 'string' }, fix_plan: { type: 'string' } } } })
log(`Diagnose: ${diag ? diag.category : 'n/a'} — ${diag ? diag.root_cause : ''}`)

phase('Fix')
const fix = await agent(`${COMMON}

Diagnosis: ${diag ? JSON.stringify(diag) : 'unknown — re-diagnose'}.
PHASE 2 — FIX the root cause. If a self-host miscompile: fix the codegen bug (and add/extend a differential test that would have caught it — compile the reducing case with cmcc vs clang, run both, compare). If a cmlibc/ABI bug: fix cmlibc (correct malloc/realloc/calloc/alignment/the broken libc fn) or the ABI mismatch. Rebuild stage0 clean, re-run run_selfhost.sh, and confirm stage1 cmcc1 now compiles a trivial file AND a real toolchain TU in the VM without crashing. Do NOT regress the 4 gates (clean rebuild) or the 102/102 host self-compile.
Return JSON: fixed (bool), files_changed, what_fixed, cmcc1_compiles_in_vm (bool), gates, self_compile_102 (bool).`,
  { label: 'fix', phase: 'Fix', schema: {
    type: 'object', required: ['fixed', 'files_changed', 'what_fixed', 'cmcc1_compiles_in_vm', 'gates', 'self_compile_102'],
    properties: { fixed: { type: 'boolean' }, files_changed: { type: 'array', items: { type: 'string' } },
      what_fixed: { type: 'string' }, cmcc1_compiles_in_vm: { type: 'boolean' }, gates: { type: 'string' }, self_compile_102: { type: 'boolean' } } } })
log(`Fix: fixed=${fix && fix.fixed}; cmcc1-in-vm=${fix && fix.cmcc1_compiles_in_vm}`)

phase('Gate')
const gate = await agent(`${COMMON}

Fix status: ${fix ? JSON.stringify(fix) : 'unknown'}.
PHASE 3 — COMPLETE THE SELF-HOST GATE. With stage1 cmcc1 now compiling in the VM, drive run_selfhost.sh to completion:
1. stage2: cmcc1 compiles every TU + cmld1 links cmcc2/cmas2/cmld2/cmar2 in the VM. Any TU that crashes/miscompiles is another self-host bug — root-cause + fix it (loop back as needed).
2. stage3: cmcc2 -> cmcc3/cmas3/cmld3/cmar3.
3. THE GATE: sha256/cmp every stage2 object vs stage3, and each tool binary (cmcc2 vs cmcc3, ...). BYTE-IDENTICAL => self-host achieved. Any diff = nondeterminism: root-cause (hash-order iteration to output, uninit padding, address/time/path leakage, unsorted tables, SOURCE_DATE_EPOCH) and fix, then re-run the chain.
Report honestly how far it got and whether stage2==stage3 byte-identical. Keep the 4 gates green (clean rebuild).
Return JSON: stage2_built, stage3_built, stage2_eq_stage3, artifacts_compared, diffs_and_fixes, self_host_achieved, gates_green, summary.`,
  { label: 'gate', phase: 'Gate', schema: {
    type: 'object', required: ['stage2_built', 'stage3_built', 'stage2_eq_stage3', 'artifacts_compared', 'diffs_and_fixes', 'self_host_achieved', 'gates_green', 'summary'],
    properties: { stage2_built: { type: 'boolean' }, stage3_built: { type: 'boolean' }, stage2_eq_stage3: { type: 'boolean' },
      artifacts_compared: { type: 'number' }, diffs_and_fixes: { type: 'string' }, self_host_achieved: { type: 'boolean' },
      gates_green: { type: 'boolean' }, summary: { type: 'string' } } } })

return { diagnose: diag, fix, gate }
