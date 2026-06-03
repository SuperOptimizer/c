export const meta = {
  name: 'cm-m7i-selfhost-finish',
  description: 'Fix the last self-host bug (stage1 cmcc1 mislowers cm_arm64_emit.c -> "block has no terminator"), then complete stage2/stage3 and prove stage2==stage3 byte-identical = SELF-HOST',
  phases: [
    { title: 'FindBug', detail: 'ddmin: which cmcc-built TU(s)+function does stage1 cmcc1 miscompile so it emits a no-terminator block compiling cm_arm64_emit.c' },
    { title: 'FixVerify', detail: 'fix the codegen root cause; confirm stage2 compiles cm_arm64_emit.c (and all TUs) in the VM' },
    { title: 'Gate', detail: 'stage2 -> stage3; prove stage2==stage3 byte-identical (self-host achieved)' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'

const COMMON = `
You are fixing the LAST self-host bug of the **cm** C toolchain (pure C23), working dir ${ROOT}, then completing the bootstrap. cmcc self-compiles 102/102 (verified). The cmld linker bug is FIXED. 8 cmcc codegen miscompiles are FIXED. stage1 cmcc1/cmas1/cmld1/cmar1 now LINK and RUN in the VM, and stage2 cmcc1 compiles several files — then fails on ONE file.

THE BUG (precisely localized — do NOT restart from zero): running tests/bootstrap/run_selfhost.sh, stage2 fails at "STAGE-FAIL compile cm_arm64_emit" with "error: block has no terminator / cmcc: codegen failed (IR verification)". So stage1 cmcc1 (which is cmcc-compiled) MISLOWERS something in src/codegen/cm_arm64_emit.c, producing a CMIR basic block with no terminator. It is a SECOND-ORDER miscompile: stage0 cmcc (clang-built) lowers cm_arm64_emit.c CORRECTLY; only cmcc1 (cmcc-built) gets it wrong — i.e. a RESIDUAL cmcc codegen bug makes cmcc miscompile its OWN lowering/codegen code such that the resulting compiler emits a malformed block. The fail-loud IR verifier caught it (good — no silent miscompile).

SUSPECTED AREA: for-loop / continue lowering. cm_arm64_emit_module (cm_arm64_emit.c:405) is a for-list loop 'for (cm_func *fn = m->funcs; fn; fn = fn->next)' with TWO continues, one after a side effect ('if (!mf) { ok = false; continue; }'). A "block has no terminator" is classic for a continue/break edge or a loop-latch not getting its branch. BUT a reduced repro (/tmp/lc.c: for-list + two continues incl one after a side effect) lowers CORRECTLY both on host cmcc AND with only cm_lower.o cmcc-built — so cm_lower.o ALONE is not the culprit and the simple shape does not capture it. The real trigger needs the specific cm_arm64_emit.c source compiled by a cmcc with the residual bug.

HOST-SIDE REPRO (use it — NO VM-gdb needed, that crashed prior workflows): /tmp/bisect has build_both.sh (builds all 102 TUs as cmcc_o/ and clang_o/), linktest.sh <clang-list> (links cmcc using clang objects for basenames in the list, cmcc objects otherwise; runs in VM). To find the miscompiled TU(s): start all-clang (RESULT: OK), then move TUs from clang to cmcc (remove from the list) until the built cmcc, when compiling cm_arm64_emit.c in the VM, emits "block has no terminator". DDMIN the set of must-be-cmcc-built TUs, then within the smallest culprit TU find the function (per-function: compile that TU with cmcc but force one function at a time from clang — or compare cmcc vs clang asm for the suspect functions), then the wrong instruction. The CMIR-level bug is likely in cm_lower.c (loop/continue/break/CFG edge) or a regalloc/isel issue that only manifests for that code shape. To test a candidate cmcc: build it (linktest.sh leaves /tmp/bisect/cmcc_test), scp to VM, run 'cmcc_test -c -O0 -target aarch64-linux -o /tmp/x.o src/codegen/cm_arm64_emit.c' (copy the source + headers into the VM, or compile a self-contained reduced version).

BUILD: ./build (host clang for stage0). 'rm -rf out && ./build' before measuring (no header-dep tracking). Warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). Host shell is ZSH (no word-split of unquoted vars — pass flags explicitly or use bash). VM: ${VM} <x86_64|aarch64> <elf>; retry infra 124/125/139. Self-compile per-TU uses EXPLICIT -I/-isystem (13 -I dirs + -isystem SR/gcc-include -isystem SR/include, SR=/Users/forrest/cm-vm/sysroot-<arch>). DO NOT regress the 4 gates (cpp 20/20, sema 28/28, parse 20/20 [cmparse], codegen both arches) or binutils-conformance or self-compile 102/102 — verify clean rebuild. Determinism is load-bearing (stage2==stage3).
`

phase('FindBug')
const find = await agent(`${COMMON}

PHASE 1 — FIND THE BUG. Reproduce stage2's "block has no terminator" on cm_arm64_emit.c via the host-side bisection harness (/tmp/bisect). DDMIN to the minimal set of cmcc-built TUs that triggers it, then to the specific miscompiled FUNCTION (and ideally the wrong instruction). The bug is a residual cmcc codegen defect that mislowers some code shape in the cm codegen/lower sources. Pin it precisely: which TU, which function, what the wrong codegen is (e.g. a continue/break edge dropped, a loop latch with no branch, a CFG succ link missing, a block emitted out of order). Provide a minimal C reproducer that, compiled by a cmcc-built cmcc, produces a no-terminator block (or the smallest you can get).
Return JSON: culprit_tus, culprit_function, root_cause (the wrong codegen), minimal_repro, fix_plan.`,
  { label: 'find-bug', phase: 'FindBug', schema: {
    type: 'object', required: ['culprit_tus', 'culprit_function', 'root_cause', 'minimal_repro', 'fix_plan'],
    properties: { culprit_tus: { type: 'string' }, culprit_function: { type: 'string' }, root_cause: { type: 'string' },
      minimal_repro: { type: 'string' }, fix_plan: { type: 'string' } } } })
log(`FindBug: ${find ? find.culprit_function : 'n/a'} — ${find ? find.root_cause : ''}`)

phase('FixVerify')
const fix = await agent(`${COMMON}

Diagnosis: ${find ? JSON.stringify(find) : 'unknown — re-diagnose via /tmp/bisect ddmin'}.
PHASE 2 — FIX + VERIFY. Fix the codegen root cause. Add a regression test (the minimal reproducer as a codegen-conformance case, run on both arches vs clang). Rebuild stage0 clean; re-run run_selfhost.sh; confirm stage2 cmcc1 now compiles cm_arm64_emit.c AND every other TU in the VM (stage2 fully builds cmcc2/cmas2/cmld2/cmar2). If another TU then fails, root-cause+fix it too (loop). Do NOT regress the 4 gates / binutils-conformance / self-compile 102/102 (clean rebuild).
Return JSON: fixed (bool), files_changed, what_fixed, stage2_compiles_all_tus (bool), stage2_tools_built (bool), gates, self_compile_102 (bool).`,
  { label: 'fix-verify', phase: 'FixVerify', schema: {
    type: 'object', required: ['fixed', 'files_changed', 'what_fixed', 'stage2_compiles_all_tus', 'stage2_tools_built', 'gates', 'self_compile_102'],
    properties: { fixed: { type: 'boolean' }, files_changed: { type: 'array', items: { type: 'string' } }, what_fixed: { type: 'string' },
      stage2_compiles_all_tus: { type: 'boolean' }, stage2_tools_built: { type: 'boolean' }, gates: { type: 'string' }, self_compile_102: { type: 'boolean' } } } })
log(`FixVerify: stage2-tools=${fix && fix.stage2_tools_built}`)

phase('Gate')
const gate = await agent(`${COMMON}

Fix status: ${fix ? JSON.stringify(fix) : 'unknown'}.
PHASE 3 — THE SELF-HOST GATE. With stage2 building, drive run_selfhost.sh to the end:
- stage3: cmcc2 -> cmcc3/cmas3/cmld3/cmar3 in the VM.
- GATE: sha256/cmp EVERY stage2 object vs its stage3 counterpart AND each tool binary (cmcc2 vs cmcc3, ...). BYTE-IDENTICAL => SELF-HOST ACHIEVED. Any diff = nondeterminism: root-cause (hash-order iteration to output, uninit padding in objects, address/time/path/getpid leakage, unsorted symbol/string/reloc tables, SOURCE_DATE_EPOCH) and fix in the toolchain, rebuild from stage0, re-run the chain. Iterate until byte-identical.
- Re-pass the 4 gates + a vertical exec test BY the stage2 toolchain.
Report honestly: stage2==stage3 achieved or the exact remaining diff/blocker. Keep gates green (clean rebuild).
Return JSON: stage2_built, stage3_built, stage2_eq_stage3, artifacts_compared, diffs_and_fixes, self_host_achieved, gates_green, summary.`,
  { label: 'gate', phase: 'Gate', schema: {
    type: 'object', required: ['stage2_built', 'stage3_built', 'stage2_eq_stage3', 'artifacts_compared', 'diffs_and_fixes', 'self_host_achieved', 'gates_green', 'summary'],
    properties: { stage2_built: { type: 'boolean' }, stage3_built: { type: 'boolean' }, stage2_eq_stage3: { type: 'boolean' },
      artifacts_compared: { type: 'number' }, diffs_and_fixes: { type: 'string' }, self_host_achieved: { type: 'boolean' },
      gates_green: { type: 'boolean' }, summary: { type: 'string' } } } })

return { find, fix, gate }
