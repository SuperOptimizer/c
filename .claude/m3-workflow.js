export const meta = {
  name: 'cm-m3-sema',
  description: 'Implement M3: semantic analysis + type system (constraints, UAC, constexpr, _BitInt, attrs) + sema-conformance, per docs/04 §7-8',
  phases: [
    { title: 'SemaSeam', detail: 'complete type engine (canon, promote/UAC, _BitInt), cm_apint/apfloat in support, cm_target_layout, sema context+scopes' },
    { title: 'CheckAreas', detail: 'decls/linkage, exprs/conversions, stmts/flow, const-eval/constexpr/initializers — parallel' },
    { title: 'Integrate', detail: 'sema driver (-fsyntax-only verdict), wire build.c, run sema-conformance (accept/reject+fix-its+std lineage)' },
    { title: 'Review', detail: 'adversarial: constraint coverage, UAC correctness, constexpr, fix-it accuracy, std/pedantic gating, determinism' },
  ],
}

const ROOT = '/Users/forrest/c'

const COMMON = `
You are implementing M3 of the **cm** C toolchain in pure C23. Working dir: ${ROOT}.
Authoritative spec: docs/04-frontend.md §7 (type system) and §8 (sema); docs/03 (diagnostics + fix-its); docs/13-resolutions.md (locked: __GNUC__=13; plain char SIGNED on x86-64/arm64-Linux and multichar value = big-endian pack §04-OQ5; decimal-FP keywords parse+typecheck but evaluation deferred §04-OQ2; UB is CLASSIFIED here, weaponized later by the optimizer per brief §UB policy — §8.9 strict-aliasing is a TAGGED ASSUMPTION, not enforced as an error).

GOAL OF M3 (docs/12 M3 gate): the frontend now ACCEPTS well-formed and REJECTS ill-formed translation units with correct diagnostics. Full constraint checking, type computation (integer promotions + usual arithmetic conversions), C23 type features (_BitInt arithmetic, typeof_unqual, constexpr evaluation, auto inference), attribute semantics, -std= lineage gating (C89->C23) and exact -pedantic-errors. NO CMIR yet — M3 produces a VERIFIED TYPED AST: every expression node gets its canonical cm_type filled and implicit-conversion nodes (CM_AST_IMPLICIT_CONV) inserted where the standard requires.

M0/M1/M2 ARE DONE AND COMMITTED — build on them, do not reimplement.
- M0 (src/support/): cm_status.h, cm_arena.h, cm_vector.h, cm_hashmap.h, cm_interner.h (cm_strid), cm_sort.h, cm_bytesink.h, cm_textout.h, cm_io.h, cm_platform.h. (src/diag/): cm_loc.h, cm_source.h, cm_diag.h (record incl fix-it support), cm_diag_engine.h, cm_diag_render.h.
- M1 (src/cpp/): cm_cppdrv.{h,c} (the reusable preprocess pipeline), cm_pptok.h, cm_lex.h (cm_langopts/cm_std), etc.
- M2 (src/parse/): cm_token.h (cm_token/cm_token_kind), cm_type.{h,c} (cm_type/cm_type_kind + builders cm_type_builtin/pointer/array/vla/function/record/enum/bitint/atomic/typedef/typeof/qualify + predicates cm_type_is_integer/floating/arithmetic/scalar; cm_type_ctx), cm_ast.{h,c} (cm_ast_node: kind/id/range/PENDING cm_type *type/kids; CM_AST_IMPLICIT_CONV reserved for sema; error nodes), cm_scope.{h,c}, cm_parser.{h,c}, cm_ast_dump.{h,c}, cmparse_main.c (out/cmparse: cpp->7a->parse->dump).
- IMPORTANT: M2 builds the FULL AST in a separate pass already. The docs §8.10 sema-API sketch shows parser-callback signatures (cm_sema_build_binop etc.) as guidance — but since the AST already exists, implement M3 as a POST-PARSE AST-WALKING sema pass (cm_sema_run(tu) that fills types + checks + inserts conversion nodes). Do NOT restructure the M2 parser. You MAY have the parser keep calling cm_sema_is_typedef_name (it already disambiguates via cm_scope) — leave that working.
- build.c is the declarative-C-graph build tool. Extend node tables in the existing style.

HARD RULES: pure C23, clang -std=c23 -pedantic-errors -Wall -Wextra ZERO warnings. cm_*/CM_*. No global mutable state, no static non-const state-carrying locals. [[nodiscard]]+cm_status+CM_TRY. DETERMINISM (docs/02 §7, docs/13 §00-OQ4): canonical-type interning by pointer-equality must be deterministic; diagnostics + any dump byte-stable; constant-eval uses our own cm_apint/cm_apfloat (NEVER host long double / printf %g / strtod for values that affect output or diagnostics); no host qsort/strcoll/time reaching output; symbol tables sorted/stable. All diagnostics + fix-its via the M0 engine; every checked node keeps its cm_srcrange.

New code lives under src/sema/ ; arbitrary-precision arithmetic goes in src/support/ (cm_apint.*, cm_apfloat.*). Write real, compiling, warning-clean C23.
`

