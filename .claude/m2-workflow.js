export const meta = {
  name: 'cm-m2-parser-ast',
  description: 'Implement M2: full C23+GNU lex->parse to a typed-but-not-sema AST + parse-conformance, per docs/04 §6,§9',
  phases: [
    { title: 'AstSeam', detail: 'cm_token (phase 7a) + cm_ast node model + parser skeleton + scope/typedef table — the shared seam' },
    { title: 'ParseAreas', detail: 'declarations/declarators, statements+Pratt expressions, initializers/_Generic/attributes — parallel' },
    { title: 'Integrate', detail: '--dump-ast driver, wire build.c, run parse-conformance + recovery + determinism' },
    { title: 'Review', detail: 'adversarial: typedef-name ambiguity, declarator chains, attribute placement, recovery non-cascade' },
  ],
}

const ROOT = '/Users/forrest/c'

const COMMON = `
You are implementing M2 of the **cm** C toolchain in pure C23. Working dir: ${ROOT}.
Authoritative spec: docs/04-frontend.md §6 (parser), §7 (type system — STRUCTURAL needs only for M2), §9 (the AST contract); docs/03 (diagnostics + AST dump); docs/13-resolutions.md (locked rulings: K&R only under <=gnu17 §04-OQ6, multichar/char-signedness owned by 07 §04-OQ5, __GNUC__=13).

IMPORTANT SCOPE FENCE — M2 is PARSE-ONLY:
- M2 produces a "typed-BUT-NOT-YET-SEMA'd AST" (docs/12 M2 gate). You parse the FULL C23 + GNU grammar into an AST with structural type representations (declarator chains resolved to cm_type shapes), with EXCELLENT error recovery.
- You do NOT do semantic analysis: no constraint checking, no usual-arithmetic-conversions, no constexpr evaluation, no overload/compatibility verdicts, no "undeclared identifier" errors. That is M3. docs/04 §9 describes the FINAL (post-M3) fully-typed AST; for M2, expression nodes may have a null/pending cm_type to be filled by sema. Parse correctly; defer meaning.
- The ONE semantic-ish thing you MUST do at parse time is the typedef-name disambiguation (§6.2): maintain a lexical scope symbol table that records which identifiers are typedef-names, so the parser can resolve the declaration-vs-expression ambiguity. This is syntactic necessity, not sema.

M0 + M1 ARE DONE AND COMMITTED — build on them, do not reimplement.
- M0 (src/support/, src/diag/): cm_status.h, cm_arena.h, cm_vector.h, cm_hashmap.h, cm_interner.h (cm_strid), cm_sort.h, cm_bytesink.h, cm_textout.h, cm_io.h, cm_platform.h; cm_loc.h, cm_source.h (+ cm_srcmgr_set_macro_resolver), cm_diag.h, cm_diag_engine.h, cm_diag_render.h.
- M1 (src/cpp/): cm_pptok.h (cm_pptok / cm_pptok_kind — the pp-token), cm_lex.h (cm_lex_create/cm_lex_next), cm_macro.h, cm_directive.h, cm_include.h, cm_ppout.h, cmcpp_main.c. The preprocessor produces a stream of pp-tokens; M2 phase-7a converts pp-tokens to cm_tokens.
- build.c is the declarative-C-graph build tool: ./build builds out/libcm_support.a, out/cmcpp, runs cpp-torture. Node arrays follow the SUP_*_in/out / CPP_*_in/out pattern; extend it the same way.

HARD RULES: pure C23, clang -std=c23 -pedantic-errors -Wall -Wextra ZERO warnings. cm_*/CM_*. No global mutable state, no static non-const state-carrying locals. [[nodiscard]]+cm_status+CM_TRY. DETERMINISM (docs/02 §7, docs/13 §00-OQ4): AST node ids stable & arena-owned; --dump-ast byte-stable; no host printf(%g/%f)/qsort/strcoll/time reaching output; symbol tables sorted/stable, never hash-order-iterated into output. All diagnostics via the M0 engine; every AST node carries a cm_srcrange.

New code lives under src/parse/ (parser+AST) and src/parse/cm_type*.{h,c} for the structural type model. Write real, compiling, warning-clean C23.
`

// ---------------------------------------------------------------------------
phase('AstSeam')

