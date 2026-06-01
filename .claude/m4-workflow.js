export const meta = {
  name: 'cm-m4-cmir-codegen',
  description: 'Implement M4: CMIR + AST lowering + dual-target (x86-64 & arm64) -O0 native codegen -> static ELF runs exit 42, per docs/05,07',
  phases: [
    { title: 'IrSeam', detail: 'CMIR module/types/insts/builder/verifier/text-roundtrip + cm_target_desc abstraction (the dual-target seam)' },
    { title: 'Codegen', detail: 'AST->CMIR lowering, x86-64 SysV backend, arm64 AAPCS backend — parallel against shared seam' },
    { title: 'Integrate', detail: 'cmcc -c/-S/-o driver, crt0, scaffolding as(clang)+ld(lld), vertical-42 + exec-conformance via run-elf.sh' },
    { title: 'Review', detail: 'adversarial: verifier soundness, ABI correctness both targets, text round-trip determinism, no silent miscompile' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'   // host->VM exec, exits with the ELF's code (set up separately)

const COMMON = `
You are implementing M4 of the **cm** C toolchain in pure C23. Working dir: ${ROOT}.
Authoritative spec: docs/05-cmir.md (CMIR: §3 structure, §4 types/values, §5 instruction set, §6 phi/SSA, §10 text round-trip, §11 verifier, §12 UB-assumption flags, §13 API), docs/07-backend.md (§2 abstract backend vtable + co-equal dual-target, §3 MIR, §4 regalloc linear-scan, §5 dual asm path / -S text, §6 PEI prologue/epilogue, §7 target/ABI descriptors x86-64 SysV + arm64 AAPCS), docs/13-resolutions.md (locked: -O0 = NO UB weaponization, plain char signed, f80 only on x86-family, -S text is GNU-as-compatible during scaffolding §07-OQ4/5).

GOAL OF M4 (docs/12 M4 gate, scope to THIS): lower the typed AST (from M3) to CMIR (SSA), run the IR verifier (rejects malformed IR as a HARD error -- no silent miscompile), and emit a STATIC ELF executable for BOTH x86-64 (SysV) and arm64 (AAPCS) at -O0, such that 'int main(void){return 42;}' compiles, links, and runs exiting 42 on both targets, plus a small exec-conformance subset (integer arithmetic, if/while/for control flow, function calls under the ABI, locals/params). This is the FIRST RUNNING BINARY. Keep it -O0 and correct; optimization is M5, the integrated object emitter + full ELF is later -- M4 uses the -S text path + SCAFFOLDING assembler/linker.

SCAFFOLDING (brief §Bootstrap; system as/ld permitted until M6): the dev box is macOS/arm64. Use clang AS THE CROSS-ASSEMBLER for our -S output and ld.lld as the linker to produce static Linux ELFs:
  x86-64:  clang -target x86_64-linux-gnu -c our.s -o our.o   ;  ld.lld -static -o prog crt0_x86.o our.o
  arm64:   clang -target aarch64-linux-gnu -c our.s -o our.o  ;  ld.lld -static -o prog crt0_arm.o our.o
Our -S text MUST be GNU-as/clang-integrated-as-compatible (AT&T for x86-64, standard gas/UAL for arm64). Execute the resulting static ELF and capture its exit code with:
  ${VM} x86_64 ./prog        # exits with prog's exit code, echoes stdout
  ${VM} aarch64 ./prog
(${VM} is an Alpine qemu-system VM runner set up separately; if it is not yet present/working when you reach execution, STILL produce correct ELFs and verify them structurally with llvm-objdump/llvm-readelf + clang's disassembler, and report which targets you could actually execute vs only structurally verify. Do not block on the VM; report honestly.)

M0-M3 ARE DONE AND COMMITTED -- build on them, do not reimplement.
- M0 src/support/: cm_status.h, cm_arena.h, cm_vector.h, cm_hashmap.h, cm_interner.h (cm_strid), cm_sort.h, cm_bytesink.h, cm_textout.h, cm_io.h, cm_apint.h/.c, cm_apfloat.h/.c, cm_platform.h. src/diag/: cm_loc.h, cm_source.h, cm_diag*.h.
- M1 src/cpp/: cm_cppdrv.h (preprocess pipeline), cm_lex.h (cm_langopts).
- M2 src/parse/: cm_token.h, cm_type.h/.c (cm_type/cm_type_kind + builders), cm_ast.h/.c (cm_ast_node: kind/id/range/type/kids; CM_AST_IMPLICIT_CONV), cm_scope.h, cm_parser.h, cm_ast_dump.h.
- M3 src/sema/: cm_sema.h (cm_sema_run -> verified typed AST: every expr has canonical cm_type, implicit-conv nodes inserted), cm_type_rules.h, cm_target_layout.h/.c (x86_64-linux & arm64-linux layout: LP64, sizes/aligns -- REUSE THIS for IR datalayout + ABI sizes; the backend's cm_target_desc should be consistent with it). out/cmcc is the frontend driver (cpp->7a->parse->sema).
- build.c is the declarative-C-graph build tool; extend node tables in the existing style.

HARD RULES: pure C23, clang -std=c23 -pedantic-errors -Wall -Wextra ZERO warnings. cm_*/CM_*. No global mutable state, no static non-const state-carrying locals. [[nodiscard]]+cm_status+CM_TRY. DETERMINISM (docs/02 §7): CMIR text print(parse(print(M)))==print(M) byte-for-byte; block/value ordering deterministic; -S output byte-stable; NO host printf(%g/%f)/qsort/strcoll/time reaching output; use cm_textout for all emission. All diagnostics + verifier failures via the M0 diag engine. The verifier MUST reject malformed IR (lead axis: no silent miscompile).

New code: src/ir/ (libcm_ir: CMIR), src/codegen/ (lowering + MIR + backends). Write real, compiling, warning-clean C23.
`

// ---------------------------------------------------------------------------
phase('IrSeam')

const seam = await agent(`${COMMON}

PHASE 1 — THE CMIR SEAM + TARGET ABSTRACTION (you run alone; lowering + both backends build on this). The co-equal dual-target requirement means the target abstraction MUST be right here or M4 forks into two backends.

Read docs/05 §3,§4,§5,§6,§10,§11,§13 and docs/07 §2,§7. Produce:
1. src/ir/cm_ir.h / cm_ir.c — CMIR core: cm_module (triple+datalayout, function decls/defs, globals, the type table), cm_func (params as SSA values, basic blocks in deterministic order), cm_block (instructions + exactly one terminator), cm_value (typed SSA value: param/inst-result/constant/global-ref; cm_valkind), cm_inst (opcode + ordered operand list + result). The IR type system (§4.2): cm_ty_void/int(bits)/float(fpkind)/ptr(addrspace)/array/vec/struct/func, interned so pointer-identity==type-identity. Opcodes (§5) needed for the M4 slice AND a complete-enough set: add/sub/mul/(s/u)div/(s/u)rem, and/or/xor/shl/(l/a)shr, icmp(preds eq..sle), fadd/fsub/fmul/fdiv, trunc/zext/sext/fptrunc/fpext/(si/ui)tofp/fpto(si/ui)/bitcast, alloca/load/store, gep, call, ret/br/condbr/switch/unreachable, phi, select. Constants (int via cm_apint, fp via cm_apfloat, null, undef, global addr). Arena-allocated (cm_module_new(arena, triple, datalayout)).
2. src/ir/cm_irbuilder.h / cm_irbuilder.c — IRBuilder-style API (§13): cm_builder_new(func), set_insert(block), and cm_build_{add,sub,mul,...,load,store,gep,call,ret,br,condbr,icmp,alloca,...} returning cm_value*, with flag params (CM_FLAG_NSW/NUW). Deterministic value numbering for unnamed values.
3. src/ir/cm_irprint.h + cm_irparse — the textual format (§10): print a module to cm_textout (version line '; cmir 1', target triple/datalayout, module assumptions snapshot, functions with %-locals and @-globals, blocks, typed instructions) AND a parser cm_ir_parse(arena, src) so that print(parse(print(M)))==print(M) byte-for-byte. This round-trip is a gate item.
4. src/ir/cm_irverify.h / cm_irverify.c — the verifier (§11): type/structural rules (operand arities+types match opcode signature, ret matches func type, call arg/ret types match, every value's type interned in this module), SSA rules (§6: each value defined once, defs dominate uses, phi has one entry per predecessor), block/terminator rules (each block exactly one terminator, branch targets valid), f80-only-on-x86 (§11.1 normative). Returns cm_verify_result; emits cm_diag via the M0 engine; a FULL level recomputes dominance. Malformed IR => hard error.
5. src/codegen/cm_target.h / cm_target.c — the cm_target_desc abstraction (docs/07 §7): cm_os/cm_objfmt, cm_data_model (LP64 both), cm_cc_desc (calling convention), and the register file / classes / ABI hooks (param/return register sequences, aggregate classification hook, stack alignment, etc.) for BOTH x86_64-linux-SysV and arm64-linux-AAPCS, selectable by triple. Consistent with src/sema/cm_target_layout. This is THE seam that keeps the two backends from forking: both backends consume cm_target_desc, neither is "the default".

VERIFY: every new .c compiles -fsyntax-only clean under clang -std=c23 -pedantic-errors -Wall -Wextra -Isrc/support -Isrc/diag -Isrc/parse -Isrc/sema -Isrc/ir -Isrc/codegen. Build a tiny scratch test: hand-build a CMIR module for 'int main(){return 42;}' via the builder, print it, parse it back, print again, assert byte-identical, and run the verifier (expect pass); then corrupt it (wrong ret type) and assert the verifier rejects. Delete the scratch before returning.

Return JSON: files; verbatim cm_module/cm_func/cm_block/cm_value/cm_inst structs + opcode enum; the builder API signatures; the verifier API; and the cm_target_desc struct + its x86-64/arm64 ABI hook signatures (lowering + both backends depend on these EXACT names). Be precise.`,
  { label: 'ir-seam', phase: 'IrSeam', schema: {
    type: 'object', required: ['ok', 'files', 'ir_core_def', 'opcode_enum', 'builder_api', 'verify_api', 'target_desc_api', 'notes'],
    properties: {
      ok: { type: 'boolean' }, files: { type: 'array', items: { type: 'string' } },
      ir_core_def: { type: 'string' }, opcode_enum: { type: 'string' }, builder_api: { type: 'string' },
      verify_api: { type: 'string' }, target_desc_api: { type: 'string', description: 'cm_target_desc struct + ABI hook prototypes both backends implement/consume' },
      notes: { type: 'string' },
    },
  }})

if (!seam || !seam.ok) { log('IR SEAM FAILED — aborting M4.'); return { aborted: 'ir-seam', seam } }
log('CMIR seam + target abstraction done. Lowering + both backends build on it.')

const SHARED = `
The CMIR seam + target abstraction are done. USE THESE REAL DEFINITIONS verbatim:
== IR core (module/func/block/value/inst) == ${seam.ir_core_def}
== opcodes == ${seam.opcode_enum}
== builder API == ${seam.builder_api}
== verifier API == ${seam.verify_api}
== cm_target_desc + ABI hooks == ${seam.target_desc_api}
Seam files: ${JSON.stringify(seam.files)}
`

// ---------------------------------------------------------------------------
phase('Codegen')

const PARTS = [
  { key: 'lowering', prompt: `${COMMON}\n${SHARED}

PHASE 2 — PART A: AST -> CMIR LOWERING (frontend M3 typed AST -> SSA CMIR).
Implement src/codegen/cm_lower.h / cm_lower.c: walk the M3 verified typed AST and build a CMIR module via the IRBuilder. For the M4 slice, lower: function definitions (params -> SSA values or alloca'd slots at -O0; -O0 is allowed to be naive: allocate every local + param to an alloca, load/store around uses -- simplest correct SSA, the verifier still passes since alloca/load/store is well-defined; mem2reg is M5), statements (compound, if->condbr+blocks, while/for->loop blocks, return->ret, expression-stmt), expressions (integer + basic float arithmetic with correct CMIR opcodes honoring signedness for div/rem/shr and icmp predicates, comparisons, assignment->store, &/*->gep/load, calls->call with ABI-correct arg types, casts/implicit-conv nodes -> trunc/zext/sext/fptrunc/.../bitcast, constants via cm_apint/cm_apfloat). Use the frontend cm_type -> CMIR type mapping consistently (sizes from cm_target_layout). At -O0 do NO UB weaponization (docs/13). Emit allocas in the entry block. Produce a cm_module ready for the verifier. Diagnostics for anything unsupported in the M4 slice = clean 'not yet lowered: X' (CM_ERR_UNSUPPORTED), never a crash or silent wrong code.
VERIFY -fsyntax-only clean; if feasible, lower a hand-written 'int main(){return 42;}' AST or via the integrated path and run cm_ir_verify (expect pass). Return JSON {files, compile_ok, summary}.` },
  { key: 'backend-x86', prompt: `${COMMON}\n${SHARED}

PHASE 2 — PART B: x86-64 SysV BACKEND (CMIR -> MIR -> regalloc -> -S AT&T text).
Implement under src/codegen/: the MIR (docs/07 §3: cm_vreg, cm_mir_inst, per-func MIR) IF the seam didn't already define it (coordinate -- if MIR types belong in a shared header, put them in src/codegen/cm_mir.h and the arm64 agent will reuse them; if you create cm_mir.h, keep it target-neutral). Then the x86-64 path: instruction selection (CMIR -> x86-64 MIR), a LINEAR-SCAN register allocator (docs/07 §4; target-neutral core driven by cm_target_desc register classes -- write the allocator GENERICALLY so arm64 reuses it; only the register file/classes differ), PEI (docs/07 §6: prologue/epilogue, stack frame for allocas+spills, SysV 16-byte alignment), and an AT&T-syntax -S text emitter (GNU-as/clang-compatible: .text/.globl/labels/mnemonics/.cfi if easy). Honor SysV calling convention (args in rdi,rsi,rdx,rcx,r8,r9; return in rax/eax; callee-saved rbx,rbp,r12-r15). Files e.g. src/codegen/cm_x86_isel.c, cm_regalloc.c (SHARED/generic), cm_x86_emit.c, cm_mir.{h,c}.
VERIFY -fsyntax-only clean. Coordinate with arm64 agent on shared cm_mir.h/cm_regalloc.c by keeping them TARGET-NEUTRAL (driven by cm_target_desc). Return JSON {files, compile_ok, shared_files, summary}.` },
  { key: 'backend-arm64', prompt: `${COMMON}\n${SHARED}

PHASE 2 — PART C: arm64 AAPCS BACKEND (CMIR -> MIR -> regalloc -> -S gas/UAL text).
Implement the arm64 path consuming the SAME target-neutral MIR + generic linear-scan regalloc the x86 agent writes (src/codegen/cm_mir.h, cm_regalloc.c -- these are TARGET-NEUTRAL, parameterized by cm_target_desc register classes; do NOT duplicate them, do NOT make them x86-specific; if they don't exist yet when you start, create cm_mir.h target-neutrally and the integrator reconciles). arm64 path: instruction selection (CMIR -> arm64 MIR), PEI (AAPCS frame, 16-byte SP alignment, FP/LR save), and a standard gas/UAL -S text emitter for aarch64 (clang -target aarch64-linux-gnu -c must assemble it). Honor AAPCS (args x0-x7, return x0/w0, x8 indirect-result, callee-saved x19-x28, FP=x29 LR=x30). Files e.g. src/codegen/cm_arm64_isel.c, cm_arm64_emit.c.
VERIFY -fsyntax-only clean. Return JSON {files, compile_ok, summary}.` },
]

const codegen = await pipeline(
  PARTS,
  p => agent(p.prompt, { label: `impl:${p.key}`, phase: 'Codegen', schema: {
    type: 'object', required: ['files', 'compile_ok', 'summary'],
    properties: { files: { type: 'array', items: { type: 'string' } }, compile_ok: { type: 'boolean' }, summary: { type: 'string' }, shared_files: { type: 'array', items: { type: 'string' } } },
  }}).then(r => ({ ...r, key: p.key })),
)
log(`Codegen parts: ${codegen.filter(Boolean).map(r => `${r.key}:${r.compile_ok?'ok':'FAIL'}`).join(' ')}`)

// ---------------------------------------------------------------------------
phase('Integrate')

const integrate = await agent(`${COMMON}\n${SHARED}

PHASE 3 — INTEGRATION: the driver, crt0, scaffolding link, and the vertical-42 + exec-conformance gate on BOTH targets.
Parts delivered:
${codegen.filter(Boolean).map(r => `- ${r.key}: ${JSON.stringify(r.files)} compile_ok=${r.compile_ok}\n  ${r.summary}`).join('\n')}

Steps:
1. Wire the full pipeline into out/cmcc: add -c (compile to object via scaffolding), -S (emit our .s text), -o, --dump-cmir (print CMIR, must round-trip byte-stable), -target {x86_64,aarch64}-linux. Flow: cpp->parse->sema->LOWER->verify->backend(-S text)-> then for -c/exe invoke the SCAFFOLDING assembler (clang -target T -c) and for an executable invoke ld.lld -static with crt0. Resolve ALL cross-part seam errors (lowering<->ir<->backend<->target_desc; shared cm_mir.h/cm_regalloc.c reconciliation between the two backends -- ensure they're truly target-neutral and both backends link). -std=c23 -pedantic-errors -Wall -Wextra clean.
2. Minimal crt0 (docs/10): a tiny per-arch _start that calls main and does exit(main_ret) via the raw syscall (x86-64: syscall exit_group; arm64: svc). Write as our -S asm OR a .s we assemble with the scaffolding -- the point is a static ELF with no libc. (No __libc_start_main needed for the slice; just _start -> call main -> exit.) Put in src/rt/ or tests harness; keep per-arch.
3. Edit build.c: add src/ir/*.c, src/codegen/*.c nodes (-Isrc/ir -Isrc/codegen), link them into cmcc, and add an ir round-trip test + a vertical-42 + exec-conformance test node. Follow the existing node-table pattern.
4. Create tests/codegen/:
   - vertical-42: int main(void){return 42;} -> compile+link static ELF for x86_64 AND aarch64 -> run via ${VM} <arch> ./prog -> assert exit code 42 on BOTH.
   - exec-conformance subset (~8-12 tiny programs): integer arithmetic (+ - * / % with signed/unsigned), comparisons + if/else, while + for loops (e.g. sum 1..10 = 55), a function call passing/returning ints (e.g. add(int,int), a recursive factorial or fib), locals + params, a couple of casts. Each returns a known small int via main's return; the harness builds for each arch, runs via ${VM}, asserts the expected exit code. Run on BOTH targets.
   - cmir round-trip: --dump-cmir on a few programs, parse+reprint, assert byte-identical; double-run determinism.
   If ${VM} is unavailable, still build+link the ELFs and verify structurally (llvm-readelf -h confirms ELF/arch, llvm-objdump -d shows the expected mov \$42 / mov w0,#42 + syscall), and clearly report execution as 'structural-only' for affected arches.
5. Run it all. The CMIR verifier must REJECT a deliberately malformed module (add a negative test: hand-build bad IR, assert verify fails with a diagnostic).

Do real edits until: ./build builds cmcc clean (zero warnings); vertical-42 exits 42 on both targets (or structurally-verified + honestly reported if VM not ready); exec-conformance subset passes on both; --dump-cmir round-trip byte-identical; verifier rejects malformed IR; no regression (cpp-torture/parse/sema still green); second ./build up-to-date.
Return JSON final state -- be explicit about which arches actually EXECUTED vs structural-only.`,
  { label: 'integrate', phase: 'Integrate', schema: {
    type: 'object', required: ['builds', 'vertical42_x86', 'vertical42_arm64', 'exec_conformance', 'cmir_roundtrip', 'verifier_rejects_bad', 'execution_mode', 'no_regression', 'remaining_issues', 'summary'],
    properties: {
      builds: { type: 'boolean' },
      vertical42_x86: { type: 'string', enum: ['executed-42', 'structural-only', 'fail'] },
      vertical42_arm64: { type: 'string', enum: ['executed-42', 'structural-only', 'fail'] },
      exec_conformance: { type: 'string' }, cmir_roundtrip: { type: 'boolean' },
      verifier_rejects_bad: { type: 'boolean' },
      execution_mode: { type: 'string', description: 'did run-elf.sh work? which arches executed vs structural-only' },
      no_regression: { type: 'boolean' }, remaining_issues: { type: 'array', items: { type: 'string' } }, summary: { type: 'string' },
    },
  }})

// ---------------------------------------------------------------------------
phase('Review')

const review = await agent(`${COMMON}\n${SHARED}

PHASE 4 — ADVERSARIAL REVIEW of M4. Read src/ir/ + src/codegen/ and build/run probes. Find real codegen/IR bugs. This is the first milestone that emits MACHINE CODE -- correctness bugs here are silent miscompiles, the worst kind.
Integration report: ${JSON.stringify(integrate)}

Priority checks:
1. Verifier SOUNDNESS (lead axis: no silent miscompile): does it actually reject use-before-def / def-not-dominating-use, missing/duplicate terminator, type-mismatched operands, ret-type mismatch, call arity/type mismatch, f80-on-arm64? Hand-build several malformed modules and confirm REJECTION with a diagnostic (not a crash, not acceptance).
2. ABI correctness BOTH targets: args in the right registers (x86 rdi,rsi,...; arm64 x0-x7), return in rax/x0, callee-saved registers preserved, stack 16-byte aligned at calls, frame setup/teardown balanced. Verify by disassembling (llvm-objdump -d) a function-call test for each arch and reading the prologue/epilogue + arg setup. A recursive factorial/fib that returns the right value is a strong end-to-end signal -- run it via ${VM} both arches if available.
3. Correctness of arithmetic: signed vs unsigned div/rem/shift lowered to the right opcode; comparison predicates (slt vs ult); integer width/trunc/ext correct; e.g. (unsigned)-1 > 0, -7/2, 1<<31. Build small programs exercising these, run, check exit codes both arches.
4. Text round-trip determinism: print(parse(print(M)))==print(M) byte-for-byte on several modules; --dump-cmir byte-identical across a double run (re-run yourself); -S output byte-stable; no host printf(%g)/qsort/time reaching output.
5. The two backends genuinely SHARE the target-neutral MIR + linear-scan regalloc (not two copies); cm_target_desc is the only target-specific seam; neither target is hardcoded as default.
6. -O0 does NO UB weaponization (docs/13): signed overflow wraps, no code deleted; confirm the lowering didn't sneak in nsw-based folding at -O0.
7. crt0/link: static ELF, correct arch in the ELF header (llvm-readelf -h), no dynamic deps, _start->main->exit wired so the exit code is main's return.
8. No regression (cpp-torture/parse/sema green); warning-clean -std=c23 -pedantic-errors -Wall -Wextra; no global mutable / static state-carrying locals.

For each finding: file:line, severity, fix. Fix blockers/majors yourself and re-verify build + vertical-42 + exec-conformance + no-regression. Report fixed vs remaining, and state clearly which arches you EXECUTED (exit codes) vs only structurally verified.
Return JSON.`,
  { label: 'review', phase: 'Review', schema: {
    type: 'object', required: ['verdict', 'findings', 'fixed', 'still_builds', 'gate_status', 'executed_arches', 'summary'],
    properties: {
      verdict: { type: 'string', enum: ['clean', 'fixed-all-blockers', 'blockers-remain'] },
      findings: { type: 'array', items: { type: 'object', properties: {
        file: { type: 'string' }, severity: { type: 'string' }, issue: { type: 'string' }, status: { type: 'string' } } } },
      fixed: { type: 'array', items: { type: 'string' } },
      still_builds: { type: 'boolean' },
      gate_status: { type: 'string', description: 'vertical-42 + exec-conformance status both targets' },
      executed_arches: { type: 'string', description: 'which arches actually ran (exit codes) vs structural-only' },
      summary: { type: 'string' },
    },
  }})

return {
  ir_seam: { ok: seam.ok, files: seam.files },
  codegen: codegen.filter(Boolean).map(r => ({ key: r.key, compile_ok: r.compile_ok, files: r.files })),
  integrate, review,
}
