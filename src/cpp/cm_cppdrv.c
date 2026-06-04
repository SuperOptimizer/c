// cm_cppdrv.c — the reusable cm preprocessor driver (docs/04 §4.11).
//
// Extracted from cmcpp_main.c so cmcpp and cmparse share one preprocessor.
// All output bytes go through cm_textout/cm_bytesink (no host printf); all
// storage is arena-owned; no global mutable state (docs/02 §7, docs/13 §00-OQ4).

#if defined(__APPLE__)
#  define _DARWIN_C_SOURCE 1
#else
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include "cm_cppdrv.h"

#include <stdlib.h>
#include <string.h>

#include "cm_bytesink.h"
#include "cm_textout.h"
#include "cm_io.h"
#include "cm_diag.h"

// Diagnostic ids local to the driver (stable for golden tests).
enum {
    CM_DIAG_DRV_OPEN = 4400,
    CM_DIAG_DRV_INCLUDE_DEPTH,
    CM_DIAG_DRV_UNTERMINATED_COND,
    CM_DIAG_DRV_EMBED_NOT_FOUND,
};
enum { CM_DRV_WGROUP_NONE = 0 };

#define CM_DRV_MAX_INCLUDE_DEPTH 200u

// ---------------------------------------------------------------------------
// Small helpers.
// ---------------------------------------------------------------------------
static cm_strid drv_intern(cm_cppdrv *d, const char *s, size_t n) {
    return cm_intern(d->in, s, n);
}
static cm_strid drv_intern_cstr(cm_cppdrv *d, const char *s) {
    return cm_intern_cstr(d->in, s);
}
static cm_strid drv_dirname(cm_cppdrv *d, const char *path, size_t len) {
    size_t slash = len;
    for (size_t i = len; i > 0; i--) {
        if (path[i - 1] == '/') { slash = i - 1; break; }
    }
    if (slash == len) return drv_intern_cstr(d, "");
    return drv_intern(d, path, slash);
}

// ---------------------------------------------------------------------------
// File registry + srcmgr view.
// ---------------------------------------------------------------------------
static uint32_t drv_register_file(cm_cppdrv *d, const char *name,
                                  const char *data, size_t size,
                                  uint32_t inc_level, bool is_system,
                                  size_t found_slot) {
    cm_cppdrv_file f = {
        .name = drv_intern_cstr(d, name),
        .dir  = drv_dirname(d, name, strlen(name)),
        .data = data,
        .size = size,
        .loc_base = d->next_loc_base,
        .inc_level = inc_level,
        .found_slot = found_slot,
        .is_system = is_system,
    };
    d->next_loc_base += (uint32_t)size + 1u;
    cm_vec_push_value(&d->files, &f);
    d->sm_valid = false;
    return (uint32_t)(d->files.len - 1);
}

void cm_cppdrv_rebuild_srcmgr(cm_cppdrv *d) {
    size_t n = d->files.len;
    d->sm_files = CM_ARENA_NEW_N(d->arena, cm_src_file, n ? n : 1);
    d->sm_bases = CM_ARENA_NEW_N(d->arena, size_t, n ? n : 1);
    for (size_t i = 0; i < n; i++) {
        cm_cppdrv_file *f = &CM_VEC_AT(&d->files, cm_cppdrv_file, i);
        d->sm_files[i].name = cm_intern_str(d->in, f->name, nullptr);
        d->sm_files[i].data = f->data;
        d->sm_files[i].size = f->size;
        d->sm_bases[i] = f->loc_base;
    }
    d->sm_count = n;
    d->sm.files = d->sm_files;
    d->sm.bases = d->sm_bases;
    d->sm.file_count = n;
    d->sm_valid = true;
}

static const cm_cppdrv_file *drv_file_of_loc(const cm_cppdrv *d, cm_loc l) {
    if (l.raw == 0) return nullptr;
    const cm_cppdrv_file *best = nullptr;
    for (size_t i = 0; i < d->files.len; i++) {
        const cm_cppdrv_file *f =
            &CM_VEC_AT((cm_vec *)&d->files, cm_cppdrv_file, i);
        if (l.raw >= f->loc_base && l.raw <= f->loc_base + (uint32_t)f->size) {
            best = f;
        }
    }
    return best;
}

static uint32_t drv_line_of_loc(const cm_cppdrv *d, cm_loc l) {
    const cm_cppdrv_file *f = drv_file_of_loc(d, l);
    if (!f) return 0;
    uint32_t off = l.raw - f->loc_base;
    if (off > (uint32_t)f->size) off = (uint32_t)f->size;
    uint32_t line = 1;
    for (uint32_t i = 0; i < off; i++) {
        if (f->data[i] == '\n') line++;
    }
    return line;
}

// ---------------------------------------------------------------------------
// Macro builtin host hooks.
// ---------------------------------------------------------------------------
static cm_strview drv_hook_file(void *ctx, cm_loc loc) {
    cm_cppdrv *d = ctx;
    const cm_cppdrv_file *f = drv_file_of_loc(d, loc);
    if (!f) return CM_SV("<built-in>");
    size_t len = 0;
    const char *s = cm_intern_str(d->in, f->name, &len);
    return (cm_strview){ .ptr = s, .len = len };
}
static bool drv_macro_resolver(void *ctx, cm_loc loc, cm_loc *out_spelling,
                               cm_loc *out_expansion, cm_strview *out_name) {
    const cm_macro_engine *me = ctx;
    cm_macro_prov p = cm_macro_provenance(me, loc);
    if (!p.found) return false;
    if (out_spelling)  *out_spelling  = p.spelling;
    if (out_expansion) *out_expansion = p.expansion;
    if (out_name)      *out_name      = p.macro_name;
    return true;
}
static uint32_t drv_hook_line(void *ctx, cm_loc loc) {
    return drv_line_of_loc((cm_cppdrv *)ctx, loc);
}
static uint32_t drv_hook_inclevel(void *ctx, cm_loc loc) {
    cm_cppdrv *d = ctx;
    const cm_cppdrv_file *f = drv_file_of_loc(d, loc);
    return f ? f->inc_level : 0;
}
static void drv_hook_date(void *ctx, char out[12]) {
    memcpy(out, ((cm_cppdrv *)ctx)->date_str, 12);
}
static void drv_hook_time(void *ctx, char out[9]) {
    memcpy(out, ((cm_cppdrv *)ctx)->time_str, 9);
}

