export const meta = {
  name: 'cm-m1-preprocessor',
  description: 'Implement M1: cmcpp preprocessor (translation phases 1-6) + cpp-torture suite, per docs/04 §4-5',
  phases: [
    { title: 'TokenLayer', detail: 'pp-token type + lexer (phases 1-3) — the shared seam everyone consumes' },
    { title: 'Engine', detail: 'macro expansion, directives/conditionals, #include/#embed search — parallel, compile-verified' },
    { title: 'Integrate', detail: 'cmcpp driver (-E/-dM/-dD), wire build.c, run cpp-torture + determinism' },
    { title: 'Review', detail: 'adversarial: __VA_OPT__/##/hide-set corners, expansion-stack diagnostics, determinism' },
  ],
}

const ROOT = '/Users/forrest/c'

const COMMON = `
You are implementing M1 of the **cm** C toolchain in pure C23. Working dir: ${ROOT}.
The authoritative spec is docs/04-frontend.md §3-5 (cmcpp + lexer), docs/03 (diagnostics + macro-expansion stacks), docs/13-resolutions.md (locked rulings: __GNUC__=13, UTF-8-only source §04-OQ3, #embed snapshot §03-OQ2, #assert recognize+warn §04-OQ4). READ the cited sections before writing code; the docs are the contract.

M0 IS DONE AND COMMITTED — build on it, do not reimplement it. Available under src/support/ and src/diag/ (all have headers):
  cm_status.h (canonical cm_status: CM_OK..CM_ERR_INTERNAL; CM_TRY macro), cm_arena.h, cm_vector.h, cm_hashmap.h, cm_interner.h (uint32 cm_strid), cm_sort.h, cm_bytesink.h, cm_textout.h (own int/float formatting), cm_io.h, cm_platform.h
  cm_loc.h (cm_loc/cm_range), cm_source.h (source manager), cm_diag.h (cm_diag record), cm_diag_engine.h, cm_diag_render.h
The build tool is build.c (declarative C graph; SUP_*_in/out arrays → out/*.o → out/libcm_support.a). Build with: ./build  (or clang -std=c23 -pedantic-errors -Wall -Wextra build.c -o build first).

HARD RULES:
- Pure C23, compiled clang -std=c23 -pedantic-errors -Wall -Wextra, ZERO warnings.
- Public symbols cm_*, macros CM_*. No global mutable state, no static non-const state-carrying locals.
- Functions that can fail are [[nodiscard]] and return cm_status; out-data via pointer params; use CM_TRY.
- DETERMINISM (docs/02 §7, docs/13 §00-OQ4): never host printf(%g/%f)/qsort/strcoll/time for anything reaching output. Macro tables, dumped output, diagnostics must be byte-stable. Stable sort by name. Locations are byte columns.
- All diagnostics go through the M0 diag engine; macro-expansion provenance uses the source manager's macro-step API (docs/03 §3.2) so caret traces render "in expansion of macro FOO" deterministically.
- Source is UTF-8 only (docs/13 §04-OQ3); -finput-charset accepts utf-8 else errors.

New code lives under src/cpp/. Write real, compiling, warning-clean C23. No stubs that don't compile.
`

// ---------------------------------------------------------------------------
phase('TokenLayer')

