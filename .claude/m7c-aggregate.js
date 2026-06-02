export const meta = {
  name: 'cm-m7c-aggregate-abi',
  description: 'Land struct/union by-value ABI end-to-end (SysV x86-64 + AAPCS arm64): layout offsets -> CMIR struct lowering + member access -> both ISel backends -> differential-vs-clang. The dominant M7 self-host blocker.',
  phases: [
    { title: 'Layout', detail: 'member byte-offsets in cm_target_layout + cm_member; struct size/align both targets' },
    { title: 'CMIR', detail: 'map struct->CM_TY_STRUCT, member access via GEP, struct locals/copies, alloca/load/store' },
    { title: 'x86ABI', detail: 'SysV eightbyte classification, multi-reg/SSE args, sret-in-rdi, byval stack args, struct returns' },
    { title: 'arm64ABI', detail: 'AAPCS composite/HFA passing, x8 sret, struct returns' },
    { title: 'Verify', detail: 'differential vs clang on a struct battery, both arches via run-elf.sh; re-measure self-compile; no gate regressions' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'
const INC = '-Isrc/support -Isrc/diag -Isrc/cpp -Isrc/parse -Isrc/sema -Isrc/ir -Isrc/codegen -Isrc/object -Isrc/as -Isrc/ld -Isrc/ar -Isrc/binutils -Isrc/opt'

const COMMON = `
You are landing the AGGREGATE (struct/union) BY-VALUE ABI in **cm**, pure C23, working dir ${ROOT}. This is the single dominant blocker for M7 self-host (39 of 102 toolchain files fail on 'not yet lowered: aggregate (struct/union) type'). Get it CORRECT on BOTH targets; a silent miscompile here is the worst outcome — the hard rules forbid it.

STATE (HEAD 9fc9b19, all VERIFIED CLEAN): typedef + tag-interning fixes are committed. Gate-clean SCAFFOLDING already exists toward this work (review it first, build on it, do not duplicate): cm_lower.c has groundwork; cm_objemit.c/cm_x86_isel.c/cm_x86_encode.c have partial additions; AST has case-fold fields; cm_global.is_declaration exists. The ABI CLASSIFICATION hooks already exist in cm_target.c (x64 eightbyte INTEGER/SSE/MEMORY + sret-in-rdi; arm64 HFA/composite + x8 sret) — USE them. CMIR data model is ready in cm_ir.h (CM_TY_STRUCT, GEP, EXTRACT/INSERTVALUE, ALLOCA/LOAD/STORE).

KNOWN GAPS to close (diagnosed): (1) cm_member (src/parse/cm_type.h) stores NO per-member byte offset; cm_target_layout.c (M3 skeleton) does not compute member offsets — so GEP can't be generated. FIX FIRST. (2) cm_lower.c map_type() hard-errors on CM_TYPE_STRUCT/UNION (~line 355) — structs never reach CMIR; CM_AST_MEMBER unhandled in lower_lvalue/lower_rvalue; struct locals/copies/args/returns unlowered. (3) x86 ISel (cm_x86_isel.c) CALL/RET pass only one integer reg per scalar — no eightbyte split, no SSE class, no sret, no byval/stack args, and NO GEP case. (4) arm64 ISel has a GEP case but scalar-only CALL/RET.

BUILD: ./build does NOT track header deps — after editing ANY .h run 'rm -f out/*.o' before ./build. Build must be warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). Gates that must stay GREEN (verify with clean rebuilds): cpp-torture 20/20 (./out/cpp_torture out/cmcpp tests/cpp); sema 28/28 (./out/sema_conformance out/cmcc tests/sema); parse 20/20 (./out/parse_conformance out/cmparse tests/parse — arg1 is cmparse NOT cmcc); codegen 26/26 both arches (sh tests/codegen/run_codegen_conformance.sh).

DIFFERENTIAL VERIFY (the correctness bar): for each struct test program, compile+link+run with cmcc (our tools only: cmcc -c, cmld -static, cmas crt0) via ${VM} <x86_64|aarch64> on BOTH arches, AND compile+run with clang as the oracle; exit codes (and any stdout) MUST match. Retry VM infra codes 124/125/139 (flake != miscompile). clang only as foreign oracle, never on the cm path.
Self-compile measure (x86_64): for f in $(find src -name '*.c'); do ./out/cmcc -c -O0 -target x86_64-linux ${INC} -isystem ${SRX}/gcc-include -isystem ${SRX}/include -o /tmp/o.o "$f" 2>/dev/null && echo OK; done | grep -c OK
`

phase('Layout')
const layout = await agent(`${COMMON}

PHASE 1 — RECORD LAYOUT. Add a byte-offset to cm_member (src/parse/cm_type.h) and compute member offsets + struct/union size+align in cm_target_layout.c for BOTH targets (C rules: members in order, each at the next offset aligned to its alignment; union members all at 0; struct size rounded up to its alignment; respect bitfields minimally or document deferral; flexible array member = size 0 contributes nothing). Wire layout to run for record types reached by sema (so offsets are filled before lowering). Verify with sizeof/offsetof-style checks against clang for a battery of structs (mixed int/char/double, nested, arrays-in-struct, alignment-forcing) on both x86_64 and arm64 layout. No gate regressions; clean rebuild.
Return JSON: approach, files_changed, layout_matches_clang (bool + which cases), gates.`,
  { label: 'layout', phase: 'Layout', schema: {
    type: 'object', required: ['approach', 'files_changed', 'layout_matches_clang', 'gates'],
    properties: { approach: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } },
      layout_matches_clang: { type: 'string' }, gates: { type: 'string' } } } })
log(`Layout: ${layout ? layout.layout_matches_clang : 'n/a'}`)

phase('CMIR')
const cmir = await agent(`${COMMON}

PHASE 1 (layout) done: ${layout ? layout.layout_matches_clang : '?'}.
PHASE 2 — CMIR STRUCT LOWERING (no ABI yet — just intra-function structs). In cm_lower.c: map CM_TYPE_STRUCT/UNION to CM_TY_STRUCT (stop hard-erroring); lower CM_AST_MEMBER (the '.'/'->' access) via GEP using the offsets from PHASE 1, in BOTH lower_lvalue and lower_rvalue; struct locals via ALLOCA; struct assignment/copy via load+store (or a memcpy intrinsic for large/by-ref); struct initializers. NOT the call/return boundary yet (that's PHASE 3/4). Verify with programs that stay within one function: struct local, member read/write, nested member, struct-to-struct copy, array of structs — compile -c to object (must pass map_type/member), and where runnable without cross-call ABI, run via ${VM} and diff vs clang. Re-measure self-compile (the 'not yet lowered: member'/'aggregate' counts should drop). Clean rebuild, gates green.
Return JSON: approach, files_changed, intra_func_works (bool), sources_compiling, remaining_failure_classes, gates.`,
  { label: 'cmir-struct', phase: 'CMIR', schema: {
    type: 'object', required: ['approach', 'files_changed', 'intra_func_works', 'sources_compiling', 'remaining_failure_classes', 'gates'],
    properties: { approach: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } },
      intra_func_works: { type: 'boolean' }, sources_compiling: { type: 'number' },
      remaining_failure_classes: { type: 'string' }, gates: { type: 'string' } } } })