const seam = await agent(`${COMMON}

PHASE 1 — THE AST SEAM (you run alone; the parser areas + dump + driver all build on this).

Read: docs/04 §6.1 (phase-7a token conversion + the cm_token type: one enum value per keyword/punctuator/literal-class, cm_strid for idents, parsed literal values), §6.2 (the scope symbol table for typedef-name disambiguation), §9 (the AST node model — arena-owned, stable node ids, every node a cm_srcrange; for M2 the cm_type pointer may be pending), §7.1 intro (the structural cm_type shape: base/qualifiers/pointer/array/function/struct-union-enum/typedef-ref/_BitInt — enough to REPRESENT what the declarator grammar yields; sema fills/checks later).

Produce:
1. src/parse/cm_token.h / cm_token.c — phase 7a: cm_token_kind enum (uint16_t: keywords gated by -std/gnu, punctuators, literal classes), cm_token struct (kind, cm_strid ident, parsed literal value union + suffix flags, cm_srcrange, flags). A converter that pulls pp-tokens (cm_pptok via the M1 macro/directive pipeline or cm_lex for a raw stream) and yields cm_tokens: keyword recognition, pp-number -> typed integer/float literal with C23 forms (binary, digit separators, suffixes, hex float), char/string literal value decoding (escapes, prefixes, UTF-8/16/32), and concatenation of adjacent string literals (phase 6 — if not already done by cmcpp, do it here at 7a).
2. src/parse/cm_type.h / cm_type.c — the STRUCTURAL type model: cm_type + cm_type_kind (void, bool, the integer/float zoo incl _BitInt(N), pointer, array [sized/unsized/VLA-expr], function (params+variadic), struct/union/enum (tag + member list, possibly incomplete), typedef-name reference, atomic/qualified wrappers, typeof). Interning/canonicalization can be minimal for M2 (sema canonicalizes); just represent faithfully. Arena-owned.
3. src/parse/cm_ast.h / cm_ast.c — cm_ast_kind enum (uint16_t: translation-unit, the declaration nodes, declarator nodes if you keep them, the statement nodes, the expression nodes — full C23+GNU set incl stmt-expr, compound-literal, _Generic, generic-assoc, designated-initializer, label-addr/computed-goto, attribute nodes), the cm_ast_node struct (kind, cm_srcrange, stable uint32 node id, a pending cm_type*, and a compact child representation — arena-allocated child arrays, NOT a hashmap). Node constructors that assign deterministic monotonic ids. A cm_ast_arena/context.
4. src/parse/cm_scope.h / cm_scope.c — the lexical scope stack + symbol table for §6.2: push/pop scope, declare(name, is_typedef), and is_typedef_name(name) lookup walking outward. Sorted/stable; never hash-iterated into output.
5. src/parse/cm_parser.h — the parser context type + the public API sketch (cm_parse_translation_unit(...) -> AST + cm_status) and INTERNAL declarations the area-agents will implement (parse_declaration, parse_statement, parse_expr, parse_initializer, parse_generic, parse_attributes, parse_declarator). Provide cm_parser.c with the parser-context create/destroy, token cursor (peek/advance/expect with recovery hook), and a stub body for each area entry that the next phase fills — each stub must COMPILE (return a placeholder error node or CM_ERR_UNSUPPORTED) so the skeleton links.

VERIFY: every new .c compiles -fsyntax-only clean under clang -std=c23 -pedantic-errors -Wall -Wextra -Isrc/support -Isrc/diag -Isrc/cpp -Isrc/parse. Fix until clean.

Return JSON: files, the verbatim cm_token struct+kind, cm_ast_node struct+kind enum (or its scheme), cm_type scheme, the cm_parser internal entry-point signatures (so area agents implement the exact prototypes), and the scope API. Be precise — area agents depend on these names.`,
  { label: 'ast-seam', phase: 'AstSeam', schema: {
    type: 'object', required: ['ok', 'files', 'token_def', 'ast_def', 'type_def', 'parser_entrypoints', 'scope_api', 'notes'],
    properties: {
      ok: { type: 'boolean' },
      files: { type: 'array', items: { type: 'string' } },
      token_def: { type: 'string' }, ast_def: { type: 'string' }, type_def: { type: 'string' },
      parser_entrypoints: { type: 'string', description: 'verbatim internal parse_* prototypes the area agents must implement' },
      scope_api: { type: 'string' }, notes: { type: 'string' },
    },
  }})

if (!seam || !seam.ok) { log('AST SEAM FAILED — aborting M2.'); return { aborted: 'ast-seam', seam } }
log('AST seam done. Area agents implement against the real cm_token/cm_ast/cm_type/parser entrypoints.')

const SHARED = `
The AST seam is done. USE THESE REAL DEFINITIONS verbatim (do not invent names):
== cm_token ==        ${seam.token_def}
== cm_ast ==          ${seam.ast_def}
== cm_type ==         ${seam.type_def}
== parser entrypoints (implement these exact prototypes) == ${seam.parser_entrypoints}
== scope API ==       ${seam.scope_api}
Seam files: ${JSON.stringify(seam.files)}
Each area agent FILLS the stub bodies for its entrypoints in NEW .c files (or the designated stub file) and must keep the skeleton compiling. Coordinate via the headers above; do not redefine seam types.
`

// ---------------------------------------------------------------------------
phase('ParseAreas')