// ---------------------------------------------------------------------------
// SOURCE_DATE_EPOCH -> deterministic __DATE__/__TIME__ (no host time()).
// ---------------------------------------------------------------------------
static void drv_compute_datetime(cm_cppdrv *d) {
    uint64_t epoch = 0;
    const char *e = getenv("SOURCE_DATE_EPOCH");
    if (e) {
        for (const char *p = e; *p >= '0' && *p <= '9'; p++) {
            epoch = epoch * 10u + (uint64_t)(*p - '0');
        }
    }
    uint64_t days = epoch / 86400u;
    uint64_t secs = epoch % 86400u;
    uint32_t hh = (uint32_t)(secs / 3600u);
    uint32_t mm = (uint32_t)((secs % 3600u) / 60u);
    uint32_t ss = (uint32_t)(secs % 60u);

    int64_t z = (int64_t)days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    uint64_t doe = (uint64_t)(z - era * 146097);
    uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = (int64_t)yoe + era * 400;
    uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint64_t mp = (5 * doy + 2) / 153;
    uint64_t day = doy - (153 * mp + 2) / 5 + 1;
    uint64_t month = mp < 10 ? mp + 3 : mp - 9;
    if (month <= 2) y += 1;

    static const char *mon[12] = { "Jan","Feb","Mar","Apr","May","Jun",
                                   "Jul","Aug","Sep","Oct","Nov","Dec" };
    const char *mn = mon[(month - 1) % 12];
    d->date_str[0] = mn[0]; d->date_str[1] = mn[1]; d->date_str[2] = mn[2];
    d->date_str[3] = ' ';
    d->date_str[4] = (day < 10) ? ' ' : (char)('0' + (day / 10) % 10);
    d->date_str[5] = (char)('0' + day % 10);
    d->date_str[6] = ' ';
    uint64_t yr = (uint64_t)y;
    d->date_str[7]  = (char)('0' + (yr / 1000) % 10);
    d->date_str[8]  = (char)('0' + (yr / 100) % 10);
    d->date_str[9]  = (char)('0' + (yr / 10) % 10);
    d->date_str[10] = (char)('0' + yr % 10);
    d->date_str[11] = '\0';

    d->time_str[0] = (char)('0' + (hh / 10) % 10);
    d->time_str[1] = (char)('0' + hh % 10);
    d->time_str[2] = ':';
    d->time_str[3] = (char)('0' + (mm / 10) % 10);
    d->time_str[4] = (char)('0' + mm % 10);
    d->time_str[5] = ':';
    d->time_str[6] = (char)('0' + (ss / 10) % 10);
    d->time_str[7] = (char)('0' + ss % 10);
    d->time_str[8] = '\0';
}

// ---------------------------------------------------------------------------
// Predefined object-like macros.
// ---------------------------------------------------------------------------
static void drv_define_object(cm_cppdrv *d, const char *name, const char *body) {
    cm_strid nm = drv_intern_cstr(d, name);
    size_t blen = strlen(body);
    char *buf = CM_ARENA_NEW_N(d->arena, char, blen + 1);
    memcpy(buf, body, blen + 1);
    uint32_t fid = drv_register_file(d, "<built-in>", buf, blen, 0, false,
                                     SIZE_MAX);
    cm_cppdrv_file *f = &CM_VEC_AT(&d->files, cm_cppdrv_file, fid);

    cm_lexer *lx = nullptr;
    if (cm_lex_create(&lx, d->arena, &d->lo, d->in, d->dg, buf, blen,
                      f->loc_base) != CM_OK) {
        return;
    }
    cm_vec body_toks; cm_vec_init(&body_toks, sizeof(cm_pptok), d->arena);
    for (;;) {
        cm_pptok t = cm_lex_next(lx);
        if (t.kind == CM_PPTOK_EOF || t.kind == CM_PPTOK_NEWLINE) break;
        cm_vec_push_value(&body_toks, &t);
    }
    cm_macro def = {
        .kind = CM_MACRO_OBJECT,
        .body = (const cm_pptok *)body_toks.data,
        .body_len = (uint32_t)body_toks.len,
    };
    (void)cm_macro_define(d->me, nm, &def);
}

