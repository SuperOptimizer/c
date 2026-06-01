# 10 — Runtime and C Library: `cmrt` + `cmlibc`

> Scope: this document specifies the two *runtime* deliverables of the `cm`
> toolchain — **`cmrt`** (the compiler-support runtime: `crt0`/`crtbegin`/
> `crtend` startup objects, compiler builtins/helper routines, and a minimal
> DWARF unwinder scoped only to what `__attribute__((cleanup))` and
> `setjmp`/`longjmp` require) and **`cmlibc`** (a complete C23 hosted C library
> plus a freestanding subset, with a POSIX layer and a thin per-arch Linux
> syscall layer in the musl model). It covers the **startup flow**
> (`crt0 → __libc_start_main → main`), the `errno`/`environ`/`atexit`/
> stdio-flush-at-exit contracts, **TLS via the loader**, the **freestanding
> subset** for kernel-style builds, and the **scope ordering** (what subset is
> needed to self-host, to build arbitrary software, and to build the kernel).
>
> No implementation exists yet. All C below is **illustrative C23 API sketch**,
> not shipping code. Names obey the locked namespace (`DECISIONS.md` §Identity):
> binaries `cm*`, libraries `libcm_*`, macros `CM_*`, public *toolchain-internal*
> symbols `cm_*`. **Note the namespace caveat in §1.3:** the *standard* symbols
> `cmlibc` exports (`malloc`, `printf`, `pthread_create`, …) are dictated by ISO C
> and POSIX and are therefore **not** `cm_`-prefixed — `cm_*` governs our
> toolchain's own API surface, not the library we ship to user programs.
>
> This document rivals **compiler-rt / libgcc** (for `cmrt`) and **glibc / musl**
> (for `cmlibc`), per the component table in `DECISIONS.md`.

---

## 1. Purpose, posture, and what these two are

### 1.1 Two deliverables, one chapter

`cmrt` and `cmlibc` are grouped because they are the toolchain's **runtime
substrate**: the code that runs *inside* the programs `cm` compiles, rather than
the code that does the compiling. They are simultaneously:

- **outputs** of the toolchain — both are compiled by `cmcc` and assembled/
  linked by `cmas`/`cmld` (or, during bring-up, by the system `as`/`ld`
  scaffold, `DECISIONS.md` §Bootstrap), and both must eventually build *under
  `cmcc`* as part of the self-host bootstrap; and
- **inputs** to every ordinary link — the `cmcc` driver injects `cmrt`'s
  startup objects and `cmlibc`'s `libc.a`/`libc.so` into the link of a normal
  program (`01-architecture.md` §7.2.5), unless suppressed by
  `-nostdlib`/`-nostartfiles`/`-nodefaultlibs`/`-ffreestanding`.

```
   cmcc compiles them  ──►   cmrt.o set, libc.a, libc.so   ──►  injected into
   (self-host: under cmcc)         (these deliverables)          every user link
```

### 1.2 Division of labor between `cmrt` and `cmlibc`

The seam is deliberate and matters for layering:

| Concern | Owner | Why |
|---|---|---|
| Process entry (`_start`), `__libc_start_main` handoff | **`cmrt`** (`crt0`) | it is the ABI-defined entry; tiny, per-arch asm; must exist before libc is even reachable |
| `crtbegin`/`crtend` (`init_array`/`fini_array` brackets, frame/eh registration) | **`cmrt`** | compiler-emitted constructor/destructor glue; matches what the backend emits (`07-backend.md`) |
| Compiler builtins/helpers (`__divti3`, `__udivdi3`, `__multi3`, soft-float, `memcpy`/`memset` lowering targets, atomic fallbacks) | **`cmrt`** | the *compiler* lowers to these; they are not C-standard functions |
| The unwinder (DWARF CFI driver, `_Unwind_*` subset) scoped to `cleanup`/`setjmp` | **`cmrt`** | EH machinery, paired with the backend's CFI emission (`07-backend.md`) |
| Everything ISO C and POSIX (`stdio`, `malloc`, `string`, `math`, `time`, `threads`, `setjmp`, `signal`, `locale`, `wchar`, `unistd`, `pthread`, `dlfcn`, …) | **`cmlibc`** | the C library proper |
| The per-arch Linux **syscall layer** | **`cmlibc`** | the kernel ABI surface both `cmrt` *helpers* and `cmlibc` *functions* sit on |

There is **one subtlety**: `__libc_start_main` is logically libc's entry shim,
but `crt0` (in `cmrt`) is what *calls* it. We resolve this by making
`__libc_start_main` a **`cmlibc` symbol** that `crt0` references — `cmrt`'s
`crt0` is the only place that names it. `crt0` therefore has a link-time
dependency on `cmlibc`, which is fine: startup objects are always linked
together with libc in a hosted link, and in `-ffreestanding`/`-nostartfiles`
links neither is injected.

`setjmp`/`longjmp` are split: the **register save/restore** is `cmlibc`
(`<setjmp.h>` is ISO C), but the *unwinder interaction* for `longjmp`-through-
`cleanup` frames is `cmrt`. See §4.4.

### 1.3 The namespace caveat (load-bearing)

`DECISIONS.md` §Identity locks `cm_*` for *public C symbols of the toolchain*.
`cmlibc` is a paradox under that rule: the symbols it must export are mandated by
ISO C / POSIX (`malloc`, `memcpy`, `open`, `pthread_mutex_lock`, …) and cannot be
renamed without ceasing to be a C library. We resolve as follows, and flag it in
§Open questions for the consistency critic:

- **Externally visible standard symbols** keep their standard names (`malloc`,
  `printf`, …). This is a *required* divergence; `cm_*` does not apply to the
  library-we-ship's ABI.
- **Internal, non-standard symbols** of `cmlibc`/`cmrt` (private helpers, lock
  primitives, the syscall wrappers, init plumbing) use the **reserved namespace**
  ISO C grants the implementation: a **leading underscore + uppercase** or
  **double underscore** prefix, specifically **`__cm_*`** (e.g.
  `__cm_stdio_flush_all`, `__cm_tls_init`). This is both standards-legal
  (reserved identifiers) *and* visibly ours, and does not collide with the
  toolchain's `cm_*` API surface used by `cmcc`/`cmld`/etc.
- The **compiler-helper** symbols `cmrt` exports are dictated by the codegen ABI
  the backend emits calls to — the libgcc/compiler-rt names (`__divti3`,
  `__udivti3`, `__floattidf`, `memcpy`, …). These are also fixed by the ABI and
  keep their conventional names so our objects link against gcc/clang objects
  that call the same helpers (external-compat, `DECISIONS.md` §Dual-format).

> **Invariant N (namespace).** `cmlibc`/`cmrt` export exactly three name classes:
> (a) ISO C / POSIX standard names, (b) ABI-fixed compiler-helper names, (c)
> internal `__cm_*` reserved names. No `cm_*` (single-underscore-free) name leaks
> from a shipped runtime object into a user program's namespace.

### 1.4 Dependency posture

`cmrt`/`cmlibc` depend, at runtime, on **the OS kernel syscall surface only** —
*not* on glibc, *not* on the system libc (`00-charter.md` §Mission; the musl
model, `DECISIONS.md` §Host/dev/CI). At *build* time they are compiled by `cmcc`
and may use `libcm_support`'s freestanding subset (arenas/containers with an
injected page allocator) **only in their self-tests**, never in shipped code:
the shipped library must not depend on any `libcm_*` toolchain library (those
are build-host code; `cmlibc` is target code). This is a hard layering rule.

