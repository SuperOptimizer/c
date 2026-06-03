export const meta = {
  name: 'cm-m8b-formats',
  description: 'M8b: Mach-O (arm64+x86-64) and COFF/PE read+write in libcm_object + binutils readers; format-matrix {ELF,Mach-O,COFF}x{x86-64,arm64} read/write/link; no self-host regression',
  phases: [
    { title: 'MachO', detail: 'Mach-O mach_header_64 + LC_SEGMENT_64/LC_SYMTAB/relocs read+write; cmcc -c can emit a Mach-O .o that the host linker links + runs' },
    { title: 'COFF', detail: 'COFF/PE IMAGE_FILE_HEADER + section table + COFF symbols/relocs read+write; structurally validated vs llvm-readobj' },
    { title: 'Verify', detail: 'format-matrix gate (read+write+roundtrip both formats both arches), readers (cmreadelf-equivalent) parse them; self-host still byte-identical' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'

const COMMON = `
You are implementing M8b (Mach-O + COFF/PE object formats) of the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (M7: tests/bootstrap/run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — DO NOT REGRESS) and has dynamic ELF linking (M8a, committed). Spec: docs/08-formats-binutils.md (§6 Mach-O/COFF sketch + the format-agnostic object model §2-3) and DECISIONS.md ("ELF first, then Mach-O, then COFF/PE").

CURRENT STATE: libcm_object is format-agnostic by design (cm_object.h has a neutral section/symbol/reloc model; CM_FMT_ELF fully implemented in src/object/cm_elf.c; CM_FMT_MACHO and CM_FMT_COFF are enum slots marked "later" with NO implementation). The neutral model (sections, symbols, relocs, addends) is the seam to fill. cmcc/cmas already produce neutral objects serialized to ELF; the goal is to also serialize/parse Mach-O and COFF, selected by target (e.g. -target arm64-apple-macho / x86_64-apple-macho / x86_64-pc-windows-coff) or an explicit -fmt flag.

M8b GOAL (docs/08 §6 + the "format-matrix" exit sub-gate, {ELF,Mach-O,COFF} x {x86-64,arm64}, read+write+link at the per-cell scope that exists at M8):
- Mach-O 64-bit (cm_macho.c): mach_header_64, LC_SEGMENT_64 (+ sections), LC_SYMTAB/LC_DYSYMTAB, nlist_64 symbols, relocation_info / scattered relocs, the x86_64 (X86_64_RELOC_*) and arm64 (ARM64_RELOC_*) reloc kinds, map our neutral relocs <-> Mach-O. Read AND write. This HOST IS macOS — use the system 'otool -lvr', 'nm', 'ld', and clang as oracles: a cmcc-emitted Mach-O .o should be linkable by the host ld and RUN natively (x86_64 + arm64-macos), and our reader must agree with otool on a clang-emitted .o.
- COFF/PE (cm_coff.c): IMAGE_FILE_HEADER, section table, COFF symbols + string table, IMAGE_REL_AMD64_* / IMAGE_REL_ARM64_* relocs, map neutral <-> COFF. Read AND write. Validate structurally with llvm-readobj (the host has llvm tools) — byte-level COFF roundtrip + llvm-readobj agreement; native execution is not available (no Windows), so COFF is structural+roundtrip-gated.
- Wire format selection into cm_object emit/read (and cmas/cmcc/cmreadelf/cmnm/cmobjdump as needed) so the binutils readers handle all three formats.

BUILD: ./build (host clang). 'rm -rf out && ./build' before measuring (no header-dep tracking). Warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). cm_*/CM_*. Host shell is ZSH (pass flags explicitly / use bash). Host is macOS (otool/nm/ld/clang/llvm-readobj available as oracles); Linux VM at ${VM} for ELF exec. Determinism load-bearing (sorted tables, no input-order leakage).
HARD RULES: DO NOT regress self-host (run tests/bootstrap/run_selfhost.sh -> must still print BYTE-IDENTICAL) or the 4 gates (cpp 20/20, sema 28/28, parse 20/20 [./out/parse_conformance out/cmparse tests/parse], codegen both arches) or M8a dynlink (tests/dynlink/run_loader_smoke.sh). ELF path UNCHANGED (default). Verify with CLEAN rebuilds. Fix root causes; never emit malformed objects silently — validate against the oracle.
`

phase('MachO')
const macho = await agent(`${COMMON}

PHASE 1 — MACH-O. Implement Mach-O 64-bit read+write in src/object/cm_macho.c, mapping the neutral cm_object model: mach_header_64, LC_SEGMENT_64 + sections, LC_SYMTAB/LC_DYSYMTAB, nlist_64, relocation_info (x86_64 X86_64_RELOC_* and arm64 ARM64_RELOC_*). Wire a target/-fmt selection so cmcc -c can emit a Mach-O .o. VERIFY with the macOS host oracle: (a) write — cmcc emits a Mach-O .o for a small program; 'otool -lvr' parses it; the host 'ld'/clang links it into a native exe that RUNS with the right exit code (do BOTH x86_64-apple and arm64-apple — this host can run arm64 natively, and x86_64 via Rosetta or at least link+otool-verify); (b) read — our reader on a clang-emitted .o agrees with otool on sections/symbols/relocs. Report what writes/reads/links/runs.
Return JSON: files_changed, macho_write_ok, macho_read_ok, links_and_runs_native (which arches), otool_agrees, notes, gates.`,
  { label: 'macho', phase: 'MachO', schema: {
    type: 'object', required: ['files_changed', 'macho_write_ok', 'macho_read_ok', 'links_and_runs_native', 'otool_agrees', 'notes', 'gates'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, macho_write_ok: { type: 'boolean' }, macho_read_ok: { type: 'boolean' },
      links_and_runs_native: { type: 'string' }, otool_agrees: { type: 'boolean' }, notes: { type: 'string' }, gates: { type: 'string' } } } })
log(`MachO: write=${macho && macho.macho_write_ok} runs=${macho ? macho.links_and_runs_native : '?'}`)

phase('COFF')
const coff = await agent(`${COMMON}

Mach-O status: ${macho ? JSON.stringify(macho) : 'unknown'}.
PHASE 2 — COFF/PE. Implement COFF object read+write in src/object/cm_coff.c mapping the neutral model: IMAGE_FILE_HEADER, section table, COFF symbols + string table, IMAGE_REL_AMD64_* and IMAGE_REL_ARM64_* relocs. Wire -fmt/target selection so cmcc -c can emit a COFF .o (x86_64 + arm64). VERIFY structurally (no Windows to run on): llvm-readobj parses the cmcc-emitted COFF and agrees on header/sections/symbols/relocs; a write->read->write byte roundtrip is stable; our reader agrees with llvm-readobj on a clang-emitted COFF (clang -target x86_64-pc-windows-msvc -c). Report.
Return JSON: files_changed, coff_write_ok, coff_read_ok, llvm_readobj_agrees, roundtrip_stable, notes, gates.`,
  { label: 'coff', phase: 'COFF', schema: {
    type: 'object', required: ['files_changed', 'coff_write_ok', 'coff_read_ok', 'llvm_readobj_agrees', 'roundtrip_stable', 'notes', 'gates'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, coff_write_ok: { type: 'boolean' }, coff_read_ok: { type: 'boolean' },
      llvm_readobj_agrees: { type: 'boolean' }, roundtrip_stable: { type: 'boolean' }, notes: { type: 'string' }, gates: { type: 'string' } } } })
log(`COFF: write=${coff && coff.coff_write_ok} llvm_ok=${coff && coff.llvm_readobj_agrees}`)

phase('Verify')
const verify = await agent(`${COMMON}

Mach-O: ${macho ? JSON.stringify(macho) : '?'}; COFF: ${coff ? JSON.stringify(coff) : '?'}.
PHASE 3 — FORMAT-MATRIX + NO REGRESSION. Build tests/formats/ a format-matrix gate: for {ELF, Mach-O, COFF} x {x86-64, arm64} at the in-scope per-cell level — write a .o with cmcc, read it back with our reader, roundtrip byte-stable, and cross-check vs the native oracle (otool for Mach-O, llvm-readobj for COFF, readelf/cmreadelf for ELF); Mach-O additionally links+runs natively on this macOS host (x86_64 and/or arm64). Wire the binutils readers (cmreadelf/cmnm/cmobjdump) to dispatch on format. Then CONFIRM NO REGRESSION on a CLEAN rebuild: self-host bootstrap still BYTE-IDENTICAL; cpp/sema/parse/codegen gates; M8a dynlink smoke. Report honestly per-cell what passes and what's deferred.
Return JSON: format_matrix (per-cell pass summary), macho_runs_native, coff_structural_ok, readers_dispatch, selfhost_byte_identical, gates_green, deferred, summary.`,
  { label: 'verify', phase: 'Verify', schema: {
    type: 'object', required: ['format_matrix', 'macho_runs_native', 'coff_structural_ok', 'readers_dispatch', 'selfhost_byte_identical', 'gates_green', 'deferred', 'summary'],
    properties: { format_matrix: { type: 'string' }, macho_runs_native: { type: 'boolean' }, coff_structural_ok: { type: 'boolean' },
      readers_dispatch: { type: 'boolean' }, selfhost_byte_identical: { type: 'boolean' }, gates_green: { type: 'boolean' }, deferred: { type: 'string' }, summary: { type: 'string' } } } })

return { macho, coff, verify }
