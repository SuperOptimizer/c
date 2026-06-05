export const meta = {
  name: 'cm-m18-o1-alias',
  description: 'Conventional-tier O1 (the keystone): upgrade cm\'s v1 alias oracle to a real flow-insensitive points-to + refined TBAA + field-sensitivity, behind the existing cm_alias_query surface; then RE-ENABLE LICM load-hoisting safely behind the improved oracle (reverting the conservative "never hoist loads" from the -O2 miscompile fix). Gated by the dual-oracle harness; self-host byte-identical. Worktree-isolated.',
  phases: [
    { title: 'AliasUpgrade', detail: 'replace the v1 alias oracle (distinct-alloca + coarse pointer-identity TBAA) in src/opt/cm_analysis.c with a real points-to (Andersen- or Steensgaard-style or demand-driven) + proper TBAA type-hierarchy + struct field-sensitivity + escape/no-capture, behind the unchanged cm_alias_query surface; dual-oracle clean, self-host byte-identical' },
    { title: 'ReenableLICM', detail: 'with a real per-site alias gate available, re-enable LICM hoisting of loads (back out cm_licm.c\'s "CM_OP_LOAD -> not movable") guarded on "no may-alias store in the loop" via the new oracle; prove the o2_miscompile_cs36 repro STAYS correct and loads now hoist where safe' },
    { title: 'Verify', detail: 'dual-oracle (csmith+yarpgen all -O levels) 0 new miscompiles incl. the LICM repros; self-host BYTE-IDENTICAL; 4 gates; torture MISCOMPILE=0; measure the alias precision + LICM-hoist wins' },
  ],
}

const ROOT = '/Users/forrest/c'

const COMMON = `
You are implementing the **O1 alias & dependence milestone** (the keystone of the optimization plan) for the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — never regress). YOU WORK IN AN ISOLATED GIT WORKTREE (your own repo copy) so you don't collide with sibling workflows; build/test entirely within it.

WHY THIS IS THE KEYSTONE (docs/PLAN-optimization-dominance.md, O1 + the lit appendix): most high-value optimizations are gated on PROVING memory doesn't alias. cm's current alias oracle is a weak v1 (src/opt/cm_analysis.c, CM_AN_ALIAS, ~lines 455+): distinct-alloca + no-escape + coarse pointer-IDENTITY TBAA (same access type => MAY, different => NO under CM_UB_STRICT_ALIASING), everything else conservative MAY. Because it's weak, **LICM's load-hoisting was DISABLED** this session (cm_licm.c: CM_OP_LOAD returns false from is_pure_movable — see lines ~82/139 and the comment referencing tests/diff/repros/o2_miscompile_cs36.c) after a real -O2 miscompile where a load was hoisted past an aliasing store. A real oracle re-enables that (and memory GVN, store-to-load forwarding, vectorization legality later) SAFELY.

KEY DESIGN FACTS:
- The query surface cm_alias_query is FIXED and consumers don't change — the comment in cm_analysis.c says "A precise oracle can replace cm_alias_query without touching consumers." So upgrade the IMPLEMENTATION behind it.
- Lit (verified, in the plan appendix): demand-driven CFL-reachability (Zheng-Rugina POPL'08) answered 96% of SPEC2000 queries at 0.52ms, 37x faster than points-to-set intersection, and fits query-based passes. Andersen (inclusion-based, more precise) and Steensgaard (unification, near-linear, less precise) are the classic whole-program options. CHOOSE what fits cm's per-function SSA + the query surface; demand-driven or a function-local Andersen with escape analysis is a reasonable v1. Add a REAL TBAA type hierarchy (not pointer-identity) honoring C's char-aliases-everything rule, and struct FIELD sensitivity (distinct fields of the same object don't alias).
- CORRECTNESS IS PARAMOUNT: an alias oracle that wrongly says NO-ALIAS miscompiles everything downstream. Every NO-ALIAS answer must be provably sound. When unsure, answer MAY. The dual-oracle harness (tests/diff/) is the gate — and re-enabling LICM loads is the canary (o2_miscompile_cs36 must STAY correct).

BUILD: ./build (host clang) in your worktree, warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). Build out/ir_serial_roundtrip (./build test/ir_serial_roundtrip) or codegen gate false-fails.
HYGIENE: timeouts on every cmcc/VM cmd; CM_ARENA_MAX_MB=1500 on fuzz input. The VM (x86_64, cm@127.0.0.1 key id_cm port 2322) is SHARED with sibling workflows — keep VM use short and serialized; if contended, rely on self-host byte-identity (idle-VM, when you can get it) + the host-side dual-oracle oracle agreement as primary signals and note contention. Stop VMs after a batch.
HARD RULES: self-host BYTE-IDENTICAL; 4 gates green; torture MISCOMPILE=0 (the OK-count is VM-flaky per project memory — MISCOMPILE=0 is the signal); determinism. A more-precise oracle that introduces ANY miscompile is REVERTED to the safe answer, not patched. Every flagged miscompile must be checked against the pristine baseline (rebuild without your change) to confirm it's new vs pre-existing (known pre-existing: cs_5, the o2_miscompile family at -O2, 970217-1 at -O0).
`

