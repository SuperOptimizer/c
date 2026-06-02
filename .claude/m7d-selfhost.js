export const meta = {
  name: 'cm-m7d-selfhost-close',
  description: 'Close M7 self-host: fix the cpp include-resolution bug (89 files), then codegen gaps (string-lit, short-circuit, ternary, sizeof, float, x86 aggregate ABI) to 102/102, then 3-stage in-VM bootstrap stage2==stage3',
  phases: [
    { title: 'IncludeBug', detail: 'root-cause + fix the "file not found" at EOF that appears when -Isrc/cpp is on the path (blocks 89/102 files)' },
    { title: 'Codegen', detail: 'lower string literals, short-circuit && ||, ternary ?:, sizeof/alignof, float-through-memory + float-literal decode' },
    { title: 'x86Aggregate', detail: 'x86-64 SysV by-value aggregate CALL/RET (eightbyte/SSE/sret/byval) — currently a guarded hard-error' },
    { title: 'CloseGaps', detail: 'iterate remaining self-compile failures to 102/102' },
    { title: 'Bootstrap', detail: 'stage0 host-cross -> stage1 Linux-ELF tools -> stage2/3 in-VM; assert stage2==stage3 byte-identical' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'
const INC = '-Isrc/support -Isrc/diag -Isrc/cpp -Isrc/parse -Isrc/sema -Isrc/ir -Isrc/codegen -Isrc/object -Isrc/as -Isrc/ld -Isrc/ar -Isrc/binutils -Isrc/opt'
const SYS = `-isystem ${SRX}/gcc-include -isystem ${SRX}/include`

const COMMON = `
You are CLOSING M7 self-host of the **cm** C toolchain (pure C23), working dir ${ROOT}. GATE: cmcc compiles cmcc; 3-stage chain with stage2==stage3 byte-identical.

STATE (HEAD 9d097cd, all VERIFIED CLEAN): M0-M6 + typedef/tag-interning + aggregate-ABI(layout+CMIR+arm64) committed. Gates GREEN (verify with CLEAN rebuilds — ./build does NOT track header deps, so 'rm -f out/*.o' before ./build after ANY .h edit): cpp-torture 20/20 (./out/cpp_torture out/cmcpp tests/cpp); sema 28/28 (./out/sema_conformance out/cmcc tests/sema); parse 20/20 (./out/parse_conformance out/cmparse tests/parse — arg1 is cmparse NOT cmcc); codegen 26/26 both arches (sh tests/codegen/run_codegen_conformance.sh). Build warning-clean under clang -std=c23 -pedantic-errors -Wall -Wextra. DO NOT REGRESS.

MEASURE self-compile (count of src/*.c compiling -c to object, x86_64) — ALWAYS include -isystem or every file spuriously fails on <stdint.h>:
  ok=0; for f in $(find src -name '*.c'); do ./out/cmcc -c -O0 -target x86_64-linux ${INC} ${SYS} -o /tmp/o.o "$f" 2>/dev/null && ok=$((ok+1)); done; echo "$ok/102"
Full first-error histogram: replace the body with: e=$(./out/cmcc -c -O0 -target x86_64-linux ${INC} ${SYS} -o /tmp/o.o "$f" 2>&1 | grep -m1 'error:'); echo "$e" ; then sort|uniq -c|sort -rn.

DIFFERENTIAL bar for codegen: compile+link+run each test with cmcc (our tools only: cmcc full driver, or cmcc -c + cmld -static + cmas crt0) on BOTH arches via ${VM} <x86_64|aarch64>, AND with clang as the foreign oracle; exit codes (and stdout) MUST match. clang NEVER on the cm path. Retry VM infra codes 124/125/139 (flake != miscompile). Determinism is load-bearing (stage2==stage3 tests it): no hash-order iteration to output, no uninit padding in objects.
`

phase('IncludeBug')
const inc = await agent(`${COMMON}

PHASE 1 — THE INCLUDE-RESOLUTION BUG (blocks 89/102 files; the #1 self-host blocker). PRECISELY REPRODUCED (do not re-derive, root-cause + FIX):
  src/diag/cm_diag.c preprocesses CLEANLY with: ./out/cmcpp -Isrc/diag -Isrc/support ${SYS} src/diag/cm_diag.c
  but FAILS with 'fatal error: file not found' (mislocated at EOF, no filename shown) as soon as -Isrc/cpp is added to the path:
  ./out/cmcpp -Isrc/diag -Isrc/support -Isrc/cpp ${SYS} src/diag/cm_diag.c   -> 3x 'file not found' at line 161 (the closing brace).
  cm_diag.c includes only "cm_diag.h" (-> <stddef.h> <stdint.h> "cm_status.h" "cm_loc.h") and "cm_arena.h" (-> <stddef.h> <stdint.h>). A minimal 2-include file does NOT reproduce; the full cm_diag.c content does. The line markers show preprocessing reaches cm_diag.c:111 (past all includes) then dies at EOF. Adding an UNRELATED angle dir (src/cpp) changes include resolution for some header that IS found without it — strongly implies a bug in: (a) the angle/quote search order or slot accounting (cm_include.c cm__search), (b) the #include_next found_slot logic (cm_cppdrv.c cm_cppdrv_file.found_slot + cur_found_slot hook + cm_directive.c next_after computation — added recently), or (c) the once-guard / #pragma once interacting with a header reached via a different slot when more -I dirs precede it. The mislocation-at-EOF + missing filename suggests the failing #include's tokens/location are corrupted. INSTRUMENT cm__search / cm__do_include (temporary stderr trace of every resolve: name, angled, cur_dir, found_slot, result) to see the EXACT header that fails and why adding src/cpp changes it; then fix the root cause. Likely a header in src/cpp (cm_pptok.h/cm_lex.h/etc.) is being mis-selected for some angle include, or found_slot is wrong so #include_next mis-resumes.
After fixing, verify cm_diag.c AND all previously-failing files preprocess; RE-MEASURE self-compile; keep all 4 gates green (clean rebuild). Remove all instrumentation.
Return JSON: root_cause, fix, files_changed, sources_compiling, remaining_failure_classes, gates.`,
  { label: 'include-bug', phase: 'IncludeBug', schema: {
    type: 'object', required: ['root_cause', 'fix', 'files_changed', 'sources_compiling', 'remaining_failure_classes', 'gates'],
    properties: { root_cause: { type: 'string' }, fix: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } },
      sources_compiling: { type: 'number' }, remaining_failure_classes: { type: 'string' }, gates: { type: 'string' } } } })
log(`IncludeBug: ${inc ? inc.sources_compiling : 0}/102. root=${inc ? inc.root_cause : 'n/a'}`)

phase('Codegen')
const cg = await agent(`${COMMON}

Include bug fixed: ${inc ? inc.sources_compiling : '?'}/102 now compile. Classes: ${inc ? inc.remaining_failure_classes : ''}
PHASE 2 — CODEGEN LOWERING GAPS (the cmcc source uses all of these; lower correctly on BOTH arches, differential-verify each vs clang in-VM):
  - STRING LITERALS ('not yet lowered: string-lit'): emit a .rodata symbol with the bytes (NUL-terminated), reference its address. Dedup identical literals deterministically. char[] init from string literal too.
  - SHORT-CIRCUIT && and || ('not yet lowered: short-circuit'): lower to branches + a phi/result (0/1), no double-eval of the RHS, correct sequencing.
  - TERNARY ?: : branch to two values, phi the result; handle void arms and lvalue results.
  - sizeof / _Alignof ('not yet lowered: sizeof'/'alignof'): fold to the type's size/align constant (from cm_target_layout) — including sizeof on expressions (no eval of the operand) and on VLAs (runtime) if reached.
  - FLOAT-THROUGH-MEMORY + FLOAT-LITERAL (pre-existing, both backends): float/double load/store via a pointer/GEP currently uses integer MOV (wrong); sema never decodes the float literal value (e->u.lit.v.f64) so 'double d=40.0' yields 0.0. Wire FP loads/stores to XMM (x86) / FP regs (arm64) and decode float literals to their bit pattern. Differential-verify FP arithmetic + struct float members.
RE-MEASURE after each; differential-verify; clean rebuild; no gate regressions.
Return JSON: gaps_closed, files_changed, sources_compiling, differential_summary, remaining_failure_classes, gates.`,
  { label: 'codegen-gaps', phase: 'Codegen', schema: {
    type: 'object', required: ['gaps_closed', 'files_changed', 'sources_compiling', 'differential_summary', 'remaining_failure_classes', 'gates'],
    properties: { gaps_closed: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } },
      sources_compiling: { type: 'number' }, differential_summary: { type: 'string' }, remaining_failure_classes: { type: 'string' }, gates: { type: 'string' } } } })
