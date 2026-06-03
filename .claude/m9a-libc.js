export const meta = {
  name: 'cm-m9a-libc-core',
  description: 'M9a: grow cmlibc from the ~75-fn self-host scaffold toward a real C23 hosted libc — string/ctype/stdlib/stdio/math core + headers, each behavior-diffed against musl in the VM; no self-host regression',
  phases: [
    { title: 'Headers+String+Ctype', detail: 'proper <string.h>/<ctype.h>/<stdlib.h core>/<errno.h>/<stdint.h>/<limits.h> + the string/mem/ctype/conv functions, musl-diffed' },
    { title: 'Stdio+Stdlib', detail: 'real buffered <stdio.h> (FILE, fopen/fread/fwrite/fprintf/fgets/fseek/flush-at-exit), <stdlib.h> (malloc/free/realloc/calloc, qsort/bsearch, strtol/strtod, env, exit/atexit, abs/div)' },
    { title: 'Math+Verify', detail: '<math.h> core (the common double fns) + a libc-conformance suite behavior-diffing every implemented fn vs musl in the VM; self-host still byte-identical' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'

const COMMON = `
You are implementing M9a (core cmlibc) of the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (M7: tests/bootstrap/run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — DO NOT REGRESS), has dynamic linking/formats/DWARF/LTO (M8 done). Spec: docs/10-libc-runtime.md (cmlibc = a complete C23 hosted library, 3-tier: ISO C23 API -> internal -> thin per-arch Linux syscall layer, musl model; + cmrt startup/builtins).

CURRENT STATE: src/rt/cmlibc/cmlibc.c is a ~517-line, ~75-function BRING-UP SCAFFOLD — just enough to self-host (raw syscalls: read/write/open/close/mmap/exit; a coarse mmap-bump malloc; minimal printf/string/mem). It is monolithic and incomplete. M9a grows it toward a real libc, restructured into proper per-header translation units, each function behavior-diffed against musl.

GOAL M9a (the highest-leverage core — what real C programs + the kernel toolchain need; full breadth like <wchar>/<locale>/<threads>/<complex> is later M9 slices): implement, with correct C23 semantics, restructured under src/rt/cmlibc/ into per-header .c files + matching headers (so cmcc -isystem can use cm's OWN headers eventually, but for now keep using the musl sysroot headers and just provide the FUNCTIONS):
- <string.h>: memcpy/memmove/memset/memcmp/memchr/strlen/strnlen/strcpy/strncpy/strcat/strncat/strcmp/strncmp/strchr/strrchr/strstr/strspn/strcspn/strpbrk/strtok/strdup/strndup/strerror.
- <ctype.h>: isalpha/isdigit/isalnum/isspace/isupper/islower/ispunct/iscntrl/isxdigit/isprint/isgraph/isblank/toupper/tolower (C locale).
- <stdlib.h>: malloc/free/realloc/calloc (a REAL allocator — size classes / bins, not just bump; correct free+realloc; aligned_alloc), abort/exit/atexit/_Exit/quick_exit, abs/labs/llabs/div/ldiv, strtol/strtoll/strtoul/strtoull/strtod/strtof/atoi/atol/atoll/atof, qsort/bsearch (deterministic), getenv/setenv/unsetenv, rand/srand (deterministic PRNG).
- <stdio.h>: a REAL buffered FILE layer — fopen/fdopen/freopen/fclose, fread/fwrite, fgetc/getc/fgets/ungetc, fputc/putc/fputs/puts, printf-family (printf/fprintf/sprintf/snprintf/vsnprintf with full conversions incl %d/%u/%x/%o/%c/%s/%p/%f/%e/%g/%ld/%lld/%zu/width/precision/flags), scanf-family (sscanf/fscanf at least), fseek/ftell/rewind/fflush, setvbuf, stdin/stdout/stderr, flush-all-at-exit, perror.
- <math.h>: the common double functions cmcc/programs use: fabs/floor/ceil/round/trunc/sqrt/fmod/pow/exp/log/log2/log10/sin/cos/tan/atan/atan2/fmin/fmax/copysign/isnan/isinf/frexp/ldexp (correctly-rounded enough to match musl on a test grid; use known good algorithms).
- <errno.h>: a real thread-local-ish errno set by the syscall layer.
- startup/exit: ensure atexit handlers + stdio flush run on exit (cmrt/__cm_stdio_flush_all).

VERIFICATION (musl is the ORACLE, in the VM): for EACH implemented function, build a tiny driver that calls cm's version (link against cmlibc) AND musl's version (link against musl via gcc) over a battery of inputs (edge cases: NULL/0/overlap for mem*, INT_MIN, empty strings, NaN/Inf/denormals for math, %.17g for printf round-trips, overlapping memmove, realloc grow/shrink, free patterns) and assert identical results/output/exit. Run in the Alpine VM (gcc+musl present). The libc itself is built with cmcc (it's cm's own code) — a libc bug is a cmlibc bug OR a cmcc miscompile (differentiate: compile the same cmlibc fn with clang and compare).

BUILD: ./build (host clang for the toolchain; cmlibc is a runtime artifact built separately, excluded from the self-host source set — like today). 'rm -rf out && ./build' before measuring. Warning-clean (clang -std=c23 -pedantic-errors -Wall -Wextra) for the toolchain; cmlibc compiles under -ffreestanding -nostdinc. cm_*/CM_* only in the toolchain (cmlibc uses standard libc names — that's its job). Host shell is ZSH (explicit flags / bash). VM ${VM} <x86_64|aarch64>; ${SRX} sysroot.
HARD RULES: DO NOT regress self-host (run_selfhost.sh -> BYTE-IDENTICAL) — cmlibc is what the stage1 tools link against, so a cmlibc bug breaks the bootstrap; keep the self-host-critical subset working at all times. Don't regress the 4 gates or M8a-f. Determinism (qsort, rand seeded, no address leakage). Match musl behavior; never silently wrong.
`

phase('Headers+String+Ctype')
const s1 = await agent(`${COMMON}

PHASE 1 — STRING + CTYPE + STDLIB-CORE + restructure. Restructure src/rt/cmlibc/ into per-header TUs (string.c, ctype.c, stdlib.c, errno.c, the syscall tier, startup) without breaking the self-host link. Implement the full <string.h> + <ctype.h> + the stdlib NUMERIC-CONVERSION + abs/div + abort/exit/atexit set listed above, with correct C23 semantics. Behavior-diff EACH vs musl in the VM (mem* overlap/NULL/0, str* edges, strtol bases/overflow/errno, INT_MIN). Keep cmlibc building with cmcc and the self-host bootstrap BYTE-IDENTICAL. Report which functions pass the musl diff.
Return JSON: files_changed, functions_added, musl_diff_pass (summary + any mismatches), selfhost_byte_identical, gates, notes.`,
  { label: 'string-ctype', phase: 'Headers+String+Ctype', schema: {
    type: 'object', required: ['files_changed', 'functions_added', 'musl_diff_pass', 'selfhost_byte_identical', 'gates', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, functions_added: { type: 'string' }, musl_diff_pass: { type: 'string' },
      selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, notes: { type: 'string' } } } })
log(`P1: ${s1 ? s1.functions_added : 'n/a'}`)

phase('Stdio+Stdlib')
const s2 = await agent(`${COMMON}

Phase 1: ${s1 ? JSON.stringify(s1) : '?'}.
PHASE 2 — REAL STDIO + REAL ALLOCATOR. Implement a real buffered <stdio.h> FILE layer (fopen/fclose/fread/fwrite/fgetc/fgets/fputc/fputs/puts, the full printf-family incl snprintf with width/precision/flags/%f/%e/%g/%p/length-mods, sscanf, fseek/ftell/fflush/setvbuf, stdin/stdout/stderr, flush-at-exit, perror) and a REAL <stdlib.h> allocator (size-classed/binned malloc/free/realloc/calloc/aligned_alloc with correct reuse+coalescing — replace the bump allocator), plus qsort/bsearch (deterministic), getenv/setenv, rand/srand (deterministic). Behavior-diff vs musl in the VM: printf round-trips (%.17g of doubles, width/precision/flags grid), snprintf truncation/return value, fread/fwrite on a temp file, fseek, sscanf parsing; malloc stress (random alloc/free/realloc, alignment, large/small) compared for correctness; qsort stability/order; strtod round-trips. Keep self-host BYTE-IDENTICAL. Report.
Return JSON: files_changed, stdio_ok (printf/file/scanf summary), allocator_ok (bool + notes), musl_diff_pass, selfhost_byte_identical, gates, notes.`,
  { label: 'stdio-stdlib', phase: 'Stdio+Stdlib', schema: {
    type: 'object', required: ['files_changed', 'stdio_ok', 'allocator_ok', 'musl_diff_pass', 'selfhost_byte_identical', 'gates', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, stdio_ok: { type: 'string' }, allocator_ok: { type: 'boolean' },
      musl_diff_pass: { type: 'string' }, selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, notes: { type: 'string' } } } })
log(`P2: stdio=${s2 ? s2.stdio_ok : '?'} alloc=${s2 && s2.allocator_ok}`)

phase('Math+Verify')
const verify = await agent(`${COMMON}

Phase1: ${s1 ? JSON.stringify(s1) : '?'} ; Phase2: ${s2 ? JSON.stringify(s2) : '?'}.
PHASE 3 — MATH + LIBC-CONFORMANCE SUITE. Implement the <math.h> core (fabs/floor/ceil/round/trunc/sqrt/fmod/pow/exp/log/log2/log10/sin/cos/tan/atan/atan2/fmin/fmax/copysign/isnan/isinf/frexp/ldexp) using known-good algorithms; diff vs musl on a grid incl NaN/Inf/denormal/huge (ULP-bounded for transcendentals, exact for fabs/floor/etc). THEN build tests/libc/ : a libc-conformance gate that, for every implemented function across string/ctype/stdlib/stdio/math, runs cm-vs-musl differential batteries in the VM and reports pass counts. Then CONFIRM NO REGRESSION (clean rebuild): self-host BYTE-IDENTICAL; the 4 gates; M8 features intact; cmlibc still links the bootstrap tools. Report the per-area pass counts and what's deferred to later M9 slices (wchar/locale/threads/complex/time/signal/etc).
Return JSON: math_diff_pass, libc_conformance (per-area pass summary), selfhost_byte_identical, gates_green, total_functions, deferred, summary.`,
  { label: 'math-verify', phase: 'Math+Verify', schema: {
    type: 'object', required: ['math_diff_pass', 'libc_conformance', 'selfhost_byte_identical', 'gates_green', 'total_functions', 'deferred', 'summary'],
    properties: { math_diff_pass: { type: 'string' }, libc_conformance: { type: 'string' }, selfhost_byte_identical: { type: 'boolean' },
      gates_green: { type: 'boolean' }, total_functions: { type: 'string' }, deferred: { type: 'string' }, summary: { type: 'string' } } } })

return { s1, s2, verify }
