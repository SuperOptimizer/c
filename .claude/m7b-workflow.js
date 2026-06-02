export const meta = {
  name: 'cm-m7b-selfhost-codegen',
  description: 'M7 cont: tag-interning (sema) + aggregate struct/union by-value ABI lowering (codegen) + remaining gaps so cmcc self-compiles, then 3-stage in-VM bootstrap stage2==stage3',
  phases: [
    { title: 'TagIntern', detail: 'global (kind,tag) interning in cm_type_ctx so all refs to struct/union/enum X share one canonical node; completion adopts it' },
    { title: 'Aggregate', detail: 'SysV + AAPCS struct/union by-value param/return/local lowering (classification, sret, byval) in codegen' },
    { title: 'CloseGaps', detail: 'iterate remaining self-compile failure classes (non-local refs, switch, inc/dec, cpp macro-arg) until 102/102 compile' },
    { title: 'Bootstrap', detail: 'stage0 host-cross -> stage1 Linux-ELF tools -> stage2/3 in-VM; assert stage2==stage3 byte-identical' },
    { title: 'Review', detail: 'adversarial: ABI correctness vs clang (differential), nondeterminism breaking stage2==stage3, no gate regressions' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'
const SRA = '/Users/forrest/cm-vm/sysroot-aarch64'
const INC = '-Isrc/support -Isrc/diag -Isrc/cpp -Isrc/parse -Isrc/sema -Isrc/ir -Isrc/codegen -Isrc/object -Isrc/as -Isrc/ld -Isrc/ar -Isrc/binutils -Isrc/opt'
const SYSX = `-isystem ${SRX}/gcc-include -isystem ${SRX}/include`
const MEASURE = `for f in $(find src -name '*.c' | sort); do ./out/cmcc -c -O0 -target x86_64-linux ${INC} ${SYSX} -o /tmp/o.o "$f" 2>/tmp/e.txt && echo "OK $f" || echo "FAIL $f :: $(grep -m1 'error:' /tmp/e.txt | sed -E 's#^[^ ]+:[0-9]+:[0-9]+: ##')"; done | grep -c '^OK'`

const COMMON = `
You are continuing M7 (SELF-HOST) of the **cm** C toolchain, pure C23. Working dir: ${ROOT}.
GATE: cmcc compiles cmcc; 3-stage chain with stage2==stage3 byte-identical.

STATE (HEAD 5ad8cc4, ALL VERIFIED CLEAN this session): M0-M6 + the typedef-resolution fix are committed. Gates GREEN: build warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra); cpp-torture 20/20 (./out/cpp_torture out/cmcpp tests/cpp); sema-conformance 28/28 (./out/sema_conformance out/cmcc tests/sema); parse-conformance 20/20 (RUN AS: ./out/parse_conformance out/cmparse tests/parse — arg1 MUST be cmparse not cmcc); codegen-conformance 26/26 exec both arches (sh tests/codegen/run_codegen_conformance.sh). DO NOT REGRESS ANY OF THESE.
BUILD GOTCHA: ./build does NOT track header deps. After editing ANY .h (cm_type.h, cm_sema.h, ...), run 'rm -f out/*.o' before ./build or you measure a stale binary (this caused a false gate report last run — VERIFY with clean rebuilds).

SYSROOTS (real musl + gcc-freestanding, pulled from the Alpine VMs): ${SRX} and ${SRA} (subdirs include/=musl, gcc-include/=freestanding). Measure self-compile (count of src/*.c compiling -c to object on x86_64):
  ${MEASURE}
For the full failure histogram, drop the trailing 'grep -c' and pipe through: | sed -E 's/^OK.*//; s/.* :: //' | sort | uniq -c | sort -rn.

THE REMAINING BLOCKERS (precisely diagnosed — FIX at root, do not re-derive; current self-compile = 0/102, all crashes eliminated, failures are now genuine sema/codegen gaps):
1. TAG INTERNING (~20 files: "conflicting types for redeclaration", "no member named", "comparison of distinct pointer types", "incompatible type passing argument/assigning"). ROOT: struct/union/enum TAGS are not globally interned — the single-pass parser mints a fresh cm_type node per 'struct X' occurrence, so two references to the same tag are distinct nodes and cm_type_same/cm_type_canonical (src/sema/cm_type_rules.c) treat them as different types. A prior attempt pinned t->canonical to the incomplete shape before completion (stale-canonical bug) — avoid that. FIX: a (kind, tag-strid) interning table at file scope in cm_type_ctx; every reference to a tag resolves to the ONE canonical node; a completing definition fills THAT node's body in place (so earlier incomplete refs see the members). Anonymous/untagged records stay per-occurrence (compared structurally). Keep deterministic (no hash-order iteration reaching output).
2. AGGREGATE ABI LOWERING (~39 files: "not yet lowered: aggregate (struct/union) type"). struct/union passed/returned/stored BY VALUE. Implement per-target (cm_target_desc / cm_lower / cm_*_isel+emit): SysV x86-64 (eightbyte classification INTEGER/SSE/MEMORY, ≤16B in regs else by memory; returns >16B via hidden sret pointer in rdi) and AAPCS arm64 (≤16B in x0-x7/v0-v7 per HFA/composite rules, else byref; large returns via x8 sret). Struct copies, field access on by-value aggregates, and aggregate locals must lower. This is THE milestone-level blocker. Verify correctness DIFFERENTIALLY against clang (compile the same struct-passing program with clang -> run, and with cmcc -> run via ${VM}; exit codes must match) on BOTH arches.
3. Codegen residue: "reference to non-local object" (static/global symbol refs, ~11 files), switch lowering, unary ++/-- ("not yet lowered: unary operator").
4. CPP: "unterminated argument list invoking macro" (~6 files) — a function-like macro invocation whose args span constructs the arg-collector mishandles.

EXECUTION: ${VM} <x86_64|aarch64> <static-elf> exits with the binary's code (60s timeout; retry on infra codes 124/125/139 — a VM flake is not a miscompile). Build cm objects with OUR tools only (cmcc -c / cmcc -S|cmas, link cmld -static with a cmas-assembled crt0); clang only as a foreign DIFFERENTIAL reference, never on the cm path.

HARD RULES: pure C23, ZERO warnings, cm_*/CM_*. Determinism is load-bearing (stage2==stage3 tests it). Fix ROOT causes; NEVER silently miscompile. Re-verify every gate with a CLEAN rebuild before claiming green.
`

phase('TagIntern')
const tag = await agent(`${COMMON}

PHASE 1 — TAG INTERNING. Implement blocker #1 exactly as described: a (kind, tag-strid) interning table at file scope in cm_type_ctx; all references to a tag share one canonical node; completing definitions fill that node in place; anonymous records stay structural; avoid the stale-canonical pin. Verify these repros type+compile (-c) correctly:
  struct S; struct S *p;  struct S { int x; };  int f(struct S *q){ return q->x; }   // forward ref then completion
  two TUs / two headers each 'typedef struct T T;' then use T->field             // distinct incomplete nodes unify
Then RE-MEASURE self-compile (count + histogram) with a CLEAN rebuild (rm out/*.o). Confirm all four committed gates still green (clean rebuild). Report.
Return JSON: approach, files_changed, repros_pass, sources_compiling, remaining_failure_classes, gates.`,
  { label: 'tag-intern', phase: 'TagIntern', schema: {
    type: 'object', required: ['approach', 'files_changed', 'repros_pass', 'sources_compiling', 'remaining_failure_classes', 'gates'],
    properties: { approach: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } },
      repros_pass: { type: 'boolean' }, sources_compiling: { type: 'number' },
      remaining_failure_classes: { type: 'string' }, gates: { type: 'string' } },
  }})
log(`TagIntern: ${tag ? tag.sources_compiling : 0}/102. gates=${tag ? tag.gates : 'n/a'}`)

phase('Aggregate')
const agg = await agent(`${COMMON}

PHASE 1 done (tag interning): ${tag ? tag.sources_compiling : '?'}/102 compile. ${tag ? tag.remaining_failure_classes : ''}

PHASE 2 — AGGREGATE BY-VALUE ABI LOWERING (blocker #2, the dominant one). Implement SysV x86-64 + AAPCS arm64 struct/union by-value param/return/local lowering as described (classification, sret, byval, field access, copies). Lower correctly on BOTH targets. VERIFY DIFFERENTIALLY against clang: write a battery of struct-passing programs (small ≤16B by-reg, large >16B by-memory, mixed int/float fields, nested, struct return, struct local + field mutation), compile each with clang AND with cmcc, link+run both, assert identical exit codes on x86_64 AND aarch64 via ${VM}. Then RE-MEASURE self-compile (clean rebuild). Do not regress gates.
Return JSON: approach, files_changed, differential_results (per-arch pass/fail summary), sources_compiling, remaining_failure_classes, gates.`,
  { label: 'aggregate-abi', phase: 'Aggregate', schema: {
    type: 'object', required: ['approach', 'files_changed', 'differential_results', 'sources_compiling', 'remaining_failure_classes', 'gates'],
    properties: { approach: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } },
      differential_results: { type: 'string' }, sources_compiling: { type: 'number' },
      remaining_failure_classes: { type: 'string' }, gates: { type: 'string' } },
  }})
