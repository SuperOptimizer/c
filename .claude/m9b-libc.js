export const meta = {
  name: 'cm-m9b-libc-breadth',
  description: 'M9b: finish cmlibc breadth — time/setjmp/signal/threads/stdatomic, wchar + C/UTF-8 locale, broad long-double math + bignum dtoa, complex; each musl-diffed; no self-host regression',
  phases: [
    { title: 'TimeSetjmpSignal', detail: 'time.h (clock/time/gmtime/localtime/mktime/strftime/difftime), setjmp.h (real setjmp/longjmp), signal.h (signal/raise/sigaction surface)' },
    { title: 'ThreadsLocaleWchar', detail: 'threads.h + stdatomic.h (thrd/mtx/cnd/once/tss + C11 atomics), locale.h (C + UTF-8), wchar.h/wctype.h core, uchar.h' },
    { title: 'MathComplexVerify', detail: 'broad math.h (sinh/asin/cbrt/hypot/erf/fma/*f/*l) + bignum dtoa for exact %f + complex.h; full libc-conformance vs musl; self-host byte-identical' },
  ],
}

const ROOT = '/Users/forrest/c'
const VM = '/Users/forrest/cm-vm/run-elf.sh'
const SRX = '/Users/forrest/cm-vm/sysroot-x86_64'

const COMMON = `
You are implementing M9b (cmlibc breadth) of the **cm** C toolchain (pure C23), working dir ${ROOT}. cm is SELF-HOSTING (M7: run_selfhost.sh -> "BYTE-IDENTICAL: stage2 == stage3" — DO NOT REGRESS) with M8 (dyn-link/formats/DWARF/LTO) done and M9a core libc done (163 fns, musl-diffed). Spec: docs/10-libc-runtime.md.

CURRENT STATE: src/rt/cmlibc/ is per-header TUs (errno/syscall/string/ctype/stdlib/stdio/math/startup + cm_internal.h; cmlibc.c is an umbrella that #includes them so the bootstrap links one _cmlibc.o). M9a delivered string/ctype/stdlib/stdio + a math double-core. M9b adds the REMAINING standard headers + breadth, same discipline: per-header TU, correct C23 semantics, every function behavior-diffed against musl in the VM.

GOAL M9b (the rest of the hosted C23 library):
- <time.h>: time/clock/clock_gettime, difftime, mktime, gmtime/localtime(_r), asctime/ctime, strftime (C locale), nanosleep, timespec_get (proleptic-Gregorian, UTC; TZ minimal/UTC for now).
- <setjmp.h>: setjmp/longjmp (per-arch asm save/restore of callee-saved + sp + return addr) — REAL, not stub. sigsetjmp/siglongjmp.
- <signal.h>: signal/raise/sigaction/sigprocmask/kill over the syscall tier + the standard signal constants.
- <threads.h> + <stdatomic.h>: thrd_create/join/exit/sleep/yield, mtx/cnd/once/tss (over clone/futex), and the C11 atomics (atomic_load/store/exchange/compare_exchange/fetch_add/... mapped to the compiler __atomic_* / lock-free — this DIRECTLY feeds kernel-readiness atomics). call_once.
- <locale.h>: setlocale/localeconv for "C" and "C.UTF-8".
- <wchar.h>/<wctype.h>/<uchar.h>: wide-char core (wcslen/wcscpy/wcscmp/wmemcpy...), mbrtowc/wcrtomb/mbstowcs/wcstombs (UTF-8), wctype predicates, c8/c16/c32 conversions.
- broad <math.h>: sinh/cosh/tanh/asin/acos/asinh/acosh/atanh/cbrt/hypot/expm1/log1p/exp2/lgamma/tgamma/erf/erfc, nearbyint/rint/lrint/llrint/remainder/remquo/nextafter/fma, and the *f (float) + *l (long double) variants of the common functions; plus a bignum dtoa so %f of huge-magnitude doubles is EXACT (the M9a gap).
- <complex.h>: cabs/carg/creal/cimag/conj/cexp/clog/csqrt/cpow/the trig — double.

VERIFICATION: musl is the ORACLE in the Alpine VM (gcc+musl). Extend tests/libc/run.sh: for EACH new function a cm-vs-musl differential battery (exact for string/wide/time-formatting/setjmp-control-flow/atomics-sequencing; ULP-bounded for math/complex). setjmp/longjmp: verify control flow + longjmp restores the value and volatile locals survive. atomics: verify correct fetch results + sequencing. time: strftime coverage, mktime/gmtime round-trips, leap years. Run in the VM. cmlibc is clang-cross-built today (a cmlibc bug vs a cmcc miscompile is differentiable by compiling the same TU with clang vs cmcc).

BUILD: ./build (host clang). cmlibc compiles -ffreestanding -nostdinc -std=c23, warning-clean. Host shell ZSH (explicit flags/bash). VM ${VM} <x86_64|aarch64>; ${SRX} sysroot.
HARD RULES: DO NOT regress self-host (run_selfhost.sh -> BYTE-IDENTICAL — cmlibc backs the bootstrap) or the 4 gates or M8/M9a. Determinism. Match musl; never silently wrong. Keep the self-host-critical subset working at all times.
`

