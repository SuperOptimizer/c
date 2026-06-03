export const meta = {
  name: 'cm-m8a-dynamic-linking',
  description: 'M8a: grow cmld to emit dynamic ELF (PIE exe + shared .so: .dynamic/PLT/GOT/dynsym/DT_NEEDED + dynamic relocations), and build cmld.so the runtime loader; verify dynlink-suite, no self-host regression',
  phases: [
    { title: 'Design', detail: 'survey current static-only cmld + docs/09 §6 dynamic spec; plan .dynamic/PLT/GOT/dynsym + reloc set + cmld.so scope' },
    { title: 'EmitDynamic', detail: 'cmld -shared / dynamic-exe: .dynamic, .dynsym/.dynstr/.hash, PLT/GOT, R_*_RELATIVE/GLOB_DAT/JUMP_SLOT, DT_NEEDED, PT_INTERP/PT_DYNAMIC' },
    { title: 'Loader', detail: 'cmld.so runtime linker: map segments, apply RELATIVE/GLOB_DAT relocs, lazy PLT bind, TLS, init/fini; no-malloc bring-up' },
    { title: 'Verify', detail: 'dynlink-suite: a cmld-built dynamic exe + .so loads and runs (via cmld.so AND musl ld.so interop); self-host bootstrap still byte-identical' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'

const COMMON = `
You are implementing M8a (DYNAMIC LINKING) of the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (M7 done: 3-stage bootstrap stage2==stage3 byte-identical via tests/bootstrap/run_selfhost.sh — DO NOT REGRESS IT). Spec: docs/09-as-ld-loader.md (esp. §6 dynamic output + cmld.so) and docs/08 (ELF dynamic section/reloc bytes).

CURRENT STATE: cmld is STATIC-ONLY (no -shared, no .dynamic/PLT/GOT/dynsym, no runtime loader). cmas/cmld/libcm_object exist and are solid for static ELF on x86-64 + arm64. The GOT-building + TLS work from the static linker (src/ld/cmld_link.c) is a foundation to build on. The VM (Alpine, x86_64 port 2322 / aarch64 2222, key /Users/forrest/cm-vm/id_cm) has musl's dynamic loader (/lib/ld-musl-x86_64.so.1) + gcc — use it as the interop oracle (load a cmld-built .so with musl ld.so; load a gcc-built .so with cmld.so).

M8a GOAL (docs/09 §6, exit sub-gate "dynlink-suite"):
1. cmld emits DYNAMIC images: a dynamic executable (PT_INTERP + PT_DYNAMIC) and a shared object (-shared, ET_DYN). Build .dynamic (DT_NEEDED/DT_HASH/DT_STRTAB/DT_SYMTAB/DT_RELA/DT_PLTGOT/DT_INIT/DT_FINI...), .dynsym/.dynstr, a symbol hash (.hash or .gnu.hash), PLT+GOT, and dynamic relocations (x86-64: R_X86_64_RELATIVE, GLOB_DAT, JUMP_SLOT, COPY; arm64: R_AARCH64_RELATIVE, GLOB_DAT, JUMP_SLOT). PIE support (ET_DYN exe). Deterministic (sorted dynsym/reloc tables, docs/09 §determinism).
2. cmld.so — the runtime loader (src/ld/ + a cmrt entry): a no-malloc, position-independent loader that maps PT_LOAD segments, reads its own .dynamic, resolves DT_NEEDED, applies RELATIVE + GLOB_DAT (+ JUMP_SLOT eager initially; lazy PLT binding as a refinement), sets up TLS, runs DT_INIT/DT_INIT_ARRAY then the program, runs DT_FINI on exit. It is the PT_INTERP of cmld-built dynamic exes.
Start x86-64; arm64 is co-equal but ship x86-64 first (docs/09 §"shipped reloc tables are x86-64"). Lazy binding + symbol versioning can be refinements; correctness first (eager binding OK for the exit gate).

BUILD: ./build (host clang for the toolchain). 'rm -rf out && ./build' before measuring (no header-dep tracking). Warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). cm_*/CM_*. Host shell is ZSH (no word-split of unquoted vars — pass flags explicitly or use bash scripts). VM exec: ${VM} <x86_64|aarch64> <elf>; retry infra 124/125/139. Sysroot at ${SRX} (-isystem gcc-include + include, explicit).
HARD RULES: DO NOT regress the self-host gate (run tests/bootstrap/run_selfhost.sh -> must still print "BYTE-IDENTICAL: stage2 == stage3") or the 4 gates (cpp 20/20, sema 28/28, parse 20/20 [./out/parse_conformance out/cmparse tests/parse], codegen both arches). Determinism is load-bearing. Fix root causes; never silently miscompile. Verify with CLEAN rebuilds.
`

phase('Design')
const design = await agent(`${COMMON}

PHASE 1 — DESIGN. Survey src/ld/cmld_link.c (static linker, existing GOT/TLS), src/object/ (ELF emit/read), and docs/09 §6 + docs/08 dynamic-section/reloc spec. Produce a concrete plan: the exact section/segment additions (.dynamic, .dynsym, .dynstr, .hash/.gnu.hash, .plt, .got.plt, .rela.dyn, .rela.plt), the DT_* entries, the dynamic reloc types to support first (x86-64 RELATIVE/GLOB_DAT/JUMP_SLOT), how cmld decides static-vs-dynamic-exe-vs-shared, and the cmld.so loader architecture (entry, self-relocation, segment mapping via mmap, reloc application, TLS, init/fini, PT_INTERP wiring). Identify what in the existing static GOT code is reusable. Define a minimal dynlink-suite test plan (build a .so with cmld, a dynamic exe linking it, run via cmld.so AND via musl ld.so; reverse: cmld.so loads a gcc-built .so).
Return JSON: plan, sections_segments, dt_entries, reloc_types_first, loader_arch, reusable_from_static, test_plan.`,
  { label: 'design', phase: 'Design', schema: {
    type: 'object', required: ['plan', 'sections_segments', 'dt_entries', 'reloc_types_first', 'loader_arch', 'reusable_from_static', 'test_plan'],
    properties: { plan: { type: 'string' }, sections_segments: { type: 'string' }, dt_entries: { type: 'string' },
      reloc_types_first: { type: 'string' }, loader_arch: { type: 'string' }, reusable_from_static: { type: 'string' }, test_plan: { type: 'string' } } } })
log(`Design: ${design ? design.reloc_types_first : 'n/a'}`)

phase('EmitDynamic')
const emit = await agent(`${COMMON}

Design: ${design ? JSON.stringify(design) : 'proceed from docs/09 §6'}.
PHASE 2 — cmld DYNAMIC OUTPUT. Implement cmld emitting dynamic ELF on x86-64: add -shared (ET_DYN) and dynamic-executable modes; build .dynamic/.dynsym/.dynstr/.hash, PLT+GOT (.plt/.got.plt), .rela.dyn (RELATIVE, GLOB_DAT) + .rela.plt (JUMP_SLOT), DT_NEEDED for shared deps, PT_INTERP (pointing at cmld.so) + PT_DYNAMIC program headers, PIE. Keep static linking unchanged (default). Deterministic tables.
VERIFY incrementally with the musl oracle: a cmld-built shared .so must load under musl ld.so in the VM (a dynamic exe built by gcc linking the cmld .so resolves+runs); and cmreadelf -d/-r parses the dynamic section. Report what loads/runs.
Return JSON: modes_added, files_changed, so_loads_under_musl (bool), dynexe_runs (bool), cmreadelf_parses (bool), notes, gates.`,
  { label: 'emit-dynamic', phase: 'EmitDynamic', schema: {
    type: 'object', required: ['modes_added', 'files_changed', 'so_loads_under_musl', 'dynexe_runs', 'cmreadelf_parses', 'notes', 'gates'],
    properties: { modes_added: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } },
      so_loads_under_musl: { type: 'boolean' }, dynexe_runs: { type: 'boolean' }, cmreadelf_parses: { type: 'boolean' }, notes: { type: 'string' }, gates: { type: 'string' } } } })
log(`EmitDynamic: so_loads_musl=${emit && emit.so_loads_under_musl} dynexe=${emit && emit.dynexe_runs}`)

phase('Loader')
const loader = await agent(`${COMMON}

cmld dynamic output status: ${emit ? JSON.stringify(emit) : 'unknown'}.
PHASE 3 — cmld.so RUNTIME LOADER. Implement cmld.so (docs/09 §"cmld.so"): a no-malloc, position-independent ELF loader. It self-relocates (apply its own RELATIVE relocs before using globals), then for the program: mmap PT_LOAD segments, parse .dynamic, load DT_NEEDED dependencies (search standard paths), apply RELATIVE + GLOB_DAT relocations, resolve + apply JUMP_SLOT (eager bind is fine for the gate; lazy as refinement), set up TLS (initial-exec), run DT_INIT/DT_INIT_ARRAY, jump to the entry, run DT_FINI on exit. Wire it as the PT_INTERP of cmld-built dynamic exes. Build+test in the VM: a cmld-built dynamic exe with PT_INTERP=cmld.so runs correctly under cmld.so; cmld.so can also load a gcc-built .so (interop).
Return JSON: loader_works (bool), self_relocates (bool), loads_cmld_exe (bool), loads_gcc_so (bool), tls_ok (bool), files_changed, notes.`,
  { label: 'loader', phase: 'Loader', schema: {
    type: 'object', required: ['loader_works', 'self_relocates', 'loads_cmld_exe', 'loads_gcc_so', 'tls_ok', 'files_changed', 'notes'],
    properties: { loader_works: { type: 'boolean' }, self_relocates: { type: 'boolean' }, loads_cmld_exe: { type: 'boolean' },
      loads_gcc_so: { type: 'boolean' }, tls_ok: { type: 'boolean' }, files_changed: { type: 'array', items: { type: 'string' } }, notes: { type: 'string' } } } })
log(`Loader: works=${loader && loader.loader_works}`)

phase('Verify')
const verify = await agent(`${COMMON}

Loader status: ${loader ? JSON.stringify(loader) : 'unknown'}.
PHASE 4 — DYNLINK-SUITE + NO REGRESSION. Build tests/dynlink/ : (a) cmld -shared builds libfoo.so (a function + a global); (b) a dynamic exe links it; (c) run the exe under cmld.so -> correct result; (d) run it under musl ld.so -> correct (interop both ways: cmld.so loads gcc .so, musl loads cmld .so); (e) TLS + init/fini ordering correct; (f) determinism: the .so/exe are byte-identical across two links. Wire a dynlink-suite gate script. Then CONFIRM NO REGRESSION on a CLEAN rebuild: tests/bootstrap/run_selfhost.sh still "BYTE-IDENTICAL: stage2==stage3"; cpp 20/20, sema 28/28, parse 20/20, codegen both arches, binutils-conformance. Report honestly what works and what's deferred (lazy binding, symbol versioning, arm64 dynamic — note if not yet done).
Return JSON: dynlink_suite_pass, interop_both_ways, determinism_ok, selfhost_still_byte_identical, gates_green, deferred, summary.`,
  { label: 'verify', phase: 'Verify', schema: {
    type: 'object', required: ['dynlink_suite_pass', 'interop_both_ways', 'determinism_ok', 'selfhost_still_byte_identical', 'gates_green', 'deferred', 'summary'],
    properties: { dynlink_suite_pass: { type: 'boolean' }, interop_both_ways: { type: 'boolean' }, determinism_ok: { type: 'boolean' },
      selfhost_still_byte_identical: { type: 'boolean' }, gates_green: { type: 'boolean' }, deferred: { type: 'string' }, summary: { type: 'string' } } } })

return { design, emit, loader, verify }
