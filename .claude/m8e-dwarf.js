export const meta = {
  name: 'cm-m8e-dwarf',
  description: 'M8e: DWARF -g debug info — emit .debug_info/.debug_abbrev/.debug_line/.debug_str (DWARF5) for line tables, functions, params/locals, base+derived types; validate with llvm-dwarfdump + a debugger; wire cmaddr2line; no self-host regression',
  phases: [
    { title: 'LineTable', detail: '-g emits .debug_line (file:line:col program) + .debug_info CU + .debug_abbrev/.debug_str; llvm-dwarfdump validates; addr2line maps addresses' },
    { title: 'TypesVars', detail: 'DW_TAG_subprogram (with frame_base + params/locals as DW_TAG_variable + DW_AT_location), base/pointer/array/struct/typedef DIEs' },
    { title: 'Verify', detail: 'llvm-dwarfdump --verify clean; a debugger (lldb on macho / gdb in VM on elf) sets a line breakpoint + inspects a local; cmaddr2line works; self-host still byte-identical' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'

const COMMON = `
You are implementing M8e (DWARF -g DEBUG INFO) of the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (M7: tests/bootstrap/run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — DO NOT REGRESS), has dynamic linking (M8a) and 3 object formats ELF/Mach-O/COFF (M8b). Spec: docs/07-backend.md (debug-info / line tables) + docs/08 (DWARF sections carried as PROGBITS; the producer is 07's job).

CURRENT STATE: NO -g, NO DWARF emission. The object layer carries .debug_* sections verbatim but nothing generates them; cmaddr2line + cmobjdump --dwarf are stubs awaiting a producer. cmcc has the AST + types + per-instruction source locations (cm_loc, mapped to file:line:col via the source manager) and the lowerer/backend know each MIR instruction's originating location and each function's frame layout (frame slots for params/locals) — that is the raw material for DWARF.

M8e GOAL: cmcc -g emits standard DWARF (target DWARF5, or DWARF4 if simpler to validate) into .debug_info, .debug_abbrev, .debug_line, .debug_str (+ .debug_line_str for v5), with the right relocations (addresses to .text via the object format's reloc kinds; works in ELF first, Mach-O __DWARF segment is a refinement). Specifically:
- .debug_line: the line-number program mapping .text addresses -> file:line:column, with the file/dir tables. This is the highest-value piece (backtraces, addr2line, breakpoints).
- .debug_info: one DW_TAG_compile_unit (DW_AT_name/comp_dir/producer/low_pc/high_pc/stmt_list/language=DW_LANG_C11), DW_TAG_subprogram per function (name, low_pc/high_pc, frame_base = DW_OP_call_frame_cfa or reg, DW_AT_external), DW_TAG_formal_parameter + DW_TAG_variable for params/locals with DW_AT_location (DW_OP_fbreg offset to the frame slot), and the type DIEs they reference: DW_TAG_base_type (int/char/float/_Bool/... with encoding+byte_size), pointer/array/const/typedef/structure_type+member/enumeration_type/subroutine_type.
- .debug_abbrev: the abbrev table; .debug_str/.debug_line_str: string pools.
- Wire -g into cmcc driver + the emitter; emit only when -g. Deterministic (stable DIE/offset ordering, no address/hash leakage).
- Wire cmaddr2line (and cmobjdump --dwarf) to parse .debug_line so addr2line maps addresses to file:line.

ORACLES (strong verification, no new env needed): llvm-dwarfdump (host) — '--verify' must be clean; '--debug-line'/'--debug-info' show correct entries. A REAL debugger: on macOS build a Mach-O (or ELF in the VM) -g binary and use lldb (host) / gdb (in VM, Alpine has gdb) to set a breakpoint at a source line and read a parameter/local value — proving the line table + locations are correct. addr2line cross-check: cmaddr2line and llvm-addr2line agree on a .text address.

BUILD: ./build (host clang). 'rm -rf out && ./build' before measuring. Warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). cm_*/CM_*. Host shell is ZSH (pass flags explicitly / use bash). Host macOS has clang/lldb/llvm-dwarfdump/llvm-addr2line; Linux VM (${VM} <x86_64|aarch64>) has gcc/gdb + ${SRX} sysroot.
HARD RULES: DO NOT regress self-host (run_selfhost.sh -> BYTE-IDENTICAL) or the 4 gates (cpp 20/20, sema 28/28, parse 20/20 [out/cmparse], codegen both arches) or M8a dynlink smoke / M8b formats. -g is OPT-IN; the default (no -g) path stays byte-identical. Verify with CLEAN rebuilds. Never emit malformed DWARF silently — gate on llvm-dwarfdump --verify.
`

phase('LineTable')
const line = await agent(`${COMMON}

PHASE 1 — LINE TABLE + MINIMAL CU. Implement cmcc -g emitting .debug_line (the line-number program: address rows mapping .text -> file:line:col, with file/dir tables), a minimal .debug_info CU (DW_TAG_compile_unit with name/comp_dir/producer/low_pc/high_pc/stmt_list/language), .debug_abbrev, .debug_str (+ .debug_line_str if DWARF5), and the needed relocations (CU low_pc / line-program addresses -> .text). ELF first. Wire -g into the driver + emitter (opt-in). VERIFY: llvm-dwarfdump --debug-line shows correct file:line rows for a small program; llvm-dwarfdump --verify is clean for the line section; cmaddr2line (wire it to read .debug_line) and llvm-addr2line AGREE on a .text address -> file:line. Report.
Return JSON: files_changed, dwarf_version, dwarfdump_line_ok, dwarfdump_verify_clean, addr2line_agrees, notes, gates.`,
  { label: 'linetable', phase: 'LineTable', schema: {
    type: 'object', required: ['files_changed', 'dwarf_version', 'dwarfdump_line_ok', 'dwarfdump_verify_clean', 'addr2line_agrees', 'notes', 'gates'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, dwarf_version: { type: 'string' }, dwarfdump_line_ok: { type: 'boolean' },
      dwarfdump_verify_clean: { type: 'boolean' }, addr2line_agrees: { type: 'boolean' }, notes: { type: 'string' }, gates: { type: 'string' } } } })
log(`LineTable: line_ok=${line && line.dwarfdump_line_ok} verify=${line && line.dwarfdump_verify_clean}`)

phase('TypesVars')
const types = await agent(`${COMMON}

Line-table status: ${line ? JSON.stringify(line) : 'unknown'}.
PHASE 2 — SUBPROGRAMS, VARIABLES, TYPES. Extend .debug_info: DW_TAG_subprogram per function (name, low_pc/high_pc, frame_base, DW_AT_external, return type ref); DW_TAG_formal_parameter + DW_TAG_variable for params/locals with DW_AT_location = DW_OP_fbreg(frame-slot offset) (use the backend's actual frame layout); and the type DIE graph: DW_TAG_base_type (all scalar types w/ DW_AT_encoding+byte_size), pointer_type, array_type (with subrange count), const_type/typedef, structure_type + DW_TAG_member (with DW_AT_data_member_location offsets from the layout), enumeration_type + enumerator, subroutine_type. Deterministic DIE ordering + offset references. VERIFY: llvm-dwarfdump --debug-info shows correct subprograms/params/locals/types; --verify clean. Report.
Return JSON: files_changed, subprograms_ok, locals_have_locations, type_dies_ok, dwarfdump_verify_clean, notes, gates.`,
  { label: 'typesvars', phase: 'TypesVars', schema: {
    type: 'object', required: ['files_changed', 'subprograms_ok', 'locals_have_locations', 'type_dies_ok', 'dwarfdump_verify_clean', 'notes', 'gates'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, subprograms_ok: { type: 'boolean' }, locals_have_locations: { type: 'boolean' },
      type_dies_ok: { type: 'boolean' }, dwarfdump_verify_clean: { type: 'boolean' }, notes: { type: 'string' }, gates: { type: 'string' } } } })
log(`TypesVars: subprograms=${types && types.subprograms_ok} locals=${types && types.locals_have_locations}`)

phase('Verify')
const verify = await agent(`${COMMON}

Status: line=${line ? JSON.stringify(line) : '?'} ; types=${types ? JSON.stringify(types) : '?'}.
PHASE 3 — DEBUGGER + NO REGRESSION. The decisive test: build a -g program with cmcc, link it, and drive a REAL debugger:
- ELF in the VM: cmcc -g a small program (e.g. a function with params + a loop), link static, run under gdb in the Alpine VM — set a breakpoint at a SOURCE LINE (break file.c:N), confirm it stops there, 'info locals'/'print param' shows correct values, 'backtrace' shows file:line. (Alpine has gdb; apk add gdb via doas if needed.)
- AND/OR Mach-O on host: cmcc -g -fmt macho, link with clang, lldb 'b file.c:N' + 'frame variable' (DWARF in __DWARF segment — if Mach-O DWARF isn't done, do ELF-in-VM and note Mach-O deferred).
- cmaddr2line on the -g binary matches llvm-addr2line.
- Build a tests/dwarf/ gate (llvm-dwarfdump --verify clean + addr2line agreement + the debugger breakpoint check).
Then CONFIRM NO REGRESSION (clean rebuild): self-host BYTE-IDENTICAL; cpp/sema/parse/codegen gates; default (no -g) objects unchanged. Report honestly what a debugger can do and what's deferred (Mach-O DWARF, .debug_frame/CFI, inlined-subroutine, macros).
Return JSON: debugger_breakpoint_works, debugger_reads_locals, addr2line_agrees, dwarf_verify_clean, selfhost_byte_identical, gates_green, deferred, summary.`,
  { label: 'verify', phase: 'Verify', schema: {
    type: 'object', required: ['debugger_breakpoint_works', 'debugger_reads_locals', 'addr2line_agrees', 'dwarf_verify_clean', 'selfhost_byte_identical', 'gates_green', 'deferred', 'summary'],
    properties: { debugger_breakpoint_works: { type: 'boolean' }, debugger_reads_locals: { type: 'boolean' }, addr2line_agrees: { type: 'boolean' },
      dwarf_verify_clean: { type: 'boolean' }, selfhost_byte_identical: { type: 'boolean' }, gates_green: { type: 'boolean' }, deferred: { type: 'string' }, summary: { type: 'string' } } } })

return { line, types, verify }