static void drv_install_predefined(cm_cppdrv *d) {
    (void)cm_macro_define_builtin(d->me, drv_intern_cstr(d, "__FILE__"),
                                  CM_MACRO_BUILTIN_FILE);
    (void)cm_macro_define_builtin(d->me, drv_intern_cstr(d, "__LINE__"),
                                  CM_MACRO_BUILTIN_LINE);
    (void)cm_macro_define_builtin(d->me, drv_intern_cstr(d, "__DATE__"),
                                  CM_MACRO_BUILTIN_DATE);
    (void)cm_macro_define_builtin(d->me, drv_intern_cstr(d, "__TIME__"),
                                  CM_MACRO_BUILTIN_TIME);
    (void)cm_macro_define_builtin(d->me, drv_intern_cstr(d, "__COUNTER__"),
                                  CM_MACRO_BUILTIN_COUNTER);
    (void)cm_macro_define_builtin(d->me, drv_intern_cstr(d, "__INCLUDE_LEVEL__"),
                                  CM_MACRO_BUILTIN_INCLUDE_LEVEL);

    drv_define_object(d, "__STDC__", "1");
    drv_define_object(d, "__STDC_HOSTED__", "1");
    const char *ver = "202311L";
    switch (d->lo.std) {
        case CM_STD_C89: ver = nullptr; break;
        case CM_STD_C99: ver = "199901L"; break;
        case CM_STD_C11: ver = "201112L"; break;
        case CM_STD_C17: ver = "201710L"; break;
        case CM_STD_C23: ver = "202311L"; break;
    }
    if (ver) drv_define_object(d, "__STDC_VERSION__", ver);
    drv_define_object(d, "__STDC_UTF_16__", "1");
    drv_define_object(d, "__STDC_UTF_32__", "1");

    drv_define_object(d, "__x86_64__", "1");
    drv_define_object(d, "__LP64__", "1");
    drv_define_object(d, "__SIZEOF_INT__", "4");
    drv_define_object(d, "__SIZEOF_LONG__", "8");
    drv_define_object(d, "__SIZEOF_POINTER__", "8");
    drv_define_object(d, "__CHAR_BIT__", "8");
    drv_define_object(d, "__ORDER_LITTLE_ENDIAN__", "1234");
    drv_define_object(d, "__ORDER_BIG_ENDIAN__", "4321");
    drv_define_object(d, "__BYTE_ORDER__", "1234");

    // The 128-bit integer "builtin typedefs". gcc/clang predefine these as
    // typedef-names; libc headers (e.g. musl aarch64 <bits/signal.h>'s SIMD
    // vreg save area) use them directly. We provide them as object-like macros
    // mapping to the __int128 keyword the parser already understands, which is
    // the simplest deterministic, arch-independent way to satisfy those headers.
    drv_define_object(d, "__int128_t", "__int128");
    drv_define_object(d, "__uint128_t", "unsigned __int128");

    // GCC/Clang predefine the underlying type of each standard typedef as a
    // *_TYPE__ object-like macro; code and libc headers use them directly (e.g.
    // `void *malloc(__SIZE_TYPE__);`). The values match the LP64 SysV ABI shared
    // by both supported targets (x86_64 / aarch64 Linux).
    drv_define_object(d, "__SIZE_TYPE__",      "long unsigned int");
    drv_define_object(d, "__PTRDIFF_TYPE__",   "long int");
    drv_define_object(d, "__INTPTR_TYPE__",    "long int");
    drv_define_object(d, "__UINTPTR_TYPE__",   "long unsigned int");
    drv_define_object(d, "__WCHAR_TYPE__",     "int");
    drv_define_object(d, "__WINT_TYPE__",      "unsigned int");
    drv_define_object(d, "__CHAR16_TYPE__",    "short unsigned int");
    drv_define_object(d, "__CHAR32_TYPE__",    "unsigned int");
    drv_define_object(d, "__INT8_TYPE__",      "signed char");
    drv_define_object(d, "__UINT8_TYPE__",     "unsigned char");
    drv_define_object(d, "__INT16_TYPE__",     "short int");
    drv_define_object(d, "__UINT16_TYPE__",    "short unsigned int");
    drv_define_object(d, "__INT32_TYPE__",     "int");
    drv_define_object(d, "__UINT32_TYPE__",    "unsigned int");
    drv_define_object(d, "__INT64_TYPE__",     "long int");
    drv_define_object(d, "__UINT64_TYPE__",    "long unsigned int");
    drv_define_object(d, "__INTMAX_TYPE__",    "long int");
    drv_define_object(d, "__UINTMAX_TYPE__",   "long unsigned int");

    drv_define_object(d, "__cm__", "1");
    drv_define_object(d, "__cm_major__", "1");
    drv_define_object(d, "__cm_minor__", "0");

    // C11 memory_order constants, predefined by GCC/Clang as the integer values
    // the __atomic_* builtins accept (also used by <stdatomic.h> and the kernel).
    drv_define_object(d, "__ATOMIC_RELAXED", "0");
    drv_define_object(d, "__ATOMIC_CONSUME", "1");
    drv_define_object(d, "__ATOMIC_ACQUIRE", "2");
    drv_define_object(d, "__ATOMIC_RELEASE", "3");
    drv_define_object(d, "__ATOMIC_ACQ_REL", "4");
    drv_define_object(d, "__ATOMIC_SEQ_CST", "5");

    // <float.h> / <limits.h>-float compiler builtin macros. GCC/Clang predefine
    // the whole __*__ float-limits family; gcc's <float.h> is just `#define
    // FLT_MAX __FLT_MAX__` etc., so a program is unbuildable without these.
    // Values are IEEE-754 for the x86_64 SysV ABI: float = binary32, double =
    // binary64, long double = 80-bit x87 extended precision. The spellings
    // match gcc -dM exactly (including the F/L suffixes and decimal digits) so
    // that printf("%a") and float comparisons agree with gcc.
    drv_define_object(d, "__FLT_RADIX__", "2");
    drv_define_object(d, "__FLT_EVAL_METHOD__", "0");
    drv_define_object(d, "__FLT_EVAL_METHOD_TS_18661_3__", "0");
    drv_define_object(d, "__DECIMAL_DIG__", "21");

    // float (binary32)
    drv_define_object(d, "__FLT_MANT_DIG__",   "24");
    drv_define_object(d, "__FLT_DIG__",        "6");
    drv_define_object(d, "__FLT_MIN_EXP__",    "(-125)");
    drv_define_object(d, "__FLT_MIN_10_EXP__", "(-37)");
    drv_define_object(d, "__FLT_MAX_EXP__",    "128");
    drv_define_object(d, "__FLT_MAX_10_EXP__", "38");
    drv_define_object(d, "__FLT_DECIMAL_DIG__","9");
    drv_define_object(d, "__FLT_MAX__",        "3.40282346638528859811704183484516925e+38F");
    drv_define_object(d, "__FLT_NORM_MAX__",   "3.40282346638528859811704183484516925e+38F");
    drv_define_object(d, "__FLT_MIN__",        "1.17549435082228750796873653722224568e-38F");
    drv_define_object(d, "__FLT_EPSILON__",    "1.19209289550781250000000000000000000e-7F");
    drv_define_object(d, "__FLT_DENORM_MIN__", "1.40129846432481707092372958328991613e-45F");
    drv_define_object(d, "__FLT_HAS_DENORM__", "1");
    drv_define_object(d, "__FLT_HAS_INFINITY__", "1");
    drv_define_object(d, "__FLT_HAS_QUIET_NAN__", "1");

    // double (binary64)
    drv_define_object(d, "__DBL_MANT_DIG__",   "53");
    drv_define_object(d, "__DBL_DIG__",        "15");
    drv_define_object(d, "__DBL_MIN_EXP__",    "(-1021)");
    drv_define_object(d, "__DBL_MIN_10_EXP__", "(-307)");
    drv_define_object(d, "__DBL_MAX_EXP__",    "1024");
    drv_define_object(d, "__DBL_MAX_10_EXP__", "308");
    drv_define_object(d, "__DBL_DECIMAL_DIG__","17");
    drv_define_object(d, "__DBL_MAX__",        "((double)1.79769313486231570814527423731704357e+308L)");
    drv_define_object(d, "__DBL_NORM_MAX__",   "((double)1.79769313486231570814527423731704357e+308L)");
    drv_define_object(d, "__DBL_MIN__",        "((double)2.22507385850720138309023271733240406e-308L)");
    drv_define_object(d, "__DBL_EPSILON__",    "((double)2.22044604925031308084726333618164062e-16L)");
    drv_define_object(d, "__DBL_DENORM_MIN__", "((double)4.94065645841246544176568792868221372e-324L)");
    drv_define_object(d, "__DBL_HAS_DENORM__", "1");
    drv_define_object(d, "__DBL_HAS_INFINITY__", "1");
    drv_define_object(d, "__DBL_HAS_QUIET_NAN__", "1");

    // long double (80-bit x87 extended, x86_64 SysV)
    drv_define_object(d, "__LDBL_MANT_DIG__",   "64");
    drv_define_object(d, "__LDBL_DIG__",        "18");
    drv_define_object(d, "__LDBL_MIN_EXP__",    "(-16381)");
    drv_define_object(d, "__LDBL_MIN_10_EXP__", "(-4931)");
    drv_define_object(d, "__LDBL_MAX_EXP__",    "16384");
    drv_define_object(d, "__LDBL_MAX_10_EXP__", "4932");
    drv_define_object(d, "__LDBL_DECIMAL_DIG__","21");
    drv_define_object(d, "__LDBL_MAX__",        "1.18973149535723176502126385303097021e+4932L");
    drv_define_object(d, "__LDBL_NORM_MAX__",   "1.18973149535723176502126385303097021e+4932L");
    drv_define_object(d, "__LDBL_MIN__",        "3.36210314311209350626267781732175260e-4932L");
    drv_define_object(d, "__LDBL_EPSILON__",    "1.08420217248550443400745280086994171e-19L");
    drv_define_object(d, "__LDBL_DENORM_MIN__", "3.64519953188247460252840593361941982e-4951L");
    drv_define_object(d, "__LDBL_HAS_DENORM__", "1");
    drv_define_object(d, "__LDBL_HAS_INFINITY__", "1");
    drv_define_object(d, "__LDBL_HAS_QUIET_NAN__", "1");

    if (d->lo.gnu) {
        drv_define_object(d, "__GNUC__", "13");
        drv_define_object(d, "__GNUC_MINOR__", "0");
        drv_define_object(d, "__GNUC_PATCHLEVEL__", "0");
        drv_define_object(d, "__GNUC_STDC_INLINE__", "1");
    }
}