log(`CMIR: intra_func=${cmir && cmir.intra_func_works}, ${cmir ? cmir.sources_compiling : 0}/102`)

phase('x86ABI')
const x86 = await agent(`${COMMON}

PHASES 1-2 done. CMIR struct/member lowering works intra-function: ${cmir ? cmir.intra_func_works : '?'}.
PHASE 3 — x86-64 SysV AGGREGATE ABI. Implement struct/union by-value at the CALL/RET boundary in cm_x86_isel.c (+ emit/encode as needed), driving the EXISTING cm_target.c eightbyte classifier: ≤16B split into up to two eightbytes each classified INTEGER (next of rdi,rsi,rdx,rcx,r8,r9) or SSE (next of xmm0-7); >16B or MEMORY class passed on the stack (byval copy); struct return ≤16B in rax:rdx / xmm0:xmm1 per class, >16B via hidden sret pointer in rdi with caller-allocated space (and rax returns it). Handle the GEP case in x86 ISel if still missing. DIFFERENTIAL-verify on x86_64 via ${VM}: a battery — by-reg small struct arg, by-mem large struct arg, mixed int+double fields (INTEGER+SSE split), struct return small & large, struct passed through several calls, varargs with struct — each must match clang's exit code. Re-measure self-compile. Clean rebuild, gates green.
Return JSON: approach, files_changed, x86_differential (pass/fail battery summary), sources_compiling, gates.`,
  { label: 'x86-abi', phase: 'x86ABI', schema: {
    type: 'object', required: ['approach', 'files_changed', 'x86_differential', 'sources_compiling', 'gates'],
    properties: { approach: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } },
      x86_differential: { type: 'string' }, sources_compiling: { type: 'number' }, gates: { type: 'string' } } } })
