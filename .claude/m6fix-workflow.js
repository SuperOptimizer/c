export const meta = {
  name: 'cm-m6fix-asm-equivalence',
  description: 'Fix cmas encoder correctness (x86_64 mov-imm) + aarch64 asm-path divergence so cmcc -c == cmcc -S|cmas, both arches',
  phases: [
    { title: 'Diagnose', detail: 'pin the cmas x86_64 mov-imm mis-encoding + the aarch64 -c vs -S backend divergence' },
    { title: 'Fix', detail: 'fix cmas encoders + unify the two arm64 backends onto one prologue/epilogue/frame policy' },
    { title: 'Verify', detail: 'asm-path equivalence + correctness both arches via VM; no regression' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'

const COMMON = `
You are fixing an M6 BLOCKER in the **cm** C toolchain (pure C23). Working dir: ${ROOT}.
M6 built our own object layer + cmas + cmld + cmar + binutils and removed the system as/ld scaffolding. The default cmcc -c (integrated emitter) path is CORRECT and runs on both arches. BUT the standalone assembler path has two real defects that block M7 self-host (which requires cmcc -c to be EQUIVALENT to cmcc -S | cmas):

DEFECT 1 (correctness, x86_64): cmas MIS-ENCODES some instructions. Concrete repro:
  printf 'int f(int n){int s=0;int i=0;while(i<n){s=s+i;i=i+1;}return s;}int main(void){return f(11);}\\n' > /tmp/eq.c
  ${ROOT}/out/cmcc -S -target x86_64-linux -o /tmp/eq.s /tmp/eq.c     # CORRECT text (clang assembles it to a binary that exits 55)
  ${ROOT}/out/cmas -target x86_64-linux -o /tmp/eq.o /tmp/eq.s        # our assembler
  # linked+run, cmas object exits 0 (WRONG); the same .s via clang-as exits 55 (RIGHT) -> cmas is the bug.
  The diff (cmobjdump -d cmas.o vs clang.o): cmcc -S emits 'movl $0, %esi'. clang encodes it as B8+r (be 00 00 00 00, the 5-byte mov-imm-to-reg). cmas emits c7 c6 ... (0xC7 /0 form) with a WRONG ModRM/encoding, and the object is larger (816 vs 632 bytes). So cmas's 'mov \$imm32, %reg32/64' (and likely related immediate-form ALU encodings) are mis-encoded. Fix the x86_64 instruction encoder in cmas so it produces correct (and ideally identical-to-the-integrated-emitter) bytes.

DEFECT 2 (asm-path divergence, aarch64): the integrated -c emitter and the -S text emitter are TWO separate arm64 backends that diverge on prologue form (pre-index stp+mov x29,sp vs sub sp+stp+shared epilogue), epilogue (inline ldp;ret vs shared .L_epilogue branch), and frame-slot base ([sp,#off] vs [x29,#off]). Both run correctly (exit 55) but produce DIFFERENT .text bytes, so cmcc -c != cmcc -S|cmas on aarch64. M7 self-host determinism needs them equivalent. Unify: make the -S text emitter and the integrated emitter use ONE prologue/epilogue/frame-addressing policy per arch (pick the integrated emitter's policy as canonical since -c is the default/correct path), OR make cmas re-encode the text into the same bytes. The goal: cmcc -c foo.c and cmcc -S foo.c && cmas foo.s produce .text-equivalent objects (same bytes, same relocations) on BOTH arches.

KEY FILES: src/as/cm_asm_parse.c (cmas parser+encoder), src/codegen/cm_x86_encode.c + cm_arm64_encode.c (the shared MC encoders), src/codegen/cm_x86_emit.c + cm_arm64_emit.c (the -S text emitters), src/object/cm_mc.c. The MC encoder is SUPPOSED to be the single source of truth shared by the integrated emitter and cmas (docs/07 §5) — if cmas has its OWN separate encoder instead of driving the shared one, that divergence IS the bug; prefer making cmas drive the same cm_mc/cm_*_encode tables the integrated emitter uses.

EXECUTION: ${VM} <x86_64|aarch64> <static-elf> exits with the binary's code (now has a 60s timeout; retry on infra codes 124/125/139 — a VM flake is not a miscompile). Build path with OUR tools only: cmcc -c (or cmcc -S + cmas) -> cmld -static with a crt0 assembled by cmas. NO clang/lld for cm objects (scaffolding is removed; clang only as a foreign reference in differential checks).

HARD RULES: pure C23, clang -std=c23 -pedantic-errors -Wall -Wextra ZERO warnings. Determinism: byte-identical objects across runs. Do NOT regress the working integrated -c path or any committed gate (cpp-torture 20, parse 20, sema 28, codegen 26 both arches, csmith). Build with ./build.
`

phase('Diagnose')
const diag = await agent(`${COMMON}

PHASE 1 — DIAGNOSE precisely. Reproduce both defects and identify the exact root cause in the code.
1. DEFECT 1: run the x86_64 repro above. Use cmobjdump -d (and llvm-objdump as a reference) to find EVERY instruction cmas encodes differently from the correct encoding. Identify the encoder function(s) in src/as/cm_asm_parse.c (or wherever cmas encodes) responsible for mov-immediate and any other wrong forms. Determine: does cmas have its OWN x86 encoder, or does it drive the shared cm_x86_encode.c? (The fix differs: fix the standalone encoder, or make cmas drive the shared one.)
2. DEFECT 2: run the aarch64 equivalence check (cmcc -c vs cmcc -S|cmas, compare .text via cmobjdump). Pin the exact divergence sites (prologue/epilogue/frame-base) to specific functions in cm_arm64_emit.c (text) vs cm_arm64_encode.c (integrated).
Return JSON: root_cause_x86 (file:func + what's wrong), root_cause_arm64 (the divergent sites), shares_encoder (does cmas drive the shared MC encoder or have its own?), fix_plan (concrete steps), repro_confirmed (bool).`,
  { label: 'diagnose', phase: 'Diagnose', schema: {
    type: 'object', required: ['root_cause_x86', 'root_cause_arm64', 'shares_encoder', 'fix_plan', 'repro_confirmed'],
    properties: {
      root_cause_x86: { type: 'string' }, root_cause_arm64: { type: 'string' },
      shares_encoder: { type: 'string' }, fix_plan: { type: 'string' }, repro_confirmed: { type: 'boolean' },
    },
  }})

phase('Fix')
const fix = await agent(`${COMMON}

PHASE 2 — FIX both defects. Diagnosis:
${JSON.stringify(diag)}

Implement the fix_plan. Priority order:
1. FIX cmas x86_64 correctness (DEFECT 1): the mov-immediate (and any other) mis-encoding. Preferred approach: make cmas drive the SAME shared MC encoder (cm_x86_encode.c / cm_mc.c) the integrated emitter uses, so there is ONE encoder and they cannot diverge. If cmas must keep its own table, fix the encodings to be correct AND byte-identical to the integrated emitter. The x86_64 'movl $0,%esi' must encode as B8+r (be 00 00 00 00), not the broken C7 form.
2. FIX aarch64 asm-path equivalence (DEFECT 2): unify the -S text emitter (cm_arm64_emit.c) and the integrated emitter onto ONE prologue/epilogue/frame-addressing policy (use the integrated -c emitter's policy as canonical), so cmcc -S produces text that cmas encodes to the SAME bytes as cmcc -c. Update crt0 assembly if its expectations change.
Keep the integrated -c path correct throughout. Build warning-clean. After each change, rebuild and re-run the x86_64 + aarch64 repros.
Return JSON: files_changed, approach (did you unify onto the shared encoder?), x86_fixed (bool), arm64_equivalent (bool), summary.`,
  { label: 'fix', phase: 'Fix', schema: {
    type: 'object', required: ['files_changed', 'approach', 'x86_fixed', 'arm64_equivalent', 'summary'],
    properties: {
      files_changed: { type: 'array', items: { type: 'string' } }, approach: { type: 'string' },
      x86_fixed: { type: 'boolean' }, arm64_equivalent: { type: 'boolean' }, summary: { type: 'string' },
    },
  }})

phase('Verify')
const verify = await agent(`${COMMON}

PHASE 3 — VERIFY the fix holds and nothing regressed. Fix report: ${JSON.stringify(fix)}

Do ALL of these and report honestly:
1. ASM-PATH EQUIVALENCE both arches: for a set of programs (vertical42, the loop repro, fact/fib via if-else, arith, calls), confirm cmcc -c foo.c and cmcc -S foo.c && cmas foo.s produce .text-EQUIVALENT objects (same bytes via cmobjdump -d md5, same relocations). Report per-arch TEXT_EQ + REL_EQ.
2. CORRECTNESS both paths both arches: link each via cmld -static (crt0 by cmas) and run via ${VM}; both -c and -S|cmas must give the right exit code (vertical42->42, loop->55, fact(5)->120). Retry on VM infra codes 124/125/139.
3. NO REGRESSION: ./build clean 0 warnings; cpp-torture 20, parse 20, sema 28, codegen-conformance 26 (both arches), ir-roundtrip green; a csmith-diff batch (20) at -O2 both arches via our integrated -c + cmld, zero miscompiles. determinism: objects byte-identical across two runs.
4. scaffolding still removed (the scaffold-check gate passes).
Return JSON: x86_text_eq, arm64_text_eq, correctness_both_paths_both_arches, csmith_clean, no_regression, scaffolding_gone, remaining_issues, summary. Be honest — if equivalence is not fully achieved on an arch, say so and quantify (which instructions/functions still differ).`,
  { label: 'verify', phase: 'Verify', schema: {
    type: 'object', required: ['x86_text_eq', 'arm64_text_eq', 'correctness_both_paths_both_arches', 'csmith_clean', 'no_regression', 'scaffolding_gone', 'remaining_issues', 'summary'],
    properties: {
      x86_text_eq: { type: 'boolean' }, arm64_text_eq: { type: 'boolean' },
      correctness_both_paths_both_arches: { type: 'boolean' }, csmith_clean: { type: 'boolean' },
      no_regression: { type: 'boolean' }, scaffolding_gone: { type: 'boolean' },
      remaining_issues: { type: 'array', items: { type: 'string' } }, summary: { type: 'string' },
    },
  }})

return { diag, fix, verify }