// ---------------------------------------------------------------------------
phase('SemaSeam')

const seam = await agent(`${COMMON}

PHASE 1 — THE SEMA SEAM (you run alone; all checker areas build on this). Complete the type machinery + the sema context that areas plug checks into.

Read: docs/04 §7.1 (canonical-form pointer + interning so type-equality is pointer-equality and deterministic), §7.2 (integer rank, integer promotions cm_type_promote, usual arithmetic conversions cm_type_uac returning common type + the conversions to insert), §7.3 (_BitInt(N) rank + promotion rules), §7.5/§7.6/§7.7 (record/enum completion, atomics/qualifiers, pointer/function/nullptr compatibility — cm_type_compatible, composite type), §8.1 (scopes/name-spaces/linkage model), §8.10 (the sema context shape), §8.5 intro (the constant value rep: cm_apint width-tracked + cm_apfloat IEEE-754).

Produce:
1. src/support/cm_apint.h / cm_apint.c — width-tracked arbitrary/wide-precision integer (enough for intmax/__int128/_BitInt(N) up to a generous bound): create from u64/i64 + width + signedness, add/sub/mul/div/rem/and/or/xor/shl/shr/neg/not, compare, zero/sign extend + truncate to width, overflow detection, to/from decimal+hex string via cm_textout (NO host printf). Deterministic, arena- or value-based.
2. src/support/cm_apfloat.h / cm_apfloat.c — IEEE-754 binary32/binary64 (and a binary128 representation placeholder ok) constant evaluator: from-decimal/hex-float parse (own, NOT host strtod), add/sub/mul/div, compare, to-string shortest-roundtrip via cm_textout, honor round-to-nearest-even. Enough for constant folding + diagnostics; full f80/f128 arithmetic can be conservative/deferred but the TYPE must be representable.
3. src/sema/cm_target_layout.h / cm_target_layout.c — a MINIMAL cm_target_layout (docs/04 §7.9 / §8.10) for the locked default target x86_64-linux (LP64: int=32, long=64, ptr=64, long double=f80 80-bit/16-align; plain char SIGNED per docs/13 §04-OQ5), exposing sizeof/alignof for builtins + layout_record/layout_enum. This is the M3 stand-in for 07's cm_target_desc sub-view (07 lands M4+); structure it so 07 can later supply the real one. Also provide arm64-linux values behind the same struct (IEEE binary128 long double) selectable by target, so the layout isn't x86-only-hardcoded.
4. Extend src/parse/cm_type.c (or add src/sema/cm_type_rules.c) with the canonicalization + promote + uac + compatible + composite functions declared/needed above, WITHOUT breaking M2's existing builders/predicates or the parse-conformance goldens (those dump structural type shapes; keep cm_type_kind_name + the shape strings stable unless a change is clearly additive — if you must change a dump string, you will fix the affected M2 golden in integration, but PREFER not to).
5. src/sema/cm_sema.h / cm_sema.c — the sema context (cm_sema_create(ctx, langopts, target_layout, diag_engine), destroy), the scope/name-space/linkage tables (object/function/tag/label/member name spaces; storage-duration + linkage computation), the public entry cm_sema_run(cm_sema*, cm_ast_tu*) -> cm_status that walks the AST, plus INTERNAL hooks the area agents implement: sema_check_decl, sema_check_stmt, sema_type_expr (returns the cm_type of an expr + inserts CM_AST_IMPLICIT_CONV), sema_eval_iconst/sema_eval_const, sema_check_initializer. Provide a cm_sema.c skeleton with cm_sema_run walking the tree and dispatching to per-kind stubs (each stub COMPILES, returns ok / pending) so the skeleton links.

VERIFY: every new .c compiles -fsyntax-only clean under clang -std=c23 -pedantic-errors -Wall -Wextra -Isrc/support -Isrc/diag -Isrc/cpp -Isrc/parse -Isrc/sema. Quick self-test apint/apfloat with a scratch main (delete before returning).

Return JSON: files; verbatim signatures for cm_apint, cm_apfloat, cm_target_layout, the type-rule functions (promote/uac/compatible/composite/canonical), and the sema context + the internal sema_* hook prototypes the area agents must implement; notes on any cm_type/dump change. Be precise.`,
  { label: 'sema-seam', phase: 'SemaSeam', schema: {
    type: 'object', required: ['ok', 'files', 'apint_api', 'apfloat_api', 'layout_api', 'typerule_api', 'sema_hooks', 'dump_impact', 'notes'],
    properties: {
      ok: { type: 'boolean' },
      files: { type: 'array', items: { type: 'string' } },
      apint_api: { type: 'string' }, apfloat_api: { type: 'string' }, layout_api: { type: 'string' },
      typerule_api: { type: 'string' }, sema_hooks: { type: 'string', description: 'verbatim internal sema_* prototypes areas implement' },
      dump_impact: { type: 'string', description: 'any change to cm_type dump strings / M2 goldens, or "none"' },
      notes: { type: 'string' },
    },
  }})