const tok = await agent(`${COMMON}

PHASE 1 — TOKEN LAYER (you run alone; the macro engine + directive layer + driver all consume your pp-token type and lexer). Get the seam right.

Read: docs/04 §4.1-4.4 (source manager interface, phase 1 charset/trigraphs, phase 2 line splicing, phase 3 handoff), §5.1-5.5 (pp-token kinds, identifiers/UCNs/C23 keywords, numeric/char/string literals incl C23 binary literals + digit separators, punctuators incl digraphs, the lexer API: cm_pptok / cm_lexer / cm_lex_next).

Produce under src/cpp/:
- cm_pptok.h : the cm_pptok_kind enum (uint8_t) + the cm_pptok struct (kind, source range as cm_range, leading-whitespace + start-of-line flags needed to reconstruct -E text faithfully, the spelling/text handle — interned cm_strid or range into source). Include any flags §4.4 says are needed to reconstruct text and evaluate ##/#.
- cm_lex.h / cm_lex.c : phases 1-3. Trigraphs (§4.2; gated, off by default per C23 but recognizable), line splicing (§4.3 backslash-newline), then phase-3 pp-token formation: identifiers (+UCN \\u \\U), pp-numbers (the liberal pp-number grammar — NOT validated as a real constant yet, incl binary 0b, digit separators ', hex floats), char/string literals with all prefixes (u8 u U L, raw not in C), punctuators + digraphs (%: %:%: <: :> <% %>). Whitespace and comments (/* */ and //) become whitespace separators (track for -E). Newline is significant (directives need it). Convert byte offsets to cm_loc/cm_range at token creation (§4.4).

The lexer must be reusable both for preprocessing and (later, M2) for phase-7 tokenization — keep it free of macro/directive logic. Diagnostics (bad UCN, unterminated string/comment, stray byte) via the M0 diag engine.

VERIFY: clang -std=c23 -pedantic-errors -Wall -Wextra -fsyntax-only -Isrc/support -Isrc/diag -Isrc/cpp src/cpp/cm_lex.c — fix until clean. Then write a tiny scratch main if helpful to sanity-lex a sample (delete it before returning).

Return JSON: files created, the exact cm_pptok struct definition (so downstream agents use the real field names), the cm_lexer API signatures, compile status.`,
  { label: 'token-layer', phase: 'TokenLayer', schema: {
    type: 'object',
    required: ['ok', 'files', 'pptok_struct', 'lexer_api', 'notes'],
    properties: {
      ok: { type: 'boolean' },
      files: { type: 'array', items: { type: 'string' } },
      pptok_struct: { type: 'string', description: 'verbatim cm_pptok + cm_pptok_kind definitions' },
      lexer_api: { type: 'string', description: 'verbatim cm_lexer create/next/destroy signatures' },
      notes: { type: 'string' },
    },
  }})

if (!tok || !tok.ok) { log('TOKEN LAYER FAILED — aborting M1.'); return { aborted: 'token-layer', tok } }
log('Token layer done. Downstream agents will consume the real cm_pptok/cm_lexer API.')

const SHARED = `
The token layer is done. USE THESE REAL DEFINITIONS (do not invent field names):
cm_pptok / cm_pptok_kind:
${tok.pptok_struct}
lexer API:
${tok.lexer_api}
Token-layer files: ${JSON.stringify(tok.files)}
`

// ---------------------------------------------------------------------------
phase('Engine')

