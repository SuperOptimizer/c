export const meta = {
  name: 'cm-m7e-include-then-selfhost',
  description: 'Fix the order-dependent preprocessor include-resolution bug (blocks ~89 self-host files), then re-measure and close remaining codegen gaps to 102/102, then 3-stage in-VM bootstrap',
  phases: [
    { title: 'IncludeBug', detail: 'root-cause + fix the order-dependent "file not found at EOF" in cm_include.c search-path slot accounting / found_slot' },
    { title: 'CloseGaps', detail: 'with the front-door unblocked, fix the now-revealed codegen/sema failure classes to 102/102' },
    { title: 'Bootstrap', detail: 'stage0 host-cross -> stage1 Linux-ELF tools -> stage2/3 in-VM; assert stage2==stage3 byte-identical' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'
const INC = '-Isrc/support -Isrc/diag -Isrc/cpp -Isrc/parse -Isrc/sema -Isrc/ir -Isrc/codegen -Isrc/object -Isrc/as -Isrc/ld -Isrc/ar -Isrc/binutils -Isrc/opt'
const SYS = `-isystem ${SRX}/gcc-include -isystem ${SRX}/include`

const COMMON = `
You are closing M7 self-host of the **cm** C toolchain (pure C23), working dir ${ROOT}. GATE: cmcc compiles cmcc; 3-stage chain stage2==stage3 byte-identical.

CRITICAL MEASUREMENT RULE: ./build does NOT track header deps. ALWAYS 'rm -rf out && ./build' before measuring anything. Prior workflows repeatedly reported FALSE self-compile numbers (claimed 90/102 when a clean build gave 10/102) because they measured stale binaries. An independently-verified clean-build measure is the ONLY truth. Measure self-compile (x86_64) as:
  rm -rf out && ./build >/dev/null 2>&1; ok=0; for f in $(find src -name '*.c'); do ./out/cmcc -c -O0 -target x86_64-linux ${INC} ${SYS} -o /tmp/o.o "$f" 2>/dev/null && ok=$((ok+1)); done; echo "$ok/102"
ALWAYS pass -isystem (both dirs, unquoted) or every file spuriously fails on <stdint.h>.

STATE (HEAD ~2eb6ff1, gates verified green): M0-M6 + typedef/tag/aggregate-ABI + a large batch of codegen lowering (string-lit, short-circuit &&/||, ternary, sizeof, compound-lit, designated-init, indirect call, x86-64 SysV aggregate by-value) are committed and differentially verified. Gates: cpp-torture 20/20 (./out/cpp_torture out/cmcpp tests/cpp), sema 28/28 (./out/sema_conformance out/cmcc tests/sema), parse 20/20 (./out/parse_conformance out/cmparse tests/parse — arg1 is cmparse), codegen 26/26 both arches (sh tests/codegen/run_codegen_conformance.sh). Build warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). DO NOT REGRESS. Differential bar: cmcc-built ELF run in ${VM} <x86_64|aarch64> must match clang exit codes; clang never on the cm path; retry VM infra codes 124/125/139.
`

phase('IncludeBug')
const inc = await agent(`${COMMON}

PHASE 1 — THE ORDER-DEPENDENT INCLUDE BUG (verified, blocks ~89/102 files; THE dominant blocker). Do NOT re-derive or re-misdiagnose — it is NOT a stale build and NOT memory corruption (ASan-clean). It is a LOGIC bug in search-path slot accounting.

EXACT REPRODUCTION (clean build first):
  rm -rf out && ./build
  ./out/cmcpp ${INC} ${SYS} src/ir/cm_ir.c        -> FAILS: "fatal error: file not found" mislocated at src/ir/cm_ir.c:409 (the closing brace / EOF), no filename shown. cm_ir.c only includes "cm_ir.h" (-> stdbool/stddef/stdint + "cm_apfloat.h" "cm_apint.h" "cm_arena.h" "cm_loc.h") and <string.h>.
  ./out/cmcpp -Isrc/ir -Isrc/support -Isrc/diag ${SYS} src/ir/cm_ir.c   -> WORKS (exit 0) when -Isrc/ir is FIRST.
  ./out/cmcpp -Isrc/support -Isrc/diag -Isrc/ir ... (src/ir later in the list) -> FAILS.
So resolution outcome depends on the POSITION of a dir in the -I list. No duplicate header basenames exist. The mislocation-at-EOF + missing filename means the failing #include's location/tokens are corrupted, OR a deeper #include is being given a wrong start-slot so it cannot find a header it should.

LIKELY ROOT CAUSE AREA: src/cpp/cm_include.c cm__search (the search-path slot iteration + the quote-vs-angle class handling), and the found_slot / #include_next next_after_slot logic in src/cpp/cm_directive.c + src/cpp/cm_cppdrv.c (cm_cppdrv_file.found_slot + cur_found_slot hook). A header found at slot N may be recording the wrong found_slot, so a SUBSEQUENT plain #include (or a once-guarded re-include reached via a different slot) computes a wrong search start and misses. The interaction with #pragma once / include guards + slot is the key.

METHOD: INSTRUMENT cm__search and cm__do_include with a temporary stderr trace of EVERY resolve {name, angled, cur_dir, next_after_slot, chosen slot, result, path}, run the failing cm_ir.c case, and read the trace to find the EXACT header that fails and the wrong slot/index. Fix the root cause (likely an off-by-one or class-boundary error in slot numbering, or found_slot being set to a flattened-index that doesn't match the next_after_slot space). Then verify cm_ir.c AND a clean-build full self-compile measure (expect a large jump from 10/102). Remove ALL instrumentation. Keep all 4 gates green on a CLEAN rebuild.
Return JSON: root_cause, fix, files_changed, sources_compiling, remaining_failure_classes, gates.`,
  { label: 'include-bug', phase: 'IncludeBug', schema: {
    type: 'object', required: ['root_cause', 'fix', 'files_changed', 'sources_compiling', 'remaining_failure_classes', 'gates'],
    properties: { root_cause: { type: 'string' }, fix: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } },
      sources_compiling: { type: 'number' }, remaining_failure_classes: { type: 'string' }, gates: { type: 'string' } } } })
log(`IncludeBug: clean self-compile ${inc ? inc.sources_compiling : 0}/102. root=${inc ? inc.root_cause : 'n/a'}`)

phase('CloseGaps')
let round = 0, last = inc ? inc.sources_compiling : 0, closed = inc
while (round < 7) {
  round++
  const r = await agent(`${COMMON}

PHASE 2 — CLOSE-GAPS round ${round}. Clean-build self-compile: ${last}/102. Classes: ${closed ? closed.remaining_failure_classes : '?'}
Re-measure (CLEAN rebuild!), pick the most-blocking remaining failure class, fix at ROOT (codegen lowering forms, sema type-compat, cpp corners — whatever cm's own source uses), re-measure. Differential-verify risky codegen vs clang on both arches. No gate regressions. Goal: 102/102.
Return JSON: class_fixed, files_changed, sources_compiling, remaining_failure_classes, notes.`,
    { label: `closegaps-r${round}`, phase: 'CloseGaps', schema: {
      type: 'object', required: ['class_fixed', 'files_changed', 'sources_compiling', 'remaining_failure_classes', 'notes'],
      properties: { class_fixed: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } },
        sources_compiling: { type: 'number' }, remaining_failure_classes: { type: 'string' }, notes: { type: 'string' } } } })
  if (!r) { log(`round ${round}: null, stopping`); break }
  closed = r
  log(`round ${round}: ${r.sources_compiling}/102 (was ${last}); fixed ${r.class_fixed}`)
  if (r.sources_compiling >= 102) { log('ALL 102 COMPILE (clean build)!'); break }
  if (r.sources_compiling <= last && round >= 3) { log(`no progress (${r.sources_compiling}); stopping`); break }
  last = r.sources_compiling
}

