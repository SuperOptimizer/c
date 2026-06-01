export const meta = {
  name: 'cm-m0-foundation',
  description: 'Implement M0 of the cm toolchain: build.c + libcm_support + diagnostics spine + smoke tests, per docs/',
  phases: [
    { title: 'Scaffold', detail: 'repo layout, build.c, shared cm headers (canonical cm_status)' },
    { title: 'Pillars', detail: 'arena+containers, diagnostics spine, OS/determinism layer — parallel, each compile-verified' },
    { title: 'Integrate', detail: 'build everything via build.c, fix link errors, run spine-smoke tests' },
    { title: 'Review', detail: 'adversarial check vs design docs + determinism contract' },
  ],
}

const ROOT = '/Users/forrest/c'

const COMMON = `
You are implementing M0 of the **cm** C toolchain — a from-scratch self-hosting C toolchain in pure C23.
Working dir: ${ROOT}. The authoritative spec is under ${ROOT}/docs/ — READ the cited sections before writing code; the docs are the contract.

HARD RULES (from docs/DECISIONS.md, docs/02-support-and-determinism.md §1, docs/13-resolutions.md):
- Pure C23, compiled with: clang -std=c23 -pedantic-errors -Wall -Wextra. The dev box is macOS/arm64 (clang only).
- Public symbols: cm_* ; macros: CM_* . No global mutable state. No static non-const locals carrying state.
- The SINGLE canonical status enum is \`cm_status\` (CM_OK=0 ... CM_ERR_INTERNAL), owned by docs/02 §5.1. Defined ONCE in src/support/cm_status.h. Never redefine it.
- size_t for in-memory sizes/indices; fixed-width types (uint32_t/uint64_t) for anything serialized or crossing a determinism boundary. Never let host-width leak into emitted bytes.
- Determinism: our own formatting and our own stable sort — never host qsort/printf("%g")/strcoll for anything that could reach output. No timestamps, no addresses, no hash-order iteration in any output.
- [[nodiscard]] on status-returning and must-not-drop-value functions. Use the CM_TRY macro pattern.
- Build via the project's own build.c (nob/redo-style, content-hash incremental). NO make/cmake/ninja/python.

Write real, compiling, warning-clean C23. No stubs that don't compile, no TODO-only files. Every .c has a matching header where it exposes API. Keep functions small and readable.
`

// ---------------------------------------------------------------------------
phase('Scaffold')

const scaffold = await agent(`${COMMON}

PHASE 1 — SCAFFOLD (you run alone; everything else builds on your output).

Read: docs/02-support-and-determinism.md §1 (conventions), §5 (cm_status), §6 (single context);
docs/11-build-and-test.md §2 (the build.c design — B1..B7, the "rebuild myself" trick, content-hash incremental, declarative C graph), §3 (test harness shape);
docs/01-architecture.md §2 (component map) for the directory layout intent.

Produce, under ${ROOT}:

1. Directory skeleton:
   src/support/   (libcm_support)
   src/diag/      (diagnostics spine, libcm_support sub-area per docs/03)
   tests/         (smoke tests)
   build/         (build outputs — gitignored; just ensure build.c targets it)
   Add a .gitignore for build/ , *.o , build , build.new , build/.cmbuild-db

2. src/support/cm_status.h — the SINGLE canonical cm_status enum (typedef enum cm_status : int32_t {...}),
   cm_ok() inline, and the CM_TRY macro. EXACTLY as docs/02 §5.1 specifies. This header is included everywhere.

3. src/support/cm_platform.h — fixed-width type usage notes + a tiny OS abstraction declaration surface
   (cm_os_alloc/cm_os_free wrappers, isatty/NO_COLOR detection decl, a backtrace-handler install decl).
   Declarations only here; macOS+Linux impls come in phase 2. Keep it minimal.

4. build.c — a REAL, COMPILING single-TU build tool implementing docs/11 §2:
   - "rebuild myself" trick (re-exec if build.c newer than ./build)
   - a declarative graph in C data (nodes with inputs/outputs/argv)
   - content-hash up-to-date check with a vendored small xxh3-style or fnv1a-style hash (mtime only as coarse prefilter); hash db at build/.cmbuild-db (flat, sorted text)
   - topological build order by a STABLE key (never directory-walk or hash-map order)
   - compiles the toolchain with: clang -std=c23 -pedantic-errors -Wall -Wextra
   - It is fine for the graph to currently list only the files that will exist after phase 2; declare the intended node set (support lib objects, diag objects, the test binaries) so phase 3 only has to fill bodies. Guard against missing-source gracefully OR list exactly the planned paths (your choice, but \`cc build.c -o build\` MUST compile and \`./build --graph\` must run).
   - support --graph (print the graph) and --help.
   build.c itself must compile clean with: clang -std=c23 -pedantic-errors -Wall -Wextra build.c -o build

VERIFY before returning: run \`cd ${ROOT} && clang -std=c23 -pedantic-errors -Wall -Wextra build.c -o build && ./build --graph && ./build --help\`. Fix until clean.

Return JSON: the directory tree you created, the exact node list build.c declares (so phase-2 agents know the filenames/targets they must produce), and the cm_status header path. Be precise about filenames each pillar must create.`,
  { label: 'scaffold', phase: 'Scaffold', schema: {
    type: 'object',
    required: ['ok', 'tree', 'planned_nodes', 'notes'],
    properties: {
      ok: { type: 'boolean', description: 'build.c compiled and --graph/--help ran clean' },
      tree: { type: 'string', description: 'the directory + file tree created' },
      planned_nodes: { type: 'array', items: { type: 'string' }, description: 'exact source/target filenames build.c expects each pillar to produce' },
      notes: { type: 'string' },
    },
  }})