const AREAS = [
  { key: 'declarations', prompt: `${COMMON}\n${SHARED}

PHASE 2 — AREA A: DECLARATIONS + the full DECLARATOR grammar (§6.3) + the typedef-name disambiguation use (§6.2).
Implement parse_declaration and parse_declarator (and the declaration-specifiers parser, init-declarator-list, the declarator-chain -> cm_type algorithm, abstract declarators for casts/sizeof/params/_Generic, struct/union/enum specifiers with member lists + bit-fields, enum with C23 fixed underlying type, storage-class/function-specifiers/alignment-specifier, _BitInt(N), typeof/typeof_unqual, atomic type specifier, C23 auto/constexpr at the declaration level SYNTACTICALLY). Register typedef names into the scope table as declarations are parsed so subsequent parsing disambiguates. K&R param lists only under <=gnu17 (docs/13 §04-OQ6) else error. Put bodies in src/parse/cm_parse_decl.c.
VERIFY -fsyntax-only clean. Return JSON {files, compile_ok, summary}.` },
  { key: 'stmt-expr', prompt: `${COMMON}\n${SHARED}

PHASE 2 — AREA B: STATEMENTS (§6.7) + the Pratt EXPRESSION parser (§6.8).
Implement parse_statement (compound/if/switch+case+case-RANGES(gnu)/while/do/for/goto+computed-goto(gnu)/continue/break/return/labeled/expression/null/declaration-stmt, C23 [[attr]] on statements, GNU statement-expression ({...}) as a primary expression) and parse_expr as a precedence-climbing Pratt parser over all ~16 C precedence levels (comma, assignment + compound-assign, ?:, ||, &&, bitwise, equality, relational, shift, additive, multiplicative, cast, unary (incl sizeof/_Alignof/&&label address-of-label gnu/++/--/unary ops), postfix (call, [], ., ->, ++/--, compound literal), primary (ident, literals, parenthesized, _Generic, stmt-expr, generic-selection)). Build cm_ast nodes with correct cm_srcrange spans. Put bodies in src/parse/cm_parse_stmt.c and cm_parse_expr.c.
VERIFY -fsyntax-only clean. Return JSON {files, compile_ok, summary}.` },
  { key: 'init-generic-attr', prompt: `${COMMON}\n${SHARED}

PHASE 2 — AREA C: INITIALIZERS (§6.4) + _Generic (§6.5) + ATTRIBUTES (§6.6).
Implement parse_initializer (scalar, brace-enclosed nested, designated initializers .field/[index]/[lo...hi] gnu range, compound literals (type){...}), parse_generic (_Generic(expr, type: expr, default: expr) building generic-assoc nodes — NO compatibility resolution, that's sema), and parse_attributes unifying BOTH [[ns::name(args)]] (C23) and __attribute__((name(args))) (gnu) into one internal attribute list: balance brackets, store the raw arg token slice WITHOUT deep interpretation, record the attribute (namespace,name,arg-token-range) on the node. Collect attributes wherever the grammar permits (declarations, declarators, types, statements, labels). Provide an attribute-registry stub (name -> applicability) but do not enforce semantics. Put bodies in src/parse/cm_parse_init.c, cm_parse_generic.c, cm_parse_attr.c.
VERIFY -fsyntax-only clean. Return JSON {files, compile_ok, summary}.` },
]

const areas = await pipeline(
  AREAS,
  p => agent(p.prompt, { label: `impl:${p.key}`, phase: 'ParseAreas', schema: {
    type: 'object', required: ['files', 'compile_ok', 'summary'],
    properties: { files: { type: 'array', items: { type: 'string' } }, compile_ok: { type: 'boolean' }, summary: { type: 'string' } },
  }}).then(r => ({ ...r, key: p.key })),
)
log(`Parse areas: ${areas.filter(Boolean).map(r => `${r.key}:${r.compile_ok?'ok':'FAIL'}`).join(' ')}`)

// ---------------------------------------------------------------------------
phase('Integrate')