void cm_cppdrv_define(cm_cppdrv *d, const char *spec) {
    const char *eq = strchr(spec, '=');
    if (eq) {
        size_t nlen = (size_t)(eq - spec);
        char *nm = CM_ARENA_NEW_N(d->arena, char, nlen + 1);
        memcpy(nm, spec, nlen); nm[nlen] = '\0';
        drv_define_object(d, nm, eq + 1);
    } else {
        drv_define_object(d, spec, "1");
    }
}

void cm_cppdrv_undef(cm_cppdrv *d, const char *name) {
    cm_macro_undef(d->me, drv_intern_cstr(d, name));
}

// ---------------------------------------------------------------------------
// Reader: file stack + logical-line gathering + dispatch.
// ---------------------------------------------------------------------------
typedef struct {
    cm_lexer  *lx;
    uint32_t   file_id;
    cm_pptok   lookahead;
    bool       have_lookahead;
} cm_drv_frame;

typedef struct {
    cm_cppdrv   *d;
    cm_drv_frame stack[CM_DRV_MAX_INCLUDE_DEPTH + 1];
    size_t       depth;
    bool         pending_include;
    cm_resolved_header pending;
    bool         pending_is_next;
    // One-token seed for the streaming macro-expansion source: the first token
    // of a logical line is read by the main loop before expansion begins; it is
    // handed to the expander via this slot before the source pulls more tokens.
    bool         src_have_seed;
    cm_pptok     src_seed;
} cm_reader;