phase('TimeSetjmpSignal')
const s1 = await agent(`${COMMON}

PHASE 1 — TIME + SETJMP + SIGNAL. Implement <time.h> (time/clock/clock_gettime/difftime/mktime/gmtime/localtime(_r)/asctime/ctime/strftime C-locale/nanosleep/timespec_get), <setjmp.h> (REAL per-arch setjmp/longjmp + sig variants — asm save/restore), <signal.h> (signal/raise/sigaction/sigprocmask/kill + constants). Behavior-diff vs musl in the VM: strftime format grid, mktime/gmtime round-trips + leap years, setjmp returns 0 then longjmp's value with volatile locals preserved, raise(SIGUSR1) with an installed handler runs it. Keep self-host BYTE-IDENTICAL. Report.
Return JSON: files_changed, functions_added, musl_diff_pass, setjmp_works, selfhost_byte_identical, gates, notes.`,
  { label: 'time-setjmp-signal', phase: 'TimeSetjmpSignal', schema: {
    type: 'object', required: ['files_changed', 'functions_added', 'musl_diff_pass', 'setjmp_works', 'selfhost_byte_identical', 'gates', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, functions_added: { type: 'string' }, musl_diff_pass: { type: 'string' },
      setjmp_works: { type: 'boolean' }, selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, notes: { type: 'string' } } } })
log(`P1: setjmp=${s1 && s1.setjmp_works}`)

phase('ThreadsLocaleWchar')
const s2 = await agent(`${COMMON}

Phase 1: ${s1 ? JSON.stringify(s1) : '?'}.
PHASE 2 — THREADS + ATOMICS + LOCALE + WCHAR. Implement <threads.h> (thrd/mtx/cnd/once/tss over clone+futex), <stdatomic.h> (the C11 atomics — map to compiler __atomic_*/lock-free; feeds kernel-readiness), <locale.h> (C + C.UTF-8), <wchar.h>/<wctype.h>/<uchar.h> (wide core + UTF-8 mb<->wc + wctype predicates + c8/16/32). Behavior-diff vs musl in the VM: a 2-thread counter with a mutex gives the right total; atomic fetch_add from N threads sums correctly; once runs init exactly once; mbrtowc/wcrtomb UTF-8 round-trips incl multibyte + invalid sequences; wcs* exact. Keep self-host BYTE-IDENTICAL. Report.
Return JSON: files_changed, functions_added, threads_ok, atomics_ok, wchar_utf8_ok, musl_diff_pass, selfhost_byte_identical, gates, notes.`,
  { label: 'threads-locale-wchar', phase: 'ThreadsLocaleWchar', schema: {
    type: 'object', required: ['files_changed', 'functions_added', 'threads_ok', 'atomics_ok', 'wchar_utf8_ok', 'musl_diff_pass', 'selfhost_byte_identical', 'gates', 'notes'],
    properties: { files_changed: { type: 'array', items: { type: 'string' } }, functions_added: { type: 'string' }, threads_ok: { type: 'boolean' },
      atomics_ok: { type: 'boolean' }, wchar_utf8_ok: { type: 'boolean' }, musl_diff_pass: { type: 'string' }, selfhost_byte_identical: { type: 'boolean' }, gates: { type: 'string' }, notes: { type: 'string' } } } })
log(`P2: threads=${s2 && s2.threads_ok} atomics=${s2 && s2.atomics_ok}`)

phase('MathComplexVerify')
const verify = await agent(`${COMMON}

Phase1: ${s1 ? JSON.stringify(s1) : '?'} ; Phase2: ${s2 ? JSON.stringify(s2) : '?'}.
PHASE 3 — BROAD MATH + COMPLEX + FULL CONFORMANCE. Implement broad <math.h> (sinh/cosh/tanh/asin/acos/asinh/acosh/atanh/cbrt/hypot/expm1/log1p/exp2/lgamma/tgamma/erf/erfc/nearbyint/rint/lrint/llrint/remainder/remquo/nextafter/fma + the *f and *l variants of the common fns) + a bignum dtoa so %f of huge-magnitude doubles is EXACT (closing M9a's gap) + <complex.h> (double). Diff vs musl (ULP-bounded). THEN extend tests/libc/run.sh to cover EVERYTHING (string/ctype/stdlib/stdio/math/time/setjmp/signal/threads/atomics/wchar/locale/complex) and report the full per-area pass counts. CONFIRM NO REGRESSION (clean rebuild): self-host BYTE-IDENTICAL; 4 gates; M8/M9a intact. Report what (if anything) remains for a full C23 hosted libc.
Return JSON: math_complex_diff_pass, full_conformance, selfhost_byte_identical, gates_green, total_functions, remaining_for_full_c23, summary.`,
  { label: 'math-complex-verify', phase: 'MathComplexVerify', schema: {
    type: 'object', required: ['math_complex_diff_pass', 'full_conformance', 'selfhost_byte_identical', 'gates_green', 'total_functions', 'remaining_for_full_c23', 'summary'],
    properties: { math_complex_diff_pass: { type: 'string' }, full_conformance: { type: 'string' }, selfhost_byte_identical: { type: 'boolean' },
      gates_green: { type: 'boolean' }, total_functions: { type: 'string' }, remaining_for_full_c23: { type: 'string' }, summary: { type: 'string' } } } })

return { s1, s2, verify }
