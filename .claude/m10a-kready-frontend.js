export const meta = {
  name: 'cm-m10a-kernel-ready-frontend',
  description: 'Kernel-readiness 3a: GNU-C extensions the kernel needs — inline asm w/ constraints (incl codegen + cmas mnemonics), __builtin_* , statement-exprs, computed goto, typeof, __attribute__, case ranges, pre-C23 dialect (K&R/implicit-int). Each verified by execution; no self-host regression.',
  phases: [
    { title: 'GnuExtensions', detail: 'statement-exprs ({...}), computed goto (&&label/goto*), typeof, case ranges, __attribute__(section/aligned/packed/used/unused/always_inline/noreturn), the __builtin_* set the kernel uses' },
    { title: 'InlineAsm', detail: 'GNU inline asm with output/input/clobber constraints + asm goto -> real codegen (register allocation of constraints, template substitution); cmas parses the emitted mnemonics' },
    { title: 'DialectVerify', detail: 'pre-C23 dialect under -std=gnu89/gnu11 (K&R defs, implicit int, old-style); -Wall/-Wextra accepted (warning set); kernel-shaped programs compile+run; self-host byte-identical' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'

const COMMON = `
You are implementing KERNEL-READINESS slice 3a (GNU-C frontend breadth) of the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (M7: run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — DO NOT REGRESS) with M8 (dyn-link/formats/DWARF/LTO) + M9 (full cmlibc, 385 fns musl-diffed) done. The Linux kernel is built with gnu11/gnu89-era GNU C and uses these features pervasively; cm must support them. Spec: docs/04-frontend.md + docs/07-backend.md.

CONFIRMED CURRENT GAPS (probed — fix these):
- INLINE ASM: parses but "not yet lowered: asm-stmt" — NO codegen. The kernel has thousands of asm() with constraints. THIS IS THE BIGGEST ITEM.
- __builtin_expect (and friends) -> "use of undeclared identifier" — GNU builtins not wired.
- statement-expressions ({ ...; expr; }) -> error.
- computed goto (void*l=&&L; goto *l;) -> "not yet lowered: label-addr".
- -Wall -> "unknown option" (cmcc rejects it).
- (also need: typeof already partly there; __attribute__ parsing exists but many attrs ignored; case ranges; pre-C23 K&R/implicit-int dialect.)

GOAL 3a — implement, each verified by EXECUTION (compile -> link -> run in VM -> correct result), the GNU-C surface the kernel needs:
1. STATEMENT EXPRESSIONS ({ stmts; value; }) — parse (likely exists) + SEMA (type = last expr) + LOWER to CMIR (the block's value).
2. COMPUTED GOTO — &&label yields a label address (DW/CMIR block-address value); goto *expr is an indirect branch to one of the address-taken labels; lower to an indirect jump (the backend needs a jump-to-register/blockaddress).
3. typeof/__typeof__ in all positions; __auto_type.
4. CASE RANGES (case 1 ... 5:) -> lower to the right switch entries.
5. __attribute__ that AFFECT codegen/layout: section("name") (place sym in a named section — kernel uses this everywhere: __init, __exit, etc.), aligned(N), packed (struct layout — already? verify), used/unused, always_inline (force inline), noinline, noreturn, weak, visibility, cold/hot. Parse + APPLY (not just ignore) the ones that change emitted output; the kernel depends on section() + aligned + packed + weak.
6. __builtin_* the kernel uses: __builtin_expect, __builtin_unreachable, __builtin_constant_p, __builtin_choose_expr, __builtin_types_compatible_p, __builtin_offsetof (offsetof), __builtin_va_* (likely done), __builtin_return_address/__builtin_frame_address (at least __builtin_return_address(0)), __builtin_clz/ctz/popcount/ffs, __builtin_bswap16/32/64, __builtin_alloca, __builtin_trap, __builtin_memcpy/memset (lower to the ops).
7. INLINE ASM (the big one) — separate phase.

BUILD: ./build (host clang). 'rm -rf out && ./build' before measuring. Warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). cm_*/CM_*. Host shell is ZSH (explicit flags / bash). VM ${VM} <x86_64|aarch64>; ${SRX} sysroot (-isystem explicit).
HARD RULES: DO NOT regress self-host (run_selfhost.sh -> BYTE-IDENTICAL) or the 4 gates (cpp 20/20, sema 28/28, parse 20/20 [out/cmparse], codegen both arches) or M8/M9. Each new feature gets a codegen-conformance-style EXEC test (run in VM, check exit code) on BOTH arches. Determinism. Fix root causes; never silently miscompile (a wrong asm constraint binding is a kernel-killer).
`

phase('GnuExtensions')
const gnu = await agent(`${COMMON}

PHASE 1 — GNU EXTENSIONS (not inline asm yet). Implement + EXEC-verify (compile->link->run in VM, both arches): statement-expressions; computed goto (&&label + goto *expr, lower to indirect branch over address-taken labels); typeof/__typeof__/__auto_type everywhere; case ranges; the codegen/layout-affecting __attribute__ (section/aligned/packed/used/unused/always_inline/noinline/noreturn/weak/visibility — PARSE AND APPLY, esp section() and aligned and weak); and the __builtin_* set listed (expect/unreachable/constant_p/choose_expr/types_compatible_p/offsetof/return_address(0)/clz/ctz/popcount/ffs/bswap*/trap/alloca/memcpy/memset). For each, a small program that exercises it must run with the correct result on x86_64 AND aarch64. Keep self-host BYTE-IDENTICAL. Report which features pass exec-verification.
Return JSON: files_changed, features_done (per-feature exec pass list), section_attr_works, computed_goto_works, builtins_done, selfhost_byte_identical, gates, notes.`,
  { label: 'gnu-ext', phase: 'GnuExtensions', schema: {
    type: 'object', required: ['files_changed', 'features_done', 'section_attr_works', 'computed_goto_works', 'builtins_done', 'selfhost_byte_identical', 'gates', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, features_done: { type: 'string' }, section_attr_works: { type: 'boolean' },
      computed_goto_works: { type: 'boolean' }, builtins_done: { type: 'string' }, selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, notes: { type: 'string' } } } })
log(`GnuExt: cgoto=${gnu && gnu.computed_goto_works} section=${gnu && gnu.section_attr_works}`)

phase('InlineAsm')
const asm = await agent(`${COMMON}

GNU extensions status: ${gnu ? JSON.stringify(gnu) : '?'}.
PHASE 2 — INLINE ASM (the big kernel item). Implement GNU extended inline asm end to end: parse template + output operands ("=r"/"=m"/"=a"... with modifiers) + input operands ("r"/"m"/"i"/"a"/number-matching) + clobber list ("memory","cc",reg names) + asm goto (labels). SEMA validates constraints. CODEGEN: allocate registers/memory for the constrained operands, substitute %0/%1/%[name] in the template with the chosen operand text, emit the asm text into the instruction stream as an opaque block with the right register ties + clobbers so regalloc respects them (an asm that clobbers a reg must not have a live value there); volatile asm not removed; asm goto branches to its labels. The emitted assembly mnemonics must be parseable by cmas (extend cmas's mnemonic set as needed — note: SSE/FP mnemonics were previously missing). EXEC-VERIFY on x86_64 (and aarch64 with arch-appropriate asm): e.g. an add via asm("add %1,%0":"=r"(o):"r"(a),"0"(b)); a syscall via asm; a memory-clobber barrier; asm goto. Each runs with the correct result in the VM. Keep self-host BYTE-IDENTICAL. Report.
Return JSON: files_changed, inline_asm_basic, constraints_supported, asm_goto, cmas_parses_emitted, exec_verified (which cases/arches), selfhost_byte_identical, gates, notes.`,
  { label: 'inline-asm', phase: 'InlineAsm', schema: {
    type: 'object', required: ['files_changed', 'inline_asm_basic', 'constraints_supported', 'asm_goto', 'cmas_parses_emitted', 'exec_verified', 'selfhost_byte_identical', 'gates', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, inline_asm_basic: { type: 'boolean' }, constraints_supported: { type: 'string' },
      asm_goto: { type: 'boolean' }, cmas_parses_emitted: { type: 'boolean' }, exec_verified: { type: 'string' }, selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, notes: { type: 'string' } } } })
log(`InlineAsm: basic=${asm && asm.inline_asm_basic} asmgoto=${asm && asm.asm_goto}`)

phase('DialectVerify')
const verify = await agent(`${COMMON}

GNU ext: ${gnu ? JSON.stringify(gnu) : '?'} ; inline asm: ${asm ? JSON.stringify(asm) : '?'}.
PHASE 3 — PRE-C23 DIALECT + WARNINGS + KERNEL-SHAPED VERIFY. (1) Pre-C23 dialect under -std=gnu89/gnu11/c89: accept K&R function definitions (already partly?), old-style declarations, implicit int return/param (warn, don't error, under the right std), implicit function declaration (warn), other old-C the kernel/old code uses. (2) -Wall/-Wextra: stop rejecting them; implement a real warning SET driven by the existing diag engine (unused-variable, unused-function, implicit-declaration, sign-compare, uninitialized, missing-return, parentheses, format — at least the common kernel-relevant ones); -Werror promotes. (3) KERNEL-SHAPED verify: compile + run small programs that combine these features the way the kernel does (a struct with __attribute__((packed,aligned)) + section, a likely()/unlikely() macro using __builtin_expect, a per-cpu-style computed-goto dispatch, an inline-asm barrier, a container_of using offsetof) — correct results both arches. (4) Re-sweep a sample of gcc.c-torture under -std=gnu89 (the dialect that suits it) and report the new pass rate vs the prior gnu17 sweep. CONFIRM NO REGRESSION (clean rebuild): self-host BYTE-IDENTICAL; 4 gates; M8/M9 intact.
Return JSON: dialect_kr_implicitint, wall_wextra_works, warning_set, kernel_shaped_programs_run, torture_gnu89_passrate, selfhost_byte_identical, gates_green, remaining_for_kernel, summary.`,
  { label: 'dialect-verify', phase: 'DialectVerify', schema: {
    type: 'object', required: ['dialect_kr_implicitint', 'wall_wextra_works', 'warning_set', 'kernel_shaped_programs_run', 'torture_gnu89_passrate', 'selfhost_byte_identical', 'gates_green', 'remaining_for_kernel', 'summary'],
    properties: { dialect_kr_implicitint: { type: 'boolean' }, wall_wextra_works: { type: 'boolean' }, warning_set: { type: 'string' }, kernel_shaped_programs_run: { type: 'boolean' },
      torture_gnu89_passrate: { type: 'string' }, selfhost_byte_identical: { type: 'boolean' }, gates_green: { type: 'boolean' }, remaining_for_kernel: { type: 'string' }, summary: { type: 'string' } } } })

return { gnu, asm, verify }