log(`Aggregate: ${agg ? agg.sources_compiling : 0}/102. diff=${agg ? agg.differential_results : 'n/a'}`)

phase('CloseGaps')
let round = 0, last = agg ? agg.sources_compiling : 0, closed = agg
while (round < 6) {
  round++
  const r = await agent(`${COMMON}

PHASE 3 — CLOSE-GAPS round ${round}. Prior: ${last}/102 compile. Classes: ${closed ? closed.remaining_failure_classes : '?'}
Re-measure, pick the most-blocking remaining class, fix at ROOT (non-local/global refs, switch, unary ++/--, cpp macro-arg collection, residual sema), re-measure. Differential-verify risky codegen against clang on both arches. Clean rebuild before measuring; no gate regressions.
Return JSON: class_fixed, files_changed, sources_compiling, remaining_failure_classes, notes.`,
    { label: `closegaps-r${round}`, phase: 'CloseGaps', schema: {
      type: 'object', required: ['class_fixed', 'files_changed', 'sources_compiling', 'remaining_failure_classes', 'notes'],
      properties: { class_fixed: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } },
        sources_compiling: { type: 'number' }, remaining_failure_classes: { type: 'string' }, notes: { type: 'string' } },
    }})
  if (!r) { log(`round ${round}: null, stopping`); break }
  closed = r
  log(`round ${round}: ${r.sources_compiling}/102 (was ${last}); fixed ${r.class_fixed}`)
  if (r.sources_compiling >= 102) { log('ALL 102 compile!'); break }
  if (r.sources_compiling <= last && round >= 3) { log(`no progress (${r.sources_compiling}); stopping`); break }
  last = r.sources_compiling
}