```
   user program ──► cmlibc ──► Linux syscall layer ──► kernel
                       │
                       └──► cmrt helpers (called by codegen)
   (no glibc, no system libc, no libcm_* in the shipped path)
```

---

## 2. `cmrt` — the runtime support library

`cmrt` ships as a set of **object files** (startup objects, linked individually,
not from an archive) plus an **archive `libcmrt.a`** (and optionally a
`libcmrt.so` providing the helpers/unwinder) for the builtins and unwinder.

### 2.1 Startup objects

Per-arch, per-link-mode (PIE/no-PIE, shared/exe) variants, matching the
gcc/compiler-rt object set:

| Object | Role |
|---|---|
| `crt1.o` (a.k.a. `crt0.o`) | Defines `_start`, the ELF entry point. Sets up the initial stack/arg/`environ`/`auxv` view per the SysV/AAPCS process-startup ABI and tail-calls `__libc_start_main`. Used for normal executables. |
| `Scrt1.o` | PIE variant of `crt1.o` (position-independent `_start`). |
| `rcrt1.o` | Static-PIE variant (does its own early self-relocation before libc; mirrors musl's `rcrt1`). |
| `crti.o` | Function *prologue* halves of `_init`/`_fini` (the `.init`/`.fini` section openers). Legacy glue; emitted for ABI completeness. |
| `crtn.o` | Function *epilogue* halves (`.init`/`.fini` closers). |
| `crtbegin.o` / `crtbeginS.o` / `crtbeginT.o` | Head of `.init_array`/`.fini_array`, EH-frame and TLS registration begin; `S` = shared, `T` = static. Paired with the compiler's per-TU constructor emission (`07-backend.md`). |
| `crtend.o` / `crtendS.o` | Tail markers terminating the arrays/frames. |

> We standardize on the modern **`.init_array`/`.fini_array`** mechanism as the
> primary path (matching what `cmcc`'s backend emits, `07-backend.md`), and
> provide `crti`/`crtn` + `_init`/`_fini` only for ABI/legacy compatibility.

#### 2.1.1 `_start` contract (illustrative, x86-64 SysV)

`_start` is **naked per-arch assembly** (emitted via the toolchain's inline-asm /
`naked` attribute support, `DECISIONS.md` §GNU extensions). It must:

1. Zero the frame pointer / mark the stack top (terminate unwinding).
2. Recover `argc`, `argv`, `envp` from the initial stack per ABI; locate `auxv`
   (the ELF auxiliary vector after the NULL-terminated `envp`).
3. Align the stack to the ABI boundary (16 bytes x86-64; 16 bytes AArch64).
4. For static-PIE (`rcrt1`): perform early self-relocation (apply `R_*_RELATIVE`
   from `_DYNAMIC`) before any global is touched. Coordinated with `cmld.so`'s
   relocation format (`09-as-ld-loader.md`).
5. Tail-call `__libc_start_main(main, argc, argv, init, fini, rtld_fini,
   stack_end)` (the exact prototype matches the platform ABI we adopt; see §4.1).

```c
// cmrt/arch/x86_64/crt1 — ILLUSTRATIVE pseudo-C for the asm contract.
// Real implementation is naked asm; shown here for the handoff shape.
__attribute__((naked, used)) void _start(void) {
    // rdi=main, rsi=argc, rdx=argv, rcx=init, r8=fini, r9=rtld_fini per our ABI;
    // in practice argc/argv are read off the entry stack, not registers.
    // tail-call __libc_start_main; it does not return.
}
```

### 2.2 Compiler builtins / runtime helpers

These are the routines the **backend lowers to** when a target lacks a native
instruction (`07-backend.md` decides *when* to emit a call vs inline). `cmrt`
must provide the full ABI-named set so our objects are self-sufficient *and*
link against gcc/clang objects that call the same names.

| Family | Examples | Needed for |
|---|---|---|
| 64-bit int on 32-bit, 128-bit int everywhere | `__divdi3`, `__udivdi3`, `__moddi3`, `__divti3`, `__udivti3`, `__modti3`, `__multi3`, `__ashlti3`, `__lshrti3` | `long long` / `__int128` (`DECISIONS.md` §GNU: `__int128`) |
| int↔float conversions | `__floattidf`, `__floattisf`, `__fixdfti`, `__fixunsdfti`, … | `__int128`↔float |
| soft-float (only if a target lacks an FPU) | `__addsf3`, `__muldf3`, `__divdf3`, `__extendsfdf2`, `__truncdfsf2`, comparisons `__ledf2` … | bare-metal/embedded FPU-less targets |
| `_Float16`/`__bf16` helpers | `__truncsfhf2`, `__extendhfsf2` | C23 `_Float16` where no HW support |
| `_BitInt` helpers | wide `_BitInt` arithmetic out-of-line for large widths | C23 `_BitInt` (`DECISIONS.md` §C23) |
| mem primitives (fallback / lowering targets) | `memcpy`, `memmove`, `memset`, `memcmp` | the compiler lowers struct copies / `__builtin_memcpy` to these; also exported by `cmlibc` (see note) |
| atomic fallbacks | `__atomic_load_n`, `__atomic_compare_exchange`, `__atomic_*` for over-wide/under-aligned cases | `<stdatomic.h>` lowering when no native instruction (`07-backend.md`) |
| stack/CFI/sanitizer hooks | `__stack_chk_fail`, `__stack_chk_guard`, profile counters | `-fstack-protector`, instrumentation |

> **`memcpy`/`memset` ownership note.** These four are *both* C-standard
> (`<string.h>` in `cmlibc`) and codegen lowering targets. We define the
> authoritative, optimized implementation **once in `cmlibc`** and have `cmrt`
> *not* duplicate it for hosted links; in **freestanding/`-nostdlib`** links the
> compiler still emits calls to them, so `cmrt` provides a **weak, minimal
> fallback** `memcpy`/`memset`/`memmove`/`memcmp` that the full `cmlibc` versions
> override when present. This avoids a duplicate-symbol clash (weak in `cmrt`,
> strong in `cmlibc`). See §6 for the freestanding implications.

The helper set is **per-arch** behind a clean target split mirroring the
backend's (`cmrt/arch/x86_64`, `cmrt/arch/aarch64`), co-equal from day one
(`DECISIONS.md` §Targets).

### 2.3 The unwinder (scoped to C, not C++)

Per `DECISIONS.md` §Architecture posture: **CMIR is C-shaped — no C++
exception edges / `invoke` / `landingpad`.** Therefore `cmrt`'s unwinder is
**deliberately minimal**: it exists only to service

1. `__attribute__((cleanup))` — running a cleanup function when a scope exits,
   including when exited via `longjmp` that passes *through* the scope, and via
   normal fallthrough/`return`/`goto` (the common cases are handled inline by the
   backend with no unwinder at all; the unwinder is for the *non-local* exits);
   and
2. `setjmp`/`longjmp` correctness across `cleanup` frames.

It is **not** a C++ Itanium EH personality engine. There is **no**
`__cxa_throw`, no `_Unwind_RaiseException` two-phase C++ semantics required, no
landingpad dispatch. We expose a **small subset** of the `_Unwind_*` C ABI
sufficient for the above, so that DWARF CFI (emitted by the backend,
`07-backend.md`) can be walked to find and run cleanups:

```c
// cmrt/unwind.h — ILLUSTRATIVE. C-only scope; no C++ EH.
typedef struct _Unwind_Context _Unwind_Context;   // a frame's register state
typedef enum {
    _URC_NO_REASON = 0,
    _URC_END_OF_STACK = 5,
    _URC_NORMAL_STOP = 7,
    _URC_FATAL_PHASE2_ERROR = 2,
} _Unwind_Reason_Code;

// Read CFI for the current PC and recover the caller's frame. Used to walk
// frames running registered cleanups on a longjmp / cancellation path.
uintptr_t _Unwind_GetIP(_Unwind_Context *);
uintptr_t _Unwind_GetCFA(_Unwind_Context *);
uintptr_t _Unwind_GetGR(_Unwind_Context *, int reg);
void      _Unwind_SetGR(_Unwind_Context *, int reg, uintptr_t v);

// The forced-unwind entry used by longjmp-through-cleanup and by pthread
// cancellation cleanup (see §5.6). `stop` is invoked at each frame so the
// caller can run cleanups and decide when to land.
typedef _Unwind_Reason_Code (*_Unwind_Stop_Fn)(
    int version, int actions, uint64_t exc_class, void *exc,
    _Unwind_Context *ctx, void *stop_arg);
_Unwind_Reason_Code _Unwind_ForcedUnwind(void *exc, _Unwind_Stop_Fn stop, void *arg);
```

Internals: a **DWARF CFI interpreter** (parse `.eh_frame`/`.eh_frame_hdr` CIE/FDE
program, evaluate the CFA/register rules at a PC) and a per-frame stepper. The
`.eh_frame_hdr` binary-search index (built by `cmld`, `09-as-ld-loader.md`) makes
FDE lookup `O(log n)`. The interpreter is shared with `cmaddr2line`/`cmobjdump`'s
read-only CFI dumping where convenient (that code lives in `libcm_object`,
`08-formats-binutils.md`; the unwinder is the *executing* consumer at runtime).

> **Far-horizon note (C++).** The C-only-forever rule (`DECISIONS.md`) means we
> never need C++ throwing semantics in *our* code. If a user links a C program
> against a *third-party* object that uses GCC EH (rare for pure C), our unwinder
> handles forced/cleanup unwinding but does **not** implement C++ personality
> routines. This is consistent with the brief; recorded in §Open questions only
> as a compatibility boundary, not a divergence.

### 2.4 Profile / sanitizer hooks (stubs now, real later)

`__stack_chk_*`, coverage/profile counters, and sanitizer runtime entry points
are *declared* here and stubbed; their full implementations track the
sanitizer/fuzz strategy in `11-build-and-test.md`. They are listed so the ABI
surface is complete and the linker never sees an undefined `__stack_chk_fail`.

---

## 3. `cmlibc` — structure of the C library

`cmlibc` is a complete **C23 hosted** library and a **freestanding subset**,
delivered as `libc.a` + `libc.so` + the standard headers. Internally it is
layered into three tiers, top to bottom:

```
   ┌──────────────────────────────────────────────────────────────┐
   │  TIER 1  ISO C23 hosted API                                   │
   │  stdio  stdlib(malloc)  string  math  time  threads  stdatomic│
   │  setjmp  signal  locale(C/UTF-8)  wchar  ctype  errno  ...     │
   ├──────────────────────────────────────────────────────────────┤
   │  TIER 2  POSIX layer                                          │
   │  unistd  fcntl  sys/* (stat/mman/socket/wait/...)  pthread     │
   │  dlfcn (ties to cmld.so)  poll/select  dirent  pwd/grp  ...    │
   ├──────────────────────────────────────────────────────────────┤
   │  TIER 3  thin per-arch Linux SYSCALL layer  (musl model)      │
   │  __cm_syscallN wrappers; per-arch syscall numbers + asm stubs │
   │  errno mapping; cancellation points; restart-on-EINTR policy  │
   └──────────────────────────────────────────────────────────────┘
                              │
                              ▼  depends only on
                        Linux kernel ABI
```

Each tier may call **downward only**. Tier 1 `fopen` calls Tier 2 `open` calls
Tier 3 `__cm_syscall2(SYS_openat, …)`. No upward calls; no `libcm_*` build-host
dependency anywhere in shipped code (§1.4).

### 3.1 Tier 1 — ISO C23 hosted

The full C23 standard library. Highlights and the non-obvious requirements:

- **`<stdio.h>` — full buffered stdio.** `FILE` with a buffer, fill/flush, the
  three buffering modes (`_IOFBF`/`_IOLBF`/`_IONBF`), `ungetc` pushback,
  wide/byte orientation, the `printf`/`scanf` family with **complete C23
  conversions** (incl. `%a`/`%A` hex-float, `wN`/`wfN` length modifiers for
  `_BitInt`, `%b` binary in C23). Correct flushing on `exit` (§4.3). Streams are
  lock-protected (`flockfile`/`funlockfile`, the `_unlocked` fast variants).
- **`<stdlib.h>` malloc family — a *real* allocator (§3.2).** Plus `qsort`
  (deterministic, see below), `bsearch`, `strtol`/`strtod` (correct rounding),
  `atexit`/`at_quick_exit`, `getenv`, `abort`, `_Exit`, `aligned_alloc`.
- **`<string.h>` / `<strings.h>`** — `mem*`, `str*`, `strn*`, optimized per-arch
  `memcpy`/`memmove`/`memset`/`memcmp`/`strlen` (the authoritative copies; §2.2).
- **`<math.h>`** — full `libm`. **Correctly-rounded** where the standard requires
  it (`sqrt`, `fma`, the basic ops); faithfully-rounded transcendentals with a
  documented ULP bound. Honors `<fenv.h>` rounding modes and exception flags.
  `_Float16`/`long double` (80-bit x87 on x86-64 SysV → CMIR `f80`; IEEE-128/quad
  on AArch64 per AAPCS → CMIR `f128`). Per the normative CMIR rule
  (`05-cmir.md` §11.1, cited by `07`), `f80` is x86-family-only; the verifier
  rejects it elsewhere. This is a large sub-component with its own conformance
  suite (§9).
- **`<time.h>`** — `clock`, `time`, `mktime`, `localtime`/`gmtime` (reentrant
  `_r` forms), `strftime`, `timespec_get`, `nanosleep` bridge; tz database
  handling. Determinism note: library *runtime* output legitimately depends on
  wall-clock; this is unrelated to the *toolchain's* build determinism contract
  (`02-support-and-determinism.md`) — `cmlibc` runtime time is not toolchain
  output.
- **`<threads.h>` + `<stdatomic.h>`** — C11/C23 threads (`thrd_*`, `mtx_*`,
  `cnd_*`, `tss_*`, `call_once`) implemented **on top of the pthread layer**
  (§5) so there is one threading core. `<stdatomic.h>` is mostly compiler
  intrinsics (`07-backend.md`); `cmlibc` provides the `__atomic_*` library
  fallbacks' *declarations* (impl in `cmrt`, §2.2) and `atomic_flag` helpers.
- **`<setjmp.h>`** — `setjmp`/`longjmp`, `sigsetjmp`/`siglongjmp`; per-arch
  `jmp_buf` save/restore in asm. Interacts with `cmrt`'s unwinder for cleanups
  (§4.4).
- **`<signal.h>`** — `signal`/`raise`, and via Tier 2 the full `sigaction`,
  `sigprocmask`, `sigaltstack`, real-time signals; the `__cm_restore` trampoline
  per arch.
- **`<locale.h>` — at least the `C`/`POSIX` locale and a **UTF-8** locale**
  (`DECISIONS.md` §C23 implies modern charset; brief calls for "locale at least
  C/UTF-8"). `setlocale`, `localeconv`; `<wchar.h>`/`<wctype.h>` multibyte
  conversion (`mbrtowc`/`wcrtomb`, `c8`/`c16`/`c32` for `<uchar.h>`), with UTF-8
  as the canonical multibyte encoding.
- **`<wchar.h>`/`<uchar.h>`** — wide and Unicode char support; `char8_t`/
  `char16_t`/`char32_t` conversions; wide stdio.
- **C23 specifics already supported by the headers:** `<stdckdint.h>` checked
  arithmetic (maps to compiler `__builtin_*_overflow`, `DECISIONS.md` §C23),
  `<stdbit.h>` bit utilities, `nullptr`/`unreachable()` come from `<stddef.h>`/
  the compiler, `_BitInt` printf modifiers, `[[…]]` attributes in our headers.

> **Header-set note.** `cmlibc` owns the *hosted* headers; the **freestanding
> headers** (`<stddef.h>`, `<stdint.h>`, `<stdbool.h>`, `<stdarg.h>`,
> `<float.h>`, `<limits.h>`, `<stdalign.h>`, `<stdnoreturn.h>`, `<iso646.h>`,
> `<stdckdint.h>`, `<stdbit.h>`) are **compiler-provided** by `cmcc` because
> their contents depend on target/compiler properties (`07-backend.md`). `cmlibc`
> references but does not duplicate them. See §6.

### 3.2 The allocator (a *real* malloc)

Not a toy. Design target: a modern, low-fragmentation, thread-scalable allocator
in the musl-`mallocng`/`tcmalloc`-lite spirit, with:

- **Size classes** with per-class freelists; small/medium/large split.
- **Per-thread caches** (or per-CPU arenas) to avoid lock contention on the hot
  path; a global lock or sharded locks for the slow path.
- **`mmap`-backed large allocations** returned directly to the kernel
  (`munmap` on free) above a threshold; arena/heap (`brk`/`mmap`) for the rest.
- **Alignment**: `malloc` returns max-aligned; `aligned_alloc`/`posix_memalign`
  honor arbitrary power-of-two alignment.
- **Hardening (flag-gated):** out-of-band metadata or guarded inline headers,
  freelist pointer mangling, double-free detection, optional guard pages — under
  a `MALLOC_*`/build-flag policy, off by default for speed in `-O` builds, on for
  the sanitizer/fuzz config (`11-build-and-test.md`).
- **`free(NULL)` no-op, `realloc` semantics, `calloc` overflow-checked
  (via `__builtin_mul_overflow`).**

```c
// ILLUSTRATIVE internal shape (standard ABI names exported, __cm_* internals).
void *malloc(size_t n);
void  free(void *p);
void *calloc(size_t nmemb, size_t size);   // overflow-checked
void *realloc(void *p, size_t n);
void *aligned_alloc(size_t align, size_t n);
int   posix_memalign(void **out, size_t align, size_t n);  // Tier 2 alias

// internal:
typedef struct __cm_heap   __cm_heap;       // arena/heap descriptor
typedef struct __cm_tcache __cm_tcache;     // per-thread cache (TLS, §4.5)
```

The allocator's correctness and fragmentation are gated by a dedicated stress/
fuzz suite (§9). It must be **async-signal-unsafe-aware** (malloc is not
async-signal-safe; documented).

### 3.3 Tier 2 — the POSIX layer

The POSIX surface needed to host real software and, ultimately, the kernel build:

- **`<unistd.h>`** — `read`/`write`/`close`/`lseek`/`pread`/`pwrite`,
  `fork`/`execve`/`_exit`/`pipe`/`dup`/`dup2`, `getpid`/`getppid`,
  `getcwd`/`chdir`, `sysconf`, `getopt`.
- **`<fcntl.h>`** — `open`/`openat`/`fcntl`/`creat`; flags.
- **`<sys/*>`** — `stat`/`fstat`/`lstat`/`statx`, `mmap`/`munmap`/`mprotect`/
  `madvise`, `socket`/`bind`/`connect`/`send`/`recv` (sockets), `wait`/`waitpid`/
  `wait4`, `ioctl`, `uio` (`readv`/`writev`), `resource` (`getrlimit`),
  `select`/`poll`/`epoll`, `inotify`, `sysinfo`. Scope-ordered (§7): the kernel
  build needs a *wide* `sys/*` surface (e.g. `perf`, exotic `ioctl`s); arbitrary
  software needs the common core; self-host needs only file/mem/process basics.
- **`pthread`** — see §5; the threading core.
- **`<dlfcn.h>`** — `dlopen`/`dlsym`/`dlclose`/`dladdr`/`dlerror`. **These tie
  directly to `cmld.so`** (`09-as-ld-loader.md`): `cmlibc` provides the `<dlfcn.h>`
  API as a thin façade that calls into the **dynamic loader's** exported runtime
  entry points (the loader owns the link map, symbol resolution, and `RTLD_*`
  semantics). See §5.7 and the contract in §8.
- **`<dirent.h>`, `<pwd.h>`/`<grp.h>`, `<netdb.h>`/resolver, `<termios.h>`,
  `<glob.h>`, `<fnmatch.h>`, `<regex.h>`** — the rest of the practical POSIX
  surface, scope-ordered.

### 3.4 Tier 3 — thin per-arch Linux syscall layer (musl model)

The bottom seam. **We depend on the kernel, not glibc** (`DECISIONS.md`
§Host/dev/CI). Structure mirrors musl:

- **Per-arch syscall stub** in asm/inline-asm (`__cm_syscall0..6`) that loads the
  syscall number and args into the arch's registers and executes the trap
  (`syscall` on x86-64; `svc #0` on AArch64), returning the raw kernel result.
- **Per-arch syscall number tables** (`SYS_*`) generated from the kernel ABI for
  x86-64 and AArch64 (co-equal, `DECISIONS.md` §Targets). Generation is
  deterministic and checked in / regenerated from kernel headers (build concern,
  `11-build-and-test.md`).
- **errno mapping**: kernel returns `-errno` in the result range
  `[-4095, -1]`; the wrapper detects that band, stores into the **TLS `errno`**
  (§4.2), and returns `-1` (or the syscall-specific error convention).
- **EINTR policy**: a documented restart policy (`SA_RESTART` vs explicit retry
  loops); cancellation points (§5.6) check the cancel flag around the trap.
- **vDSO**: optional fast-path for `clock_gettime`/`gettimeofday`/`getcpu` via
  the kernel-provided vDSO mapped at startup (found through `auxv`
  `AT_SYSINFO_EHDR`); falls back to the real syscall if absent.

```c
// cmlibc/arch/x86_64/syscall — ILLUSTRATIVE. raw kernel result; errno handled
// one layer up in the C wrapper.
static inline long __cm_syscall3(long n, long a, long b, long c) {
    long ret;
    __asm__ volatile ("syscall"
        : "=a"(ret)
        : "a"(n), "D"(a), "S"(b), "d"(c)
        : "rcx", "r11", "memory");
    return ret;     // negative => -errno
}
```

> **Alpine/musl as reference (`DECISIONS.md` §Host/dev/CI).** Because the dev/CI
> environment is Alpine (musl-based) under QEMU, musl is our **behavioral
> reference** for syscall semantics and a **minimal libc to diff against** — not
> a dependency. Conformance tests diff `cmlibc` behavior against musl and glibc
> where they agree (§9).

---

## 4. Startup flow, process lifecycle, and TLS

### 4.1 `crt0 → __libc_start_main → main`

```
   kernel exec()  ──►  _start            (cmrt/crt1.o, naked asm, per-arch)
                          │  read argc/argv/envp/auxv off entry stack;
                          │  align stack; (static-PIE: self-relocate)
                          ▼
                       __libc_start_main  (cmlibc — the libc bootstrap shim)
                          │  1. set up environ from envp
                          │  2. parse auxv (page size, vDSO, AT_RANDOM, hwcap)
                          │  3. __cm_tls_init  (set up TLS / thread pointer, §4.5)
                          │  4. __cm_stdio_init (stdin/stdout/stderr FILE objects)
                          │  5. install __cm_init_ssp (stack-guard from AT_RANDOM)
                          │  6. run __libc_csu_init / .init_array (ctors, crtbegin)
                          │  7. atexit-register stdio flush + fini handlers
                          ▼
                       main(argc, argv, envp)   (user code)
                          │  returns int  (or calls exit())
                          ▼
                       exit(status)        (§4.3)
```

`__libc_start_main`'s exact prototype follows the platform ABI we adopt (the
glibc/musl shape: `int __libc_start_main(int (*main)(int,char**,char**), int
argc, char **argv, void (*init)(void), void (*fini)(void), void
(*rtld_fini)(void), void *stack_end)`). `rtld_fini` is non-NULL only for
dynamically linked programs (set by `cmld.so`, `09-as-ld-loader.md`) and is
registered to run loader finalizers at exit.

### 4.2 `errno` and `environ`

- **`errno`** is a **thread-local** `int` (C11/C23 requires `errno` be
  per-thread). It is exposed via the standard `errno` macro expanding to
  `(*__errno_location())`, where `__errno_location()` returns `&` the TLS slot
  (§4.5). The Tier-3 syscall wrappers write it on error.
- **`environ`** is the global `char **environ`, initialized by
  `__libc_start_main` from `envp`. `getenv`/`setenv`/`putenv`/`unsetenv` operate
  on it; `setenv` may reallocate the array (allocator-backed, with the documented
  thread-safety caveats POSIX allows).

### 4.3 `atexit`, exit, and stdio flush-at-exit

- **`atexit`/`at_quick_exit`** register handlers in a LIFO list (dynamically
  grown; at least 32 guaranteed per C standard, effectively unbounded). The
  registry is lock-protected.
- **`exit(status)`** runs, in order: (1) all `atexit` handlers LIFO; (2)
  `__cm_stdio_flush_all` — flush *and close* every open `FILE` (this is the
  **stdio-flush-at-exit** contract); (3) `_fini`/`.fini_array` destructors via
  the `crtend` glue and `rtld_fini`; (4) `_exit(status)` → `exit_group` syscall.
- **`_Exit`/`_exit`** skip all of the above and trap directly to the kernel
  (no flush) — required by the standard.
- **`quick_exit`** runs `at_quick_exit` handlers then `_Exit` (no stdio flush).
- **`abort`** raises `SIGABRT`; if uncaught, terminates without flush.

> Ordering invariant: the stdio flush registration is installed by
> `__libc_start_main` (step 7 above) *before* `main` runs, so that even a `main`
> that calls neither `exit` nor `return` cleanly (but reaches the `_start`
> epilogue's call to `exit`) flushes correctly.

### 4.4 `setjmp`/`longjmp` and `cleanup`

- `setjmp` saves callee-saved registers + SP + return address into `jmp_buf`
  (per-arch asm). `longjmp` restores them and resumes.
- When a `longjmp` target frame is *below* one or more `__attribute__((cleanup))`
  scopes, those cleanups **must run**. The backend (`07-backend.md`) emits the
  cleanups either inline on the explicit exit edges *or*, for the non-local
  `longjmp` case, marks frames with CFI/cleanup metadata that `cmrt`'s
  `_Unwind_ForcedUnwind` (§2.3) walks. `longjmp` therefore, in the presence of
  cleanups, routes through the forced-unwind path rather than a bare register
  restore.
- This is the **only** EH-ish machinery in the C-only world; it is *not* C++
  exceptions (`DECISIONS.md` §Architecture posture). `sigsetjmp`/`siglongjmp`
  additionally save/restore the signal mask via `sigprocmask`.

### 4.5 TLS via the loader

**Thread-local storage is set up cooperatively between `cmlibc` and `cmld.so`**
(`09-as-ld-loader.md` owns the loader side):

- The **static TLS block** layout (the `.tdata`/`.tbss` images and their sizes/
  alignments) comes from the linked image's `PT_TLS` program header, produced by
  `cmld` (`09-as-ld-loader.md`).
- For the **main thread**, `__cm_tls_init` (called from `__libc_start_main`)
  allocates and initializes the TLS block and sets the **thread pointer** (`%fs`
  base on x86-64 via `arch_prctl`; `TPIDR_EL0` on AArch64). For **dynamically
  linked** programs, `cmld.so` has already computed module TLS offsets and the
  `__tls_get_addr` machinery; `cmlibc`'s init defers to the loader's view.
- For **spawned threads** (§5), `pthread_create` allocates each new thread's TLS
  block (copying `.tdata` init image), its `pthread` descriptor, and its stack,
  then sets the new thread's thread pointer before entry.
- TLS access models: the compiler/backend emit the chosen TLS model
  (`local-exec`/`initial-exec`/`general-dynamic`, `07-backend.md`);
  `general-dynamic` calls `__tls_get_addr`, which is **owned by `cmld.so`** for
  dynamic modules and provided trivially by `cmlibc` for fully static images.
  The `errno`/`tcache`/`pthread-self` TLS slots use `initial-exec`/`local-exec`
  for speed.

```c
// ILLUSTRATIVE TLS / thread-pointer plumbing.
void  __cm_tls_init(void *aux);            // main-thread TLS; called from start_main
int  *__errno_location(void);              // returns &TLS errno
struct __cm_pthread *__cm_self(void);      // current thread descriptor (via TP)
// __tls_get_addr is provided by cmld.so for dynamic modules (09-as-ld-loader.md).
```

> **Cross-doc dependency (load-bearing):** the **TLS ABI and `__tls_get_addr`
> ownership** must be agreed between this doc and `09-as-ld-loader.md`. This doc
> asserts: loader owns dynamic-module TLS offsets + `__tls_get_addr`; libc owns
> TLS block allocation/init for the main thread and for `pthread_create`d
> threads, and owns the `errno`/`self`/`tcache` slots. Flagged in §Open
> questions for the critic.

---

## 5. Threads (`pthread`) — the concurrency core

`pthread` is the single threading implementation; `<threads.h>` (C11/C23) is a
thin shim over it (§3.1). Built directly on Linux primitives (the musl model):

- **`pthread_create`** → `clone(2)` with `CLONE_VM|CLONE_FS|CLONE_FILES|
  CLONE_SIGHAND|CLONE_THREAD|CLONE_SETTLS|CLONE_PARENT_SETTID|
  CLONE_CHILD_CLEARTID`, allocating stack + guard page + TLS + descriptor (§4.5).
- **Mutexes / condvars / rwlocks / semaphores** built on **`futex(2)`**:
  fast uncontended path entirely in userspace via atomics (`07-backend.md`
  intrinsics), kernel only on contention. Normal/recursive/errorcheck mutex
  types; priority-inheritance variants later (scope-ordered, §7).
- **`pthread_join`/`pthread_detach`** via the `CHILD_CLEARTID` futex wake.
- **`pthread_once`**, **`pthread_key_*`** (TSD on top of TLS), **barriers**,
  **spinlocks**.
- **Cancellation (§5.6)** uses `cmrt`'s forced-unwind (§2.3) to run cleanup
  handlers (`pthread_cleanup_push/pop`) — the second legitimate user of the
  unwinder besides `longjmp`/`cleanup`.
- **`<dlfcn.h>` (§5.7)** is implemented as a façade over `cmld.so`'s runtime
  entry points; thread-safety of `dlopen` is the loader's concern with libc
  holding no global link state.

```c
// ILLUSTRATIVE. Standard POSIX names; __cm_* internals.
int pthread_create(pthread_t *, const pthread_attr_t *,
                   void *(*start)(void *), void *arg);
int pthread_join(pthread_t, void **retval);
int pthread_mutex_lock(pthread_mutex_t *);     // futex fast path
// internal:
long __cm_futex(int *uaddr, int op, int val, const struct timespec *to);
```

`<stdatomic.h>` atomics are compiler intrinsics (`07-backend.md`); the library
relies on them and provides only the out-of-line `__atomic_*` fallbacks
(impl in `cmrt`, §2.2) and `atomic_flag` test-and-set helpers.

---

## 6. Freestanding subset (kernel-style / bare-metal)

Per `DECISIONS.md` §Freestanding and §GNU (kernel target), `cmlibc`/`cmrt`
must support `-ffreestanding`, custom entry points, and **kernel-style no-libc
builds**.

### 6.1 What "freestanding" means here

A **freestanding** translation environment (C23 §4) requires only the
*compiler-provided* headers (`<stddef.h>`, `<stdint.h>`, `<stdbool.h>`,
`<stdarg.h>`, `<float.h>`, `<limits.h>`, `<stdalign.h>`, `<stdnoreturn.h>`,
`<iso646.h>`, `<stdckdint.h>`, `<stdbit.h>`) — these come from **`cmcc`**
(§3.1 note, `07-backend.md`), **not** from `cmlibc`. A freestanding program
supplies its own entry and uses **no** hosted library functions except the four
the standard *still* implicitly permits the compiler to require:
`memcpy`, `memmove`, `memset`, `memcmp` (codegen lowering targets).

### 6.2 What `cm` provides for freestanding builds

- **From `cmrt`:** the **weak `mem*` fallbacks** (§2.2) and the compiler
  builtins/helpers (`__divti3`, soft-float, etc.) — needed by *any* compiled
  code regardless of hosting. A **custom-entry** path: `-nostartfiles` suppresses
  `crt1`, the program defines its own `_start`/entry; `crtbegin`/`crtend` may
  still be injected for `.init_array` unless `-nostdlib`. **No syscall layer, no
  `__libc_start_main`** in a true freestanding/kernel build.
- **From `cmlibc`:** a **freestanding-safe header subset** and a small set of
  pure, no-syscall routines that are legal freestanding (string/memory ops that
  don't touch the OS, `<stdbit.h>`/`<stdckdint.h>` inlines). These are compiled
  with **no dependency on Tier 2/Tier 3** so they link into a kernel image.
- **No malloc, no stdio, no threads, no syscalls** are pulled in unless the
  program explicitly uses them and is hosted.

### 6.3 Kernel-style builds (capstone)

Building the **Linux kernel** (the far-horizon capstone, `DECISIONS.md`
§Honest scope) is the extreme freestanding case: the kernel supplies its *own*
everything (its own `memcpy`, its own startup, its own "libc-like" internals)
and forbids the userspace libc. For that target, `cm`'s contribution from this
doc is narrow and precise:

- the **compiler-helper set** (`cmrt` builtins) the kernel's compiled code calls;
- the **`mem*` lowering targets** (the kernel provides its own strong versions,
  so ours must be weak / suppressible);
- **zero** Tier-1/2/3 `cmlibc` linkage (`-ffreestanding -nostdlib`).

The hard part of the kernel build is the **compiler/assembler/linker**
(inline-asm constraints, `asm goto`, exotic attributes, linker scripts — owned by
`04`/`07`/`09`), **not** the runtime. This doc's responsibility for the kernel
gate is only: *don't inject anything, and provide exactly the helper symbols its
codegen needs.*

---

## 7. Scope ordering (subset → self-host → arbitrary → kernel)

This is the **ordering deliverable** the brief asks for: which subset of
`cmrt`/`cmlibc` is needed at each milestone tier (sequenced against
`12-roadmap.md`). Smaller set first.

### 7.1 Tier S0 — minimal "hello, runnable" (first vertical slice)

`DECISIONS.md` §Targets: Linux/x86-64/ELF/**static**. Needed to make *any*
emitted binary run and print:

- `cmrt`: `crt1.o`, `crtbegin.o`/`crtend.o`; the `__int128`/64-bit int helpers
  the backend emits; weak `mem*`.
- `cmlibc`: `__libc_start_main`; Tier-3 syscall stub for x86-64 + the handful of
  syscalls `write`/`exit_group`/`brk`/`mmap`; `errno` TLS; minimal `<stdio.h>`
  (`fputs`/`puts`/`write`-backed `printf` core); `exit`/`atexit`/stdio-flush;
  `memcpy`/`memset`/`strlen`. Static link only (no loader yet).

### 7.2 Tier S1 — self-host (`cmcc` builds `cm`)

The toolchain is C23 host code; to compile **itself** (stage1→stage2,
`DECISIONS.md` §Bootstrap) the libc must support **everything the toolchain
sources use**. That is broad but bounded — it is the C23 + modest POSIX surface
`libcm_support`/`cmcc`/`cmld` actually call:

- **Full `<stdio.h>`** (buffered, `printf`/`fprintf`/`snprintf` families,
  file open/read/write/seek/close), **the real malloc** (§3.2; arenas in
  `libcm_support` sit on top of it), full `<string.h>`/`<stdlib.h>`,
  `<errno.h>`, `qsort`/`bsearch`, `<time.h>` basics, `<ctype.h>`.
- **POSIX**: `open`/`read`/`write`/`close`/`stat`/`mmap`/`getcwd`/`rename`
  (atomic file write, `02-support-and-determinism.md`), `getenv`
  (`SOURCE_DATE_EPOCH`, `02`), `fork`/`execve`/`wait` (the driver shelling out to
  `cmas`/`cmld`, `01-architecture.md` §7).
- **`<setjmp.h>`** if the toolchain uses it for error recovery; threads **only if**
  the toolchain parallelizes (`02-support-and-determinism.md` §parallel codegen)
  — otherwise deferred.
- This is the **bootstrap-critical** set. **Coordination with `12-roadmap.md`:**
  the stage2 ≡ stage3 self-host gate (`DECISIONS.md` §Bootstrap) cannot pass
  until *this* subset is complete and itself compiles under `cmcc`. See §8 on the
  bootstrap-libc role and the coordination point.

### 7.3 Tier S2 — arbitrary standard software

Compile "essentially any standard C software" (`DECISIONS.md` §Mission):

- **Complete C23 hosted library** (all of §3.1, including full `libm` with
  correct rounding, `<locale.h>` C/UTF-8, `<wchar.h>`, `<threads.h>`/
  `<stdatomic.h>`, `<signal.h>`).
- **Full POSIX Tier 2** (§3.3): the broad `sys/*`, `pthread`, sockets, `dlfcn`
  (with `cmld.so` for **dynamic linking**, §5.7), `dirent`, `termios`, `regex`,
  resolver.
- This is where the **dynamic loader** (`09-as-ld-loader.md`) becomes a hard
  dependency (dynamic executables, `dlopen`).

### 7.4 Tier S3 — the Linux kernel (capstone)

Per §6.3 and `DECISIONS.md` §Honest scope: **almost no runtime** — the helper
set + weak `mem*` + `-ffreestanding -nostdlib`. The runtime is the *easy* part of
this gate; the compiler/asm/linker are the hard part. Listed last because the
kernel needs the *least* from `cmlibc` but the *most* from everything else.

```
   set size:   S0  ⊂  S1 (self-host)  ⊂  S2 (arbitrary sw)   ;   S3 (kernel) ⊄ chain
                                                                   (it needs almost none of cmlibc,
                                                                    but all of cmcc/cmas/cmld)
```

---

## 8. Interfaces to other components (and the bootstrap-libc role)

| Counterpart | Interface | Direction | Doc |
|---|---|---|---|
| `cmcc` backend | emits calls to `cmrt` helper ABI names; emits `.init_array`/CFI/TLS-model that `cmrt`/`cmlibc` startup consume; provides freestanding headers | backend → runtime | `07-backend.md` |
| `cmcc` driver | injects `crt*`/`libc.{a,so}` at link; honors `-nostdlib`/`-nostartfiles`/`-ffreestanding`/`-static`/`-shared`/dynamic-linker path | driver → link | `01-architecture.md` §7.2.5 |
| `cmld` | produces `PT_TLS`, `.init_array`/`.fini_array`, `.eh_frame_hdr`, dynamic-linker path; static-PIE relocs `rcrt1` applies | linker → runtime images | `09-as-ld-loader.md` |
| `cmld.so` | **owns**: dynamic-module TLS offsets + `__tls_get_addr`, link map, `RTLD_*` symbol resolution, lazy binding, `rtld_fini`. `cmlibc` `<dlfcn.h>` is a **façade** over the loader's runtime entry points; `crt1` defers `rtld_fini` | loader ↔ libc | `09-as-ld-loader.md` |
| `libcm_object` | shares the **DWARF CFI reader** logic (read-only) used by the unwinder's interpreter; defines ELF section names `cmrt`/`cmlibc` startup relies on | format ↔ runtime | `08-formats-binutils.md` |
| `libcm_support` | **build-host only**; `cmrt`/`cmlibc` self-tests may use its freestanding arena/containers with an injected page allocator. **Shipped runtime never links `libcm_*`.** | (tests only) | `02-support-and-determinism.md` §freestanding |
| `12-roadmap.md` | the scope tiers of §7 map onto milestones; the self-host gate depends on Tier S1 completeness | scope ↔ schedule | `12-roadmap.md` |

### 8.1 Bootstrap-libc role — coordination with `12-roadmap.md`

The brief asks to **coordinate the bootstrap libc role with `12`**. The chain
(`DECISIONS.md` §Bootstrap):

```
   stage0 = cmcc built by host gcc/clang   ── uses the HOST libc (glibc/musl on
                                               Alpine); cmlibc not yet required.
   stage1 = cm built by stage0 cmcc        ── links against the HOST libc for the
                                               TOOLCHAIN binaries; cmlibc is being
                                               compiled but need not yet host cm.
   stage2 = cm built by stage1 (+ cmlibc)  ── the toolchain binaries now link
                                               against OUR cmlibc. cmlibc must here
                                               support the Tier S1 self-host subset
                                               (§7.2) AND itself compile under cmcc.
   stage3 = cm built by stage2             ── stage2 ≡ stage3 bit-identical
                                               (DECISIONS.md §Determinism) is the
                                               self-host gate.
```

The **transition point** is stage1→stage2: that is when `cmlibc` stops being
"a thing we compile" and becomes "the libc the toolchain *runs on*." Two
coordination obligations land on `12-roadmap.md`:

1. **Sequencing.** `cmlibc` Tier S1 (§7.2) must be complete *before* the
   stage2 milestone, or stage2 cannot link against our libc. `12` owns the
   milestone date; this doc owns the *content* of the subset.
2. **Determinism.** Because stage2 links our libc, `cmlibc` itself must be a
   **deterministic** build artifact (`02-support-and-determinism.md`): no
   timestamps, no address-dependent codegen, sorted emitted tables. A
   non-reproducible `cmlibc` would break the stage2 ≡ stage3 gate. The runtime is
   thus inside the determinism contract for its *build*, even though its
   *runtime* behavior (time, randomness) is not.

> The brief also permits the **system `as`/`ld` scaffold** during bring-up
> (`DECISIONS.md` §Bootstrap; `01-architecture.md` §8). That is orthogonal to
> `cmlibc`: even when assembled/linked by the scaffold, the *library injected* is
> `cmlibc` from stage2 on. Scaffold removal and libc maturation are independent
> gates in `12`.

---

## 9. Testing approach (this component's scope)

Detailed cross-cutting strategy is `11-build-and-test.md`; here is what is
specific to the runtime. Overarching principle: **diff against musl and glibc**
(the Alpine reference, `DECISIONS.md` §Host/dev/CI) under `qemu-user`/the Alpine
VM, and gate by **named conformance suites** (`DECISIONS.md` §Honest scope).

- **C standard conformance.** Run a C library conformance suite (e.g. the
  open-posix / glibc / musl test corpora and our own per-function tests) covering
  every Tier-1 header. Each `-std=` lineage (C89…C23, `DECISIONS.md` §Standards)
  exercises the version-appropriate API.
- **`libm` accuracy.** ULP-bounded differential tests against a high-precision
  reference (e.g. MPFR-derived expected values, computed offline and checked in
  as golden data — determinism), per rounding mode in `<fenv.h>`. Correctly-
  rounded ops (`sqrt`/`fma`) tested for exact bit results.
- **Allocator stress/fuzz.** Randomized alloc/free/realloc workloads (multi-
  thread), fragmentation metrics, and **ASan/UBSan/our-sanitizer** runs
  (`11-build-and-test.md`) catching double-free/overflow; the hardened config
  tested separately.
- **Startup/lifecycle tests.** Assert: `.init_array` ctors run in order before
  `main`; `atexit` LIFO; **stdio flushed on `exit`/`return` but not `_Exit`**;
  `environ` reflects `envp`; `errno` is per-thread; static-PIE self-relocation
  produces a correct image.
- **Syscall-layer tests.** Per-syscall wrapper: correct register marshaling
  (x86-64 + AArch64), errno-band mapping, EINTR restart policy, vDSO fast-path ≡
  raw-syscall result.
- **Threads.** pthread/`<threads.h>` correctness (mutex/condvar/once/TSD),
  cancellation-runs-cleanups (exercising the `cmrt` unwinder), TLS isolation
  across threads, futex contention paths; run under the thread sanitizer
  (`11-build-and-test.md`).
- **Unwinder tests.** `longjmp`-through-`cleanup` runs cleanups in the right
  order; `pthread` cancellation cleanups run; CFI interpreter on hand-built FDEs;
  **explicitly assert no C++ EH path exists** (consistency with `DECISIONS.md`
  §Architecture posture).
- **Freestanding tests.** A `-ffreestanding -nostdlib` TU links with only the
  compiler-provided headers + `cmrt` helpers + weak `mem*`, and pulls in **zero**
  Tier-2/3 symbols (a link-time symbol-set assertion).
- **Determinism.** `cmlibc`/`cmrt` object outputs hashed across two builds/two
  machines must match (`02-support-and-determinism.md`); part of the
  stage2 ≡ stage3 gate (`12-roadmap.md`).
- **Self-host gate.** The capstone runtime test *is* stage2 ≡ stage3: the
  toolchain linked against `cmlibc` rebuilds itself bit-identically.

---

## 10. Failure modes and invariants

### 10.1 Invariants (this doc's)

1. **Invariant N (namespace), §1.3** — only standard, ABI-helper, and `__cm_*`
   names leak from shipped runtime objects; no toolchain `cm_*` name does.
2. **Kernel-only dependency** — shipped `cmrt`/`cmlibc` depend solely on the
   Linux syscall ABI; never on glibc/system libc; never on `libcm_*`. (§1.4)
3. **Helper-ABI compatibility** — `cmrt`'s `__div*`/`mem*`/atomic helpers use the
   conventional libgcc/compiler-rt names so our objects link against gcc/clang
   objects (external-compat, `DECISIONS.md` §Dual-format).
4. **C-only EH scope** — the unwinder serves *only* `cleanup` and
   `setjmp`/`longjmp`/cancellation; no C++ personality / `invoke` / landingpad
   (`DECISIONS.md` §Architecture posture).
5. **Flush-at-exit** — `exit`/normal `main` return flush+close all streams;
   `_Exit`/`quick_exit` do not. (§4.3)
6. **`errno` per-thread**; **`memcpy`/`memset` defined once (cmlibc strong, cmrt
   weak)**. (§4.2, §2.2)
7. **Deterministic build** — the runtime's *build outputs* obey the determinism
   contract; required for the stage2 ≡ stage3 gate. (§8.1,
   `02-support-and-determinism.md`)
8. **Scope monotonicity** — S0 ⊂ S1 ⊂ S2; the self-host gate needs ≥ S1. (§7)

### 10.2 Failure modes

| Failure | Where | Response |
|---|---|---|
| Unimplemented syscall/ABI on a target | Tier 3 | hard build/link error naming the missing `SYS_*`; never a silent stub returning bogus success |
| Duplicate `memcpy` (cmrt strong + cmlibc strong) | link | prevented by `cmrt`'s `memcpy` being **weak**; a strong/strong clash is a build bug |
| `longjmp` past a destroyed frame / no `setjmp` | runtime | UB per standard; debug/hardened build traps (`__cm_*` guard); release follows standard |
| Allocator metadata corruption (double-free/overflow) | malloc | hardened build aborts with a located message; release behavior documented |
| TLS not initialized before `errno` use | startup | ordering invariant (§4.1 step 3 before any wrapper) makes this impossible; a violation is an ICE-class startup bug |
| `dlopen` of a malformed `.so` | `<dlfcn.h>` façade | loader (`cmld.so`) reports via `dlerror`; libc surfaces it (§5.7) |
| Non-reproducible runtime object | CI | fails the determinism / stage2≡stage3 gate (treated as a correctness bug, `02`) |
| Freestanding TU pulls in a hosted symbol | link test (§9) | symbol-set assertion fails the build |

---

## 11. Cross-references

- `DECISIONS.md` — source of truth: component roles, C-only-forever, dual-format,
  determinism, bootstrap, musl/syscall model, targets (x86-64 + arm64 co-equal).
- `00-charter.md` — runtime/libc as first-class from-scratch deliverables;
  kernel-only dependency posture; freestanding scope.
- `01-architecture.md` — §2.2 (runtime deliverables), §7.2.5 (link-time
  injection), §8 (scaffold), the pipeline diagram terminating in `cmrt`/`cmlibc`.
- `02-support-and-determinism.md` — determinism contract (applies to runtime
  *build*); the freestanding arena/containers used by runtime *self-tests*;
  `SOURCE_DATE_EPOCH`; atomic file write.
- `07-backend.md` — what the backend lowers to (`cmrt` helpers), CFI/TLS-model/
  `.init_array` emission, compiler-provided freestanding headers, atomics
  intrinsics.
- `08-formats-binutils.md` — `libcm_object` shared CFI reader; ELF section names
  startup relies on; `.eh_frame_hdr`.
- `09-as-ld-loader.md` — **`cmld.so`** TLS-offset/`__tls_get_addr` ownership,
  `<dlfcn.h>` runtime entry points, `PT_TLS`/`init_array`/dynamic-linker-path
  production; static-PIE relocs.
- `11-build-and-test.md` — sanitizer/fuzz/conformance harness, musl/glibc diff
  under QEMU/Alpine, the determinism CI gates.
- `12-roadmap.md` — milestone sequencing of the §7 scope tiers; the
  stage2-needs-Tier-S1 coordination; scaffold-removal vs libc-maturation gates.

---

## Open questions

> **RESOLVED.** Every item below is adjudicated with a binding ruling in [`13-resolutions.md`](13-resolutions.md). The text is retained for rationale/traceability; where an item says "needs a decision / confirm / needs owner," read it as **decided in `13`** — consult that doc for the ruling.

These are tensions or under-specified points for the deeper docs / the
consistency critic; none *contradicts* `DECISIONS.md`, but each needs an owner.

1. **Namespace exception for standard symbols (flag for critic).** `DECISIONS.md`
   §Identity locks `cm_*` for "public C symbols," but `cmlibc` *must* export ISO
   C / POSIX names (`malloc`, `printf`, `open`) and ABI-fixed compiler-helper
   names (`__divti3`, `memcpy`). This doc resolves it (§1.3) by reading `cm_*` as
   governing the *toolchain's own API*, not the *library it ships to user
   programs*, and using the reserved `__cm_*` namespace for `cmlibc`'s internal
   non-standard symbols. **The critic should confirm this reading is acceptable
   and that no other doc assumes `cmlibc` exports `cm_`-prefixed standard names.**

2. **`__libc_start_main` / `crt0` ownership seam.** This doc places `crt0` in
   `cmrt` but `__libc_start_main` in `cmlibc`, creating a `cmrt → cmlibc`
   link-time reference. That is benign (both always co-linked in hosted links),
   but `01-architecture.md` lists `crt0` startup under `cmrt` without naming the
   shim's owner. Confirm no doc assumes `__libc_start_main` lives in `cmrt`.

3. **TLS ABI ownership split with `09-as-ld-loader.md`.** This doc asserts the
   loader owns dynamic-module TLS offsets + `__tls_get_addr` while libc owns
   main-thread/`pthread_create` TLS block allocation and the `errno`/`self`/
   `tcache` slots (§4.5). `09-as-ld-loader.md` does not yet exist; the split must
   be made *identical* in both docs. Load-bearing for any dynamic executable.

4. **`<dlfcn.h>` ↔ `cmld.so` runtime entry points.** §5.7/§8 make `<dlfcn.h>` a
   façade over loader runtime entry points, but the *exact* exported loader
   symbols (`__cm_dl_open`, link-map accessors, `dlerror` storage location) are a
   `09` decision. Until `09` exists, the façade boundary is asserted, not pinned.

5. **`long double` format per target.** x86-64 SysV uses 80-bit x87 (CMIR `f80`);
   AArch64 AAPCS treats `long double` as IEEE-128 quad (CMIR `f128`). `<math.h>`/
   `libm` and the printf hex-float code must handle both. `07-backend.md` owns the
   ABI choice and `05-cmir.md` §11.1 makes `f80` x86-family-only (normative; the
   verifier rejects `f80` under a non-x86 triple); this doc matches both.
   (Co-equal targets, `DECISIONS.md` §Targets.)

6. **Threads in the self-host subset (S1).** Whether stage2's `cmlibc` must
   include pthread depends on whether the toolchain parallelizes codegen
   (`02-support-and-determinism.md` mentions per-function parallel workers). If it
   does, `pthread` enters the bootstrap-critical Tier S1 (§7.2) earlier than
   otherwise. `12-roadmap.md` + `02` should pin this so the milestone sizing is
   right.

7. **C++ EH compatibility boundary (not a divergence).** The C-only rule means we
   never *emit* C++ EH, and the unwinder (§2.3) is C-scoped. If a user ever links
   a pure-C program against a third-party object built by gcc/clang that drags in
   GCC C++ EH (uncommon but possible via some library), our unwinder handles
   forced/cleanup unwinding but not C++ personality routines. Recorded as a
   compatibility limit consistent with `DECISIONS.md`, for `11`/`12` to decide
   whether it ever needs addressing.
