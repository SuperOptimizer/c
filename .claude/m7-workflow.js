export const meta = {
  name: 'cm-m7-selfhost',
  description: 'M7 self-host: fix typedef-name resolution + remaining frontend/codegen gaps so cmcc compiles its own source, then 3-stage bootstrap stage2==stage3 in-VM',
  phases: [
    { title: 'TypedefFix', detail: 'fill CM_TYPE_TYPEDEF.aliased in sema (the dominant self-host blocker) + re-measure' },
    { title: 'CloseGaps', detail: 'iterate: compile all toolchain sources with cmcc against the musl sysroot, fix each remaining failure class' },
    { title: 'Bootstrap', detail: 'stage0->1->2->3 INSIDE the Alpine VM; prove stage2==stage3 byte-identical' },
    { title: 'Review', detail: 'adversarial: nondeterminism that breaks stage2==stage3, latent UB/order/path leakage; no regressions' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
// musl + gcc-freestanding headers pulled out of the x86_64 Alpine VM (the real
// libc the toolchain targets). aarch64 sysroot may need pulling the same way.
const SR = '/Users/forrest/cm-vm/sysroot-x86_64'
const INC = '-Isrc/support -Isrc/diag -Isrc/cpp -Isrc/parse -Isrc/sema -Isrc/ir -Isrc/codegen -Isrc/object -Isrc/as -Isrc/ld -Isrc/ar -Isrc/binutils -Isrc/opt'
const SYS = `-isystem ${SR}/gcc-include -isystem ${SR}/include`
const MEASURE = `for f in $(find src -name '*.c' | sort); do ./out/cmcc -c -O0 -target x86_64-linux ${INC} ${SYS} -o /tmp/o.o "$f" 2>/tmp/e.txt && echo "OK $f" || echo "FAIL $f :: $(grep -m1 'error:' /tmp/e.txt | sed -E 's#^[^ ]+:[0-9]+:[0-9]+: ##')"; done | sort | uniq -c`

const COMMON = `
You are implementing M7 (SELF-HOST) of the **cm** C toolchain in pure C23. Working dir: ${ROOT}.
Spec: docs/12-roadmap.md M7 gate; docs/11 §8 (3-stage bootstrap); docs/04 §7-8 (types/typedefs).

GOAL (docs/12 M7 ★★ SELF-HOST GATE ★★): cmcc compiles cmcc. The 3-stage chain:
  stage0 = toolchain built by host clang (./build output today)
  stage1 = built by stage0 cmcc ;  stage2 = built by stage1 ;  stage3 = built by stage2
  ASSERT stage2 == stage3 byte-identical  <- THE GATE (determinism made executable)

CURRENT STATE (measured + partially fixed this session):
- M0-M6 DONE+COMMITTED. Toolchain: out/cmcc (cpp+parse+sema+lower+opt+integrated-emit), out/cmcpp, out/cmas, out/cmld, out/cmar, out/cm{nm,readelf,objdump,...}. Build: ./build (host clang for stage0). Exec: ${VM} <x86_64|aarch64> <static-elf> (60s timeout; retry on infra codes 124/125/139 — a VM flake is not a miscompile).
- KEYSTONE ALREADY FIXED + COMMITTED (commit 5df06cc): (1) quote-form #include searches the including file's dir first; (2) #include_next no longer infinitely recurses (it now resumes after the slot the current file was found in — cm_cppdrv_file.found_slot + the cur_found_slot hook). cmcc now PREPROCESSES its own sources cleanly against the musl sysroot.
- SYSROOT: real musl + gcc-freestanding headers were pulled from the x86_64 Alpine VM to ${SR} (subdirs: include/ = musl, gcc-include/ = freestanding stdarg/stddef/stdint/etc). USE THESE to measure self-compile on the host. The aarch64 VM needs musl-dev+gcc installed and its sysroot pulled the same way for the aarch64 path (doas apk add --no-cache musl-dev gcc; then tar /usr/include and gcc -print-file-name=include).

THE DOMINANT REMAINING BLOCKER (diagnosed precisely — do NOT re-derive, FIX it):
  TYPEDEF-NAME RESOLUTION. The parser, being single-pass, creates every typedef-name type node as cm_type_typedef(name, /*aliased=*/nullptr) (src/parse/cm_parse_decl.c ~lines 259,269). It records the AST correctly (cmparse --dump-ast shows 'func(typedef-name myint)'). BUT sema NEVER fills u.typedef_.aliased — grep confirms 'aliased =' appears ONLY in the parser. So cm_type_desugar (src/sema/cm_type_rules.c:20) hits 'if (!next) break;' and returns the unresolved typedef node, which downstream type queries treat as a pointer. RESULT: every typedef-named parameter / local / field mis-types. Minimal repro that MUST work after the fix:
    typedef int myint;            int g(myint s){ return s==0; }          // currently: "comparison between pointer and integer"
    typedef struct S{int x;} S;   int g(S s){ return s.x; }               // currently: "'.' base operand is not a struct or union"
    typedef enum E:int{A=0} E;    int g(E s){ switch(s){case A:return 1;} return 0; }
  THE FIX (sema side): add a recursive sema_resolve_type(cm_sema*, cm_type*) that, for a CM_TYPE_TYPEDEF node, looks up the typedef symbol by name (cm_sema_lookup(s, CM_NS_ORDINARY, name) — the sym has is_typedef=true and sym->type = the aliased type) and sets u.typedef_.aliased to it; recurse through pointer/array/function(params+ret)/atomic/struct-member/enum-underlying so NESTED typedef uses resolve too. Also resolve struct/union/enum tag references and typeof if those are likewise left unresolved. Call it at every point a declarator type enters sema: check_typedef, check_object_or_func (the 'ty = decl->u.decl.decl_type ...' lines), parameter types in the prototype, and struct/union field types. Idempotent + cached (don't re-resolve or loop on recursive typedefs). Keep it deterministic. This single fix should flip parse-conformance typedef_yes/knr and a large fraction of the 102 self-compiles.

HARD RULES: pure C23, clang -std=c23 -pedantic-errors -Wall -Wextra ZERO warnings on the toolchain build (./build). cm_*/CM_*. DETERMINISM is now LOAD-BEARING and TESTED by stage2==stage3 — no hash-order iteration reaching output, no uninitialized padding in objects, no path/timestamp/address leakage. Fix ROOT causes, never silently miscompile. Do NOT regress committed gates: cpp-torture 20/20, sema-conformance 28/28 (./out/cpp_torture out/cmcpp tests/cpp ; ./out/sema_conformance out/cmcc tests/sema), codegen-conformance both arches, csmith, binutils-conformance. NOTE: parse-conformance currently 6/20 fail at HEAD (typedef_yes, knr, exprs, designated_init, computed_goto, nested_func) — the typedef ones should turn GREEN with your fix; investigate the dump!=golden ones (real gap vs stale golden) and fix or re-bless with justification.

MEASURE self-compile any time with (from ${ROOT}):
  ${MEASURE}
`

// ---------------------------------------------------------------------------
phase('TypedefFix')
const tf = await agent(`${COMMON}

PHASE 1 — TYPEDEF-NAME RESOLUTION. Implement the sema-side fix described above (sema_resolve_type filling CM_TYPE_TYPEDEF.aliased via cm_sema_lookup, recursing through all compound type forms, wired at every declarator-type entry point). Verify the three minimal repros above type correctly AND lower/compile (-c) to an object. Then RE-MEASURE the 102 self-compiles and report the new count + the remaining failure-class histogram. Build ./build warning-clean. Confirm cpp-torture 20/20 and sema-conformance 28/28 still pass, and report parse-conformance (typedef_yes/knr should now pass).
Return JSON: approach, files_changed, repros_pass (bool), sources_compiling (count of ~102), remaining_failure_classes, gates (cpp/sema/parse status).`,
  { label: 'typedef-fix', phase: 'TypedefFix', schema: {
    type: 'object', required: ['approach', 'files_changed', 'repros_pass', 'sources_compiling', 'remaining_failure_classes', 'gates'],
    properties: {
      approach: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } },
      repros_pass: { type: 'boolean' }, sources_compiling: { type: 'number' },
      remaining_failure_classes: { type: 'string' }, gates: { type: 'string' },
    },
  }})
log(`TypedefFix: ${tf ? tf.sources_compiling : 0}/102 compile. repros_pass=${tf && tf.repros_pass}. Remaining: ${tf ? tf.remaining_failure_classes : 'n/a'}`)

// ---------------------------------------------------------------------------
phase('CloseGaps')
let round = 0, lastCount = tf ? tf.sources_compiling : 0
let closed = tf
while (round < 7) {
  round++
  const r = await agent(`${COMMON}

PHASE 2 — CLOSE-GAPS round ${round}. Prior: ${lastCount}/102 sources compile with cmcc.
Prior remaining classes: ${closed ? closed.remaining_failure_classes : 'unknown'}

This round: re-measure (the MEASURE command above), pick the most-blocking remaining failure class (most files / deepest cascade root), fix it at its ROOT in the frontend/sema/codegen, re-measure, report. The cmcc codebase is real C23 + light GNU — whatever it uses must work: _Generic, designated/compound initializers, statement-exprs, computed goto, flexible array members, bitfields, function pointers, switch on enums, var-args (va_list from gcc-freestanding stdarg.h — __builtin_va_* must lower), more 'not yet lowered' codegen forms (struct/array params & returns, globals, address-of-function, etc.), preprocessor corners. Lower correctly; never silently miscompile.
Keep ./build warning-clean; do NOT regress cpp-torture/sema/codegen/csmith/binutils gates. Verify risky fixes with the relevant conformance suite + a VM run.
Return JSON: class_fixed, files_changed, sources_compiling (new count), remaining_failure_classes, notes.`,
    { label: `closegaps-r${round}`, phase: 'CloseGaps', schema: {
      type: 'object', required: ['class_fixed', 'files_changed', 'sources_compiling', 'remaining_failure_classes', 'notes'],
      properties: {
        class_fixed: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } },
        sources_compiling: { type: 'number' }, remaining_failure_classes: { type: 'string' }, notes: { type: 'string' },
      },
    }})
  if (!r) { log(`round ${round}: agent returned null, stopping`); break }
  closed = r
  log(`round ${round}: ${r.sources_compiling}/102 (was ${lastCount}); fixed ${r.class_fixed}`)
  if (r.sources_compiling >= 102) { log('ALL 102 toolchain sources compile with cmcc!'); break }
  if (r.sources_compiling <= lastCount && round >= 3) { log(`no progress (${r.sources_compiling}); stopping to avoid spin`); break }
  lastCount = r.sources_compiling
}

