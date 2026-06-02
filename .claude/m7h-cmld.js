export const meta = {
  name: 'cm-m7h-cmld-gotpcrelx',
  description: 'Fix the cmld linker bug (silent GOTPCRELX mis-relaxation) that makes self-built tools crash, then complete the 3-stage bootstrap to stage2==stage3 byte-identical (self-host)',
  phases: [
    { title: 'FixCmld', detail: 'fix cmld apply_reloc GOTPCREL[X] relaxation / GOT handling so a self-linked cmcc runs (host-side repro, no VM-gdb needed)' },
    { title: 'Bootstrap', detail: 'run stage1->stage2->stage3 in the VM; prove stage2==stage3 byte-identical' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'

const COMMON = `
You are fixing the LAST self-host blocker for the **cm** C toolchain (pure C23), working dir ${ROOT}: a LINKER (cmld) bug. cmcc self-compiles 102/102 (verified). The 3-stage bootstrap's stage2 crashes because the self-linked cmcc segfaults.

ROOT CAUSE — DECISIVELY ISOLATED (do NOT re-investigate from scratch; it is cmld, NOT cmcc, NOT cmlibc): A host-side bisection built all 102 toolchain TUs with BOTH cmcc and clang. Results: all-cmcc objects + cmld -> CRASH (exit 139); all-CLANG objects + cmld -> CRASH (same correct objects); all-clang objects + lld -> WORKS (exit 0). So CMLD produces a broken executable from CORRECT objects. The crash is a global-variable access through a mis-resolved GOT: fault is 'movq (%rax),%r10' with rax = (call-result)+8, i.e. a garbage pointer from a global accessed via R_X86_64_REX_GOTPCRELX. The toolchain objects contain 148 GOTPCRELX relocations.

THE SUSPECT CODE: src/ld/cmld_link.c apply_reloc(), the GOTPCREL[X] relaxation around lines 326-360. It rewrites MOV(opcode 0x8B)->LEA(0x8D) and writes disp=S+A-P, but ONLY recognizes opcode 0x8B; ANY OTHER GOTPCRELX-decorated opcode (e.g. 0x3B cmp, 0x03 add, 0x8B with different ModRM, test, etc., and the CALL 0xFF/2 form which it currently ld_err's on) either errors or falls through and writes S+A-P WITHOUT rewriting the instruction — leaving a GOT-load instruction reading from a non-GOT address => garbage. Also our own cmreadelf can't parse cmld's output (-S/-l show nothing) while it parses lld's fine, and lld emits .got/.data.rel.ro/.tbss that cmld may not — so cmld's GOT/segment handling may be deeper-broken than just the relax opcode set.

THE FIX (choose the correct one): Either (a) handle ALL relaxable GOTPCREL[X] opcodes correctly (the x86-64 psABI defines the legal relaxations: MOV m->LEA; and for non-relaxable forms or CALL/JMP *foo@GOTPCREL build a real GOT slot), OR (b) the robust general fix — actually BUILD A .got section: for every GOTPCREL[X] reloc, allocate a GOT slot holding the symbol's final address S, and resolve the reloc as a GOT-relative load (GOT_slot_addr + A - P) WITHOUT rewriting the instruction. (b) is correct for all opcodes and matches what lld does. Whichever you pick, the result must be byte-runnable. Verify cmld's emitted ELF is well-formed (cmreadelf -S/-l/-h must parse it like lld's).

FAST HOST REPRODUCTION (already set up — use it, it needs NO VM-gdb):
  bash /tmp/bisect/build_both.sh           # rebuilds /tmp/bisect/{cmcc_o,clang_o}/*.o (102 each) + crt + cmlibc
  bash /tmp/bisect/linktest.sh /tmp/bisect/all.list    # links all-CLANG objs with cmld, runs in VM on trivial.c -> RESULT: CRASH/OK
  (linktest.sh with an empty list = all-cmcc; it prints RESULT: OK when cmld is fixed.)
Iterate: edit cmld, rebuild it ('cd ${ROOT} && rm -rf out && ./build'), re-run linktest.sh -> want RESULT: OK. Then also confirm an all-CMCC-objects link runs (the real bootstrap config).

HARD RULES: pure C23, warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). Do NOT regress the 4 gates (cpp 20/20, sema 28/28, parse 20/20 [./out/parse_conformance out/cmparse tests/parse], codegen 27/27 both arches) or binutils-conformance — verify on a CLEAN rebuild (rm -rf out && ./build). Determinism matters (stage2==stage3). The host shell is ZSH (no word-split of unquoted vars) — pass flags explicitly or use bash scripts. VM exec: ${VM} <x86_64|aarch64> <elf>; retry infra codes 124/125/139.
`

phase('FixCmld')
const fix = await agent(`${COMMON}

PHASE 1 — FIX CMLD. Use the host reproduction (/tmp/bisect/linktest.sh) to iterate. Root-cause precisely (which GOTPCRELX opcode/form is mis-relaxed, and/or whether cmld needs a real .got + correct segment/section emission), implement the correct fix, and drive linktest.sh to RESULT: OK for BOTH all-clang and all-cmcc object sets. Confirm the cmld-emitted binary is well-formed (cmreadelf parses it). Add a focused regression: a small program using several globals (forcing GOTPCRELX) linked by cmld must run correctly in the VM. Keep the 4 gates + binutils-conformance green on a clean rebuild.
Return JSON: root_cause, fix_approach, files_changed, linktest_clang_ok, linktest_cmcc_ok, cmld_elf_wellformed, gates.`,
  { label: 'fix-cmld', phase: 'FixCmld', schema: {
    type: 'object', required: ['root_cause', 'fix_approach', 'files_changed', 'linktest_clang_ok', 'linktest_cmcc_ok', 'cmld_elf_wellformed', 'gates'],
    properties: { root_cause: { type: 'string' }, fix_approach: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } },
      linktest_clang_ok: { type: 'boolean' }, linktest_cmcc_ok: { type: 'boolean' }, cmld_elf_wellformed: { type: 'boolean' }, gates: { type: 'string' } } } })
log(`FixCmld: clang_ok=${fix && fix.linktest_clang_ok} cmcc_ok=${fix && fix.linktest_cmcc_ok}`)

phase('Bootstrap')
const boot = await agent(`${COMMON}

cmld fix status: ${fix ? JSON.stringify(fix) : 'unknown — if linktest not OK, finish fixing cmld first'}.
PHASE 2 — COMPLETE THE 3-STAGE BOOTSTRAP (self-host gate). With cmld fixed, run tests/bootstrap/run_selfhost.sh end to end:
- stage1: stage0 cmcc -c every TU -> Linux ELF; stage0 cmld links cmcc1/cmas1/cmld1/cmar1 (now they should RUN in the VM without crashing).
- stage2 (in VM): cmcc1 -> cmcc2/cmas2/cmld2/cmar2. Any TU that crashes/miscompiles = another self-host bug; root-cause + fix (loop as needed).
- stage3 (in VM): cmcc2 -> cmcc3/...
- THE GATE: sha256/cmp every stage2 object vs stage3 + each tool binary. BYTE-IDENTICAL => SELF-HOST ACHIEVED. Any diff = nondeterminism: root-cause (hash-order to output, uninit padding, address/time/path leakage, unsorted tables, SOURCE_DATE_EPOCH) + fix, re-run.
Report honestly. Keep the 4 gates green (clean rebuild).
Return JSON: stage1_runs_in_vm, stage2_built, stage3_built, stage2_eq_stage3, artifacts_compared, diffs_and_fixes, self_host_achieved, gates_green, summary.`,
  { label: 'bootstrap', phase: 'Bootstrap', schema: {
    type: 'object', required: ['stage1_runs_in_vm', 'stage2_built', 'stage3_built', 'stage2_eq_stage3', 'artifacts_compared', 'diffs_and_fixes', 'self_host_achieved', 'gates_green', 'summary'],
    properties: { stage1_runs_in_vm: { type: 'boolean' }, stage2_built: { type: 'boolean' }, stage3_built: { type: 'boolean' },
      stage2_eq_stage3: { type: 'boolean' }, artifacts_compared: { type: 'number' }, diffs_and_fixes: { type: 'string' },
      self_host_achieved: { type: 'boolean' }, gates_green: { type: 'boolean' }, summary: { type: 'string' } } } })

return { fix, boot }