if (!scaffold || !scaffold.ok) {
  log('SCAFFOLD FAILED — aborting; build.c must compile before pillars can build against it.')
  return { aborted: 'scaffold', scaffold }
}
log(`Scaffold done. Planned nodes: ${(scaffold.planned_nodes || []).join(', ')}`)

// ---------------------------------------------------------------------------
phase('Pillars')

const PILLARS = [
  {
    key: 'support-core',
    prompt: `${COMMON}

PHASE 2 — PILLAR A: libcm_support core (arena + containers + deterministic I/O + own formatting/sort).
The scaffold already created src/support/cm_status.h and cm_platform.h and a build.c that expects your files.
Scaffold's planned node list: ${JSON.stringify(scaffold.planned_nodes)}.
Scaffold tree:\n${scaffold.tree}

Read and implement EXACTLY: docs/02-support-and-determinism.md §2 (arena: the §2.4 API verbatim — cm_arena_create/destroy/alloc/calloc/strdup/memdup, CM_ARENA_NEW(_N), reset/mark/reset_to, stats; bump allocator, power-of-two align, fatal-abort on OOM per §2.6), §3 (core containers: a growable byte/elem buffer (cm_buf/cm_vec), a string interner returning uint32_t cm_strid with a SORTED index not a hash table iterated for output, a sorted-key map for lookups), §4 (deterministic I/O helpers: read-whole-file, atomic write-via-temp+rename, OUR OWN integer + shortest-round-trip float formatting — NO host printf %g for anything reaching output), §7 (determinism obligations — own stable sort).

Files (match scaffold's planned paths): typically src/support/cm_arena.{h,c}, cm_buf.{h,c} (or cm_vec), cm_intern.{h,c}, cm_io.{h,c}, cm_fmt.{h,c}, cm_sort.{h,c}. Use the actual names scaffold planned; if scaffold's list differs, follow scaffold's list.

Do NOT touch diagnostics (pillar B) or OS-impl backtrace/tty (pillar C) — only declare against cm_platform.h.

VERIFY: compile each of your .c with \`clang -std=c23 -pedantic-errors -Wall -Wextra -c -Isrc/support src/support/<file>.c -o /tmp/<file>.o\`. Fix until every file compiles warning-clean.
Return JSON listing files created and their compile status.`,
  },
  {
    key: 'diag-spine',
    prompt: `${COMMON}

PHASE 2 — PILLAR B: the DIAGNOSTICS + SELF-DEBUGGING SPINE (the LEAD AXIS — most important M0 deliverable).
Scaffold planned nodes: ${JSON.stringify(scaffold.planned_nodes)}. Scaffold tree:\n${scaffold.tree}

Read and implement: docs/03-diagnostics.md §3 (cm_loc / cm_range location data model — byte columns, the source manager that maps loc->file/line/col), §4 (the cm_diag record: severity, code, message, primary range, notes, fix-its — DATA FIRST), §5 (the cm_diag_engine + cm_diag_sink: collect, dedup, sort by deterministic key (group notes with parent — docs/13 §03-OQ4), severity counts, error limit), §6 (rendering: human text with caret underlines + color gated by isatty/NO_COLOR via cm_platform; and the NDJSON-on-fd structured sink per docs/13 §01-OQ4 — bytes columns always in JSON).
Also stub the single top-level ICE setjmp hook surface per docs/13 §02-OQ1 (declare cm_ice_* entry; the driver wires it later) and §8.4 backtrace handler DECLARATION (impl is pillar C).

Files (per scaffold plan), typically under src/diag/: cm_loc.{h,c}, cm_source.{h,c} (source manager), cm_diag.{h,c} (record), cm_diag_engine.{h,c}, cm_diag_render.{h,c} (human + NDJSON sinks). Use scaffold's exact planned names.

Depend only on src/support/cm_status.h, cm_platform.h, and the arena/buf/intern headers pillar A will provide (include them; they will exist). Do NOT implement the arena yourself.

VERIFY: \`clang -std=c23 -pedantic-errors -Wall -Wextra -fsyntax-only -Isrc/support -Isrc/diag src/diag/<file>.c\` (use -fsyntax-only so missing pillar-A objects don't block; headers must exist — coordinate by including the planned header names). Fix until syntax-clean.
Return JSON listing files created and syntax-check status.`,
  },
  {
    key: 'os-determinism',
    prompt: `${COMMON}

PHASE 2 — PILLAR C: OS abstraction impl (macOS + Linux) + the determinism harness + smoke tests.
Scaffold planned nodes: ${JSON.stringify(scaffold.planned_nodes)}. Scaffold tree:\n${scaffold.tree}

Read: docs/02 §4 (deterministic I/O), §6 (single explicit context, no globals); docs/03 §6.1 (isatty/NO_COLOR), §8.4 (signal/backtrace handler — must work on BOTH macOS and Linux); docs/11 §3 (test harness shape), §9 (determinism CI — hash every emitted artifact, require byte-stability), §10 (the macOS<->Linux gap, 3-host matrix incl macOS-arm64 per docs/13 §02-OQ3).

Implement:
1. src/support/cm_platform_posix.c (or scaffold's planned name): cm_os_alloc/free (mmap or malloc wrapper), isatty/NO_COLOR detection, and a signal/backtrace handler install (SIGSEGV/SIGABRT -> print backtrace via backtrace()/backtrace_symbols on both Darwin and Linux). Use #if defined(__APPLE__)/__linux__ where they genuinely differ; keep it tiny.
2. tests/ : a minimal C test harness (per docs/11 §3) — a tiny assert/expect framework (no external deps) + a 'spine-smoke' suite that exercises: arena alloc/reset/mark, the interner determinism (same strings -> same sorted ids), atomic file write+read roundtrip, own-integer-format and own-float-format output stability, and the diag engine emitting one error + note rendered both human and NDJSON. (Call the pillar-A/B APIs by their planned header names.)
3. A determinism check script/target: run a smoke binary twice, hash stdout/artifacts, assert byte-identical. Wire it as a build.c node if scaffold left a slot, else as tests/determinism_check.

VERIFY: \`clang -std=c23 -pedantic-errors -Wall -Wextra -fsyntax-only ...\` your files. Fix until clean.
Return JSON listing files created and check status.`,
  },
]