phase('Bootstrap')
const bootstrap = await agent(`${COMMON}

PHASE 3 — 3-STAGE BOOTSTRAP. Clean-build self-compile: ${closed ? closed.sources_compiling : '?'}/102. If <102, close the rest first (re-measure, fix root cause; the bootstrap needs every TU to compile AND link). Then:
- stage1: HOST stage0 cmcc cross-compiles every toolchain .c to Linux ELF objects; stage0 cmld links Linux-ELF tool binaries (cmcc1, cmas1, cmld1, cmar1) — runnable in the VM.
- stage2: INSIDE the Alpine VM (its /usr/include musl + gcc-freestanding -isystem; sources copied in/shared), cmcc1 compiles+links -> cmcc2 (+cmas2/cmld2/cmar2). stage3: cmcc2 -> cmcc3.
- THE GATE: stage2 vs stage3 BYTE-IDENTICAL — cmp/sha256 every object AND each tool binary in-VM. Any diff = nondeterminism: find+fix root cause (hash-order, uninit padding, path/time/addr leakage; SOURCE_DATE_EPOCH + sorted tables must hold).
- Re-pass vertical-42 + codegen-conformance BY the stage2 toolchain, both arches.
Build the harness (tests/bootstrap/ + build.c). Report HONESTLY how far it got and the exact blocker if not closed. Remember: verify with CLEAN rebuilds, never stale.
Return JSON: stage1_built, stage2_built, stage3_built, stage2_eq_stage3, nondeterminism_found, gates_repassed, remaining_blocker, summary.`,
  { label: 'bootstrap', phase: 'Bootstrap', schema: {
    type: 'object', required: ['stage1_built', 'stage2_built', 'stage3_built', 'stage2_eq_stage3', 'nondeterminism_found', 'gates_repassed', 'remaining_blocker', 'summary'],
    properties: { stage1_built: { type: 'boolean' }, stage2_built: { type: 'boolean' }, stage3_built: { type: 'boolean' },
      stage2_eq_stage3: { type: 'boolean' }, nondeterminism_found: { type: 'string' }, gates_repassed: { type: 'string' },
      remaining_blocker: { type: 'string' }, summary: { type: 'string' } } } })

return { include: inc, closeGaps: closed, bootstrap }
