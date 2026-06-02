export const meta = {
  name: 'cm-m7f-bootstrap',
  description: 'M7 final gate: drive the 3-stage in-VM bootstrap (stage0 host-cross -> stage1 Linux-ELF tools -> stage2/stage3 in-VM) and prove stage2==stage3 byte-identical; hunt+fix any nondeterminism',
  phases: [
    { title: 'Stage1', detail: 'stage0 cmcc/cmld cross-build the toolchain into runnable Linux-ELF tool binaries (cmcc1/cmas1/cmld1/cmar1)' },
    { title: 'Stage23', detail: 'in the Alpine VM, cmcc1 -> stage2 tools; cmcc2 -> stage3 tools' },
    { title: 'Gate', detail: 'assert stage2==stage3 byte-identical (every object + tool binary); fix any nondeterminism at root' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'

const COMMON = `
You are driving the M7 SELF-HOST FINAL GATE for the **cm** C toolchain (pure C23), working dir ${ROOT}: the 3-stage bootstrap proving the toolchain rebuilds itself to a byte-identical fixpoint.

STATE (HEAD a0aa481, VERIFIED): cmcc compiles ALL 102 of its own .c files to object on BOTH x86_64 and aarch64 (clean rebuild). Gates green: cpp 20/20, sema 28/28, parse 20/20, codegen 26/26 both arches. Build warning-clean.

CRITICAL SHELL NOTE: the host shell is ZSH which does NOT word-split unquoted variables. NEVER pass include flags via a single variable (INC='-Ia -Ib'; cmd $INC sends ONE bogus arg -> spurious "file not found"). Pass -I/-isystem EXPLICITLY as separate words, or use a bash function, or zsh word-split flags. The self-compile invocation per TU is:
  ./out/cmcc -c -O0 -target x86_64-linux -Isrc/support -Isrc/diag -Isrc/cpp -Isrc/parse -Isrc/sema -Isrc/ir -Isrc/codegen -Isrc/object -Isrc/as -Isrc/ld -Isrc/ar -Isrc/binutils -Isrc/opt -isystem ${SRX}/gcc-include -isystem ${SRX}/include -o out.o <file>
(102/102 verified with these EXPLICIT flags.) Build everything with ./build (host clang for stage0). Always 'rm -rf out && ./build' before measuring; ./build does not track header deps.

THE 3 STAGES:
  stage0 = host-clang ./build output (out/cmcc, out/cmas, out/cmld, out/cmar) — runs on macOS, emits Linux ELF.
  stage1 = stage0 cmcc cross-compiles every toolchain .c to Linux-ELF .o; stage0 cmld links the tool BINARIES (cmcc1, cmas1, cmld1, cmar1) as static Linux ELF — these RUN IN THE VM.
  stage2 = INSIDE the Alpine VM (musl /usr/include + gcc-freestanding -isystem), stage1's cmcc1 compiles+links the sources -> cmcc2 (+cmas2/cmld2/cmar2).
  stage3 = cmcc2 -> cmcc3.
  GATE: stage2 == stage3 BYTE-IDENTICAL (cmp/sha256 every emitted .o AND each final tool binary). Equal = determinism proven = self-host achieved.

A harness scaffold exists: tests/bootstrap/run_bootstrap.sh + self_compile_count.sh. Build on it. Exec in VM: ${VM} <x86_64|aarch64> <static-elf> (60s timeout; retry infra codes 124/125/139).

HARD RULES: pure C23, warning-clean, never regress the 4 gates. Determinism is the whole point now: any stage2!=stage3 diff is nondeterminism — hunt the ROOT cause (hash-map iteration reaching output, uninitialized struct padding written into objects, pointer-address/time/path/getpid leakage, unsorted symbol/string tables, SOURCE_DATE_EPOCH not honored) and fix it. Fix root causes, never paper over.
`

phase('Stage1')
const s1 = await agent(`${COMMON}

PHASE 1 — STAGE1 (cross-build runnable Linux-ELF tools with stage0). Using the EXPLICIT-flag invocation above:
1. Compile every toolchain .c (the 102 sources, minus the *_main.c duplication issues — figure out the correct per-tool TU sets: cmcc, cmas, cmld, cmar each link a subset + shared libs) to Linux-ELF .o with stage0 out/cmcc, for BOTH x86_64 and aarch64.
2. Link the four tool binaries (cmcc1/cmas1/cmld1/cmar1) as STATIC Linux ELF with stage0 out/cmld (crt0 assembled by cmas). Note: the integrated 'cmcc -c' path is complete; the standalone cmas does NOT yet parse SSE/FP mnemonics, so for any TU that needs FP, use cmcc -c (integrated), NOT cmcc -S | cmas.
3. Verify each stage1 tool RUNS in the VM (${VM}): cmcc1 --version / a trivial compile; cmas1/cmld1/cmar1 basic smoke.
Report exactly what built and what (if anything) blocks linking a runnable cmcc1. If a tool can't link/run yet, that's the blocker to fix here.
Return JSON: stage1_tools_built (which of cmcc1/cmas1/cmld1/cmar1), runs_in_vm, blocker, files_changed, notes.`,
  { label: 'stage1', phase: 'Stage1', schema: {
    type: 'object', required: ['stage1_tools_built', 'runs_in_vm', 'blocker', 'files_changed', 'notes'],
    properties: { stage1_tools_built: { type: 'string' }, runs_in_vm: { type: 'string' }, blocker: { type: 'string' },
      files_changed: { type: 'array', items: { type: 'string' } }, notes: { type: 'string' } } } })
log(`Stage1: tools=${s1 ? s1.stage1_tools_built : 'n/a'}; runs=${s1 ? s1.runs_in_vm : '?'}`)

phase('Stage23')
const s23 = await agent(`${COMMON}

Stage1 status: ${s1 ? JSON.stringify(s1) : 'unknown'}.
PHASE 2 — STAGE2 + STAGE3 (in-VM rebuild). If stage1 isn't fully runnable, fix that first (it's the precondition). Then, INSIDE the Alpine VM:
1. Get the toolchain sources + the musl/gcc-freestanding headers available in the VM (copy in, or shared dir).
2. stage2: use stage1's cmcc1 (Linux ELF, running in the VM) to compile every TU and link cmcc2/cmas2/cmld2/cmar2 in the VM.
3. stage3: use cmcc2 to produce cmcc3/cmas3/cmld3/cmar3.
4. Collect SHA256 of every stage2 and stage3 emitted .o and each tool binary.
Report how far it got (stage2 built? stage3 built?) and the first blocker if it stalls (e.g. a TU stage1's cmcc miscompiles so stage2 cmcc1 can't process it — that's a self-host miscompile to root-cause).
Return JSON: stage2_built, stage3_built, stage2_objects, stage3_objects, first_blocker, files_changed, notes.`,
  { label: 'stage23', phase: 'Stage23', schema: {
    type: 'object', required: ['stage2_built', 'stage3_built', 'stage2_objects', 'stage3_objects', 'first_blocker', 'files_changed', 'notes'],
    properties: { stage2_built: { type: 'boolean' }, stage3_built: { type: 'boolean' }, stage2_objects: { type: 'number' },
      stage3_objects: { type: 'number' }, first_blocker: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } }, notes: { type: 'string' } } } })
log(`Stage23: s2=${s23 && s23.stage2_built} s3=${s23 && s23.stage3_built}`)

phase('Gate')
const gate = await agent(`${COMMON}

Stage2/3 status: ${s23 ? JSON.stringify(s23) : 'unknown'}.
PHASE 3 — THE GATE: stage2 == stage3 BYTE-IDENTICAL. If stage2/stage3 aren't both built, finish them (fixing any self-host miscompile root cause). Then:
1. cmp/sha256 EVERY stage2 object vs its stage3 counterpart, and each final tool binary (cmcc2 vs cmcc3, etc.).
2. For ANY diff: that is nondeterminism. Find the ROOT cause (hash-map iteration order reaching emitted output, uninitialized struct/section padding written to objects, pointer-address/time/path/getpid leakage, unsorted symbol/string/reloc tables, SOURCE_DATE_EPOCH). Fix it in the toolchain, rebuild from stage0, re-run the whole chain. Iterate until stage2==stage3 byte-identical for ALL artifacts.
3. Re-pass the 4 gates + vertical-42/codegen-conformance BY the stage2 toolchain. Keep the host build warning-clean.
Report honestly: is stage2==stage3 achieved (self-host DONE)? If not, the exact remaining diff + root cause.
Return JSON: stage2_eq_stage3, artifacts_compared, diffs_found, nondeterminism_fixed, gates_green, self_host_achieved, summary.`,
  { label: 'gate', phase: 'Gate', schema: {
    type: 'object', required: ['stage2_eq_stage3', 'artifacts_compared', 'diffs_found', 'nondeterminism_fixed', 'gates_green', 'self_host_achieved', 'summary'],
    properties: { stage2_eq_stage3: { type: 'boolean' }, artifacts_compared: { type: 'number' }, diffs_found: { type: 'string' },
      nondeterminism_fixed: { type: 'string' }, gates_green: { type: 'boolean' }, self_host_achieved: { type: 'boolean' }, summary: { type: 'string' } } } })

return { stage1: s1, stage23: s23, gate }