const PARTS = [
  { key: 'macro-engine', prompt: `${COMMON}\n${SHARED}

PHASE 2 — PART A: the MACRO ENGINE (phase 4 expansion). The hardest correctness surface in M1.

Read docs/04 §4.5 in full: §4.5.1 macro tables (cm_macro_kind {OBJECT,FUNCTION}, cm_macro struct; store with stable-by-name sort), §4.5.2 object vs function-like expansion (empty-arg rules, varargs), §4.5.3 argument prescan + # stringize (unexpanded arg, exact whitespace rules) + ## paste (left-to-right, paste validity = constraint error) + __VA_OPT__ (C23 full semantics incl interaction with ## and placemarkers) + GNU ,##__VA_ARGS__ comma-swallow, §4.5.4 hide sets / blue paint (each expanded token carries a hide set of macro ids; no infinite recursion), placemarkers.

Produce src/cpp/cm_macro.h / cm_macro.c:
- the macro table (define/undef, redefinition-compatibility check per the standard),
- object- and function-like expansion driven by a pp-token stream from the lexer/directive layer,
- #/##/__VA_OPT__/placemarker machinery, hide-set propagation,
- expansion provenance recorded via the source manager macro-step API (docs/03 §3.2) so diagnostics show the expansion chain.
Expose a clean API the directive layer calls to expand a token run, and to define/undef macros. Predefined macros (__STDC__, __STDC_VERSION__, __FILE__, __LINE__, __DATE__/__TIME__ honoring SOURCE_DATE_EPOCH, __GNUC__=13 per docs/13) — provide a registration hook; the actual -std-gated set can be populated by the driver.

VERIFY: -fsyntax-only clean. Return JSON: files, the expansion API signatures, compile status.`,
  },
  { key: 'directives', prompt: `${COMMON}\n${SHARED}

PHASE 2 — PART B: the DIRECTIVE DISPATCHER + CONDITIONAL EVALUATION (phase 4 control).

Read docs/04 §4.5 (dispatcher: directive fires on # / %: as first pp-token of a logical line; the directive set: #define #undef #include #include_next(gnu) #embed #if #ifdef #ifndef #elif #elifdef(C23) #elifndef(C23) #else #endif #line #error #warning #pragma; null directive; #ident/#sccs/#assert/#unassert gnu per docs/13 §04-OQ4 recognize+warn; unknown directive = error in strict, accepted under gnu), §4.7 conditional inclusion (the #if constant-expression evaluator: defined X/defined(X) handled BEFORE macro expansion; __has_include/__has_include_next/__has_attribute/__has_builtin/__has_feature evaluated; then macro-expand; then evaluate the integer constant expression with the full C operator precedence — ?: || && | ^ & == != < <= > >= << >> + - * / % unary + - ~ !, intmax/uintmax arithmetic, unknown identifiers → 0), §4.9 #pragma/_Pragma (operator form destringizes and re-injects), #line, #error/#warning.

Produce src/cpp/cm_directive.h / cm_directive.c and cm_ppexpr.h / cm_ppexpr.c (the #if expression evaluator). Call the macro engine (cm_macro.h — assume its API: it provides define/undef + expand-token-run; coordinate by including cm_macro.h) for expansion, and the include-search part (cm_include.h) for #include/#embed/__has_include resolution.

VERIFY: -fsyntax-only clean (include cm_macro.h, cm_include.h — they will exist). Return JSON: files, directive+ppexpr API signatures, compile status.`,
  },
  { key: 'include-embed', prompt: `${COMMON}\n${SHARED}

PHASE 2 — PART C: #include / #include_next / #embed SEARCH + the pp-token output buffer.

Read docs/04 §4.5 (#include "..." vs <...> search order, #include_next gnu semantics), §4.9 (#embed C23: search like #include, read bytes, emit as a comma-separated integer pp-token sequence with parameters limit()/prefix()/suffix()/if_empty(); honor docs/13 §03-OQ2 — full snapshot capability for repro but that's the driver's concern; here just resolve+read+emit tokens), §4.1 (source manager — push/pop include stack via the M0 cm_source manager).

Produce src/cpp/cm_include.h / cm_include.c:
- search-path model (quote dirs, angle dirs, system dirs; -I/-isystem; add a deterministic ordering),
- resolve a header name to a file (for #include) or test existence (for __has_include), pushing onto the source manager's include stack with correct cm_loc provenance,
- #embed: resolve + read bytes + produce the integer pp-token list honoring the C23 embed parameters, deterministically.
Also provide cm_ppout.h / cm_ppout.c: the buffer that accumulates output pp-tokens and reconstructs faithful -E text (respecting leading-whitespace/start-of-line flags from cm_pptok, inserting line markers # LINE "FILE" flags like gcc).

VERIFY: -fsyntax-only clean. Return JSON: files, include + ppout API signatures, compile status.`,
  },
]

const engine = await pipeline(
  PARTS,
  p => agent(p.prompt, { label: `impl:${p.key}`, phase: 'Engine', schema: {
    type: 'object', required: ['files', 'compile_ok', 'api', 'summary'],
    properties: {
      files: { type: 'array', items: { type: 'string' } },
      compile_ok: { type: 'boolean' },
      api: { type: 'string', description: 'key API signatures this part exposes' },
      summary: { type: 'string' },
    },
  }}).then(r => ({ ...r, key: p.key })),
)
log(`Engine parts: ${engine.filter(Boolean).map(r => `${r.key}:${r.compile_ok?'ok':'FAIL'}`).join(' ')}`)

// ---------------------------------------------------------------------------
phase('Integrate')