if (!seam || !seam.ok) { log('SEMA SEAM FAILED — aborting M3.'); return { aborted: 'sema-seam', seam } }
log(`Sema seam done. dump_impact: ${seam.dump_impact}`)

const SHARED = `
The sema seam is done. USE THESE REAL APIs verbatim (do not invent names):
== cm_apint ==   ${seam.apint_api}
== cm_apfloat == ${seam.apfloat_api}
== cm_target_layout == ${seam.layout_api}
== type rules (promote/uac/compatible/composite/canonical) == ${seam.typerule_api}
== sema context + internal hooks (implement these exact prototypes) == ${seam.sema_hooks}
Seam files: ${JSON.stringify(seam.files)}
Each area agent FILLS its sema_* hook bodies in NEW src/sema/*.c files and keeps the skeleton compiling. Use the M0 diag engine for every diagnostic; attach fix-its where docs/03/§8.3 call for them.
`

// ---------------------------------------------------------------------------
phase('CheckAreas')

const AREAS = [
  { key: 'decl-linkage', prompt: `${COMMON}\n${SHARED}

PHASE 2 — AREA A: DECLARATIONS, scopes, linkage, tags, attributes semantics.
Implement sema_check_decl and the §8.1 machinery: redeclaration compatibility + composite type, linkage (external/internal/none) + storage duration, tentative definitions, tag completion (struct/union/enum) + member layout via cm_target_layout, enum constant value assignment (cm_apint, fixed-underlying-type C23), typedef redefinition rules, C23 'auto'/'constexpr' object declarations (auto type inference from initializer; constexpr object must have a constant initializer), _Static_assert, alignment specifiers, attribute SEMANTICS via a registry (applicability + a few real ones: deprecated->warning on use, noreturn, aligned/packed affecting layout, unused, fallthrough marker, unknown attribute -> -Wattributes warning not error). -std lineage gating of declaration features; -pedantic-errors for extensions. Bodies in src/sema/cm_sema_decl.c.
VERIFY -fsyntax-only clean. Return JSON {files, compile_ok, summary}.` },
  { key: 'expr-conv', prompt: `${COMMON}\n${SHARED}

PHASE 2 — AREA B: EXPRESSIONS — typing, constraints, implicit conversions (§8.2, §8.3, §8.4, §7.2 UAC).
Implement sema_type_expr: compute the canonical cm_type + value category (lvalue/rvalue) of every expression node; apply integer promotions + usual arithmetic conversions (cm_type_uac) INSERTING CM_AST_IMPLICIT_CONV nodes (lvalue-to-rvalue, array-to-pointer, function-to-pointer, arithmetic conversions, pointer conversions, null-pointer-constant, bool conversions); constraint-check every operator (arithmetic on arithmetic types, pointer arithmetic rules, comparison/equality incl pointer-null/void*, assignment compatibility + qualifier rules, &/* , member access ./-> on the right aggregate, [] , function-call arg/param matching incl prototype vs old-style + default-arg-promotions for varargs, _Generic selection by compatible type, sizeof/_Alignof, casts validity, comma, conditional ?: common type). Diagnose constraint violations with gcc/clang-parity wording and fix-its where natural (e.g. '&' suggestion, missing cast). Decimal-FP: typecheck but flag evaluation deferred (docs/13 §04-OQ2). Bodies in src/sema/cm_sema_expr.c.
VERIFY -fsyntax-only clean. Return JSON {files, compile_ok, summary}.` },
  { key: 'stmt-flow', prompt: `${COMMON}\n${SHARED}

PHASE 2 — AREA C: STATEMENTS + flow analysis (§8.8) + value-needing contexts.
Implement sema_check_stmt: typecheck controlling expressions (if/while/do/for scalar; switch integer + the case-label constant-eval + duplicate/range checks + enum coverage warning), return-type compatibility (+ conversion insertion) incl 'return;' in non-void / value in void, goto/label resolution + computed-goto, break/continue context, declaration statements, GNU statement-expression typing (value of last expr), labels/case scoping. Flow analysis: uninitialized-use (best-effort, -Wmaybe-uninitialized style), missing-return on a value-returning path, unreachable-code warning, [[fallthrough]] correctness in switch, [[noreturn]] respect. These are WARNINGS (flow) vs ERRORS (constraints) — classify correctly; do not weaponize UB (brief §UB policy). Bodies in src/sema/cm_sema_stmt.c.
VERIFY -fsyntax-only clean. Return JSON {files, compile_ok, summary}.` },
  { key: 'const-init', prompt: `${COMMON}\n${SHARED}

PHASE 2 — AREA D: CONSTANT-EXPRESSION evaluator (§8.5), C23 constexpr (§8.6), INITIALIZER semantics (§8.7).
Implement sema_eval_iconst/sema_eval_const: fold integer constant expressions with cm_apint (width/sign-tracked, overflow detection -> error in required-ICE contexts like case/array-size/_Alignas/static_assert/_BitInt-width/#if-already-handled, else non-constant), float constants with cm_apfloat; arithmetic-constant-expression vs integer-constant-expression vs address-constant distinctions; sizeof/_Alignof/_Generic in constant contexts; constexpr (C23 §8.6): a constexpr object/initializer must be a constant of compatible type with no narrowing, evaluated and stored. INITIALIZER semantics (§8.7): scalar vs aggregate, brace nesting + flattening, designated-initializer resolution (.field/[idx]/[lo...hi]), excess-initializer + missing (zero-init) handling, string-literal-initializes-char-array, compound-literal typing, static-storage requires constant initializers. Bodies in src/sema/cm_sema_const.c and cm_sema_init.c.
VERIFY -fsyntax-only clean. Return JSON {files, compile_ok, summary}.` },
]

