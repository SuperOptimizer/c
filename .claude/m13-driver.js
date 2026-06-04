export const meta = {
  name: 'cm-m13-driver',
  description: 'Unified cc-style driver: gcc-compatible flag surface (-c/-o/-S/-E/-l/-L/-I/-D/-Wl,/-O/-g/-std/-f.../-MD) orchestrating cpp->compile->as->ld over multiple inputs, + dependency generation (-M/-MD/-MMD/-MF/-MT) so real Makefiles + kbuild work. No self-host regression.',
  phases: [
    { title: 'DriverFlags', detail: 'gcc-compatible flag parsing + multi-input orchestration: -c/-o/-S/-E, multiple .c/.o/.a inputs, -l/-L/-Wl,/-Xlinker pass-through to cmld, -nostdlib/-static, -I/-D/-U/-include, -O/-g/-std/-f*/-W* routed' },
    { title: 'DepGen', detail: '-M/-MM/-MD/-MMD/-MF/-MT/-MP dependency generation (emit .d makefile fragments from the include graph); -E preprocess-only to stdout/-o' },
    { title: 'Verify', detail: 'drive a real multi-file Makefile build end-to-end (compile separately, link, .d deps trigger rebuilds); kbuild-style $(CC) invocations work; self-host byte-identical' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'

const COMMON = `
You are implementing the unified cc-style DRIVER for the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (M7: run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — DO NOT REGRESS) with M8 + M9 + kernel-ready 3a/3b + torture-hardening + sanitizers done. Spec: docs/11 (build/test) + docs/04/07.

WHY: the Linux kernel (and every real Makefile) drives the compiler via $(CC) with gcc-compatible flags — separate compile (-c) of each .c to .o with -I/-D/-O/-g/-std/-f.../-W..., dependency generation (-MD) to .d files, then a link step with -l/-L/-Wl,. cmcc today compiles+links a SINGLE file but is NOT a real driver: no -l/-L, no -E, no -M/-MD dep-gen, no multi-input, no -Wl, pass-through, no compile-many-then-link flow. This is KERNEL-BLOCKING.

GOAL: a gcc-compatible driver. Either extend cmcc into the driver OR add a thin cm/cc front driver that orchestrates the existing tools (cmcpp/cmcc-core/cmas/cmld) — your call; keep cmcc's current single-file behavior working. Implement:
- MULTI-INPUT + MODES: any mix of .c/.s/.S/.o/.a inputs; -c (compile each to .o, no link), -S (asm), -E (preprocess to stdout or -o), default (compile all + link to a.out/-o). -o names the single output.
- LINK FLAGS routed to cmld: -l<name> (find lib<name>.{so,a} on -L paths + default dirs), -L<dir>, -Wl,<opt> / -Xlinker <opt> pass-through, -static / -shared / -pie / -nostdlib / -nostartfiles, -e <entry>, default crt0 + cmlibc link (so 'cm foo.c -o foo' links a runnable program with libc).
- COMPILE FLAGS routed correctly: -I/-iquote/-isystem/-D/-U/-include, -O0..3/-Os/-Oz, -g, -std=, -f* (incl -fsanitize=, -fPIC/-fPIE), -W*/-Werror, -pedantic, -target/-m. Unknown -W/-f warn-and-ignore (gcc-compat) rather than error.
- DEP-GEN: -M (all deps to stdout), -MM (skip system headers), -MD (deps to .d alongside -o, plus normal compile), -MMD, -MF <file>, -MT <target> / -MQ, -MP (phony targets for headers). The .d is a valid makefile fragment 'out.o: foo.c foo.h ...'. This is what kbuild's .*.cmd / fixdep consumes.
- PASSTHROUGH niceties: -pipe, -c with multiple files -> multiple .o, -print-* basics, response files (@file) if cheap. -x lang optional.

BUILD: ./build (host clang). 'rm -rf out && ./build' before measuring. Warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra). cm_*/CM_*. Host shell ZSH (explicit flags/bash). VM ${VM} <x86_64|aarch64>; ${SRX} sysroot. NOTE: codegen gate false-fails unless out/ir_serial_roundtrip is built first.
HYGIENE: timeouts on every cmcc/VM command; stop VMs after a batch.
HARD RULES: DO NOT regress self-host (run_selfhost.sh -> BYTE-IDENTICAL) or the 4 gates or M8/M9/3a/3b/sanitizers or the torture ratchet (floor 1468). Determinism (sorted/stable .d output, no path nondeterminism beyond the actual inputs). The single-file cmcc behavior the bootstrap relies on must keep working IDENTICALLY (the self-host build invokes the compiler directly — don't break it).
`

phase('DriverFlags')
const flags = await agent(`${COMMON}

PHASE 1 — DRIVER FLAG SURFACE + ORCHESTRATION. Implement the multi-input, multi-mode gcc-compatible driver: mixed .c/.s/.o/.a inputs; -c/-S/-E/default modes; -l/-L/-Wl,/-Xlinker/-static/-shared/-pie/-nostdlib/-e routed to cmld; -I/-D/-O/-g/-std/-f*/-W*/-pedantic routed to compile; unknown -W/-f warn-and-ignore. 'cm foo.c -o foo' must link a runnable program against crt0+cmlibc and run correctly in the VM; 'cm -c a.c b.c' produces a.o b.o; 'cm a.o b.o -lfoo -Ldir -o app' links. Keep cmcc's existing single-file path IDENTICAL (self-host depends on it). VERIFY in VM: a 3-file program compiled separately then linked runs correctly; -lm/-l<cmlibc-provided> resolves. Self-host BYTE-IDENTICAL.
Return JSON: approach (extend cmcc or new cm driver), files_changed, multi_input_ok, link_flags_ok, compile_flags_ok, runs_in_vm, selfhost_byte_identical, gates, notes.`,
  { label: 'driver-flags', phase: 'DriverFlags', schema: {
    type: 'object', required: ['approach', 'files_changed', 'multi_input_ok', 'link_flags_ok', 'compile_flags_ok', 'runs_in_vm', 'selfhost_byte_identical', 'gates', 'notes'],
    properties: { approach: { type: 'string' }, files_changed: { type: 'array', items: { type: 'string' } }, multi_input_ok: { type: 'boolean' }, link_flags_ok: { type: 'boolean' },
      compile_flags_ok: { type: 'boolean' }, runs_in_vm: { type: 'boolean' }, selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, notes: { type: 'string' } } } })
log(`DriverFlags: multi=${flags && flags.multi_input_ok} link=${flags && flags.link_flags_ok}`)

phase('DepGen')
const dep = await agent(`${COMMON}

Driver flags status: ${flags ? JSON.stringify(flags) : '?'}.
PHASE 2 — DEPENDENCY GENERATION + -E. Implement -M/-MM/-MD/-MMD/-MF/-MT/-MQ/-MP: emit a valid makefile-fragment .d from the actual include graph (the preprocessor already resolves includes — capture the list). -MD/-MMD produce '<out>.o: <src> <hdr>...' to a .d (default <out>.d or -MF target) while ALSO compiling; -M/-MM print to stdout (deps only, no compile); -MT/-MQ override the target name (-MQ quotes); -MP adds a phony empty target per header (so deleting a header doesn't break the build). -E preprocess-only (to stdout or -o). Deterministic, stable dep order. VERIFY: the .d is a correct makefile fragment that make consumes; touching a listed header triggers a rebuild; -MP works; -E output matches cmcpp. Self-host BYTE-IDENTICAL.
Return JSON: files_changed, depgen_flags_done (list), dep_fragment_valid, MP_works, E_mode_works, selfhost_byte_identical, gates, notes.`,
  { label: 'depgen', phase: 'DepGen', schema: {
    type: 'object', required: ['files_changed', 'depgen_flags_done', 'dep_fragment_valid', 'MP_works', 'E_mode_works', 'selfhost_byte_identical', 'gates', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, depgen_flags_done: { type: 'string' }, dep_fragment_valid: { type: 'boolean' },
      MP_works: { type: 'boolean' }, E_mode_works: { type: 'boolean' }, selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, notes: { type: 'string' } } } })
log(`DepGen: deps=${dep && dep.dep_fragment_valid} E=${dep && dep.E_mode_works}`)

phase('Verify')
const verify = await agent(`${COMMON}

Flags: ${flags ? JSON.stringify(flags) : '?'} ; DepGen: ${dep ? JSON.stringify(dep) : '?'}.
PHASE 3 — REAL MAKEFILE BUILD + NO REGRESSION. Build tests/driver/ : a small multi-file C PROJECT with a real Makefile that uses the cm driver as $(CC) the way a normal project (and kbuild) does — pattern rules '%.o: %.c ; $(CC) $(CFLAGS) -MD -c $< -o $@', a link rule '$(CC) $(OBJS) -o app $(LDFLAGS)', -include $(DEPS). Run 'make' with CC=<the cm driver>: it compiles each TU, generates .d deps, links, and the program RUNS correctly in the VM; then touch a header and confirm 'make' rebuilds only the dependent TUs (proving dep-gen works). A kbuild-shaped invocation ($(CC) -Wp,-MD,dep -nostdinc -isystem ... -c -o) also works. CONFIRM NO REGRESSION (clean rebuild): self-host BYTE-IDENTICAL; 4 gates; torture ratchet 1468; sanitizers + M8/M9 intact; cmcc single-file path unchanged. Stop VMs after. Report what works + any gcc-flag gaps a real kernel build would still hit.
Return JSON: makefile_build_works, depgen_triggers_rebuild, kbuild_shaped_invocation_ok, selfhost_byte_identical, gates_green, ratchet_holds, remaining_flag_gaps, summary.`,
  { label: 'verify', phase: 'Verify', schema: {
    type: 'object', required: ['makefile_build_works', 'depgen_triggers_rebuild', 'kbuild_shaped_invocation_ok', 'selfhost_byte_identical', 'gates_green', 'ratchet_holds', 'remaining_flag_gaps', 'summary'],
    properties: { makefile_build_works: { type: 'boolean' }, depgen_triggers_rebuild: { type: 'boolean' }, kbuild_shaped_invocation_ok: { type: 'boolean' },
      selfhost_byte_identical: { type: 'boolean' }, gates_green: { type: 'boolean' }, ratchet_holds: { type: 'boolean' }, remaining_flag_gaps: { type: 'string' }, summary: { type: 'string' } } } })

return { flags, dep, verify }