static cm_pptok reader_next(cm_reader *r) {
    cm_drv_frame *fr = &r->stack[r->depth - 1];
    if (fr->have_lookahead) {
        fr->have_lookahead = false;
        return fr->lookahead;
    }
    return cm_lex_next(fr->lx);
}
static cm_pptok reader_peek(cm_reader *r) {
    cm_drv_frame *fr = &r->stack[r->depth - 1];
    if (!fr->have_lookahead) {
        fr->lookahead = cm_lex_next(fr->lx);
        fr->have_lookahead = true;
    }
    return fr->lookahead;
}
static void reader_set_header_mode(cm_reader *r, bool on) {
    cm_drv_frame *fr = &r->stack[r->depth - 1];
    cm_lex_set_header_mode(fr->lx, on);
}

static void drv_diag(cm_cppdrv *d, cm_severity sev, uint32_t id, cm_loc at,
                     cm_strview msg, cm_strview arg, bool has_arg) {
    cm_diag_builder b = cm_diag_engine_begin(d->dg, sev, id, CM_DRV_WGROUP_NONE,
                                             false, at, msg);
    if (has_arg) cm_diag_arg_tok(&b, arg);
    cm_diag_span_primary(&b, cm_range_point(at), CM_SV(""));
    (void)cm_diag_engine_emit(d->dg, &b);
    if (sev >= CM_SEV_ERROR) d->had_error = true;
}

static cm_status reader_on_include(void *ctx, const cm_resolved_header *hdr,
                                   bool is_next, cm_loc at) {
    (void)at;
    cm_reader *r = ctx;
    r->pending_include = true;
    r->pending = *hdr;
    r->pending_is_next = is_next;
    return CM_OK;
}

// Directory of the file containing `at` (for the quote-form #include current-
// directory search, docs/04 §4.8). Empty view when unknown.
static cm_strview reader_cur_dir(void *ctx, cm_loc at) {
    cm_reader *r = ctx;
    cm_cppdrv *d = r->d;
    const cm_cppdrv_file *f = drv_file_of_loc(d, at);
    if (!f) return CM_SV("");
    size_t len = 0;
    const char *s = cm_intern_str(d->in, f->dir, &len);
    return (cm_strview){ .ptr = s, .len = len };
}

// Search-path slot the file containing `at` was resolved from, so an
// #include_next in it resumes after that slot (docs/04 §4.8). SIZE_MAX when
// unknown (primary input / cur-dir hit).
static size_t reader_cur_found_slot(void *ctx, cm_loc at) {
    cm_reader *r = ctx;
    cm_cppdrv *d = r->d;
    const cm_cppdrv_file *f = drv_file_of_loc(d, at);
    return f ? f->found_slot : SIZE_MAX;
}

static bool reader_push_file(cm_reader *r, const cm_resolved_header *hdr,
                             cm_loc at) {
    cm_cppdrv *d = r->d;
    if (r->depth > CM_DRV_MAX_INCLUDE_DEPTH) {
        drv_diag(d, CM_SEV_FATAL, CM_DIAG_DRV_INCLUDE_DEPTH, at,
                 CM_SV("#include nested too deeply"), CM_SV(""), false);
        return false;
    }
    size_t plen = 0;
    const char *path = cm_intern_str(d->in, hdr->path, &plen);

    cm_strid pid = hdr->path;
    CM_VEC_FOREACH(&d->once_files, cm_strid, it) {
        if (*it == pid) return true;
    }

    cm_span sp;
    if (cm_read_file(d->arena, path, &sp) != CM_OK) {
        drv_diag(d, CM_SEV_FATAL, CM_DIAG_DRV_OPEN, at,
                 CM_SV("cannot open included file"),
                 (cm_strview){ .ptr = path, .len = plen }, true);
        return false;
    }
    uint32_t parent_level = 0;
    if (r->depth > 0) {
        const cm_cppdrv_file *pf =
            &CM_VEC_AT(&d->files, cm_cppdrv_file, r->stack[r->depth - 1].file_id);
        parent_level = pf->inc_level;
    }
    char *namebuf = CM_ARENA_NEW_N(d->arena, char, plen + 1);
    memcpy(namebuf, path, plen + 1);
    uint32_t fid = drv_register_file(d, namebuf, (const char *)sp.data, sp.len,
                                     parent_level + 1, hdr->is_system,
                                     hdr->found_slot);
    cm_cppdrv_file *f = &CM_VEC_AT(&d->files, cm_cppdrv_file, fid);

    cm_lexer *lx = nullptr;
    if (cm_lex_create(&lx, d->arena, &d->lo, d->in, d->dg,
                      (const char *)sp.data, sp.len, f->loc_base) != CM_OK) {
        return false;
    }
    r->stack[r->depth].lx = lx;
    r->stack[r->depth].file_id = fid;
    r->stack[r->depth].have_lookahead = false;
    r->depth++;
    return true;
}

static void reader_gather_line(cm_reader *r, cm_vec *line) {
    for (;;) {
        cm_pptok t = reader_next(r);
        cm_vec_push_value(line, &t);
        if (t.kind == CM_PPTOK_NEWLINE || t.kind == CM_PPTOK_EOF) break;
    }
}

static bool reader_embed_operand(cm_cppdrv *d, const cm_pptok *line, size_t n,
                                 const char **name, size_t *name_len,
                                 bool *angled) {
    if (n == 0 || line[0].kind != CM_PPTOK_HEADERNAME) return false;
    size_t len = 0;
    const char *s = cm_intern_str(d->in, line[0].spelling, &len);
    return cm_directive_split_header(s, len, name, name_len, angled);
}

static cm_directive_kind reader_classify(cm_cppdrv *d, const cm_pptok *t) {
    if (t->kind != CM_PPTOK_IDENT) {
        if (t->kind == CM_PPTOK_NUMBER) return CM_DIR_NONE;
        return CM_DIR_UNKNOWN;
    }
    size_t len = 0;
    const char *s = cm_intern_str(d->in, t->spelling, &len);
    return cm_directive_classify(s, len);
}

