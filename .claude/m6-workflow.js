export const meta = {
  name: 'cm-m6-binutils-link',
  description: 'Implement M6: libcm_object (ELF+CMO) + integrated emitter + cmas + cmld + cmar + binutils -> REMOVE system as/ld scaffolding, per docs/08,09',
  phases: [
    { title: 'ObjSeam', detail: 'libcm_object: format-neutral model + ELF64 read/write (byte-exact) + CMO + relocation tables — the shared seam' },
    { title: 'Tools', detail: 'integrated emitter+cmas, cmld(static)+cmar, binutils suite — parallel against libcm_object' },
    { title: 'Integrate', detail: 'emitter default, crt objects, re-pass vertical-42/exec/csmith via cmas+cmld+cmar both arches, REMOVE as/ld, binutils-conformance' },
    { title: 'Review', detail: 'adversarial: ELF external-compat byte-exactness, reloc breadth, asm-path equivalence, determinism, scaffolding truly gone' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'

const COMMON = `
You are implementing M6 of the **cm** C toolchain in pure C23. Working dir: ${ROOT}.
Authoritative spec: docs/08-formats-binutils.md (§2 libcm_object model, §3 CMO, §4 relocations, §5 ELF64 read+write external-compat, §7 archives, §8 binutils suite, §11 differential testing), docs/09-as-ld-loader.md (§3 cmas, §5 cmld static linking, §7 archives/cmar), docs/07 §5 (the -S text the emitter/cmas must agree on), docs/13-resolutions.md (locked: default .o = ELF, CMO only for -flto §01-OQ1; per-field timestamp policy — CMO omits, ELF/ar uses SOURCE_DATE_EPOCH default 0 §00-OQ2; single canonical asm syntax per target, cmas accepts what -S emits §07-OQ4).

GOAL OF M6 (docs/12 M6 gate — the ★ SCAFFOLDING-REMOVAL GATE ★): replace the system as/ld scaffolding. Ship the INTEGRATED object emitter as cmcc's default fast path PLUS standalone cmas; ship cmld (static link), cmar, and the binutils readers. At the end, system as/ld (and the clang cross-assembler + ld.lld scaffolding) are REMOVED from the build/test graph: cmcc -> cmas -> cmld -> cmar is the ONLY object/link path. Exit gate: binutils-conformance clean (our ELF objects link with gcc/clang objects and vice versa — EXTERNAL byte-compat, brief §Dual-format; cmld consumes a system .a; binutils readers agree with llvm-readelf/objdump/nm on an object corpus); vertical-42 + the M5 exec-conformance/csmith-diff levels RE-PASS using cmas+cmld+cmar only, on BOTH x86-64 and arm64; all emitted objects/exes byte-identical (sorted symbol tables, no timestamps — SOURCE_DATE_EPOCH).

M0-M5 ARE DONE AND COMMITTED -- build on them, do not reimplement.
- M0 src/support/ (arenas, vectors, sort, interner, io, textout, apint), src/diag/. M1 src/cpp/. M2 src/parse/. M3 src/sema/. M4 src/ir/ (CMIR + verifier). M5 src/opt/ (pass manager + -O2 pipeline).
- src/codegen/: cm_lower, cm_target (dual-target desc), cm_mir + cm_regalloc, x86/arm64 isel + EMIT (currently -S TEXT only), cm_compile. out/cmcc currently: cmcc -S -target T-linux -> [SCAFFOLD: clang -target T-linux-gnu -c] -> [SCAFFOLD: ld.lld -static + src/rt/crt0_T.s]. M6 REPLACES the two scaffold steps with our own cmas + cmld.
- src/rt/: crt0_x86_64.s, crt0_aarch64.s (raw exit syscall). M6 should assemble these with OUR cmas.
- Execution: ${VM} <x86_64|aarch64> <static-elf> -> exits with the ELF exit code. Both VMs work.
- Reference tools for the differential: /opt/homebrew/opt/llvm/bin/llvm-readelf, llvm-objdump, llvm-nm; clang (as a foreign ELF producer for interop tests); /usr/bin/nm. csmith 2.3.0 installed.
- build.c is the declarative-C-graph build tool; extend node tables in the existing style. CRITICAL: by end of M6, build.c and all test harnesses must NOT invoke system as / ld / clang-as / ld.lld for the cm object/link path (a CI check must fail if they appear).

HARD RULES: pure C23, clang -std=c23 -pedantic-errors -Wall -Wextra ZERO warnings. cm_*/CM_*. No global mutable state, no static non-const state-carrying locals. [[nodiscard]]+cm_status+CM_TRY. DETERMINISM (docs/02 §7, docs/08): emitted ELF/CMO/archives byte-identical across runs; sorted symbol tables (never hash-order); NO timestamps (CMO omits; ELF/ar metadata from SOURCE_DATE_EPOCH default 0); no addresses leaking; no host qsort/printf/time reaching output. EXTERNAL ELF COMPAT must be byte-plausible to gcc/clang/lld/GNU ld — the differential harness (llvm-readelf/objdump + real interop links) is the authority, not intuition. The MC layer (encoder) is shared by the integrated emitter, cmas, and cmobjdump (decode) per docs/07 §5 — ONE encoder/decoder table pair per target.

New code: src/object/ (libcm_object), src/as/ (cmas), src/ld/ (cmld), src/ar/ (cmar), src/binutils/ (the suite). Write real, compiling, warning-clean C23.
`

// ---------------------------------------------------------------------------
phase('ObjSeam')

const seam = await agent(`${COMMON}

PHASE 1 — THE libcm_object SEAM (you run alone; emitter, cmas, cmld, cmar, binutils ALL build on this). External ELF byte-exactness starts here.

Read docs/08 §2 (the format-neutral model: cm_obj / cm_section / cm_symbol / cm_reloc + cm_obj_read/write/verify; pluggable format backends; cm_obj_sniff for CMO-vs-ELF auto-detect), §3 (CMO in-house format: fixed-size LE, naturally aligned, versioned, mmap-parseable, O(1) tables, NO timestamps), §4 (the arch-neutral relocation model + the per-target mapping to R_X86_64_* and R_AARCH64_*), §5 (ELF64 read + write, externally compatible: Elf64_Ehdr/Shdr/Phdr/Sym/Rela, section/symbol/string tables, the relocation types a C toolchain emits). Also docs/07 §5.1 (the MC layer: emit_label/emit_inst/emit_bytes/emit_reloc/emit_cfi vtable — the encoder shared by emitter+cmas+objdump).

Produce under src/object/:
1. cm_object.h / cm_object.c — the format-neutral model (cm_obj, cm_section, cm_symbol, cm_reloc, enums for symbol binding/type/visibility, section kinds), and cm_obj_read()/cm_obj_write()/cm_obj_verify()/cm_obj_sniff() dispatching to format backends. Arena-owned, deterministic (sorted symbol/section emission).
2. cm_elf.h / cm_elf.c — ELF64 reader AND writer, EXTERNALLY byte-compatible. Writer: emit ET_REL objects + ET_EXEC static executables for x86-64 and arm64 with correct Elf64 headers, section headers, symbol table (.symtab/.strtab), .shstrtab, and .rela.text relocations. Reader: parse what gcc/clang/lld emit (ET_REL/ET_EXEC, Shdr/Phdr/Sym/Rela, both REL and RELA — synthesize addends from REL). NO timestamps; SOURCE_DATE_EPOCH where a field conventionally carries one. This is THE external-compat surface; design it to pass llvm-readelf and to link against clang objects.
3. cm_cmo.h / cm_cmo.c — the CMO in-house format (self-compatible only; clean, versioned, no timestamps). Reader+writer.
4. cm_reloc.h / cm_reloc.c — the arch-neutral relocation kinds + the mapping tables to R_X86_64_{64,PC32,PLT32,32S,...} and R_AARCH64_{ABS64,CALL26,ADR_PREL_PG_HI21,ADD_ABS_LO12_NC,...} — at least the set the -O0..-O2 codegen + crt0 need (abs64, pc-relative call, page+lo12 for arm64 addressing). Addend semantics defined here.
5. cm_mc.h — the shared MC encoder vtable (docs/07 §5.1) IF not already in src/codegen; the integrated emitter and cmas both drive it to produce cm_obj sections+relocs, and cmobjdump decodes. If the codegen already has an emit abstraction, extend/wrap it; coordinate so there is ONE encoder per target. (You may place the per-target instruction encode/decode tables here or reference codegen's; the key is a single source of truth.)

VERIFY: every .c compiles -fsyntax-only clean (-Isrc/support -Isrc/diag -Isrc/ir -Isrc/codegen -Isrc/object). Scratch test: write a tiny ELF ET_REL object via the writer (one .text with a couple of bytes + one symbol + one reloc), run llvm-readelf -h -S -s -r on it and confirm it parses as a valid x86-64 (and arm64) ELF object; read it back with your reader and assert round-trip; also write+read a CMO. Delete scratch before returning.

Return JSON: files; verbatim cm_obj/cm_section/cm_symbol/cm_reloc structs; the cm_obj_read/write/verify/sniff API; the ELF writer/reader entry points; the relocation kind enum + arch mapping; and the MC encoder vtable. Be precise -- all M6 tools depend on these.`,
  { label: 'obj-seam', phase: 'ObjSeam', schema: {
    type: 'object', required: ['ok', 'files', 'model_api', 'elf_api', 'cmo_api', 'reloc_api', 'mc_api', 'notes'],
    properties: {
      ok: { type: 'boolean' }, files: { type: 'array', items: { type: 'string' } },
      model_api: { type: 'string' }, elf_api: { type: 'string' }, cmo_api: { type: 'string' },
      reloc_api: { type: 'string' }, mc_api: { type: 'string' }, notes: { type: 'string' },
    },
  }})

if (!seam || !seam.ok) { log('OBJECT SEAM FAILED — aborting M6.'); return { aborted: 'obj-seam', seam } }
log('libcm_object seam done. Emitter/cmas/cmld/cmar/binutils build on it.')

const SHARED = `
The libcm_object seam is done. USE THESE REAL APIs verbatim:
== model (cm_obj/section/symbol/reloc + read/write/verify/sniff) == ${seam.model_api}
== ELF64 reader+writer == ${seam.elf_api}
== CMO == ${seam.cmo_api}
== relocation kinds + arch mapping == ${seam.reloc_api}
== MC encoder vtable == ${seam.mc_api}
Seam files: ${JSON.stringify(seam.files)}
`

// ---------------------------------------------------------------------------
phase('Tools')

const PARTS = [
  { key: 'emitter-cmas', prompt: `${COMMON}\n${SHARED}

PHASE 2 — PART A: the INTEGRATED OBJECT EMITTER + standalone cmas.
Read docs/07 §5 (integrated emitter is the default fast path; drives the MC encoder -> cm_obj sections+relocs -> ELF/CMO writer) and docs/09 §3 (cmas: assembly text -> one relocatable object; must parse EXACTLY what cmcc -S emits, AT&T x86-64 + gas/UAL arm64; two-pass; directives .text/.data/.globl/.section/.byte/.quad/labels/.cfi; asm-path equivalence: cmcc -c foo.c ≡ cmcc -S foo.c && cmas foo.s).
Produce: src/codegen integration so cmcc gains an INTEGRATED emit path (CMIR/MIR -> MC encoder -> cm_obj -> ELF writer) producing a .o directly (no text round-trip) -- this becomes the -c default. AND src/as/cmas_main.c + the asm parser (src/as/cm_asm_parse.c) building out/cmas: parse our -S text via the shared instruction tables -> cm_obj -> writer. Both must drive the SAME MC encoder (one source of truth). Default output format ELF (CMO under --format=cmo).
VERIFY -fsyntax-only clean. Return JSON {files, compile_ok, summary}.` },
  { key: 'cmld-cmar', prompt: `${COMMON}\n${SHARED}

PHASE 2 — PART B: cmld (static linker) + cmar (archiver).
Read docs/09 §5 (cmld static linking: input resolution + archive semantics incl --start-group, symbol resolution rules — strong/weak/common/multiple-def/unresolved, default section->segment layout producing a static ET_EXEC, relocation application using the cm_reloc tables, _start entry) and docs/08 §7 (archives: static .a System V format + thin; cmar archiver + ranlib symbol index).
Produce: src/ld/cmld_main.c + the linker core (input loading via cm_obj_read accepting MIXED CMO+ELF inputs, global symbol table, resolution, layout, relocation, ELF ET_EXEC static output) building out/cmld; src/ar/cmar_main.c building out/cmar (create/extract/list .a + ranlib symbol index, deterministic, no timestamps). cmld must: link our objects into a runnable static ELF, AND consume a system .a / foreign clang .o (external compat). Produce byte-identical output (sorted symbols, SOURCE_DATE_EPOCH).
VERIFY -fsyntax-only clean. Return JSON {files, compile_ok, summary}.` },
  { key: 'binutils', prompt: `${COMMON}\n${SHARED}

PHASE 2 — PART C: the binutils suite (readers, bimodal CMO+ELF).
Read docs/08 §8. Produce under src/binutils/ (each a small main + shared via libcm_object): cmnm (list symbols, rivals nm), cmreadelf (ELF structural dump: -h header, -S sections, -s symbols, -r relocations, -l program headers — must match llvm-readelf semantics for the differential), cmobjdump (disassemble .text via the MC DECODER + dump sections), cmsize (section sizes), cmstrings (printable strings), cmstrip + cmobjcopy (copy/convert/transform/remove sections — cmstrip is a cmobjcopy subset), cmaddr2line (address->file:line via debug line info if present, else best-effort). All bimodal (cm_obj_sniff auto-detects CMO vs ELF). Deterministic output. Focus on cmnm/cmreadelf/cmobjdump correctness (those drive the differential gate); the rest can be solid-but-minimal.
VERIFY -fsyntax-only clean. Return JSON {files, compile_ok, summary}.` },
]

const tools = await pipeline(
  PARTS,
  p => agent(p.prompt, { label: `impl:${p.key}`, phase: 'Tools', schema: {
    type: 'object', required: ['files', 'compile_ok', 'summary'],
    properties: { files: { type: 'array', items: { type: 'string' } }, compile_ok: { type: 'boolean' }, summary: { type: 'string' } },
  }}).then(r => ({ ...r, key: p.key })),
)
log(`Tools: ${tools.filter(Boolean).map(r => `${r.key}:${r.compile_ok?'ok':'FAIL'}`).join(' ')}`)

// ---------------------------------------------------------------------------
phase('Integrate')

const integrate = await agent(`${COMMON}\n${SHARED}

PHASE 3 — INTEGRATION: make cmas+cmld+cmar the ONLY path, REMOVE scaffolding, pass binutils-conformance + re-pass everything.
Tools delivered:
${tools.filter(Boolean).map(r => `- ${r.key}: ${JSON.stringify(r.files)} compile_ok=${r.compile_ok}\n  ${r.summary}`).join('\n')}

Steps:
1. Make cmcc -c default to the INTEGRATED emitter (CMIR->MC->cm_obj->ELF), and the executable path drive OUR cmas (for -S->.o) + OUR cmld (link) + crt0 assembled by cmas. Resolve all seam errors (emitter<->object<->cmas<->cmld<->cmar). Assert asm-path equivalence: cmcc -c foo.c produces a cm_obj equivalent to cmcc -S foo.c && cmas foo.s (same .text bytes + relocations; ideally byte-identical object).
2. REMOVE THE SCAFFOLDING: edit build.c and ALL test harnesses (tests/codegen/run_codegen_conformance.sh, tests/opt/csmith_diff.sh, etc.) so the cm object/link path uses out/cmas + out/cmld + out/cmar ONLY -- no clang -c, no ld.lld, no system as/ld for cm outputs. (clang/lld may still be used ONLY as the foreign-producer in interop differential tests, never to build cm's own objects/exes.) Add a CI check (a build.c target or test) that greps the build/test graph and FAILS if as/ld/ld.lld/clang-as appear in the cm path.
3. Edit build.c: add src/object/*.c, src/as/*.c, src/ld/*.c, src/ar/*.c, src/binutils/*.c nodes (-Isrc/object etc.), link the new binaries (cmas/cmld/cmar/cmnm/cmreadelf/cmobjdump/cmsize/cmstrings/cmstrip/cmobjcopy/cmaddr2line), and add binutils-conformance + the re-pass test nodes.
4. RE-PASS THE GATES via cmas+cmld+cmar only, BOTH arches: vertical-42 exits 42; the M4 exec-conformance corpus; a csmith-diff batch (e.g. 30) at -O2 -- all CLEAN, no miscompiles, no scaffolding. Run via ${VM}.
5. binutils-conformance (tests/binutils/): (a) EXTERNAL COMPAT both directions: our cmcc -c .o links with a clang-produced .o via cmld into a running exe; a clang/lld link consumes OUR .o; cmld consumes a system/Alpine .a. (b) READER AGREEMENT: cmreadelf -h/-S/-s/-r and cmnm and cmobjdump agree with llvm-readelf/llvm-nm/llvm-objdump on an object corpus (our objects + clang objects). (c) DETERMINISM: emitted .o/.a/exe byte-identical across two runs. Report which checks pass.

Do real edits until: ./build clean (zero warnings); scaffolding GONE (the CI grep check passes); vertical-42 + exec-conformance + csmith batch re-pass via our tools on both arches; binutils-conformance external-compat + reader-agreement + determinism pass; no regression (cpp-torture/parse/sema/ir-roundtrip green, now all through our pipeline); second ./build up-to-date.
Return JSON -- be explicit about external-compat results (both directions), which arches re-passed, and confirmation the scaffolding is removed.`,
  { label: 'integrate', phase: 'Integrate', schema: {
    type: 'object', required: ['builds', 'scaffolding_removed', 'vertical42_both', 'exec_conformance', 'csmith_clean', 'extern_compat_ours_links_theirs', 'extern_compat_theirs_links_ours', 'reader_agreement', 'determinism_pass', 'no_regression', 'remaining_issues', 'summary'],
    properties: {
      builds: { type: 'boolean' }, scaffolding_removed: { type: 'boolean' },
      vertical42_both: { type: 'boolean' }, exec_conformance: { type: 'string' }, csmith_clean: { type: 'boolean' },
      extern_compat_ours_links_theirs: { type: 'boolean' }, extern_compat_theirs_links_ours: { type: 'boolean' },
      reader_agreement: { type: 'string' }, determinism_pass: { type: 'boolean' },
      no_regression: { type: 'boolean' }, remaining_issues: { type: 'array', items: { type: 'string' } }, summary: { type: 'string' },
    },
  }})

// ---------------------------------------------------------------------------
phase('Review')

const review = await agent(`${COMMON}\n${SHARED}

PHASE 4 — ADVERSARIAL REVIEW of M6 (the scaffolding-removal gate — removing the safety net; regressions here block everything downstream). Read src/object/, src/as/, src/ld/, src/ar/, src/binutils/ and build/run probes.
Integration report: ${JSON.stringify(integrate)}

Priority checks:
1. SCAFFOLDING TRULY GONE: grep the entire build.c + every test harness for 'clang ', ' as ', 'ld.lld', '/usr/bin/ld', system-assembler invocations on cm outputs. The ONLY permitted clang/lld use is as a foreign ELF producer in interop differential tests. Confirm the CI check actually fails when as/ld are reintroduced (test it).
2. ELF EXTERNAL BYTE-EXACTNESS: run llvm-readelf -a and llvm-objdump -dr on our objects AND executables; compare structure against clang's for the same trivial input. Our .o must link (via real lld AND via our cmld) with a clang .o BOTH directions and the result must RUN (exit code) on the VM. cmld must consume a real Alpine/system .a. Reloc types correct for both arches (R_X86_64_*, R_AARCH64_* page/lo12).
3. ASM-PATH EQUIVALENCE (determinism/self-host depends on it): cmcc -c foo.c vs cmcc -S foo.c && cmas foo.s produce equivalent objects (same .text + relocs; ideally byte-identical). Check several inputs; a mismatch is a blocker (it breaks M7 self-host determinism).
4. DETERMINISM: emitted .o/.a/exe byte-identical across two runs (re-run yourself); symbol tables sorted; NO timestamps (check ar headers + ELF); SOURCE_DATE_EPOCH honored; no host qsort/printf/time. A nondeterministic object is a self-host blocker.
5. MISCOMPILE/LINK CORRECTNESS: re-run a fresh csmith-diff batch (e.g. 30-50) at -O2 through cmcc(integrated)+cmld on BOTH arches vs reference -- zero miscompiles (the new emitter/linker must not introduce them). vertical-42 + exec-conformance both arches via our tools.
6. binutils reader agreement: cmreadelf/cmnm/cmobjdump vs llvm tools on a corpus -- differences must be cosmetic (formatting) not semantic (wrong symbol/section/reloc/addr).
7. No regression: full suite (cpp-torture/parse/sema/ir-roundtrip/codegen/opt) green through the now-scaffolding-free pipeline; warning-clean; no global mutable / static state-carrying locals.

For each finding: file:line, severity, fix. Fix blockers/majors yourself (ESPECIALLY any miscompile, nondeterminism, asm-path mismatch, or external-compat failure) and re-verify. Report fixed vs remaining, external-compat status both directions, and confirm scaffolding removal holds.
Return JSON.`,
  { label: 'review', phase: 'Review', schema: {
    type: 'object', required: ['verdict', 'findings', 'fixed', 'still_builds', 'scaffolding_gone', 'extern_compat_both_ways', 'csmith_clean', 'determinism_ok', 'summary'],
    properties: {
      verdict: { type: 'string', enum: ['clean', 'fixed-all-blockers', 'blockers-remain'] },
      findings: { type: 'array', items: { type: 'object', properties: {
        file: { type: 'string' }, severity: { type: 'string' }, issue: { type: 'string' }, status: { type: 'string' } } } },
      fixed: { type: 'array', items: { type: 'string' } },
      still_builds: { type: 'boolean' }, scaffolding_gone: { type: 'boolean' },
      extern_compat_both_ways: { type: 'boolean' }, csmith_clean: { type: 'boolean' }, determinism_ok: { type: 'boolean' }, summary: { type: 'string' },
    },
  }})

return {
  obj_seam: { ok: seam.ok, files: seam.files },
  tools: tools.filter(Boolean).map(r => ({ key: r.key, compile_ok: r.compile_ok, files: r.files })),
  integrate, review,
}