// ---------------------------------------------------------------------------
phase('Bootstrap')
const bootstrap = await agent(`${COMMON}

PHASE 3 — THE 3-STAGE BOOTSTRAP. Current self-compile: ${closed ? closed.sources_compiling : '?'}/102.
If not all 102 compile, FIRST close the rest (re-measure, fix root cause). Then:

1. The tools must RUN to compile the next stage, but our toolchain emits Linux ELF while the build host is macOS. SO RUN STAGES 1-3 INSIDE THE ALPINE VM. Build a bootstrap harness (tests/bootstrap/ + build.c integration or a script) that: copies the toolchain sources + headers into the VM (or uses a shared dir), and inside the VM uses the prior stage's cmcc/cmas/cmld/cmar (Linux ELF) to compile+link the next stage's tool binaries. The VM already has musl-dev + gcc (gcc only as a foreign reference, NOT on the cm path). Use the VM's own /usr/include (musl) and the gcc-freestanding include dir as -isystem inside the VM.
   - stage0 = host-clang ./build output, but its cmcc is a macOS binary — you cannot run it in the VM. So produce stage1 by having the HOST stage0 cmcc cross-compile the toolchain TUs to Linux ELF objects and stage0 cmld link them into Linux-ELF tool binaries (cmcc1, cmas1, cmld1, cmar1). Those ARE runnable in the VM.
   - stage2 = inside the VM, cmcc1 compiles+links -> cmcc2 etc.  stage3 = cmcc2 -> cmcc3.
2. THE GATE: stage2 vs stage3 BYTE-IDENTICAL — compare every emitted object and the final tool binaries (cmp / sha256 inside the VM). Any diff = nondeterminism: hunt the root cause (hash-order iteration, uninitialized padding, path/time/address leakage; SOURCE_DATE_EPOCH + sorted tables must hold) and fix it.
3. Re-pass prior gates run BY the self-hosted (stage2) toolchain: vertical-42, codegen-conformance, both arches.

Report HONESTLY how far it got (stage1 ELF tools built? stage2? stage3? stage2==stage3?), nondeterminism found+fixed, and the exact remaining blocker if not fully closed.
Return JSON: stage1_built, stage2_built, stage3_built, stage2_eq_stage3, approach, nondeterminism_found, gates_repassed, remaining_blocker, summary.`,
  { label: 'bootstrap', phase: 'Bootstrap', schema: {
    type: 'object', required: ['stage1_built', 'stage2_built', 'stage3_built', 'stage2_eq_stage3', 'approach', 'nondeterminism_found', 'gates_repassed', 'remaining_blocker', 'summary'],
    properties: {
      stage1_built: { type: 'boolean' }, stage2_built: { type: 'boolean' }, stage3_built: { type: 'boolean' },
      stage2_eq_stage3: { type: 'boolean' }, approach: { type: 'string' }, nondeterminism_found: { type: 'string' },
      gates_repassed: { type: 'string' }, remaining_blocker: { type: 'string' }, summary: { type: 'string' },
    },
  }})