phase('Bootstrap')
const bootstrap = await agent(`${COMMON}

PHASE 4 — 3-STAGE BOOTSTRAP. Self-compile now: ${closed ? closed.sources_compiling : '?'}/102. If <102, close the rest first (re-measure, fix root cause). Then:
- stage1: HOST stage0 cmcc cross-compiles every toolchain .c to Linux ELF objects; stage0 cmld links Linux-ELF tool binaries (cmcc1,cmas1,cmld1,cmar1) — runnable in the VM.
- stage2: inside the Alpine VM (use its /usr/include musl + gcc-freestanding -isystem), cmcc1 compiles+links -> cmcc2 etc.  stage3: cmcc2 -> cmcc3.
- THE GATE: stage2 vs stage3 BYTE-IDENTICAL (cmp/sha256 every object + tool binary in-VM). Any diff = nondeterminism: find+fix the root cause (hash-order, uninit padding, path/time/addr leakage; SOURCE_DATE_EPOCH + sorted tables hold).
- Re-pass vertical-42 + codegen-conformance BY the stage2 toolchain, both arches.
Build the harness (tests/bootstrap/ + build.c integration). Report honestly how far it got.
Return JSON: stage1_built, stage2_built, stage3_built, stage2_eq_stage3, nondeterminism_found, gates_repassed, remaining_blocker, summary.`,
  { label: 'bootstrap', phase: 'Bootstrap', schema: {
    type: 'object', required: ['stage1_built', 'stage2_built', 'stage3_built', 'stage2_eq_stage3', 'nondeterminism_found', 'gates_repassed', 'remaining_blocker', 'summary'],
    properties: { stage1_built: { type: 'boolean' }, stage2_built: { type: 'boolean' }, stage3_built: { type: 'boolean' },
      stage2_eq_stage3: { type: 'boolean' }, nondeterminism_found: { type: 'string' }, gates_repassed: { type: 'string' },
      remaining_blocker: { type: 'string' }, summary: { type: 'string' } },
  }})

phase('Review')
const review = await agent(`${COMMON}

PHASE 5 — ADVERSARIAL REVIEW. Bootstrap: ${JSON.stringify(bootstrap)}
If stage2==stage3 achieved: hunt residual nondeterminism (hash-map iteration to output, uninit padding in objects, getpid/time/addr/path leakage, qsort/strcoll); re-run the full bootstrap yourself; confirm stage2==stage3 byte-identical; confirm gates re-pass under the self-hosted toolchain both arches; DIFFERENTIAL-check aggregate ABI vs clang once more.
If NOT achieved: triage the blocker, fix, re-run, report where it stands.
Verify with CLEAN rebuilds: ./build 0 warnings; cpp-torture 20/20, sema 28/28, parse 20/20 (cmparse!), codegen 26 both arches; no new global mutable state.
Return JSON: verdict, stage2_eq_stage3_confirmed, findings, fixed, gates_green, summary.`,
  { label: 'review', phase: 'Review', schema: {
    type: 'object', required: ['verdict', 'stage2_eq_stage3_confirmed', 'findings', 'fixed', 'gates_green', 'summary'],
    properties: { verdict: { type: 'string', enum: ['self-host-achieved', 'partial-progress', 'blocked'] },
      stage2_eq_stage3_confirmed: { type: 'boolean' },
      findings: { type: 'array', items: { type: 'object', properties: { issue: { type: 'string' }, severity: { type: 'string' }, status: { type: 'string' } } } },
      fixed: { type: 'array', items: { type: 'string' } }, gates_green: { type: 'boolean' }, summary: { type: 'string' } },
  }})

return { tagIntern: tag, aggregate: agg, closeGaps: closed, bootstrap, review }