const areas = await pipeline(
  AREAS,
  p => agent(p.prompt, { label: `impl:${p.key}`, phase: 'CheckAreas', schema: {
    type: 'object', required: ['files', 'compile_ok', 'summary'],
    properties: { files: { type: 'array', items: { type: 'string' } }, compile_ok: { type: 'boolean' }, summary: { type: 'string' } },
  }}).then(r => ({ ...r, key: p.key })),
)
log(`Check areas: ${areas.filter(Boolean).map(r => `${r.key}:${r.compile_ok?'ok':'FAIL'}`).join(' ')}`)

// ---------------------------------------------------------------------------
phase('Integrate')

const integrate = await agent(`${COMMON}\n${SHARED}

PHASE 3 — INTEGRATION: wire cm_sema_run into the frontend, build.c, and pass sema-conformance.
Areas delivered:
${areas.filter(Boolean).map(r => `- ${r.key}: ${JSON.stringify(r.files)} compile_ok=${r.compile_ok}\n  ${r.summary}`).join('\n')}

Steps:
1. Make cm_sema_run drive all four areas in the right order over the AST (decls/tags first for forward refs as the standard scoping requires; then bodies: stmts/exprs/const/init), filling types + inserting CM_AST_IMPLICIT_CONV + emitting diagnostics. Resolve all cross-area seam errors (signatures, shared helpers, duplicate symbols). Keep -std=c23 -pedantic-errors -Wall -Wextra clean.
2. Wire it into the tool: add a sema pass to cmparse_main (or a new out/cmcc front driver) so '-fsyntax-only' runs cpp->7a->parse->SEMA and reports pass/fail with diagnostics, and '--dump-ast' now shows FILLED types + inserted conversions. Choose: extend cmparse (simplest) OR introduce out/cmcc (the real frontend driver name). Prefer introducing out/cmcc as the proper frontend (-fsyntax-only, -std=, -I, -D, -pedantic-errors, --dump-ast) while keeping out/cmparse for the M2 parse-only goldens. Whichever you pick, KEEP parse-conformance 20/20 and cpp-torture 20/20 green (no regression).
3. If the seam changed any cm_type dump string, update ONLY the affected M2 parse goldens minimally and note it. The M2 parse-conformance tool path should still pass (parse-only, no sema) — if --dump-ast now always runs sema, add a parse-only flag so M2 goldens stay meaningful, OR re-bless them with filled types and note it.
4. Edit build.c: add src/support/cm_apint.c, cm_apfloat.c, src/sema/*.c nodes (-Isrc/sema), the frontend tool link, and a sema-conformance test node. Follow the existing node-table pattern.
5. Create tests/sema/ a sema-conformance suite (docs/12 M3 gate): a must-ACCEPT corpus (well-formed C23+GNU: UAC across mixed arithmetic, pointer arithmetic, _Generic selection, constexpr/auto, _BitInt arithmetic, designated/compound initializers, attribute semantics, full std lineage features) that must type-check with ZERO errors; a must-REJECT corpus (one well-defined constraint violation each: type mismatch, assignment to const, incompatible pointer, bad implicit conversion, duplicate case, non-constant case/array-size, redeclaration conflict, missing-return where required, narrowing constexpr init, etc.) each checked for the RIGHT diagnostic (match a substring/code) AND, where applicable, the expected fix-it. Plus -std gating cases (a C23 feature rejected under -std=c11; a GNU feature flagged under -pedantic-errors). Double-run for determinism. Harness compares diagnostics (stderr) against goldens byte-stably.

Do real edits until: ./build builds clean (zero warnings); sema-conformance passes (accept set 0 errors, reject set correct diagnostics+fix-its, std-gating correct); diagnostics byte-identical across a double run; cpp-torture + parse-conformance still green; second ./build up-to-date. Don't disable warnings or skip cases.
Return JSON final state.`,
  { label: 'integrate', phase: 'Integrate', schema: {
    type: 'object', required: ['builds', 'sema_conformance_pass', 'no_regression', 'determinism_pass', 'incremental_ok', 'remaining_issues', 'summary'],
    properties: {
      builds: { type: 'boolean' }, sema_conformance_pass: { type: 'boolean' },
      no_regression: { type: 'boolean', description: 'cpp-torture + parse-conformance still green' },
      determinism_pass: { type: 'boolean' }, incremental_ok: { type: 'boolean' },
      remaining_issues: { type: 'array', items: { type: 'string' } }, summary: { type: 'string' },
    },
  }})

