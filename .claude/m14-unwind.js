export const meta = {
  name: 'cm-m14-unwind',
  description: 'Backtraces + unwinding: emit .eh_frame/.eh_frame_hdr DWARF CFI (CIE/FDE, CFA + saved-reg rules) so stack unwinding works; a backtrace() over .eh_frame; setjmp/longjmp + cleanup-style unwinding correct. Verified by unwinding; no self-host regression.',
  phases: [
    { title: 'CFIEmit', detail: 'emit .eh_frame (CIE + per-function FDE with CFA/saved-reg DW_CFA ops from the real prologue/epilogue) + .eh_frame_hdr (binary-search index); llvm-dwarfdump --verify clean, gdb/lldb can unwind' },
    { title: 'Backtrace', detail: 'a runtime unwinder (_Unwind_* core or a direct .eh_frame walker) + backtrace()/backtrace_symbols in cmlibc; a crash/abort prints a real stack trace with file:line via the M8e DWARF line table' },
    { title: 'Verify', detail: 'unwind-suite: gdb backtrace through several frames is correct; backtrace() in-process matches; setjmp/longjmp unwinds cleanly; both arches; self-host byte-identical' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'

const COMMON = `
You are implementing BACKTRACES + UNWINDING for the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (M7: run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — DO NOT REGRESS) with M8 (incl DWARF -g line tables, M8e) + M9 (full libc) + kernel-ready 3a/3b + torture-hardening + sanitizers + the cc-driver done. Spec: docs/07 (backend/CFI) + docs/08 (.eh_frame as carried section) + docs/10 §2.3 (the unwinder, scoped to C).

CURRENT STATE: NO .eh_frame / CFI / unwinder exists — greenfield. cmcc emits DWARF -g LINE tables (M8e) but NO call-frame info, so a debugger can't reliably unwind optimized frames and there's no backtrace. The kernel needs CFI for oops/panic backtraces + exception tables; C programs need it for backtraces and setjmp/longjmp-with-cleanups.

GOAL (C-shaped unwinding — NOT a C++ exception personality, per docs):
1. .eh_frame + .eh_frame_hdr: at codegen, emit DWARF Call Frame Information — a CIE (code/data alignment, return-addr column, initial CFA rule) + one FDE per function describing, at each PC range, the CFA (canonical frame address) and where callee-saved registers + the return address are saved, derived from the REAL prologue/epilogue the backend emits (push rbp/mov rbp,rsp + sub rsp / the arm64 stp x29,x30 + mov x29,sp + sub sp). DW_CFA_* program: advance_loc, def_cfa/def_cfa_offset/def_cfa_register, offset (saved reg), remember/restore state. Plus .eh_frame_hdr (version 1, the binary-search-table of FDE pointers sorted by PC) so an unwinder finds the FDE for a PC fast. Emit always for ELF exes (gcc emits .eh_frame by default; match that — needed for backtraces even without -g). x86-64 first, arm64 co-equal.
2. A runtime unwinder + backtrace: in cmlibc, either a minimal _Unwind_* core (the C subset docs/10 §2.3 sketches) OR a direct .eh_frame walker, and backtrace()/backtrace_symbols() that walk .eh_frame from the current frame collecting return addresses. A crash handler (SIGSEGV/abort) that prints a real stack trace, symbolized to function + file:line via the M8e DWARF .debug_line + .symtab. setjmp/longjmp already exist (M9b); ensure they interoperate.

VERIFICATION (UNWINDING is the test): llvm-dwarfdump --verify the .eh_frame is clean; gdb 'backtrace' through a chain f->g->h->(breakpoint) shows all frames with correct functions/lines; an in-process backtrace() returns the right return addresses + symbolizes; a deliberate crash prints a correct symbolized stack trace; on BOTH x86_64 and aarch64 in the VM. Cross-check the .eh_frame structurally vs gcc's.

BUILD: ./build (host clang). 'rm -rf out && ./build' before measuring. Warning-clean. cm_*/CM_*. Host shell ZSH (explicit flags/bash). VM ${VM} <x86_64|aarch64>; ${SRX} sysroot. NOTE: codegen gate false-fails unless out/ir_serial_roundtrip is built first.
HYGIENE: timeouts on every cmcc/VM command; stop VMs after a batch.
HARD RULES: DO NOT regress self-host (run_selfhost.sh -> BYTE-IDENTICAL) or the 4 gates or M8/M9/3a/3b/sanitizers/driver or the torture ratchet (floor 1468). If .eh_frame is emitted always, confirm stage2==stage3 still holds (the CFI is a deterministic function of the prologue — fine — but if it perturbs the bootstrap, gate .eh_frame behind a flag for the self-host build). Determinism. Never emit malformed CFI silently — gate on llvm-dwarfdump --verify + a real gdb unwind.
`

phase('CFIEmit')
const cfi = await agent(`${COMMON}

PHASE 1 — EMIT .eh_frame + .eh_frame_hdr. At codegen, emit DWARF CFI: a CIE + per-function FDE describing the CFA + saved-register/return-address rules across the prologue/body/epilogue, derived from the backend's real frame setup (x86-64 push rbp/mov/sub; arm64 stp x29,x30/mov/sub). DW_CFA program with advance_loc + def_cfa(_offset/_register) + offset rules. Plus .eh_frame_hdr (the sorted binary-search FDE index). Both arches. CRITICAL: confirm self-host stays BYTE-IDENTICAL (gate .eh_frame behind a flag for the bootstrap if it perturbs anything; else verify stage2==stage3). VERIFY: llvm-dwarfdump --debug-frame shows correct CIE/FDEs; --verify clean; gdb can 'backtrace' through a multi-frame program (frames + functions correct) on both arches.
Return JSON: files_changed, eh_frame_emitted, eh_frame_hdr_emitted, dwarfdump_verify_clean, gdb_unwinds, selfhost_byte_identical, gates, notes.`,
  { label: 'cfi-emit', phase: 'CFIEmit', schema: {
    type: 'object', required: ['files_changed', 'eh_frame_emitted', 'eh_frame_hdr_emitted', 'dwarfdump_verify_clean', 'gdb_unwinds', 'selfhost_byte_identical', 'gates', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, eh_frame_emitted: { type: 'boolean' }, eh_frame_hdr_emitted: { type: 'boolean' },
      dwarfdump_verify_clean: { type: 'boolean' }, gdb_unwinds: { type: 'string' }, selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, notes: { type: 'string' } } } })
log(`CFIEmit: ehframe=${cfi && cfi.eh_frame_emitted} gdb=${cfi ? cfi.gdb_unwinds : '?'}`)

phase('Backtrace')
const bt = await agent(`${COMMON}

CFI status: ${cfi ? JSON.stringify(cfi) : '?'}.
PHASE 2 — RUNTIME UNWINDER + BACKTRACE. In cmlibc, implement a .eh_frame walker (or the minimal _Unwind_* C core) + backtrace()/backtrace_symbols() that unwind from the current frame collecting return addresses, and a crash handler (install on SIGSEGV/SIGABRT) that prints a real stack trace symbolized to function + file:line using the M8e .debug_line + .symtab. VERIFY (VM, both arches): a program calling backtrace() from h() in f->g->h returns the right 3+ return addresses and backtrace_symbols/the crash handler print 'func at file:line' for each; a forced crash prints a correct symbolized trace. Keep self-host BYTE-IDENTICAL.
Return JSON: files_changed, backtrace_works, symbolized_to_file_line, crash_handler_works, both_arches, selfhost_byte_identical, gates, notes.`,
  { label: 'backtrace', phase: 'Backtrace', schema: {
    type: 'object', required: ['files_changed', 'backtrace_works', 'symbolized_to_file_line', 'crash_handler_works', 'both_arches', 'selfhost_byte_identical', 'gates', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, backtrace_works: { type: 'boolean' }, symbolized_to_file_line: { type: 'boolean' },
      crash_handler_works: { type: 'boolean' }, both_arches: { type: 'boolean' }, selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, notes: { type: 'string' } } } })
log(`Backtrace: works=${bt && bt.backtrace_works} symbolized=${bt && bt.symbolized_to_file_line}`)

phase('Verify')
const verify = await agent(`${COMMON}

CFI: ${cfi ? JSON.stringify(cfi) : '?'} ; Backtrace: ${bt ? JSON.stringify(bt) : '?'}.
PHASE 3 — UNWIND-SUITE + NO REGRESSION. Build tests/unwind/ : (a) gdb backtrace through a deep call chain is correct (frames/functions/lines) both arches; (b) in-process backtrace() matches; (c) a crash prints a correct symbolized trace; (d) setjmp/longjmp across frames works and interoperates with the CFI; (e) .eh_frame llvm-dwarfdump --verify clean. Wire an unwind gate. CONFIRM NO REGRESSION (clean rebuild): self-host BYTE-IDENTICAL; 4 gates; torture ratchet 1468; sanitizers/driver/M8/M9 intact. Stop VMs after. Report what unwinds + deferred (C++ personality is out of scope).
Return JSON: unwind_suite_pass, gdb_backtrace_correct, inprocess_backtrace_correct, crash_trace_symbolized, setjmp_longjmp_ok, dwarfdump_verify_clean, selfhost_byte_identical, gates_green, ratchet_holds, deferred, summary.`,
  { label: 'verify', phase: 'Verify', schema: {
    type: 'object', required: ['unwind_suite_pass', 'gdb_backtrace_correct', 'inprocess_backtrace_correct', 'crash_trace_symbolized', 'setjmp_longjmp_ok', 'dwarfdump_verify_clean', 'selfhost_byte_identical', 'gates_green', 'ratchet_holds', 'deferred', 'summary'],
    properties: { unwind_suite_pass: { type: 'boolean' }, gdb_backtrace_correct: { type: 'boolean' }, inprocess_backtrace_correct: { type: 'boolean' }, crash_trace_symbolized: { type: 'boolean' },
      setjmp_longjmp_ok: { type: 'boolean' }, dwarfdump_verify_clean: { type: 'boolean' }, selfhost_byte_identical: { type: 'boolean' }, gates_green: { type: 'boolean' }, ratchet_holds: { type: 'boolean' }, deferred: { type: 'string' }, summary: { type: 'string' } } } })

return { cfi, bt, verify }
