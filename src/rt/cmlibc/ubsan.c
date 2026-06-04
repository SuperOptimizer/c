// ubsan.c — minimal UBSan runtime for cm (-fsanitize=undefined).
//
// The compiler (src/codegen/cm_lower.c) inserts, on the cold path of each UB
// check, a call to one of the __ubsan_handle_<kind> entry points below with the
// failing source location. Each handler prints a one-line diagnostic of the form
//
//     <file>:<line>:<col>: runtime error: <kind>
//
// to stderr, increments a global failure counter, and then either continues
// (the default, "recover" mode) or aborts the process (trap mode). The compiler
// selects the mode by linking against either __ubsan_recover (default) or a unit
// that sets __ubsan_abort_on_error (under -fsanitize-trap / -fno-sanitize-
// recover the compiler emits a call to __ubsan_handle_<kind>_abort variants —
// here both share one body keyed by a per-call abort flag passed in the loc).
//
// This is intentionally tiny and freestanding: it talks to the kernel through
// write(2) only and uses abort() from stdlib.c. No printf, no malloc. The whole
// design is OPT-IN; nothing here runs unless the program was built with
// -fsanitize=undefined, so the default (non-sanitized) path is untouched.

#include "cm_internal.h"

// Process-wide count of UB reports (queryable from tests / a harness).
unsigned long __ubsan_error_count = 0;

// When non-zero, every handler aborts after printing. WEAK so that a program
// compiled with -fsanitize-trap / -fno-sanitize-recover can override it with a
// strong `int __ubsan_abort_on_error = 1;` definition the compiler emits; in the
// default (recover) build only this weak zero is present.
__attribute__((weak)) int __ubsan_abort_on_error = 0;

void abort(void);   // stdlib.c

// The compiler emits one of these per check site and passes its address. Keeping
// the location in a struct (instead of three scalar args) matches the classic
// UBSan ABI shape and keeps the per-site call cheap (one pointer argument).
typedef struct {
    const char *file;   // source path (may be null)
    unsigned    line;   // 1-based
    unsigned    col;    // 1-based
} __ubsan_source_location;

// --- tiny formatting helpers (no stdio dependency) ------------------------
static void ub_puts(const char *s) {
    if (!s) return;
    unsigned long n = 0;
    while (s[n]) n++;
    if (n) (void)write(2, s, n);
}

static void ub_putu(unsigned v) {
    char buf[12];
    int i = (int)sizeof buf;
    buf[--i] = '\0';
    if (v == 0) buf[--i] = '0';
    while (v) { buf[--i] = (char)('0' + (v % 10u)); v /= 10u; }
    ub_puts(buf + i);
}

// The common report body. `kind` is a stable human string; `loc` locates the op.
static void ub_report(const __ubsan_source_location *loc, const char *kind) {
    __ubsan_error_count++;
    if (loc && loc->file) {
        ub_puts(loc->file);
        ub_puts(":");
        ub_putu(loc->line);
        ub_puts(":");
        ub_putu(loc->col);
        ub_puts(": ");
    }
    ub_puts("runtime error: ");
    ub_puts(kind);
    ub_puts("\n");
    if (__ubsan_abort_on_error) abort();
}

// --- the public handler set (names mirror the §11 / classic-UBSan kinds) ---
// Each is a cold-path callee; the hot path is the inline compare + branch the
// compiler emits. Signatures take the loc blob plus (for arithmetic) nothing
// else — the diagnostic deliberately omits operand values to keep call sites
// uniform and the runtime trivial; the kind + location pinpoint the bug.

#define UB_HANDLER(name, text) \
    void __ubsan_handle_##name(const __ubsan_source_location *loc) { \
        ub_report(loc, text); \
    }

UB_HANDLER(add_overflow,       "signed integer overflow in addition")
UB_HANDLER(sub_overflow,       "signed integer overflow in subtraction")
UB_HANDLER(mul_overflow,       "signed integer overflow in multiplication")
UB_HANDLER(negate_overflow,    "signed integer overflow in negation")
UB_HANDLER(divrem_overflow,    "signed division overflow (INT_MIN / -1)")
UB_HANDLER(divrem_zero,        "division by zero")
UB_HANDLER(shift_oob,          "shift exponent out of range")
UB_HANDLER(null_deref,         "null pointer dereference")
UB_HANDLER(misaligned,         "misaligned pointer access")
UB_HANDLER(out_of_bounds,      "array index out of bounds")
UB_HANDLER(unreachable,        "execution reached __builtin_unreachable()")
UB_HANDLER(bool_load,          "value is not a valid _Bool (0 or 1)")
UB_HANDLER(vla_bound,          "variable-length array bound is not positive")

#undef UB_HANDLER
