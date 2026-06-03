export const meta = {
  name: 'cm-m8f-lto',
  description: 'M8f: FULL (monolithic) LTO — CMIR serialize/deserialize, -flto embeds CMIR in the CMO container, cmld merges all modules into one, runs whole-program opt, then codegens. Deterministic; no self-host regression.',
  phases: [
    { title: 'Serialize', detail: 'binary CMIR module serialize + deserialize (roundtrip-stable, deterministic); -flto embeds CMIR in the CMO object' },
    { title: 'LinkOpt', detail: 'cmld detects CMIR-bearing CMOs, merges ALL into one module (symbol resolution across modules), runs the M5 opt pipeline whole-program, codegens to the final image' },
    { title: 'Verify', detail: 'lto-suite: a multi-TU program built with -flto runs correctly + shows cross-module inlining; deterministic; self-host still byte-identical' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'

const COMMON = `
You are implementing M8f (FULL LTO) of the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (M7: tests/bootstrap/run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — DO NOT REGRESS), has dynamic linking (M8a), 3 object formats (M8b), and DWARF -g (M8e). Spec: docs/06 (optimizer/LTO entry) + docs/08/09 (CMO container, cmld LTO entry).

DESIGN (settled with the user — FULL/monolithic LTO, NOT ThinLTO):
- -flto makes cmcc emit SERIALIZED CMIR into the CMO object container (CM_FMT_CMO) instead of (or alongside) machine code. ThinLTO (per-module summary + parallel import) is explicitly DEFERRED to post-kernel; do NOT build it now.
- cmld at link time: detect CMIR-bearing CMO inputs, deserialize them, MERGE ALL into ONE combined CMIR module (cross-module symbol resolution: defs/refs/weak/common across modules; rename/namespace locals to avoid collisions; honor one-definition-rule for globals), run the existing M5 whole-program opt pipeline on the merged module (cross-module inlining + IPO fall out naturally), then codegen the merged module to the final image (exe/.o/.so) via the normal backend.
- Keep it BYTE-DETERMINISTIC: single-threaded merge, symbol resolution in a stable sorted order, deterministic local renaming, deterministic module/function ordering. (cm's whole ethos; the self-host gate enforces determinism.)

CURRENT STATE: the CMO container (src/object/cm_cmo.c) exists but carries the NEUTRAL object model (sections/symbols), NOT CMIR. There is a CMIR TEXT printer (src/ir/cm_irprint.c) but NO binary serialize/deserialize. So you must add: (1) CMIR module binary serialize + deserialize (src/ir/, roundtrip-stable + deterministic — cover all cm_ir node kinds: module/global/func/block/inst/value/type/const, including the vector ops and the debug-locals side table if present); (2) a CMO sub-section carrying the serialized CMIR (+ a flag marking the object as LTO); (3) cmld LTO path (detect, deserialize, merge, opt, codegen); (4) -flto wiring in the cmcc driver + a cmld LTO entry. The opt pipeline (src/opt/, 16 passes incl inline/gvn/sccp/dce/globaldce) already exists and runs on a module — reuse it on the merged module.

BUILD: ./build (host clang). 'rm -rf out && ./build' before measuring (no header-dep tracking). Warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). cm_*/CM_*. Host shell is ZSH (pass flags explicitly / use bash). VM exec ${VM} <x86_64|aarch64>; ${SRX} sysroot (-isystem explicit).
HARD RULES: DO NOT regress self-host (run_selfhost.sh -> BYTE-IDENTICAL) or the 4 gates (cpp 20/20, sema 28/28, parse 20/20 [out/cmparse], codegen both arches) or M8a dynlink / M8b formats / M8e dwarf. -flto is OPT-IN; the default (non-LTO) path stays byte-identical. Verify with CLEAN rebuilds. LTO output must be correct (run it!) AND deterministic.
`

phase('Serialize')
const ser = await agent(`${COMMON}

PHASE 1 — CMIR SERIALIZATION + CMO EMBED. Implement binary serialize/deserialize of a full cm_ir module (all node kinds, roundtrip-stable, deterministic byte output). Add a CMO sub-section that carries the serialized CMIR and a flag marking the object as LTO. Wire cmcc -flto to emit a CMIR-bearing CMO (-fmt cmo + the CMIR payload). VERIFY: serialize a module, deserialize it, re-serialize -> byte-identical (roundtrip stable); a -flto .o is a valid CMO that cm_obj_read parses; the deserialized module passes the CMIR verifier (cm_irverify) and, when codegen'd directly, produces the SAME result as compiling the source normally (i.e. serialization is lossless). Report.
Return JSON: files_changed, serialize_roundtrip_stable, deserialized_verifies, lossless_vs_direct, notes, gates.`,
  { label: 'serialize', phase: 'Serialize', schema: {
    type: 'object', required: ['files_changed', 'serialize_roundtrip_stable', 'deserialized_verifies', 'lossless_vs_direct', 'notes', 'gates'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, serialize_roundtrip_stable: { type: 'boolean' }, deserialized_verifies: { type: 'boolean' },
      lossless_vs_direct: { type: 'boolean' }, notes: { type: 'string' }, gates: { type: 'string' } } } })
log(`Serialize: roundtrip=${ser && ser.serialize_roundtrip_stable} lossless=${ser && ser.lossless_vs_direct}`)

phase('LinkOpt')
const link = await agent(`${COMMON}

Serialize status: ${ser ? JSON.stringify(ser) : 'unknown'}.
PHASE 2 — cmld LTO PATH (merge + whole-program opt + codegen). In cmld: detect CMIR-bearing CMO inputs; deserialize each; MERGE ALL into one combined CMIR module — cross-module symbol resolution (strong/weak/common, one-definition for globals), deterministic local renaming to avoid collisions, deterministic module/function ordering; run the M5 opt pipeline on the merged module (so cross-module inlining + IPO happen); codegen the merged module to the final image. Mixed inputs (some CMIR-LTO, some plain machine-code .o) must still link: codegen the LTO part, combine with the native objects. VERIFY incrementally: a 2-TU program (caller in a.c, callee in b.c) built -flto links + runs correctly, and the callee gets inlined into the caller (check the disasm / that b's symbol is internalized). Report.
Return JSON: files_changed, lto_links_and_runs (bool), cross_module_inline_observed (bool), mixed_lto_native_ok (bool), deterministic (bool), notes, gates.`,
  { label: 'linkopt', phase: 'LinkOpt', schema: {
    type: 'object', required: ['files_changed', 'lto_links_and_runs', 'cross_module_inline_observed', 'mixed_lto_native_ok', 'deterministic', 'notes', 'gates'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, lto_links_and_runs: { type: 'boolean' }, cross_module_inline_observed: { type: 'boolean' },
      mixed_lto_native_ok: { type: 'boolean' }, deterministic: { type: 'boolean' }, notes: { type: 'string' }, gates: { type: 'string' } } } })
log(`LinkOpt: runs=${link && link.lto_links_and_runs} xinline=${link && link.cross_module_inline_observed}`)

phase('Verify')
const verify = await agent(`${COMMON}

Status: serialize=${ser ? JSON.stringify(ser) : '?'} ; linkopt=${link ? JSON.stringify(link) : '?'}.
PHASE 3 — LTO-SUITE + NO REGRESSION. Build tests/lto/ : a multi-TU program (3-4 .c files with cross-module calls + a global) built with cmcc -flto + cmld -> links, runs in the VM with the correct result, both arches; cross-module inlining/internalization observed (smaller/faster than non-LTO); a mixed LTO+native link works; -flto output is byte-DETERMINISTIC across two builds; LTO output runs CORRECTLY vs the same program built without -flto (same exit code/output). Wire an lto-suite gate script. Then CONFIRM NO REGRESSION (clean rebuild): self-host BYTE-IDENTICAL stage2==stage3; cpp/sema/parse/codegen gates; M8a/M8b/M8e intact; default non-LTO path unchanged. Report honestly what works + deferred (ThinLTO is intentionally deferred; note any IPO not yet exploited).
Return JSON: lto_suite_pass, runs_correct_both_arches, cross_module_opt, deterministic, selfhost_byte_identical, gates_green, deferred, summary.`,
  { label: 'verify', phase: 'Verify', schema: {
    type: 'object', required: ['lto_suite_pass', 'runs_correct_both_arches', 'cross_module_opt', 'deterministic', 'selfhost_byte_identical', 'gates_green', 'deferred', 'summary'],
    properties: { lto_suite_pass: { type: 'boolean' }, runs_correct_both_arches: { type: 'boolean' }, cross_module_opt: { type: 'boolean' },
      deterministic: { type: 'boolean' }, selfhost_byte_identical: { type: 'boolean' }, gates_green: { type: 'boolean' }, deferred: { type: 'string' }, summary: { type: 'string' } } } })

return { ser, link, verify }