log(`Codegen: ${cg ? cg.sources_compiling : 0}/102. ${cg ? cg.gaps_closed : ''}`)

phase('x86Aggregate')
const x86 = await agent(`${COMMON}

${cg ? cg.sources_compiling : '?'}/102 compile. PHASE 3 — x86-64 SysV by-value AGGREGATE ABI. Currently cm_x86_isel.c emits a guarded hard error 'x86-64 codegen not yet lowered: aggregate by-value' (so it never silently miscompiles). arm64 AAPCS already works (reference implementation in cm_arm64_isel.c). Implement the x86 path driving the EXISTING cm_target.c eightbyte classifier: ≤16B split into up to two eightbytes each INTEGER (rdi,rsi,rdx,rcx,r8,r9) or SSE (xmm0-7); >16B/MEMORY on the stack (byval copy); struct return ≤16B in rax:rdx / xmm0:xmm1 per class, >16B via hidden sret pointer in rdi (rax returns it). Remove the guard once correct. DIFFERENTIAL-verify on x86_64 via ${VM} with the same battery arm64 passed (small by-reg, large by-mem, mixed int+double split, struct return small/large, chained calls, struct-in-struct) — each matches clang's exit code. RE-MEASURE. Clean rebuild, gates green.
Return JSON: approach, files_changed, x86_differential, sources_compiling, gates.`,
  { label: 'x86-aggregate', phase: 'x86Aggregate', schema: {
    type: 'object', required: ['approach', 'files_changed', 'x86_differential', 'sources_compiling', 'gates'],
    properties: { approach: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } },
      x86_differential: { type: 'string' }, sources_compiling: { type: 'number' }, gates: { type: 'string' } } } })
