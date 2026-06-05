export const meta = {
  name: 'cm-m16b-integrate-opt-passes',
  description: 'Serially integrate the 6 harness-verified new optimization passes (peephole, reassociate, jumpthread, tailcall, memidiom, ifconvert) from their isolated worktrees into the main tree, resolving the shared-file (cm_pipeline.c/cm_passes.h/build.c) edits consistently, then verify the COMBINED result: self-host BYTE-IDENTICAL on an idle VM, 4 gates, torture floor 1468, dual-oracle clean. Drop LSR.',
  phases: [
    { title: 'Integrate', detail: 'copy the 6 new pass .c files + apply each pass\'s registration edits to the 3 shared files (cm_passes.h declarations, cm_pipeline.c FUNC_PASS+k_all_passes+SEQ, build.c OPT_*_in/out + link lists) + peephole\'s separate codegen-seam edits; build warning-clean' },
    { title: 'Verify', detail: 'COMBINED self-host stage2==stage3 BYTE-IDENTICAL (idle VM, the gate the parallel agents could NOT confirm), 4 gates, torture 1468/0-miscompiles, a dual-oracle batch 0 NEW miscompiles; revert any pass that breaks the combined build/self-host' },
  ],
}

const ROOT = '/Users/forrest/c'
const WT = `${ROOT}/.claude/worktrees`
const RUN = 'wf_654af533-ace'

const COMMON = `
You are integrating new optimization passes into the **cm** C toolchain (pure C23), working dir ${ROOT}, on branch design-baseline (HEAD has the dual-oracle harness + LICM fix + deep-nesting fix). cm is SELF-HOSTING (run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — the gate that MUST hold).

CONTEXT: a parallel fan-out (m16) developed 7 new opt passes, each in its own git worktree under ${WT}/${RUN}-{1..7}, each verified IN ISOLATION against the dual-oracle harness with 0 attributable miscompiles. The worktree->pass map:
  -1 = peephole (src/opt/cm_peephole.c)   [+ codegen-seam edits, see below]
  -2 = reassociate (src/opt/cm_reassociate.c)
  -3 = jumpthread (src/opt/cm_jumpthread.c)
  -4 = tailcall (src/opt/cm_tailcall.c)
  -5 = LSR  -- DROP, do NOT integrate (regressed size under linear-scan regalloc; revisit after O5 graph-coloring regalloc)
  -6 = memidiom (src/opt/cm_memidiom.c)   [v1 recognizer, applies no mutation yet — safe no-op]
  -7 = ifconvert (src/opt/cm_ifconvert.c)

THE INTEGRATION PROBLEM: each pass's worktree edits the SAME three shared files — src/opt/cm_passes.h (a one-line declaration), src/opt/cm_pipeline.c (FUNC_PASS descriptor + add to k_all_passes[] + SEQ into the O2/O3/Os pipelines at the pass's chosen point), and build.c (an OPT_<name>_in/out pair + a compile ARGV + a target-table entry + out/cm_<name>.o appended to the THREE cmcc link lists CMCC_in, CMCC_argv, CMLD_LTO_OBJ). Applied naively these 6 worktree diffs CONFLICT on those three files. So integrate by: (1) copy each ready pass's NEW .c file(s) into ${ROOT}/src/opt/ ; (2) for the 3 shared files, apply ALL SIX passes' registration edits CONSISTENTLY by hand (read each worktree's diff of that shared file with \`cd ${WT}/${RUN}-N && git diff <file>\`, then merge all six into the one main-tree copy — they are additive and independent, just at overlapping line regions). PEEPHOLE IS SPECIAL: it is NOT a cm_func pipeline pass; it edits src/codegen/cm_mir.h (prototype), src/codegen/cm_objemit.c + src/codegen/cm_x86_emit.c (call cm_peephole_run after cm_regalloc_run), and src/codegen/cm_x86_isel.c (set mv->is_move=true on the return-value move) — apply those from worktree -1's diff; its build.c entry still follows the OPT_*_in/out pattern. Preserve each pass's chosen SEQ position and -O-level gating exactly (e.g. tailcall is O2/O3 only not Os/Oz; reassociate goes after instcombine before gvn; jumpthread after simplifycfg).

ORDERING / SAFETY: integrate INCREMENTALLY — add passes, build, and if the combined build or a gate fails, bisect which pass and either fix the integration or DROP that one pass (report which). A pass that is individually correct can still interact; the COMBINED self-host byte-identity is the real gate and was NOT confirmable in the parallel run (shared VM was contended) — you MUST confirm it now on an idle VM.

BUILD: ./build (host clang). 'rm -rf out && ./build' before measuring. Warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). Build out/ir_serial_roundtrip too (./build test/ir_serial_roundtrip) or the codegen gate false-fails.
HYGIENE: timeouts on every cmcc/VM command; CM_ARENA_MAX_MB=1500 on fuzz input. The VM (x86_64, user cm@127.0.0.1 key id_cm port 2322) is now IDLE and yours alone — boot via sh /Users/forrest/cm-vm/boot-vm.sh x86_64, confirm ssh before heavy use, stop it when done. If self-host hits the VM boot race (ssh connection refused on first try), pre-boot + wait for ssh then re-run run_selfhost.sh.
HARD RULES: the COMBINED tree must keep self-host BYTE-IDENTICAL, 4 gates green, torture floor 1468 with 0 miscompiles, determinism. Drop (don't patch) any pass that breaks these in combination. The new passes only run at O2/O3/Os and the bootstrap compiles at -O0, so self-host SHOULD stay byte-identical — but CONFIRM it live, do not assume.
`