static void reader_lex_buffer(cm_cppdrv *d, const char *buf, size_t len,
                              cm_vec *out_toks) {
    char *copy = CM_ARENA_NEW_N(d->arena, char, len + 1);
    memcpy(copy, buf, len); copy[len] = '\0';
    uint32_t fid = drv_register_file(d, "<_Pragma>", copy, len, 0, false,
                                     SIZE_MAX);
    cm_cppdrv_file *f = &CM_VEC_AT(&d->files, cm_cppdrv_file, fid);
    cm_lexer *lx = nullptr;
    if (cm_lex_create(&lx, d->arena, &d->lo, d->in, d->dg, copy, len,
                      f->loc_base) != CM_OK) {
        return;
    }
    for (;;) {
        cm_pptok t = cm_lex_next(lx);
        if (t.kind == CM_PPTOK_EOF || t.kind == CM_PPTOK_NEWLINE) break;
        cm_vec_push_value(out_toks, &t);
    }
}

static bool reader_destringize(cm_cppdrv *d, cm_strid spelling,
                               const char **out, size_t *out_len) {
    size_t len = 0;
    const char *s = cm_intern_str(d->in, spelling, &len);
    size_t i = 0;
    while (i < len && s[i] != '"') i++;
    if (i >= len || s[i] != '"') return false;
    size_t b = i + 1;
    size_t e = len;
    while (e > b && s[e - 1] != '"') e--;
    if (e <= b) { *out = ""; *out_len = 0; return true; }
    e--;
    char *buf = CM_ARENA_NEW_N(d->arena, char, (e - b) + 1);
    size_t o = 0;
    for (size_t k = b; k < e; k++) {
        if (s[k] == '\\' && k + 1 < e && (s[k + 1] == '"' || s[k + 1] == '\\')) {
            buf[o++] = s[k + 1]; k++;
        } else {
            buf[o++] = s[k];
        }
    }
    buf[o] = '\0';
    *out = buf; *out_len = o;
    return true;
}

static void reader_do_pragma_operator(cm_reader *r, cm_strid str_spelling,
                                      cm_loc at) {
    cm_cppdrv *d = r->d;
    const char *body = nullptr; size_t blen = 0;
    if (!reader_destringize(d, str_spelling, &body, &blen)) return;
    cm_vec ptoks; cm_vec_init(&ptoks, sizeof(cm_pptok), d->arena);
    cm_pptok kw = { .kind = CM_PPTOK_IDENT, .spelling = d->id_pragma,
                    .range = cm_range_point(at) };
    cm_vec_push_value(&ptoks, &kw);
    reader_lex_buffer(d, body, blen, &ptoks);
    (void)cm_directive_line(d->dp, (const cm_pptok *)ptoks.data, ptoks.len, at);
}

// Streaming source for macro-expanding one logical line. Yields the seed token
// (the line's first token, already read by the main loop) once, then pulls raw
// pp-tokens from the current file frame. Argument-list collection inside a
// function-like macro therefore continues across physical newlines (docs/04
// §4.5). At frame EOF it leaves the EOF token in the lookahead (returns it) so
// the main loop still observes it and pops the frame.
static cm_pptok reader_line_src(void *ctx) {
    cm_reader *r = ctx;
    if (r->src_have_seed) {
        r->src_have_seed = false;
        return r->src_seed;
    }
    cm_pptok t = reader_peek(r);
    if (t.kind == CM_PPTOK_EOF) return t;   // leave EOF in lookahead
    return reader_next(r);
}

static void reader_emit_run(cm_reader *r, const cm_pptok *et, size_t n);

// Expand the logical line whose first token is `first` (already consumed from
// the frame), collecting continuation tokens across newlines as needed, then
// emit the expanded run. The terminating top-level NEWLINE (if any) is emitted
// by the streaming expander and forwarded here.
static void reader_emit_line(cm_reader *r, cm_pptok first) {
    cm_cppdrv *d = r->d;
    cm_vec exp; cm_vec_init(&exp, sizeof(cm_pptok), d->arena);
    r->src_have_seed = true;
    r->src_seed = first;
    bool hit_eof = false;
    (void)cm_macro_expand_stream(d->me, reader_line_src, r, &exp, &hit_eof);
    r->src_have_seed = false;
    reader_emit_run(r, (const cm_pptok *)exp.data, exp.len);
}

static void reader_emit_run(cm_reader *r, const cm_pptok *et, size_t n) {
    cm_cppdrv *d = r->d;
    for (size_t i = 0; i < n; i++) {
        if (et[i].kind == CM_PPTOK_IDENT && et[i].spelling == d->id_Pragma &&
            i + 1 < n && et[i + 1].kind == CM_PPTOK_PUNCT &&
            et[i + 1].punct == CM_PUNCT_LPAREN &&
            i + 2 < n && et[i + 2].kind == CM_PPTOK_STRINGLIT &&
            i + 3 < n && et[i + 3].kind == CM_PPTOK_PUNCT &&
            et[i + 3].punct == CM_PUNCT_RPAREN) {
            reader_do_pragma_operator(r, et[i + 2].spelling, et[i].range.begin);
            i += 3;
            continue;
        }
        cm_ppout_push(d->out, et[i]);
    }
}