// ---------------------------------------------------------------------------
phase('Review')

const review = await agent(`${COMMON}\n${SHARED}

PHASE 4 — ADVERSARIAL REVIEW of M3. Read src/sema/ + src/support/cm_apint,cm_apfloat and build/run probes. Find real sema bugs.
Integration report: ${JSON.stringify(integrate)}

Priority checks (where C sema breaks):
1. Usual arithmetic conversions: signed/unsigned same rank -> unsigned; rank ordering; the classic 'unsigned int + int' = unsigned; long vs unsigned int on LP64; _Bool/char/short promote to int; float+double=double; _BitInt rules per C23. Verify CM_AST_IMPLICIT_CONV inserted at the right places (dump and confirm).
2. Constraint REJECTS fire correctly AND ACCEPTS don't over-reject: assignment to const, incompatible-pointer-assignment (warning vs error parity with gcc), passing wrong arg type, returning wrong type, calling a non-function, member of non-struct, duplicate case, non-constant array size, narrowing in constexpr. Each must point at the right loc with sane wording; fix-its (where claimed) must be APPLICABLE (the suggested edit actually compiles).
3. Constant evaluation: cm_apint width/overflow correct (INT_MAX+1 in a case label = error; (1<<31) on int; large _BitInt arithmetic; division by zero in ICE context = error not crash); cm_apfloat parse is OWN not host strtod (grep for strtod/atof/scanf/%g/%lf in src/sema + src/support/cm_apfloat.c — there must be NONE reaching values).
4. constexpr / auto (C23): auto infers from initializer; constexpr requires constant + no narrowing + correct type; constexpr in nested/aggregate.
5. -std lineage + -pedantic-errors: a C23-only feature errors under -std=c11; a GNU extension warns under -pedantic-errors and is accepted under -std=gnuXX. Spot-check a few.
6. Determinism: type canonicalization deterministic (same type text -> same canonical pointer -> identical dump across runs); diagnostics + dump byte-identical across a double run (re-run yourself); no host qsort/strcoll/time/printf(%g) reaching output; symbol/tag tables not hash-iterated into diagnostics order.
7. UB posture: UB is CLASSIFIED not weaponized (brief §UB policy) — strict-aliasing is a tagged assumption (§8.9), NOT a hard error here; signed-overflow in non-constant context is not rejected. Confirm M3 didn't start deleting code or hard-erroring on runtime UB.
8. No regression: cpp-torture 20/20 + parse-conformance still green; warning-clean -std=c23 -pedantic-errors -Wall -Wextra; no global mutable / static state-carrying locals; every checked node keeps cm_srcrange and gets a non-null type (or a deliberate error type).

For each finding: file:line, severity, fix. Fix blockers/majors yourself and re-verify build + sema-conformance + no-regression. Report fixed vs remaining.
Return JSON.`,
  { label: 'review', phase: 'Review', schema: {
    type: 'object', required: ['verdict', 'findings', 'fixed', 'still_builds', 'conformance_still_passes', 'summary'],
    properties: {
      verdict: { type: 'string', enum: ['clean', 'fixed-all-blockers', 'blockers-remain'] },
      findings: { type: 'array', items: { type: 'object', properties: {
        file: { type: 'string' }, severity: { type: 'string' }, issue: { type: 'string' }, status: { type: 'string' } } } },
      fixed: { type: 'array', items: { type: 'string' } },
      still_builds: { type: 'boolean' }, conformance_still_passes: { type: 'boolean' }, summary: { type: 'string' },
    },
  }})

return {
  sema_seam: { ok: seam.ok, files: seam.files, dump_impact: seam.dump_impact },
  areas: areas.filter(Boolean).map(r => ({ key: r.key, compile_ok: r.compile_ok, files: r.files })),
  integrate, review,
}
