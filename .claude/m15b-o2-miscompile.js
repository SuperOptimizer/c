export const meta = {
  name: 'cm-m15b-o2-miscompile',
  description: 'Root-cause the CONFIRMED cm -O2+ loop miscompile (wrong checksum + infinite hangs; -O0/-O1 correct) to a single pass, then REVERT/fix it (milestone rule: miscompiling opts are reverted not patched), add a regression, and prove the dual-oracle harness is clean at all -O levels with self-host byte-identical.',
  phases: [
    { title: 'Bisect', detail: 'narrow the -O2 miscompile to ONE pass (culprit in {inline,gvn,licm} or a -O2 UB assumption) by gating passes in cm_pipeline.c; confirm which single pass flips OK->BUG on the oracle-confirmed repro' },
    { title: 'Minimize', detail: 'reduce to a SMALL standalone deterministic repro (no csmith.h, no UB) that the offending pass miscompiles; pinpoint the exact wrong transform in that pass source' },
    { title: 'FixRevert', detail: 'REVERT or correctly fix the buggy transform; re-run the dual-oracle harness (csmith+yarpgen, all -O levels) = 0 BUG; add the regression; self-host byte-identical + 4 gates + torture 1468' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'

const COMMON = `
You are fixing a CONFIRMED CORRECTNESS BUG in the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — DO NOT REGRESS) with M8/M9/kernel-ready/sanitizers/driver/unwinding done. This is the Optimization & Correctness milestone: every -O level must be as correct as -O0.

THE BUG (oracle-confirmed, pre-existing in HEAD): at **-O2/-O3/-Os** cm miscompiles loop-bearing programs; **-O0 and -O1 are CORRECT**. Two failure modes, almost certainly one root cause: (a) WRONG VALUE — verified via the dual-oracle harness (gcc==clang agree on the right answer, cm differs, and cm at -O0/-O1 agrees with the oracles, so it is NOT undefined behavior); (b) INFINITE HANG (the run times out, VM rc=124) — a loop's termination/exit is dropped. ~25-50% of csmith loop programs trip this.

AUTHORITATIVE REPRO (already in the tree): ${ROOT}/tests/diff/repros/o2_miscompile_cs36.c
  CM_DIFF_OLEVELS="-O0 -O1 -O2" bash ${ROOT}/tests/diff/diff_one.sh csmith ${ROOT}/tests/diff/repros/o2_miscompile_cs36.c
  => [-O0] OK checksum=60778b385a61ec8f  [-O1] OK same  [-O2] BUG cm=7bd3ebc8643161 oracle=60778b385a61ec8f
The dual-oracle harness lives in ${ROOT}/tests/diff/ (diff_one.sh = one program -> verdict OK/BUG/ICE/QUARANTINE; run.sh = batch; bisect.sh = auto-reduce). It boots the x86_64 VM (user cm@127.0.0.1, key id_cm, port 2322) and runs cm ELFs there; gcc/clang oracles run host-native in defined-behavior mode (-fwrapv -fno-strict-aliasing). More repros under tests/diff/work/repros/ (the FULL cs_*_seed*.c files are oracle-confirmed; some .min reductions over-reduced into UB — distrust those).

CULPRIT ALREADY NARROWED (src/opt/cm_pipeline.c, cm_opt_build_pipeline): -O1 = {mem2reg,sccp,instcombine,simplifycfg,dce,cse} is CORRECT. **-O2 adds {inline, gvn, licm} + repeat rounds** over -O1 (cse is in both). So the bug is in inline/gvn/licm or a repeat interaction — OR in the -O2 UB ASSUMPTION set (cm_opt_default_assumptions turns on the "cheap low-surprise" group at O2; if cm is exploiting real program UB the oracles compute benignly, that is a QUARANTINE not a bug — RULE THIS OUT by checking whether disabling the O2 assumptions while keeping the O2 passes still reproduces; if assumptions-off + passes-on still BUGs, it is a transform bug). There is NO per-pass -f disable flag; bisect by editing the SEQ(...) pass lists in cm_opt_build_pipeline (temporarily) to add -O2's passes one at a time onto the -O1 pipeline and find the single pass that flips OK->BUG.

MILESTONE HARD RULE: a miscompiling optimization is ROOT-CAUSED and **REVERTED, not patched** — UNLESS you can produce a provably-correct fix that the FULL harness confirms clean. Default to revert (disable the pass at the levels it is wrong, or back it out) if the correct fix is not obviously right.

BUILD: ./build (host clang). 'rm -rf out && ./build' before measuring. Warning-clean. NOTE: codegen gate false-fails unless out/ir_serial_roundtrip built first.
HYGIENE: timeouts on EVERY cmcc/VM/fuzz command; stop the VMs after a batch (sh /Users/forrest/cm-vm/stop-vm.sh {x86_64,aarch64}).
ABSOLUTE RAM RULE: EVERY cmcc call on generator/fuzz input sets CM_ARENA_MAX_MB=1500 + a timeout wrapper. Never run cmcc uncapped on csmith/yarpgen output.
HARD RULES: DO NOT regress self-host (run_selfhost.sh -> BYTE-IDENTICAL) or the 4 gates or the torture ratchet (1468) or M8/M9/sanitizers/driver/unwinding. Determinism. After the fix, the dual-oracle harness must show 0 BUG across a batch at ALL -O levels.
`

phase('Bisect')
const bisect = await agent(`${COMMON}

PHASE 1 — BISECT TO ONE PASS. Reproduce the BUG on tests/diff/repros/o2_miscompile_cs36.c (diff_one.sh, verdict BUG at -O2, OK at -O0/-O1). Then, by editing cm_opt_build_pipeline in src/opt/cm_pipeline.c, start from the KNOWN-GOOD -O1 pipeline and add the -O2-only passes (inline, gvn, licm, and the repeat rounds) ONE AT A TIME (rebuild each time, re-run diff_one.sh) until the verdict flips OK->BUG. That single pass (or the first one that flips it) is the culprit. SEPARATELY rule out the UB-assumption hypothesis: build -O2 with its passes but the -O0 assumption set (temporarily force cm_opt_default_assumptions to none for O2) and re-test — if it still BUGs, it is a transform bug (not UB exploitation); if it goes OK, the bug is an over-aggressive assumption (also a real bug to fix/revert). REVERT all your temporary pipeline edits before returning (leave the tree as you found it — this phase only DIAGNOSES). Report the exact culprit pass + whether it is a transform bug or an assumption bug.
Return JSON: culprit_pass, is_transform_or_assumption, evidence (the OK->BUG flip table), o1_confirmed_good, tree_restored, notes.`,
  { label: 'bisect', phase: 'Bisect', schema: {
    type: 'object', required: ['culprit_pass', 'is_transform_or_assumption', 'evidence', 'o1_confirmed_good', 'tree_restored', 'notes'],
    properties: { culprit_pass: { type: 'string' }, is_transform_or_assumption: { type: 'string' }, evidence: { type: 'string' },
      o1_confirmed_good: { type: 'boolean' }, tree_restored: { type: 'boolean' }, notes: { type: 'string' } } } })
log(`Bisect: culprit=${bisect ? bisect.culprit_pass : '?'} kind=${bisect ? bisect.is_transform_or_assumption : '?'}`)

phase('Minimize')
const min = await agent(`${COMMON}

Bisect result: ${bisect ? JSON.stringify(bisect) : '?'}.
PHASE 2 — MINIMIZE + PINPOINT. Produce a SMALL standalone deterministic C repro (NO csmith.h, NO undefined behavior — must be a program whose result is well-defined and where gcc==clang) that the culprit pass (${bisect ? bisect.culprit_pass : 'the bisected pass'}) miscompiles at -O2 but is correct at -O1. Use bisect.sh / C-Reduce if available, else hand-reduce, ALWAYS keeping a defined-behavior program (re-confirm gcc==clang and cm-O1==oracle at each step). Then read the culprit pass source (src/opt/cm_${'<pass>'}.c) and the minimal repro's before/after CMIR (--dump-cmir, and compare the pass's output) to PINPOINT the exact wrong transform — the specific rewrite/condition that is unsound (e.g. LICM hoisting a load past an aliasing store / a guarded op out of its guard; GVN coalescing values that aren't equal across a loop back-edge; inline mis-wiring a return/phi). Quote the offending logic.
Return JSON: minimal_repro (the C source), repro_is_defined_behavior, wrong_transform (precise description), pass_source_location, oracle_confirms, notes.`,
  { label: 'minimize', phase: 'Minimize', schema: {
    type: 'object', required: ['minimal_repro', 'repro_is_defined_behavior', 'wrong_transform', 'pass_source_location', 'oracle_confirms', 'notes'],
    properties: { minimal_repro: { type: 'string' }, repro_is_defined_behavior: { type: 'boolean' }, wrong_transform: { type: 'string' },
      pass_source_location: { type: 'string' }, oracle_confirms: { type: 'boolean' }, notes: { type: 'string' } } } })
log(`Minimize: dbz=${min ? min.repro_is_defined_behavior : '?'} where=${min ? min.pass_source_location : '?'}`)

phase('FixRevert')
const fix = await agent(`${COMMON}

Bisect: ${bisect ? JSON.stringify(bisect) : '?'} ; Minimize: ${min ? JSON.stringify(min) : '?'}.
PHASE 3 — FIX-OR-REVERT + VERIFY. Per the milestone rule, REVERT the miscompiling transform (back out the unsound pass, or disable it at the -O levels where it is wrong, or remove just the unsound condition) — UNLESS you have a PROVABLY CORRECT fix that the full harness confirms. Default to the safe revert if unsure; a correct compiler beats a fast one. Then VERIFY exhaustively: (1) the minimal repro AND tests/diff/repros/o2_miscompile_cs36.c now give verdict OK at ALL -O levels; (2) run a dual-oracle BATCH (run.sh: as many csmith + yarpgen as time allows, all -O levels) and report the BUG count — must be 0 value-miscompiles (note any remaining hangs/ICEs separately); (3) self-host run_selfhost.sh BYTE-IDENTICAL; (4) the 4 gates; (5) torture ratchet OK>=1468, 0 miscompiles; (6) determinism. Add a regression: wire tests/diff/repros/o2_miscompile_cs36.c (+ your minimal repro) into a gate that fails on any BUG verdict. If you REVERTED a pass, note the code-quality cost (it is acceptable — correctness first; the pass can be re-implemented correctly in a later phase). Stop VMs after. rm -rf out && ./build clean first.
Return JSON: action (reverted|fixed), what_changed, files_changed, repro_now_ok, batch_bug_count, remaining_hangs_ices, regression_added, selfhost_byte_identical, gates_green, torture_floor, summary.`,
  { label: 'fix-revert', phase: 'FixRevert', schema: {
    type: 'object', required: ['action', 'what_changed', 'files_changed', 'repro_now_ok', 'batch_bug_count', 'remaining_hangs_ices', 'regression_added', 'selfhost_byte_identical', 'gates_green', 'torture_floor', 'summary'],
    properties: { action: { type: 'string' }, what_changed: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } }, repro_now_ok: { type: 'boolean' },
      batch_bug_count: { type: 'string' }, remaining_hangs_ices: { type: 'string' }, regression_added: { type: 'boolean' }, selfhost_byte_identical: { type: 'boolean' },
      gates_green: { type: 'boolean' }, torture_floor: { type: 'string' }, summary: { type: 'string' } } } })

return { bisect, min, fix }