phase('AliasUpgrade')
const alias = await agent(`${COMMON}

PHASE 1 — UPGRADE THE ALIAS ORACLE. Replace the v1 oracle implementation behind cm_alias_query in src/opt/cm_analysis.c with a real one: (a) a points-to analysis (demand-driven CFL-reachability, or function-local Andersen with a proper escape/no-capture analysis — your call, justify it) that tracks what each pointer SSA value may point to through GEP/phi/select/load/store/call; (b) a REAL TBAA type hierarchy honoring char-aliases-everything (not the current pointer-identity hack); (c) struct FIELD-sensitivity (accesses to distinct fields/offsets of the same base don't alias). Keep the cm_alias_query signature + the CM_AN_ALIAS analysis registration unchanged so consumers (gvn, licm, cse, dce) get more-precise answers transparently. Soundness first: every NO-ALIAS must be provable; default MAY. Build warning-clean; the CMIR verifier and all consumers must still accept results. VERIFY: dual-oracle batch (csmith+yarpgen, all -O levels) shows 0 NEW miscompiles (check any flag vs pristine baseline); self-host BYTE-IDENTICAL; measure precision gain (e.g. count NO-ALIAS answers on a sample vs the old oracle, or GVN/DCE removing more).
Return JSON: approach (points-to algo chosen + why), files_changed, tbaa_real, field_sensitive, new_miscompiles (vs baseline), selfhost_byte_identical, precision_gain, notes.`,
  { label: 'alias-upgrade', phase: 'AliasUpgrade', schema: {
    type: 'object', required: ['approach', 'files_changed', 'tbaa_real', 'field_sensitive', 'new_miscompiles', 'selfhost_byte_identical', 'precision_gain', 'notes'],
    properties: { approach: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } }, tbaa_real: { type: 'boolean' }, field_sensitive: { type: 'boolean' },
      new_miscompiles: { type: 'string' }, selfhost_byte_identical: { type: 'boolean' }, precision_gain: { type: 'string' }, notes: { type: 'string' } } } })
log(`Alias: approach=${alias ? alias.approach : '?'} new_miscompiles=${alias ? alias.new_miscompiles : '?'} selfhost=${alias ? alias.selfhost_byte_identical : '?'}`)