static void reader_do_embed(cm_reader *r, const cm_pptok *body, size_t blen,
                            cm_loc at, bool bol) {
    cm_cppdrv *d = r->d;
    const char *name = nullptr; size_t nl = 0; bool ang = false;
    if (!reader_embed_operand(d, body, blen, &name, &nl, &ang)) {
        drv_diag(d, CM_SEV_ERROR, CM_DIAG_DRV_EMBED_NOT_FOUND, at,
                 CM_SV("#embed expects <resource> or \"resource\""),
                 CM_SV(""), false);
        return;
    }
    const cm_cppdrv_file *cur =
        &CM_VEC_AT(&d->files, cm_cppdrv_file, r->stack[r->depth - 1].file_id);
    size_t dlen = 0;
    const char *dir = cm_intern_str(d->in, cur->dir, &dlen);

    cm_embed_params params = {0};
    const cm_pptok *toks = nullptr; size_t cnt = 0;
    cm_status es = cm_embed_expand(d->sp, d->arena, d->in, name, nl, ang,
                                   dir, dlen, &params, at, bol, &toks, &cnt);
    if (es != CM_OK) {
        drv_diag(d, CM_SEV_FATAL, CM_DIAG_DRV_EMBED_NOT_FOUND, at,
                 CM_SV("embed resource not found"),
                 (cm_strview){ .ptr = name, .len = nl }, true);
        return;
    }
    cm_ppout_push_n(d->out, toks, cnt);
}

static void reader_pragma_once(cm_reader *r) {
    cm_cppdrv *d = r->d;
    const cm_cppdrv_file *cur =
        &CM_VEC_AT(&d->files, cm_cppdrv_file, r->stack[r->depth - 1].file_id);
    cm_strid pid = cur->name;
    CM_VEC_FOREACH(&d->once_files, cm_strid, it) {
        if (*it == pid) return;
    }
    cm_vec_push_value(&d->once_files, &pid);
}

static cm_status reader_on_pragma(void *ctx, const cm_pptok *toks, size_t n,
                                  cm_loc at) {
    (void)at;
    cm_reader *r = ctx;
    cm_cppdrv *d = r->d;
    if (n >= 1 && toks[0].kind == CM_PPTOK_IDENT) {
        size_t len = 0;
        const char *s = cm_intern_str(d->in, toks[0].spelling, &len);
        if (len == 4 && memcmp(s, "once", 4) == 0) {
            reader_pragma_once(r);
            return CM_OK;
        }
    }
    cm_pptok hash = {
        .kind = CM_PPTOK_PUNCT, .punct = CM_PUNCT_HASH, .at_bol = true,
        .spelling = drv_intern_cstr(d, "#"),
    };
    cm_pptok kw = {
        .kind = CM_PPTOK_IDENT, .has_leading_space = false,
        .spelling = drv_intern_cstr(d, "pragma"),
    };
    cm_ppout_push(d->out, hash);
    cm_ppout_push(d->out, kw);
    for (size_t i = 0; i < n; i++) {
        cm_pptok t = toks[i];
        t.at_bol = false;
        t.has_leading_space = true;
        cm_ppout_push(d->out, t);
    }
    cm_pptok nl = { .kind = CM_PPTOK_NEWLINE, .at_bol = false };
    cm_ppout_push(d->out, nl);
    return CM_OK;
}

static void reader_run(cm_reader *r) {
    cm_cppdrv *d = r->d;

    while (r->depth > 0) {
        cm_pptok t = reader_next(r);

        if (t.kind == CM_PPTOK_EOF) {
            r->depth--;
            continue;
        }
        if (t.kind == CM_PPTOK_NEWLINE) {
            if (cm_directive_is_live(d->dp)) cm_ppout_push(d->out, t);
            continue;
        }

        if (t.at_bol && t.kind == CM_PPTOK_PUNCT && t.punct == CM_PUNCT_HASH) {
            cm_loc hash_loc = t.range.begin;
            cm_pptok name = reader_peek(r);
            cm_directive_kind k = (name.kind == CM_PPTOK_NEWLINE ||
                                   name.kind == CM_PPTOK_EOF)
                                      ? CM_DIR_NONE
                                      : reader_classify(d, &name);

            bool header_dir = (k == CM_DIR_INCLUDE || k == CM_DIR_INCLUDE_NEXT ||
                               k == CM_DIR_EMBED);
            cm_vec line; cm_vec_init(&line, sizeof(cm_pptok), d->arena);
            if (header_dir && cm_directive_is_live(d->dp)) {
                cm_pptok nmtok = reader_next(r);
                cm_vec_push_value(&line, &nmtok);
                reader_set_header_mode(r, true);
                for (;;) {
                    cm_pptok ot = reader_next(r);
                    cm_vec_push_value(&line, &ot);
                    if (ot.kind == CM_PPTOK_NEWLINE || ot.kind == CM_PPTOK_EOF)
                        break;
                }
                reader_set_header_mode(r, false);
            } else {
                reader_gather_line(r, &line);
            }

            const cm_pptok *lp = (const cm_pptok *)line.data;
            size_t ln = line.len;

            bool live = cm_directive_is_live(d->dp);

            r->pending_include = false;
            cm_status ds = cm_directive_line(d->dp, lp, ln, hash_loc);
            (void)ds;

            if (r->pending_include) {
                r->pending_include = false;
                (void)reader_push_file(r, &r->pending, hash_loc);
            }

            if (live && k == CM_DIR_EMBED) {
                size_t blen = ln;
                while (blen > 0 && (lp[blen - 1].kind == CM_PPTOK_NEWLINE ||
                                    lp[blen - 1].kind == CM_PPTOK_EOF)) blen--;
                if (blen >= 1)
                    reader_do_embed(r, lp + 1, blen - 1, hash_loc, true);
            }
            continue;
        }

        if (cm_directive_is_live(d->dp)) {
            // Stream-expand the logical line starting at `t`, pulling
            // continuation tokens across newlines so a function-like macro
            // invocation whose argument list spans lines is gathered correctly
            // (docs/04 §4.5). The terminating top-level NEWLINE is emitted by
            // the expander.
            reader_emit_line(r, t);
        } else {
            // Dead region: skip the rest of this physical line (no expansion).
            for (;;) {
                cm_pptok nx = reader_peek(r);
                if (nx.kind == CM_PPTOK_NEWLINE || nx.kind == CM_PPTOK_EOF) break;
                if (nx.at_bol) break;
                (void)reader_next(r);
            }
        }
    }

    if (cm_directive_cond_depth(d->dp) != 0) {
        drv_diag(d, CM_SEV_ERROR, CM_DIAG_DRV_UNTERMINATED_COND, CM_LOC_NONE,
                 CM_SV("unterminated conditional directive"), CM_SV(""), false);
    }
}