log(`x86ABI: ${x86 ? x86.x86_differential : 'n/a'}; ${x86 ? x86.sources_compiling : 0}/102`)

phase('arm64ABI')
const arm = await agent(`${COMMON}

PHASES 1-3 done. x86 aggregate ABI: ${x86 ? x86.x86_differential : '?'}.
PHASE 4 — arm64 AAPCS AGGREGATE ABI. Implement struct/union by-value at CALL/RET in cm_arm64_isel.c (+ emit/encode), driving the EXISTING cm_target.c arm64 classifier: HFA/HVA (≤4 identical float/SIMD members) in v0-v7; other composites ≤16B in x0-x7 (two regs), >16B by reference to a caller copy; struct return >16B via x8 sret pointer, small returns in x0:x1 / v0.. per HFA. DIFFERENTIAL-verify on aarch64 via ${VM} with the SAME battery as x86 — each matches clang's exit code. Re-measure self-compile. Clean rebuild, gates green BOTH arches.
Return JSON: approach, files_changed, arm64_differential (battery summary), sources_compiling, gates.`,
  { label: 'arm64-abi', phase: 'arm64ABI', schema: {
    type: 'object', required: ['approach', 'files_changed', 'arm64_differential', 'sources_compiling', 'gates'],
    properties: { approach: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } },
      arm64_differential: { type: 'string' }, sources_compiling: { type: 'number' }, gates: { type: 'string' } } } })
log(`arm64ABI: ${arm ? arm.arm64_differential : 'n/a'}; ${arm ? arm.sources_compiling : 0}/102`)

phase('Verify')
const verify = await agent(`${COMMON}

PHASES 1-4 done. x86: ${x86 ? x86.x86_differential : '?'}; arm64: ${arm ? arm.arm64_differential : '?'}.
PHASE 5 — ADVERSARIAL VERIFY + CONSOLIDATE. (1) Run a LARGER struct battery (random-ish: many field-type/size/nesting combos, returning structs, struct arrays, struct-in-struct by value, calls chaining structs) compiled by cmcc AND clang, run on BOTH arches via ${VM}, assert exit-code match — report any divergence as a miscompile with the reducing case. (2) Re-measure self-compile and report the new count + the now-dominant remaining failure class. (3) Confirm ALL gates green on a CLEAN rebuild both arches and output is byte-deterministic (compile a file twice, cmp). (4) Hunt any nondeterminism the struct path introduced (padding bytes in objects must be zeroed, no uninit). Report honestly.
Return JSON: verdict, struct_battery (both-arch summary), miscompiles_found, sources_compiling, dominant_remaining_class, gates_green, deterministic, summary.`,
  { label: 'verify', phase: 'Verify', schema: {
    type: 'object', required: ['verdict', 'struct_battery', 'miscompiles_found', 'sources_compiling', 'dominant_remaining_class', 'gates_green', 'deterministic', 'summary'],
    properties: { verdict: { type: 'string', enum: ['aggregate-abi-landed', 'partial', 'blocked'] },
      struct_battery: { type: 'string' }, miscompiles_found: { type: 'string' }, sources_compiling: { type: 'number' },
      dominant_remaining_class: { type: 'string' }, gates_green: { type: 'boolean' }, deterministic: { type: 'boolean' }, summary: { type: 'string' } } } })

return { layout, cmir, x86, arm, verify }