phase('ReenableLICM')
const licm = await agent(`${COMMON}

Alias upgrade status: ${alias ? JSON.stringify(alias) : '?'}.
PHASE 2 — RE-ENABLE LICM LOAD HOISTING (safely, behind the new oracle). The -O2 miscompile fix made cm_licm.c treat CM_OP_LOAD as non-movable (never hoist loads). Now that a real alias oracle exists, re-enable hoisting a loop-invariant LOAD but GUARD it: hoist a load out of a loop ONLY IF the new oracle proves NO store anywhere in the loop may-alias the loaded location (and the usual loop-invariant-address + safe-to-speculate conditions). Use the alias query per-site; when the oracle says MAY (or can't prove), do NOT hoist (stay safe). THE CANARY: tests/diff/repros/o2_miscompile_cs36.c and tests/diff/repros/licm_load_hoist_alias.c MUST stay correct at ALL -O levels (they were the original miscompile — the loop has an aliasing store, so the oracle must say MAY and the load must NOT hoist there). ALSO verify loads DO hoist where provably safe (a load from a never-written location / non-aliased object). VERIFY: both repros correct all -O levels; dual-oracle batch 0 new miscompiles; self-host byte-identical.
Return JSON: licm_loads_reenabled, alias_gated, canary_repros_still_correct, loads_hoist_where_safe, new_miscompiles, selfhost_byte_identical, files_changed, notes.`,
  { label: 'reenable-licm', phase: 'ReenableLICM', schema: {
    type: 'object', required: ['licm_loads_reenabled', 'alias_gated', 'canary_repros_still_correct', 'loads_hoist_where_safe', 'new_miscompiles', 'selfhost_byte_identical', 'files_changed', 'notes'],
    properties: { licm_loads_reenabled: { type: 'boolean' }, alias_gated: { type: 'boolean' }, canary_repros_still_correct: { type: 'boolean' }, loads_hoist_where_safe: { type: 'boolean' },
      new_miscompiles: { type: 'string' }, selfhost_byte_identical: { type: 'boolean' }, files_changed: { type: 'array', items: { type: 'string' } }, notes: { type: 'string' } } } })
log(`LICM: reenabled=${licm ? licm.licm_loads_reenabled : '?'} canary_ok=${licm ? licm.canary_repros_still_correct : '?'}`)

phase('Verify')
const verify = await agent(`${COMMON}

Alias: ${alias ? JSON.stringify(alias) : '?'} ; LICM: ${licm ? JSON.stringify(licm) : '?'}.
PHASE 3 — VERIFY O1. Full gate on the combined change (better oracle + re-enabled guarded LICM loads): (1) self-host run_selfhost.sh BYTE-IDENTICAL (idle VM if obtainable); (2) 4 gates (cpp 20 / sema 28 / parse 20 / codegen 64); (3) a LARGE dual-oracle batch (csmith+yarpgen, all -O levels) = 0 NEW miscompiles (every flag checked vs pristine baseline; the canary LICM repros correct); (4) torture MISCOMPILE=0; (5) determinism (byte-identical recompile). Measure: alias precision gain + how many loops now legally hoist a load + any code-size/speed delta (use tests/bench if present). If ANY new miscompile cannot be eliminated by tightening the oracle to MAY, REVERT the offending precision and report. Report whether O1 is integration-ready (this worktree's diff is clean to land on main). Stop VMs after.
Return JSON: selfhost_byte_identical, gates, dual_oracle_new_miscompiles, torture_miscompiles, canary_ok, precision_and_licm_wins, integration_ready, diff_summary, notes.`,
  { label: 'verify', phase: 'Verify', schema: {
    type: 'object', required: ['selfhost_byte_identical', 'gates', 'dual_oracle_new_miscompiles', 'torture_miscompiles', 'canary_ok', 'precision_and_licm_wins', 'integration_ready', 'diff_summary', 'notes'],
    properties: { selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, dual_oracle_new_miscompiles: { type: 'string' }, torture_miscompiles: { type: 'string' },
      canary_ok: { type: 'boolean' }, precision_and_licm_wins: { type: 'string' }, integration_ready: { type: 'boolean' }, diff_summary: { type: 'string' }, notes: { type: 'string' } } } })

return { alias, licm, verify }
