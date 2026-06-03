export const meta = {
  name: 'cm-m10b-kernel-ready-codegen',
  description: 'Kernel-readiness 3b: APPLY __attribute__((section/weak/visibility/used/always_inline)), _Atomic/__atomic_* codegen + volatile audit, remaining __builtin_*, fix bit-builtin reg-pressure, backend-lowering breadth (old-C torture). Exec-verified; no self-host regression.',
  phases: [
    { title: 'Attributes', detail: 'APPLY section("name") (named-section emit + linker placement — kernel __init/__exit), weak, visibility, used/unused, always_inline/noinline, noreturn, cold/hot' },
    { title: 'AtomicsVolatile', detail: '_Atomic + __atomic_* / __sync_* codegen lowering (load/store/RMW/CAS with ordering); volatile correctness audit (no elision/reorder/coalesce of volatile mem ops)' },
    { title: 'BuiltinsBreadth', detail: 'offsetof/alloca/memcpy/memset/va_*/return_address, types_compatible_p+choose_expr parser special-form, fix bit-builtin aarch64 reg pressure, backend-lowering breadth (expr-stmt/odd positions), torture re-sweep' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'

const COMMON = `
You are implementing KERNEL-READINESS slice 3b (codegen/attribute completion) of the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (M7: run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — DO NOT REGRESS) with M8 + M9 (full cmlibc) + kernel-ready 3a (inline asm, GNU extensions, dialect, -Wall) done.

3a left these CONCRETE kernel-critical gaps (this slice closes them):
- __attribute__((section("name"))) is PARSED but NOT APPLIED — src/codegen/cm_objemit.c hard-codes section indices 0=.text/1=.data/2=.bss. The kernel uses named sections everywhere (__init/.init.text, __exit, __initdata, per-cpu, __ex_table). NEEDS: a section-name field on cm_global/cm_func (CMIR), the lowerer/objemit emitting into arbitrary named sections, and cmld placing them. THIS IS #1.
- weak/visibility/used/unused/always_inline/noinline/noreturn/cold/hot: parsed/accepted but NOT APPLIED to emitted output (linkage=weak, ELF visibility, keep-if-unreferenced, force/forbid inline, no-return-after).
- _Atomic / __atomic_* / __sync_* : the LIBC side (M9b) exists but the COMPILER lowering of _Atomic-qualified ops and the __atomic_*/__sync_* builtins to real atomic instructions (lock-prefixed x86 / LL-SC or LSE arm64, with memory ordering) is needed for the kernel.
- volatile correctness: a volatile load/store must NOT be elided, reordered across other volatiles, or coalesced (MMIO-critical). Audit the optimizer + lowering.
- remaining __builtin_*: __builtin_offsetof, __builtin_alloca, __builtin_memcpy/memset/memmove, __builtin_va_* (verify), __builtin_return_address(0) (real frame walk), __builtin_types_compatible_p/__builtin_choose_expr (need a parser type-name special form). Fix the bit-builtins (clz/ctz/popcount/ffs) heavy-unrolling that exhausts aarch64 registers at >8/function — use tighter sequences or real IR intrinsics.
- backend-lowering breadth: old-C torture still fails on 'not yet lowered: expr-stmt' at file/odd positions, some local-declaration + unresolved-type lowering paths; plus ~51 runtime-crash codegen bugs in the gcc-torture sweep.

EVERYTHING EXEC-VERIFIED: compile -> link -> run in VM, check exit code, on BOTH x86_64 and aarch64. A wrong atomic ordering or a dropped volatile is a kernel-killer.

BUILD: ./build (host clang). 'rm -rf out && ./build' before measuring. Warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). Host shell ZSH (explicit flags/bash). VM ${VM} <x86_64|aarch64>; ${SRX} sysroot (-isystem explicit). NOTE: the codegen-conformance gate FALSE-FAILS if out/ir_serial_roundtrip isn't built (run './build test/ir_serial_roundtrip' first) — that WARN is not a real failure.
HARD RULES: DO NOT regress self-host (run_selfhost.sh -> BYTE-IDENTICAL) or the 4 gates (cpp 20/20, sema 28/28, parse 20/20 [out/cmparse], codegen both arches) or M8/M9/3a. Each feature gets a VM exec test both arches. Determinism. Fix root causes; never silently miscompile.
`

phase('Attributes')
const attr = await agent(`${COMMON}

PHASE 1 — APPLY ATTRIBUTES (esp section). Make __attribute__((section("name"))) actually EMIT the symbol into that named section: add a section-name to cm_global/cm_func, have the lowerer/cm_objemit emit arbitrary named sections (ELF: a new section per unique name, correct flags from the section semantics), and cmld place + keep them (so a custom section's symbols are addressable and a linker can gather them — kernel __init etc). Then APPLY: weak (CM_LINK weak + ELF STB_WEAK), visibility(hidden/default -> st_other), used (keep even if unreferenced — exclude from globaldce), always_inline (force inline; error if impossible), noinline, noreturn (no code after; mark CMIR), cold/hot (placement hint, at least accepted+no-miscompile). EXEC-VERIFY both arches: a global in section("mysec") is reachable + readelf/cmreadelf shows it in that section; a weak symbol is overridden by a strong def; a used-but-unreferenced function survives -O2; always_inline inlines. Keep self-host BYTE-IDENTICAL.
Return JSON: files_changed, section_attr_applied (bool + evidence), weak_applied, visibility_applied, used_always_inline, selfhost_byte_identical, gates, notes.`,
  { label: 'attributes', phase: 'Attributes', schema: {
    type: 'object', required: ['files_changed', 'section_attr_applied', 'weak_applied', 'visibility_applied', 'used_always_inline', 'selfhost_byte_identical', 'gates', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, section_attr_applied: { type: 'boolean' }, weak_applied: { type: 'boolean' },
      visibility_applied: { type: 'boolean' }, used_always_inline: { type: 'string' }, selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, notes: { type: 'string' } } } })
log(`Attributes: section=${attr && attr.section_attr_applied} weak=${attr && attr.weak_applied}`)

phase('AtomicsVolatile')
const atom = await agent(`${COMMON}

Attributes status: ${attr ? JSON.stringify(attr) : '?'}.
PHASE 2 — ATOMICS CODEGEN + VOLATILE AUDIT. Lower _Atomic-qualified loads/stores/RMW and the __atomic_*/__sync_* builtins (__atomic_load/store/exchange/compare_exchange/fetch_add/sub/or/and/xor + the __sync_ legacy forms) to REAL atomic instructions with the requested memory ordering: x86-64 lock-prefixed (lock xadd/cmpxchg/...) + mfence where needed; aarch64 LL/SC (ldaxr/stlxr loops) or LSE (ldadd/cas) + barriers (dmb). atomic_compare_exchange weak/strong. VOLATILE AUDIT: ensure volatile loads/stores are never elided, reordered past other volatiles, duplicated, or coalesced through the optimizer (mem2reg/gvn/licm/dce/cse must treat volatile as a barrier) — this is MMIO-critical. EXEC-VERIFY both arches: a multi-thread atomic counter (using cmlibc threads) sums correctly; CAS loop works; a volatile counter in a loop is actually read/written each iteration (not hoisted) — verify via the emitted asm (count the loads) AND a runtime check. Keep self-host BYTE-IDENTICAL.
Return JSON: files_changed, atomics_lowered (bool + which ops/orderings), volatile_correct (bool + how verified), arm64_atomics, selfhost_byte_identical, gates, notes.`,
  { label: 'atomics-volatile', phase: 'AtomicsVolatile', schema: {
    type: 'object', required: ['files_changed', 'atomics_lowered', 'volatile_correct', 'arm64_atomics', 'selfhost_byte_identical', 'gates', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, atomics_lowered: { type: 'boolean' }, volatile_correct: { type: 'boolean' },
      arm64_atomics: { type: 'boolean' }, selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, notes: { type: 'string' } } } })
log(`Atomics: lowered=${atom && atom.atomics_lowered} volatile=${atom && atom.volatile_correct}`)

phase('BuiltinsBreadth')
const verify = await agent(`${COMMON}

Attributes: ${attr ? JSON.stringify(attr) : '?'} ; Atomics: ${atom ? JSON.stringify(atom) : '?'}.
PHASE 3 — REMAINING BUILTINS + BACKEND BREADTH + VERIFY. (1) __builtin_offsetof, __builtin_alloca (real stack alloca), __builtin_memcpy/memset/memmove (lower to the ops/calls), __builtin_va_* (verify complete), __builtin_return_address(0) (real return-addr from the frame), and the parser type-name special form for __builtin_types_compatible_p/__builtin_choose_expr. Fix the bit-builtins (clz/ctz/popcount/ffs) so 8+ in one function don't exhaust aarch64 registers (tighter sequences or real CMIR intrinsics lowered to clz/rbit/cnt). (2) BACKEND-LOWERING BREADTH: fix 'not yet lowered: expr-stmt' at file/odd positions + the local-decl/unresolved-type lowering paths; triage + fix a batch of the ~51 gcc-torture runtime-crash codegen bugs. (3) Re-sweep gcc.c-torture/execute under -std=gnu89 (compile + RUN this time where possible) and report the new pass rate. CONFIRM NO REGRESSION (clean rebuild): self-host BYTE-IDENTICAL; 4 gates; M8/M9/3a intact. Report what remains for the kernel.
Return JSON: builtins_done, bit_builtin_fixed, backend_breadth_fixed, torture_passrate, selfhost_byte_identical, gates_green, remaining_for_kernel, summary.`,
  { label: 'builtins-breadth', phase: 'BuiltinsBreadth', schema: {
    type: 'object', required: ['builtins_done', 'bit_builtin_fixed', 'backend_breadth_fixed', 'torture_passrate', 'selfhost_byte_identical', 'gates_green', 'remaining_for_kernel', 'summary'],
    properties: { builtins_done: { type: 'string' }, bit_builtin_fixed: { type: 'boolean' }, backend_breadth_fixed: { type: 'string' },
      torture_passrate: { type: 'string' }, selfhost_byte_identical: { type: 'boolean' }, gates_green: { type: 'boolean' }, remaining_for_kernel: { type: 'string' }, summary: { type: 'string' } } } })

return { attr, atom, verify }