phase('Integrate')
const integ = await agent(`${COMMON}

PHASE 1 — INTEGRATE THE 6 PASSES. Copy the 6 ready pass .c files into src/opt/ (peephole, reassociate, jumpthread, tailcall, memidiom, ifconvert; NOT lsr). Merge all six passes' edits to the 3 shared files (cm_passes.h, cm_pipeline.c, build.c) consistently, and apply peephole's codegen-seam edits (cm_mir.h, cm_objemit.c, cm_x86_emit.c, cm_x86_isel.c) from worktree -1. Read each worktree's per-file diff to get the exact edits. Then 'rm -rf out && ./build' + './build test/ir_serial_roundtrip' — must be warning-clean. Confirm all 6 passes are registered and SEQ'd at their intended points (grep the pipeline) and that cmcc links all 6 new objects. If the combined build fails, bisect + fix or drop the offending pass.
Return JSON: passes_integrated (list), build_clean, all_registered, lsr_excluded, files_touched, dropped_in_integration (list+why), notes.`,
  { label: 'integrate', phase: 'Integrate', schema: {
    type: 'object', required: ['passes_integrated', 'build_clean', 'all_registered', 'lsr_excluded', 'files_touched', 'dropped_in_integration', 'notes'],
    properties: { passes_integrated: { type: 'array', items: { type: 'string' } }, build_clean: { type: 'boolean' }, all_registered: { type: 'boolean' }, lsr_excluded: { type: 'boolean' },
      files_touched: { type: 'array', items: { type: 'string' } }, dropped_in_integration: { type: 'array', items: { type: 'string' } }, notes: { type: 'string' } } } })
log(`Integrate: ${integ ? integ.passes_integrated.length : '?'} passes, build_clean=${integ ? integ.build_clean : '?'} dropped=${integ ? JSON.stringify(integ.dropped_in_integration) : '?'}`)

phase('Verify')
const verify = await agent(`${COMMON}

Integration status: ${integ ? JSON.stringify(integ) : '?'}.
PHASE 2 — VERIFY THE COMBINED TREE (idle VM). This is the gate the parallel run could not confirm. (1) SELF-HOST: pre-boot the idle x86_64 VM, confirm ssh, run tests/bootstrap/run_selfhost.sh -> must print "BYTE-IDENTICAL: stage2 == stage3". (2) 4 GATES: cpp_torture ./out/cmcpp tests/cpp (20), sema_conformance ./out/cmcc tests/sema (28), parse_conformance ./out/cmparse tests/parse (20), sh tests/codegen/run_codegen_conformance.sh (64 OK — needs out/ir_serial_roundtrip built). (3) TORTURE: sh tests/torture/run.sh on the idle VM -> OK >= 1468, MISCOMPILE=0 (the count is VM-flaky per project memory; if it dips with high LINKFAIL/CRASH, re-run once on a freshly rebooted VM — what matters is MISCOMPILE=0 and OK>=1468 on a clean run). (4) DUAL-ORACLE: a quick csmith batch through tests/diff at -O0/-O2/-O3 -> 0 NEW miscompiles beyond the documented pre-existing ones (cs_5, o2_miscompile family, 970217-class). If self-host is NOT byte-identical, bisect which pass perturbs the bootstrap and DROP it (these passes run only at O2+ and the bootstrap is -O0, so byte-identity should hold; if it doesn't, something leaked — investigate or drop). Report final numbers. Stop the VM when done.
Return JSON: selfhost_byte_identical, gates (cpp/sema/parse/codegen), torture_ok_count, torture_miscompiles, dual_oracle_new_miscompiles, any_pass_dropped_in_verify (list), combined_ready_to_commit, notes.`,
  { label: 'verify', phase: 'Verify', schema: {
    type: 'object', required: ['selfhost_byte_identical', 'gates', 'torture_ok_count', 'torture_miscompiles', 'dual_oracle_new_miscompiles', 'any_pass_dropped_in_verify', 'combined_ready_to_commit', 'notes'],
    properties: { selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, torture_ok_count: { type: 'string' }, torture_miscompiles: { type: 'string' },
      dual_oracle_new_miscompiles: { type: 'string' }, any_pass_dropped_in_verify: { type: 'array', items: { type: 'string' } }, combined_ready_to_commit: { type: 'boolean' }, notes: { type: 'string' } } } })

return { integ, verify }