// ---------------------------------------------------------------------------
phase('Review')
const review = await agent(`${COMMON}

PHASE 4 — ADVERSARIAL REVIEW of M7. Bootstrap report: ${JSON.stringify(bootstrap)}

If stage2==stage3 achieved: HUNT residual nondeterminism that could break it on another run/host/seed — grep the whole toolchain for hash-map iteration reaching output, uninitialized struct padding written to objects, getpid/time/address/path leakage, qsort/strcoll. Re-run the full 3-stage bootstrap yourself; confirm stage2==stage3 byte-identical. Confirm prior gates re-pass under the self-hosted toolchain on BOTH arches.
If stage2==stage3 NOT achieved: triage the blocker (remaining self-compile gap or real nondeterminism), fix it, re-run, report exactly where it stands.
Verify: ./build clean 0 warnings; no regression to cpp-torture/sema/parse/codegen/csmith/binutils; no new global mutable state.
Return JSON: verdict, stage2_eq_stage3_confirmed, findings, fixed, gates_green, summary.`,
  { label: 'review', phase: 'Review', schema: {
    type: 'object', required: ['verdict', 'stage2_eq_stage3_confirmed', 'findings', 'fixed', 'gates_green', 'summary'],
    properties: {
      verdict: { type: 'string', enum: ['self-host-achieved', 'partial-progress', 'blocked'] },
      stage2_eq_stage3_confirmed: { type: 'boolean' },
      findings: { type: 'array', items: { type: 'object', properties: { issue: { type: 'string' }, severity: { type: 'string' }, status: { type: 'string' } } } },
      fixed: { type: 'array', items: { type: 'string' } }, gates_green: { type: 'boolean' }, summary: { type: 'string' },
    },
  }})

return { typedefFix: tf, closeGaps: closed, bootstrap, review }
