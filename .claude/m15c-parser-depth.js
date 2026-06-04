export const meta = {
  name: 'cm-m15c-parser-depth',
  description: 'Fix the deep-nesting SIGSEGV (rc=139, C-stack overflow): deeply-nested expressions/declarators/statements crash cmcc because the recursive-descent parser has no recursion-depth guard. Add a depth limit that emits a clean diagnostic instead of crashing (cmcc must NEVER crash). No self-host regression.',
  phases: [
    { title: 'Guard', detail: 'add a parser recursion-depth counter + limit across expression/declarator/statement/initializer recursion; on overflow emit a clean diagnostic and stop, never recurse into a segfault' },
    { title: 'Verify', detail: 'deep paren/binop/declarator/brace inputs now produce a clean error (rc!=139) not a crash; legitimate moderately-nested code still compiles; self-host byte-identical + 4 gates + torture ratchet' },
  ],
}

const ROOT = '/Users/forrest/c'

const COMMON = `
You are fixing a ROBUSTNESS bug in the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — DO NOT REGRESS) with M8/M9/kernel-ready/sanitizers/driver/unwinding done, and is in the Optimization & Correctness milestone whose discipline is: **cmcc must NEVER crash** — on any input, valid or invalid, it emits a diagnostic or compiles; it never segfaults.

THE BUG (reproduced on HEAD, rc=139 SIGSEGV / C-stack overflow): deeply-nested constructs overflow the native C stack in the recursive-descent parser (and recursive AST walkers). Confirmed repros:
  python3 -c "print('int f(void){return '+'('*20000+'1'+')'*20000+';}')" > /tmp/deep_paren.c   # nested parens
  python3 -c "print('int f(void){return '+'+'.join(['1']*20000)+';}')" > /tmp/deep_add.c        # chained binary +
  (5000 nested parens already crashes; 20000 chained + crashes)
Each: CM_ARENA_MAX_MB=1500 timeout 30 out/cmcc -O0 -c /tmp/deep_paren.c -o /tmp/x.o ; echo rc=$?  -> rc=139.
The parser has NO recursion-depth guard. Relevant files: src/parse/cm_parse_expr.c (expression recursion — paren/unary/cast/binary; check whether binary operators recurse per-operator or are loop/precedence-climbing — chained '+' crashing suggests deep recursion somewhere in the expr path), src/parse/cm_parse_decl.c (declarator nesting), src/parse/cm_parse_stmt.c (nested statements/blocks), src/parse/cm_parse_init.c (nested brace initializers), src/parse/cm_parser.c (parser state — best home for a depth counter). Also consider recursive passes that walk the AST (sema/lowering) — but the FIRST crash is in the parser, so guard there first.

THE FIX (what gcc/clang do): maintain a nesting-depth counter in the parser state, incremented on entry to each recursive parse function (expression, declarator, statement, initializer) and decremented on exit (or scoped). When depth exceeds a limit (clang uses ~256 for bracket depth by default but allows deeper for expressions; pick a generous limit that real code never hits — e.g. a few thousand — but that stops well before the native stack overflows; tune so the repros above are caught cleanly), emit a clean diagnostic ("error: maximum nesting depth exceeded" with source location) and stop parsing that construct gracefully (do not longjmp into a corrupt state; unwind cleanly / enter error recovery). The limit must be high enough that the deepest construct in cm's OWN source (it self-hosts) and the gcc-torture corpus still parse — DO NOT regress self-host or the torture ratchet by setting it too low. Verify the deepest real nesting in tests/ + src/ stays under the limit with margin.

BUILD: ./build (host clang). 'rm -rf out && ./build' before measuring. Warning-clean. NOTE: codegen gate false-fails unless out/ir_serial_roundtrip is built first (build it: ./build test/ir_serial_roundtrip).
HYGIENE: timeouts on EVERY cmcc/VM command; CM_ARENA_MAX_MB=1500 on fuzz input; stop VMs after a batch (sh /Users/forrest/cm-vm/stop-vm.sh {x86_64,aarch64}).
HARD RULES: DO NOT regress self-host (run_selfhost.sh -> BYTE-IDENTICAL) or the 4 gates (cpp/sema/parse/codegen) or the torture ratchet (floor 1468) or M8/M9/sanitizers/driver/unwinding. Determinism preserved. The diagnostic path must be DETERMINISTIC and not itself recurse unboundedly.
`

