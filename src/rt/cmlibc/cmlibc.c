// cmlibc.c — the cm freestanding C library (docs/10), umbrella translation unit.
//
// M9a restructured cmlibc into per-header translation units under
// src/rt/cmlibc/ (errno.c, syscall.c, string.c, ctype.c, stdlib.c, stdio.c,
// math.c, startup.c) per docs/10's 3-tier model (ISO C23 API -> internal ->
// thin per-arch Linux syscall layer, musl-style).
//
// The self-host bootstrap (tests/bootstrap/run_selfhost.sh) cross-builds cmlibc
// as a SINGLE object _cmlibc.o by compiling this one file. To keep that working
// while still physically splitting the source, this umbrella TU #includes the
// per-header .c files. (When the build graph learns to compile each TU
// separately and archive them into libc.a, these includes become a Makefile.)
//
// Posture (docs/10 §1): cmlibc is a runtime output of the toolchain. During
// bring-up it is built by the host cross-compiler (clang -target *-linux),
// since printf requires C variadics cmcc does not yet *define* (it can call
// them). cmlibc is a fixed artifact linked identically into stage1/2/3 tool
// binaries, so it does not perturb the self-host determinism gate.
//
// Freestanding: includes NO system headers beyond the compiler freestanding set
// (stdint/stddef/stdarg via cm_internal.h); compiles under -ffreestanding
// -nostdinc.

#include "errno.c"
#include "syscall.c"
#include "string.c"
#include "ctype.c"
#include "math.c"
#include "stdlib.c"
#include "stdio.c"
#include "signal.c"
#include "time.c"
#include "atomic.c"
#include "threads.c"
#include "locale.c"
#include "wchar.c"
#include "complex.c"
#include "startup.c"
#include "ubsan.c"
#include "asan.c"
#include "backtrace.c"
#include "pgo.c"