// ---------------------------------------------------------------------------
// -dM / -dD dump: stable byte-sorted macro table.
// ---------------------------------------------------------------------------
typedef struct {
    cm_cppdrv *d;
    cm_bytes  *out;
} cm_dump_ctx;

static void drv_dump_one(void *ctx, cm_strid name, const cm_macro *m) {
    cm_dump_ctx *dc = ctx;
    cm_cppdrv *d = dc->d;
    cm_bytes *b = dc->out;
    cm_text_puts(b, "#define ");
    size_t nlen = 0;
    const char *nm = cm_intern_str(d->in, name, &nlen);
    cm_text_write(b, nm, nlen);

    if (m->builtin) {
        cm_text_putc(b, '\n');
        return;
    }
    if (m->kind == CM_MACRO_FUNCTION) {
        cm_text_putc(b, '(');
        for (uint32_t i = 0; i < m->param_count; i++) {
            if (i) cm_text_puts(b, ", ");
            size_t pl = 0;
            const char *ps = cm_intern_str(d->in, m->params[i], &pl);
            cm_text_write(b, ps, pl);
        }
        if (m->variadic) {
            if (m->param_count) cm_text_puts(b, ", ");
            cm_text_puts(b, "...");
        }
        cm_text_putc(b, ')');
    }
    for (uint32_t i = 0; i < m->body_len; i++) {
        const cm_pptok *t = &m->body[i];
        if (i == 0 || t->has_leading_space) cm_text_putc(b, ' ');
        size_t sl = 0;
        const char *s = cm_intern_str(d->in, t->spelling, &sl);
        cm_text_write(b, s, sl);
    }
    cm_text_putc(b, '\n');
}

void cm_cppdrv_dump_macros(cm_cppdrv *d, cm_bytes *out) {
    cm_dump_ctx dc = { .d = d, .out = out };
    (void)cm_macro_for_each_sorted(d->me, drv_dump_one, &dc);
}

// ---------------------------------------------------------------------------
// Lifecycle + run.
// ---------------------------------------------------------------------------
void cm_cppdrv_init(cm_cppdrv *d, cm_arena *arena, cm_interner *in,
                    cm_langopts lo) {
    *d = (cm_cppdrv){0};
    d->arena = arena;
    d->in = in;
    d->lo = lo;
    cm_vec_init(&d->files, sizeof(cm_cppdrv_file), arena);
    cm_vec_init(&d->once_files, sizeof(cm_strid), arena);
    d->next_loc_base = 1;
    drv_compute_datetime(d);
}

cm_status cm_cppdrv_setup(cm_cppdrv *d) {
    if (d->dg == nullptr || d->sp == nullptr) return CM_ERR_INVALID_ARG;

    if (cm_macro_engine_create(&d->me, d->arena, &d->lo, d->in, d->dg) != CM_OK) {
        return CM_ERR_INTERNAL;
    }
    cm_macro_hooks hooks = {
        .ctx = d,
        .presumed_file = drv_hook_file,
        .presumed_line = drv_hook_line,
        .include_level = drv_hook_inclevel,
        .date_str = drv_hook_date,
        .time_str = drv_hook_time,
    };
    cm_macro_engine_set_hooks(d->me, &hooks, 0x40000000u);
    cm_srcmgr_set_macro_resolver(&d->sm, d->me, drv_macro_resolver);

    d->id_pragma = drv_intern_cstr(d, "pragma");
    d->id_once   = drv_intern_cstr(d, "once");
    d->id_Pragma = drv_intern_cstr(d, "_Pragma");

    drv_install_predefined(d);

    if (cm_ppout_create(&d->out, d->arena, d->in) != CM_OK) {
        return CM_ERR_INTERNAL;
    }
    return CM_OK;
}

cm_status cm_cppdrv_run(cm_cppdrv *d, const char *input_path) {
    cm_reader reader = {0};
    reader.d = d;

    cm_directive_cfg dcfg = {
        .arena = d->arena, .lo = &d->lo, .in = d->in, .dg = d->dg,
        .macros = d->me, .includes = d->sp,
        .hooks = { .on_include = reader_on_include,
                   .on_pragma  = reader_on_pragma,
                   .cur_dir    = reader_cur_dir,
                   .cur_found_slot = reader_cur_found_slot, .ctx = &reader },
        .max_cond_depth = 0,
    };
    if (cm_directive_proc_create(&d->dp, &dcfg) != CM_OK) {
        return CM_ERR_INTERNAL;
    }

    cm_span main_sp;
    if (cm_read_file(d->arena, input_path, &main_sp) != CM_OK) {
        return CM_ERR_IO;
    }
    uint32_t mfid = drv_register_file(d, input_path, (const char *)main_sp.data,
                                      main_sp.len, 0, false, SIZE_MAX);
    cm_cppdrv_file *mf = &CM_VEC_AT(&d->files, cm_cppdrv_file, mfid);
    cm_lexer *mlx = nullptr;
    if (cm_lex_create(&mlx, d->arena, &d->lo, d->in, d->dg,
                      (const char *)main_sp.data, main_sp.len,
                      mf->loc_base) != CM_OK) {
        return CM_ERR_INTERNAL;
    }
    reader.stack[0].lx = mlx;
    reader.stack[0].file_id = mfid;
    reader.stack[0].have_lookahead = false;
    reader.depth = 1;

    cm_cppdrv_rebuild_srcmgr(d);
    reader_run(&reader);
    cm_cppdrv_rebuild_srcmgr(d);

    return CM_OK;
}