log(`x86Aggregate: ${x86 ? x86.x86_differential : 'n/a'}; ${x86 ? x86.sources_compiling : 0}/102`)

phase('CloseGaps')
let round = 0, last = x86 ? x86.sources_compiling : 0, closed = x86
while (round < 6) {
  round++
  const r = await agent(`${COMMON}

PHASE 4 — CLOSE-GAPS round ${round}. ${last}/102 compile. Classes: ${closed ? (closed.remaining_failure_classes || closed.x86_differential) : '?'}
Re-measure, pick the most-blocking remaining class, fix at ROOT, re-measure. Whatever the cmcc source uses must work (more codegen forms, sema corners, cpp). Differential-verify risky codegen vs clang both arches. Clean rebuild; no gate regressions. Goal: 102/102.
Return JSON: class_fixed, files_changed, sources_compiling, remaining_failure_classes, notes.`,
    { label: `closegaps-r${round}`, phase: 'CloseGaps', schema: {
      type: 'object', required: ['class_fixed', 'files_changed', 'sources_compiling', 'remaining_failure_classes', 'notes'],
      properties: { class_fixed: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } },
        sources_compiling: { type: 'number' }, remaining_failure_classes: { type: 'string' }, notes: { type: 'string' } } } })
  if (!r) { log(`round ${round}: null, stopping`); break }
  closed = r
  log(`round ${round}: ${r.sources_compiling}/102 (was ${last}); fixed ${r.class_fixed}`)
  if (r.sources_compiling >= 102) { log('ALL 102 COMPILE!'); break }
  if (r.sources_compiling <= last && round >= 3) { log(`no progress (${r.sources_compiling}); stopping`); break }
  last = r.sources_compiling
}

phase('Bootstrap')
const bootstrap = await agent(`${COMMON}

PHASE 5 — 3-STAGE BOOTSTRAP. Self-compile: ${closed ? closed.sources_compiling : '?'}/102. If <102, close the rest first (re-measure, fix root cause — the bootstrap needs every TU to compile AND link). Then:
- stage1: HOST stage0 cmcc cross-compiles every toolchain .c to Linux ELF objects; stage0 cmld links Linux-ELF tool binaries (cmcc1, cmas1, cmld1, cmar1) — runnable in the VM.
- stage2: INSIDE the Alpine VM (use its /usr/include musl + gcc-freestanding -isystem; sources copied in or shared), cmcc1 compiles+links -> cmcc2 (+ cmas2/cmld2/cmar2). stage3: cmcc2 -> cmcc3.
- THE GATE: stage2 vs stage3 BYTE-IDENTICAL — cmp/sha256 every emitted object AND each final tool binary in-VM. Any diff = nondeterminism: find+fix the root cause (hash-order, uninit padding, path/time/addr leakage; SOURCE_DATE_EPOCH + sorted tables must hold everywhere).
- Re-pass vertical-42 + codegen-conformance BY the stage2 toolchain, both arches.
Build the harness (tests/bootstrap/ + build.c integration). Report HONESTLY how far it got (stage1/2/3 built? stage2==stage3?) and the exact blocker if not closed.
Return JSON: stage1_built, stage2_built, stage3_built, stage2_eq_stage3, nondeterminism_found, gates_repassed, remaining_blocker, summary.`,
  { label: 'bootstrap', phase: 'Bootstrap', schema: {
    type: 'object', required: ['stage1_built', 'stage2_built', 'stage3_built', 'stage2_eq_stage3', 'nondeterminism_found', 'gates_repassed', 'remaining_blocker', 'summary'],
    properties: { stage1_built: { type: 'boolean' }, stage2_built: { type: 'boolean' }, stage3_built: { type: 'boolean' },
      stage2_eq_stage3: { type: 'boolean' }, nondeterminism_found: { type: 'string' }, gates_repassed: { type: 'string' },
      remaining_blocker: { type: 'string' }, summary: { type: 'string' } } } })

return { include: inc, codegen: cg, x86, closeGaps: closed, bootstrap }