const integrate = await agent(`${COMMON}\n${SHARED}

PHASE 3 — INTEGRATION: error recovery, --dump-ast, build.c wiring, parse-conformance.
Areas delivered:
${areas.filter(Boolean).map(r => `- ${r.key}: ${JSON.stringify(r.files)} compile_ok=${r.compile_ok}\n  ${r.summary}`).join('\n')}

Steps:
1. Implement §6.9 ERROR RECOVERY in the parser: bounded, non-cascading diagnostics — synchronize at statement/declaration boundaries (skip-to ; or }), insert error/placeholder AST nodes, suppress duplicate cascade errors, cap error count. Recovery quality is an explicit M2 gate item.
2. Implement the AST dumper (docs/03 §7 + §9): a --dump-ast mode producing a byte-STABLE textual tree (node kind, src range, key attrs, children indented). Deterministic: stable node order, no addresses, no host formatting. Put in src/parse/cm_ast_dump.c.
3. Add a frontend driver entry: extend cmcpp_main into (or add) a 'cmcc' front-driver OR add a --dump-ast / --fsyntax-only path that runs cmcpp -> phase7a -> parser -> dump. Simplest: src/parse/cmparse_main.c building an out/cmparse tool (cpp+lex+parse+dump) for the conformance harness; you may instead fold into a cmcc stub. Pick one, keep it clean.
4. Edit build.c: add src/parse/*.c nodes (-Isrc/parse), the parser tool binary node (links libcm_support.a + cpp objects + parse objects), and a parse-conformance test node. Follow the existing node-table pattern exactly.
5. Create tests/parse/ a parse-conformance suite (docs/12 M2 gate): must-ACCEPT cases covering full C23 + GNU syntax (declarator combinatorics incl function-returning-pointer-to-array, typedef-name disambiguation pairs like 'T*a;' where T is/ isn't a typedef, _Generic, stmt-expr, computed goto, case ranges, __attribute__ and [[attrs]] placements, designated initializers, compound literals, _BitInt, typeof, nested functions(gnu), K&R under gnu17) each checked by byte-stable --dump-ast goldens; and must-REJECT cases (syntax errors) checked for bounded non-cascading diagnostics. Double-run for determinism. A determinism check on the dump-ast output.

Do real edits until: ./build builds the parser tool clean (zero warnings); parse-conformance passes (accept set dumps match goldens, reject set produces bounded diagnostics); --dump-ast is byte-identical across a double run; second ./build reports up-to-date. Don't disable warnings or skip cases.
Return JSON final state.`,
  { label: 'integrate', phase: 'Integrate', schema: {
    type: 'object', required: ['builds', 'conformance_pass', 'determinism_pass', 'incremental_ok', 'remaining_issues', 'summary'],
    properties: {
      builds: { type: 'boolean' }, conformance_pass: { type: 'boolean' }, determinism_pass: { type: 'boolean' },
      incremental_ok: { type: 'boolean' }, remaining_issues: { type: 'array', items: { type: 'string' } }, summary: { type: 'string' },
    },
  }})

// ---------------------------------------------------------------------------
phase('Review')

const review = await agent(`${COMMON}\n${SHARED}

PHASE 4 — ADVERSARIAL REVIEW of M2. Read src/parse/ and build/run probes. Find real parser bugs.
Integration report: ${JSON.stringify(integrate)}

Priority checks (where C parsers break):
1. typedef-name disambiguation (§6.2): 'T * x;' parses as declaration when T is a typedef, as multiplication-expression-statement when it isn't; scope shadowing (a typedef name re-declared as a variable in an inner scope, then used); 'T(x);' ambiguity; a typedef used before vs after its declaration.
2. Declarator chains: pointer-to-function, function-returning-pointer, array-of-pointers, 'int (*p)[3]', 'int (*fp)(int)', 'char *(*(*x)(void))[10]' — the dump must reflect correct nesting. Abstract declarators in casts/sizeof.
3. Attributes: [[a]][[b]] vs [[a, b]]; __attribute__((x)) before/after declarator; attribute on a statement/label; unknown attribute's args are token-balanced not interpreted; misplaced attribute = bounded diagnostic.
4. Error recovery (§6.9): a syntax error mid-declaration produces ONE diagnostic and resync, not a cascade; a missing ';' doesn't derail the rest of the file; error count is bounded. Verify a deliberately broken file gives a small, sane diagnostic set.
5. Determinism: --dump-ast byte-identical across two runs (re-run yourself); node ids stable & monotonic; NO host printf(%g/%f)/qsort/strcoll/time reaching dump output; symbol tables not hash-iterated into output.
6. SCOPE FENCE respected: no sema leaking into M2 (no usual-arithmetic, no undeclared-identifier errors, no constexpr eval) — those are M3. Expression nodes may have pending types. (If sema crept in, flag it — but do not REMOVE correct parsing; just ensure M2 doesn't reject well-formed code for semantic reasons.)
7. Pratt precedence/associativity correct (a = b = c right-assoc; a?b:c; a,b,c; unary vs postfix binding); ranges/spans (cm_srcrange) on nodes correct for caret quality.
8. Warning-clean -std=c23 -pedantic-errors -Wall -Wextra; no global mutable / static state-carrying locals; every node has a cm_srcrange.

For each finding: file:line, severity, fix. Fix blockers/majors yourself and re-verify build + parse-conformance still pass. Report fixed vs remaining.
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
  ast_seam: { ok: seam.ok, files: seam.files },
  areas: areas.filter(Boolean).map(r => ({ key: r.key, compile_ok: r.compile_ok, files: r.files })),
  integrate, review,
}