// pipeline: implement each pillar, then a per-pillar compile-verify stage (no global barrier)
const pillarResults = await pipeline(
  PILLARS,
  p => agent(p.prompt, { label: `impl:${p.key}`, phase: 'Pillars', schema: {
    type: 'object',
    required: ['files', 'compile_ok', 'summary'],
    properties: {
      files: { type: 'array', items: { type: 'string' } },
      compile_ok: { type: 'boolean' },
      summary: { type: 'string' },
    },
  }}).then(r => ({ ...r, key: p.key })),
)

const okPillars = pillarResults.filter(Boolean).filter(r => r.compile_ok)
log(`Pillars: ${okPillars.length}/${PILLARS.length} compile-clean. ${pillarResults.filter(Boolean).map(r => `${r.key}:${r.compile_ok?'ok':'FAIL'}`).join(' ')}`)

// ---------------------------------------------------------------------------
phase('Integrate')

const integrate = await agent(`${COMMON}

PHASE 3 — INTEGRATION. All three pillars have written their files. Your job: make the WHOLE thing build and pass smoke tests via build.c.

Pillar outputs:
${pillarResults.filter(Boolean).map(r => `- ${r.key}: files=${JSON.stringify(r.files)} compile_ok=${r.compile_ok}\n  ${r.summary}`).join('\n')}

Steps:
1. cd ${ROOT}. Recompile the build tool: \`clang -std=c23 -pedantic-errors -Wall -Wextra build.c -o build\`. Fix build.c if the real file set differs from its planned node list (update the declarative graph to match the actual files the pillars produced — paths, objects, the libcm_support archive, the diag objects, the test binaries).
2. Run \`./build\`. Resolve EVERY compile and link error across pillars: header include paths, missing prototypes, duplicate symbols, signature mismatches between what pillar B expected and pillar A delivered, etc. The canonical cm_status must remain single-definition. Keep everything -std=c23 -pedantic-errors -Wall -Wextra clean (zero warnings).
3. Build and run the spine-smoke test suite. All tests must pass.
4. Run the determinism check (smoke binary twice -> byte-identical). Must pass.
5. Run \`./build\` a second time and confirm the content-hash incremental check reports everything up-to-date (no rebuild).

Do real edits to real files until \`./build && ./build (test target) && (determinism check)\` all succeed. Do not paper over with disabled warnings or skipped tests.

Return JSON with the final state.`,
  { label: 'integrate', phase: 'Integrate', schema: {
    type: 'object',
    required: ['builds', 'smoke_pass', 'determinism_pass', 'incremental_ok', 'remaining_issues', 'summary'],
    properties: {
      builds: { type: 'boolean' },
      smoke_pass: { type: 'boolean' },
      determinism_pass: { type: 'boolean' },
      incremental_ok: { type: 'boolean' },
      remaining_issues: { type: 'array', items: { type: 'string' } },
      summary: { type: 'string' },
    },
  }})