const integrate = await agent(`${COMMON}\n${SHARED}

PHASE 3 — INTEGRATION. Build the cmcpp driver, wire everything into build.c, and pass cpp-torture.

Engine parts delivered:
${engine.filter(Boolean).map(r => `- ${r.key}: ${JSON.stringify(r.files)} compile_ok=${r.compile_ok}\n  api: ${r.api}`).join('\n')}

Steps:
1. Write src/cpp/cmcpp_main.c — the standalone cmcpp driver: argv parsing for -E (default), -dM (dump macros), -dD, -D/-U (cmdline defines), -I/-isystem, -std= (gate C23/gnu/older — predefined macro set + feature gating), -finput-charset (utf-8 only, else error per docs/13), -o, -pedantic-errors (flag extensions: digraphs use, ,##__VA_ARGS__, #assert, etc.). It drives: source manager → lexer → directive dispatcher (which expands macros + resolves includes) → ppout text. Diagnostics through the M0 engine; on -dM print the macro table sorted by name.
2. Resolve ALL cross-part compile/link errors: the macro engine ↔ directive ↔ include ↔ ppout ↔ lexer seams (signatures, includes, duplicate symbols). Keep -std=c23 -pedantic-errors -Wall -Wextra clean.
3. Edit build.c: add the src/cpp/*.c nodes (→ out/*.o), an out/cmcpp binary node (links libcm_support.a + the cpp objects), and a cpp-torture test node. Follow the existing SUP_*_in/out array pattern and node-table style exactly.
4. Create tests/cpp/ a cpp-torture suite (per docs/12 M1 gate + docs/04 §4.10/§4.12): cases for __VA_OPT__, ## paste + placemarkers, # stringize, hide-set recursion (FOO expands to FOO), object+function-like, empty args, ,##__VA_ARGS__, #if/#ifdef/#elifdef/defined-before-expansion, __has_include, #embed, _Pragma, #line, #error/#warning (must-reject), digit separators + binary literals at token level, predefined macros per -std. Each case: a .c input + expected -E (or expected diagnostic). Make the harness diff actual vs expected and assert byte-stable. Run cmcpp twice on the suite and assert byte-identical (determinism).

Do real edits until: ./build builds out/cmcpp clean; the cpp-torture suite passes; determinism double-run is byte-identical; a second ./build reports up-to-date. Do not disable warnings or skip cases.

Return JSON final state.`,
  { label: 'integrate', phase: 'Integrate', schema: {
    type: 'object', required: ['builds', 'torture_pass', 'determinism_pass', 'incremental_ok', 'remaining_issues', 'summary'],
    properties: {
      builds: { type: 'boolean' }, torture_pass: { type: 'boolean' },
      determinism_pass: { type: 'boolean' }, incremental_ok: { type: 'boolean' },
      remaining_issues: { type: 'array', items: { type: 'string' } }, summary: { type: 'string' },
    },
  }})

// ---------------------------------------------------------------------------
phase('Review')

const review = await agent(`${COMMON}\n${SHARED}

PHASE 4 — ADVERSARIAL REVIEW of M1. Be skeptical; find real preprocessor bugs by READING src/cpp/ and building/running.

Integration report: ${JSON.stringify(integrate)}

Priority checks (these are where preprocessors break):
1. __VA_OPT__: present-but-expands-to-nothing case; interaction with ## on both sides; nested __VA_OPT__.
2. ## paste: left-to-right, placemarker from empty arg, paste producing invalid token = constraint error (not silent), paste of two placemarkers.
3. # stringize: uses UNEXPANDED arg, correct escaping of " and \\ inside string/char literals in the arg, exact internal whitespace collapse.
4. Hide sets: self-referential macro (#define F F) terminates; mutually recursive macros; rescanning after expansion picks up newly-formed invocations correctly without re-expanding painted tokens.
5. Conditionals: 'defined' evaluated BEFORE macro expansion; unknown identifier → 0; division by zero in #if = error; __has_include actually probes the search path.
6. Determinism: -dM macro dump sorted by name; -E line markers stable; NO host printf(%g)/qsort/strcoll/time anywhere reaching output; run cmcpp twice on the torture corpus → byte-identical (re-run yourself).
7. Diagnostics: macro-expansion stack actually renders "in expansion of FOO" via the source-manager macro-step API; locations are byte columns; must-reject cases produce correct diagnostics.
8. -std/-pedantic-errors gating: gnu-only features (#include_next, ,##__VA_ARGS__, #assert, digraphs) flagged under -pedantic-errors; C23 features rejected under -std=c11.
9. Warning-clean build under -std=c23 -pedantic-errors -Wall -Wextra; no global mutable / static state-carrying locals.

For each finding: file:line, severity (blocker/major/minor), fix. Fix blockers/majors yourself and re-verify the build + torture suite still pass. Report fixed vs remaining.

Return JSON.`,
  { label: 'review', phase: 'Review', schema: {
    type: 'object', required: ['verdict', 'findings', 'fixed', 'still_builds', 'torture_still_passes', 'summary'],
    properties: {
      verdict: { type: 'string', enum: ['clean', 'fixed-all-blockers', 'blockers-remain'] },
      findings: { type: 'array', items: { type: 'object', properties: {
        file: { type: 'string' }, severity: { type: 'string' }, issue: { type: 'string' }, status: { type: 'string' } } } },
      fixed: { type: 'array', items: { type: 'string' } },
      still_builds: { type: 'boolean' }, torture_still_passes: { type: 'boolean' }, summary: { type: 'string' },
    },
  }})

return {
  token_layer: { ok: tok.ok, files: tok.files },
  engine: engine.filter(Boolean).map(r => ({ key: r.key, compile_ok: r.compile_ok, files: r.files })),
  integrate, review,
}
