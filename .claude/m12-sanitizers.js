export const meta = {
  name: 'cm-m12-sanitizers',
  description: 'UBSan + ASan: -fsanitize=undefined inserts UB checks (signed overflow, div0, shift, OOB, null, alignment, unreachable) + a __ubsan runtime; -fsanitize=address adds shadow-memory + redzones + __asan runtime catching heap/stack/global overflow + UAF. Verified by detection; no self-host regression.',
  phases: [
    { title: 'UBSan', detail: '-fsanitize=undefined: insert checks (signed-overflow/div-by-zero/shift/null-deref/OOB-where-known/alignment/__builtin_unreachable) calling __ubsan_handle_*; ship the cmlibc __ubsan runtime; verify each UB is caught' },
    { title: 'ASan', detail: '-fsanitize=address: shadow memory (1/8 scale), redzones around stack/global/heap allocations, instrument loads/stores to poison-check; __asan runtime + malloc interceptors; catch heap/stack/global overflow + use-after-free' },
    { title: 'Verify', detail: 'sanitizer-suite: each UB/memory-error class is detected (positive) and clean programs pass (no false positives); use UBSan on the torture corpus to find latent UB; self-host byte-identical' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'

const COMMON = `
You are implementing SANITIZERS (UBSan + ASan) for the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (M7: run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — DO NOT REGRESS) with M8 + M9 (full libc, 385 fns) + kernel-ready 3a/3b + torture-hardening (0 miscompiles, ratchet floor 1468) done. Spec: docs/11 (sanitizer/fuzz strategy) + docs/10 §2.4 (sanitizer runtime hooks — currently stubs).

CURRENT STATE: -fsanitize=undefined is silently ACCEPTED but does NOTHING (no instrumentation). Sanitizers are greenfield. UBSan first (higher-ROI bug finder, simpler), then ASan.

GOAL:
1. UBSAN (-fsanitize=undefined): at lowering, insert runtime checks before/around the operations that can be UB, each calling a __ubsan_handle_<kind> runtime function (which prints a diagnostic + location and, by default, continues or aborts per -fsanitize-trap / -fno-sanitize-recover). Cover the high-value set: signed integer overflow (add/sub/mul/negate), division by zero + INT_MIN/-1, shift past width / negative shift, null pointer dereference, pointer/load/store alignment, out-of-bounds where the bound is statically known (array subscript with constant size), __builtin_unreachable reached, conversion-to-_Bool that's neither 0/1 (optional), VLA bound <= 0. Each check is cheap (a compare + cold-path call). Add the __ubsan_handle_* runtime to cmlibc (a new src/rt/cmlibc/ubsan.c — minimal: format "runtime error: <kind> at file:line", increment a counter, abort under -fsanitize-trap). Wire -fsanitize=undefined (and the per-check -fsanitize=signed-integer-overflow etc.) into the cmcc driver.
2. ASAN (-fsanitize=address): shadow memory (the standard 1-byte-per-8 scheme, shadow = (addr>>3)+offset), redzones around stack locals / globals / heap allocations, instrument every load/store with a shadow poison-check (cold-path __asan_report_* on poison). __asan runtime in cmlibc (src/rt/cmlibc/asan.c): shadow map setup, poison/unpoison, malloc/free interceptors (redzoned + quarantine for use-after-free), stack-frame poisoning helpers (__asan_stack_malloc / the compiler emits poison/unpoison around frames), global registration. Catch: heap-buffer-overflow, stack-buffer-overflow, global-buffer-overflow, use-after-free, double-free. x86-64 first (arm64 a refinement).

VERIFICATION (DETECTION is the test): for each UB/memory-error class, a tiny program that triggers it must be CAUGHT (sanitizer reports the error) when built with the sanitizer, and a clean program must run with NO false positive. Build + run in the VM (${VM}). Compare against clang -fsanitize=undefined/address behavior where useful (does clang catch the same case?). HIGH VALUE: run UBSan over a sample of the gcc-torture corpus + cm's own test programs to surface latent UB.

BUILD: ./build (host clang). 'rm -rf out && ./build' before measuring. Warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). cm_*/CM_* in the toolchain; cmlibc uses standard names. Host shell ZSH (explicit flags/bash). VM ${VM} <x86_64|aarch64>; ${SRX} sysroot. NOTE: codegen gate false-fails unless out/ir_serial_roundtrip is built first.
HYGIENE: timeouts on every cmcc/VM command; stop VMs after a batch (sh /Users/forrest/cm-vm/stop-vm.sh {aarch64,x86_64}).
HARD RULES: DO NOT regress self-host (run_selfhost.sh -> BYTE-IDENTICAL) or the 4 gates or M8/M9/3a/3b or the torture ratchet (tests/torture/run.sh floor 1468). Sanitizers are OPT-IN (-fsanitize=...); the default (non-sanitized) path stays byte-identical. Determinism. A sanitizer that misses real UB or false-positives on valid code is broken — verify both directions.
`

phase('UBSan')
const ub = await agent(`${COMMON}

PHASE 1 — UBSAN. Implement -fsanitize=undefined: insert the UB checks listed (signed overflow add/sub/mul/neg, div-by-zero + INT_MIN/-1, shift width/negative, null deref, alignment, constant-bound OOB subscript, __builtin_unreachable, VLA bound<=0) at lowering, each calling __ubsan_handle_<kind>(loc, ...). Ship the runtime in a new src/rt/cmlibc/ubsan.c (prints "runtime error: <kind> file:line", abort under -fsanitize-trap, else recover+count). Wire -fsanitize=undefined + the per-check names + -fsanitize-trap/-fno-sanitize-recover into the driver. VERIFY (build+run in VM): each UB class — a program that triggers it is CAUGHT (correct kind + location); a clean program has ZERO false positives. Cross-check a couple vs clang -fsanitize=undefined. Keep self-host BYTE-IDENTICAL + default path unchanged.
Return JSON: files_changed, checks_implemented (list), each_caught (per-class detection summary), false_positives (any?), selfhost_byte_identical, gates, notes.`,
  { label: 'ubsan', phase: 'UBSan', schema: {
    type: 'object', required: ['files_changed', 'checks_implemented', 'each_caught', 'false_positives', 'selfhost_byte_identical', 'gates', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, checks_implemented: { type: 'string' }, each_caught: { type: 'string' },
      false_positives: { type: 'string' }, selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, notes: { type: 'string' } } } })
log(`UBSan: ${ub ? ub.checks_implemented : 'n/a'}`)

phase('ASan')
const as = await agent(`${COMMON}

UBSan status: ${ub ? JSON.stringify(ub) : '?'}.
PHASE 2 — ASAN (x86-64 first). Implement -fsanitize=address: the standard shadow-memory scheme (shadow=(addr>>3)+OFFSET, 1 shadow byte per 8 app bytes), redzones around stack locals + globals + heap allocations, and instrument every load/store with a shadow poison-check that calls a cold __asan_report_{load,store}{1,2,4,8,N} on poison. Runtime in src/rt/cmlibc/asan.c: shadow setup (mmap the shadow region at startup), poison/unpoison, malloc/free interceptors (redzone + quarantine -> use-after-free + double-free detection), global registration (__asan_register_globals), stack-frame poison helpers. Compiler: emit the instrumentation + frame poison/unpoison + global redzone layout. VERIFY (build+run in VM): heap-buffer-overflow, stack-buffer-overflow, global-buffer-overflow, use-after-free, double-free each CAUGHT with a report; a clean program has no false positive. Cross-check vs clang -fsanitize=address. Keep self-host BYTE-IDENTICAL + default path unchanged.
Return JSON: files_changed, shadow_scheme, errors_caught (per-class), redzones (stack/global/heap done?), false_positives, selfhost_byte_identical, gates, notes.`,
  { label: 'asan', phase: 'ASan', schema: {
    type: 'object', required: ['files_changed', 'shadow_scheme', 'errors_caught', 'redzones', 'false_positives', 'selfhost_byte_identical', 'gates', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, shadow_scheme: { type: 'string' }, errors_caught: { type: 'string' },
      redzones: { type: 'string' }, false_positives: { type: 'string' }, selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, notes: { type: 'string' } } } })
log(`ASan: caught=${as ? as.errors_caught : '?'}`)

phase('Verify')
const verify = await agent(`${COMMON}

UBSan: ${ub ? JSON.stringify(ub) : '?'} ; ASan: ${as ? JSON.stringify(as) : '?'}.
PHASE 3 — SANITIZER-SUITE + FIND-BUGS + NO REGRESSION. (1) Build tests/sanitize/ : a suite with a POSITIVE case per UB/memory-error class (must be caught) and NEGATIVE cases (clean programs, no false positive), run in the VM both ways; wire a sanitizer gate. (2) HIGH VALUE: run UBSan over a sample of the gcc-torture corpus + cm's own runnable tests to surface LATENT UB the normal sweep missed; report anything found (and whether it's a cm bug or test UB). (3) CONFIRM NO REGRESSION (clean rebuild): self-host BYTE-IDENTICAL; 4 gates; torture ratchet floor 1468 holds; M8/M9/3a/3b intact; default non-sanitized path byte-identical. Stop VMs after. Report what each sanitizer catches and what's deferred (arm64 ASan, TSan/MSan are explicitly out of scope/punted).
Return JSON: sanitizer_suite_pass, ub_classes_caught, asan_classes_caught, latent_ub_found, false_positive_free, selfhost_byte_identical, gates_green, ratchet_holds, deferred, summary.`,
  { label: 'verify', phase: 'Verify', schema: {
    type: 'object', required: ['sanitizer_suite_pass', 'ub_classes_caught', 'asan_classes_caught', 'latent_ub_found', 'false_positive_free', 'selfhost_byte_identical', 'gates_green', 'ratchet_holds', 'deferred', 'summary'],
    properties: { sanitizer_suite_pass: { type: 'boolean' }, ub_classes_caught: { type: 'string' }, asan_classes_caught: { type: 'string' }, latent_ub_found: { type: 'string' },
      false_positive_free: { type: 'boolean' }, selfhost_byte_identical: { type: 'boolean' }, gates_green: { type: 'boolean' }, ratchet_holds: { type: 'boolean' }, deferred: { type: 'string' }, summary: { type: 'string' } } } })

return { ub, as, verify }