// ---------------------------------------------------------------------------
phase('Review')

const review = await agent(`${COMMON}

PHASE 4 — ADVERSARIAL REVIEW. M0 was just implemented and integrated. Audit it against the spec and the determinism contract. Be skeptical; find real problems.

Integration report: ${JSON.stringify(integrate)}

Check, by READING the actual files under ${ROOT}/src and ${ROOT}/tests and building/running as needed:
1. Determinism violations: any host printf("%g")/%f, qsort, strcoll, time(), gethostid, address-dependent output, or hash-map iteration reaching emitted bytes? (docs/02 §7, docs/13 §00-OQ4). These are the highest-priority bugs.
2. cm_status: defined exactly once? Everyone returns it at boundaries? [[nodiscard]] honored?
3. Arena: matches docs/02 §2.4 API exactly? Alignment power-of-two enforced? reset_to/mark correct?
4. Diagnostics: data-first record, deterministic sort with notes grouped to parent (docs/13 §03-OQ4), bytes-columns, NDJSON sink present, color gated by isatty/NO_COLOR?
5. build.c: content-hash (not mtime) up-to-date decision? stable topo order? rebuild-myself trick? zero external deps?
6. Builds genuinely warning-clean under -std=c23 -pedantic-errors -Wall -Wextra? Smoke + determinism actually pass (re-run them yourself)?
7. No global mutable state, no static non-const state-carrying locals?

For each finding give: file:line, severity (blocker/major/minor), and the fix. If you can safely fix blockers/majors yourself, DO the edit and re-verify the build still passes. Report what you fixed vs what remains.

Return JSON.`,
  { label: 'review', phase: 'Review', schema: {
    type: 'object',
    required: ['verdict', 'findings', 'fixed', 'still_builds', 'summary'],
    properties: {
      verdict: { type: 'string', enum: ['clean', 'fixed-all-blockers', 'blockers-remain'] },
      findings: { type: 'array', items: { type: 'object', properties: {
        file: { type: 'string' }, severity: { type: 'string' }, issue: { type: 'string' }, status: { type: 'string' } } } },
      fixed: { type: 'array', items: { type: 'string' } },
      still_builds: { type: 'boolean' },
      summary: { type: 'string' },
    },
  }})

return {
  scaffold: { ok: scaffold.ok, planned_nodes: scaffold.planned_nodes },
  pillars: pillarResults.filter(Boolean).map(r => ({ key: r.key, compile_ok: r.compile_ok, files: r.files })),
  integrate,
  review,
}