phase('Guard')
const guard = await agent(`${COMMON}

PHASE 1 — ADD THE DEPTH GUARD. Find where the recursive-descent parser recurses (expression, declarator, statement, initializer) and where the deep-nesting crash actually overflows the stack (instrument or reason from the repros: deep parens vs chained binary-ops — confirm whether binary-op parsing is recursive or precedence-climbing; if chained '+' crashes, there is unbounded recursion in the expr path that must be guarded or converted to iteration). Add a depth counter to the parser state (cm_parser.c / the parse context) with increment-on-enter / decrement-on-exit (RAII-style via a helper, or explicit, scoped so error paths still decrement). On exceeding a generous limit (pick one real code never hits but that fires before native stack overflow — verify against the deepest nesting in cm's own src/ and the torture corpus, with margin), emit a clean diagnostic with source location and enter graceful error recovery (NO crash, NO corrupt-state longjmp). Prefer guarding ALL the recursive parse entry points (expr/decl/stmt/init) with the shared counter. If the chained-binary-op case is deep left-recursion, also consider making that loop iterative; otherwise the depth guard alone is acceptable as long as it fires cleanly. VERIFY the three repros now exit with a clean diagnostic (rc != 139, a real error message) and that a moderately-nested valid program (e.g. 200 nested parens, 500 chained +) still compiles fine.
Return JSON: files_changed, depth_limit_chosen, guarded_constructs, binop_is_recursive_or_climbing, repros_no_longer_crash, moderate_nesting_still_compiles, notes.`,
  { label: 'guard', phase: 'Guard', schema: {
    type: 'object', required: ['files_changed', 'depth_limit_chosen', 'guarded_constructs', 'binop_is_recursive_or_climbing', 'repros_no_longer_crash', 'moderate_nesting_still_compiles', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, depth_limit_chosen: { type: 'string' }, guarded_constructs: { type: 'string' },
      binop_is_recursive_or_climbing: { type: 'string' }, repros_no_longer_crash: { type: 'boolean' }, moderate_nesting_still_compiles: { type: 'boolean' }, notes: { type: 'string' } } } })
log(`Guard: limit=${guard ? guard.depth_limit_chosen : '?'} no_crash=${guard ? guard.repros_no_longer_crash : '?'}`)

phase('Verify')
const verify = await agent(`${COMMON}

Guard result: ${guard ? JSON.stringify(guard) : '?'}.
PHASE 2 — VERIFY + NO REGRESSION. Build a small robustness suite (extend tests/robustness/) that feeds deep paren / deep chained-binary-op / deep declarator (e.g. int ***...***x) / deep brace-initializer inputs and asserts cmcc exits with a CLEAN diagnostic (rc is a normal error code, NOT 139/signal) within a timeout — i.e. cmcc never crashes. Also assert a moderately-nested VALID program still compiles and runs correctly. Then CONFIRM NO REGRESSION (clean rebuild rm -rf out && ./build; build out/ir_serial_roundtrip): self-host run_selfhost.sh BYTE-IDENTICAL; the 4 gates (cpp/sema/parse/codegen) green; torture ratchet OK >= 1468 with 0 miscompiles (the depth limit must be high enough that no torture program regresses — if any torture case now hits the limit, RAISE the limit so real code is unaffected while the pathological repros still get a clean error). Determinism preserved. Stop VMs after. Report the final limit, what the suite covers, and confirm cmcc-never-crashes on the deep inputs.
Return JSON: robustness_suite_added, deep_inputs_clean_diagnostic, no_signal_crash, moderate_valid_compiles, selfhost_byte_identical, gates_green, torture_floor, final_depth_limit, summary.`,
  { label: 'verify', phase: 'Verify', schema: {
    type: 'object', required: ['robustness_suite_added', 'deep_inputs_clean_diagnostic', 'no_signal_crash', 'moderate_valid_compiles', 'selfhost_byte_identical', 'gates_green', 'torture_floor', 'final_depth_limit', 'summary'],
    properties: { robustness_suite_added: { type: 'boolean' }, deep_inputs_clean_diagnostic: { type: 'boolean' }, no_signal_crash: { type: 'boolean' }, moderate_valid_compiles: { type: 'boolean' },
      selfhost_byte_identical: { type: 'boolean' }, gates_green: { type: 'boolean' }, torture_floor: { type: 'string' }, final_depth_limit: { type: 'string' }, summary: { type: 'string' } } } })

return { guard, verify }
