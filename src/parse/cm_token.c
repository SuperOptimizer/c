// cm_token.c — phase-7a pp-token -> token conversion (docs/04 §6.1).
//
// Phase 1 (the AST seam) provides: the full keyword-gating table (area agents and
// tests depend on it), punctuator mapping, and a working converter skeleton that
// classifies keywords/punctuators/idents and carries literal spellings through.
// Full literal DECODING (pp-number validation/typing, escape/UCN decoding,
// string concatenation value arrays) is filled in by the token-area agent in
// Phase 2; for now literals carry their raw interned spelling and the converter
// records form/encoding flags it can determine cheaply. This compiles and links.
#include "cm_token.h"

#include <string.h>

// ---------------------------------------------------------------------------
// Keyword gating table (docs/04 §5.2, §6.1). Each entry: spelling, the token
// kind, the minimum standard at which the spelling is a keyword, and extension
// gates (gnu/ms). A spelling that is not a keyword under the active dialect
// stays CM_TOK_IDENT.
// ---------------------------------------------------------------------------
typedef struct {
    const char *spelling;
    cm_tokkind  kind;
    cm_std      min_std;   // keyword from this std onward (CM_STD_C89 = always)
    uint8_t     gate;      // 0 = std-gated; 1 = gnu only; 2 = ms only
} cm_kw_entry;

enum { CM_KWGATE_STD = 0, CM_KWGATE_GNU = 1, CM_KWGATE_MS = 2,
       // Reserved double-underscore builtins (e.g. __builtin_va_list) live in the
       // implementation namespace and are recognized regardless of dialect, the
       // same way clang/gcc accept them under -std=c* (not only gnu*). Used for
       // builtins that system headers reference unconditionally.
       CM_KWGATE_ALWAYS = 3 };

// Sorted-by-spelling is NOT required (we linear/exact match by interned bytes via
// a small fixed table); kept in a readable grouping. Determinism is unaffected:
// the table is const and lookups are by exact spelling, never iteration order.
static const cm_kw_entry CM_KEYWORDS[] = {
    // C89/C99/C11 core (always keywords from their std).
    { "auto",      CM_TOK_KW_AUTO,     CM_STD_C89, CM_KWGATE_STD },
    { "break",     CM_TOK_KW_BREAK,    CM_STD_C89, CM_KWGATE_STD },
    { "case",      CM_TOK_KW_CASE,     CM_STD_C89, CM_KWGATE_STD },
    { "char",      CM_TOK_KW_CHAR,     CM_STD_C89, CM_KWGATE_STD },
    { "const",     CM_TOK_KW_CONST,    CM_STD_C89, CM_KWGATE_STD },
    { "continue",  CM_TOK_KW_CONTINUE, CM_STD_C89, CM_KWGATE_STD },
    { "default",   CM_TOK_KW_DEFAULT,  CM_STD_C89, CM_KWGATE_STD },
    { "do",        CM_TOK_KW_DO,       CM_STD_C89, CM_KWGATE_STD },
    { "double",    CM_TOK_KW_DOUBLE,   CM_STD_C89, CM_KWGATE_STD },
    { "else",      CM_TOK_KW_ELSE,     CM_STD_C89, CM_KWGATE_STD },
    { "enum",      CM_TOK_KW_ENUM,     CM_STD_C89, CM_KWGATE_STD },
    { "extern",    CM_TOK_KW_EXTERN,   CM_STD_C89, CM_KWGATE_STD },
    { "float",     CM_TOK_KW_FLOAT,    CM_STD_C89, CM_KWGATE_STD },
    { "for",       CM_TOK_KW_FOR,      CM_STD_C89, CM_KWGATE_STD },
    { "goto",      CM_TOK_KW_GOTO,     CM_STD_C89, CM_KWGATE_STD },
    { "if",        CM_TOK_KW_IF,       CM_STD_C89, CM_KWGATE_STD },
    { "inline",    CM_TOK_KW_INLINE,   CM_STD_C99, CM_KWGATE_STD },
    { "int",       CM_TOK_KW_INT,      CM_STD_C89, CM_KWGATE_STD },
    { "long",      CM_TOK_KW_LONG,     CM_STD_C89, CM_KWGATE_STD },
    { "register",  CM_TOK_KW_REGISTER, CM_STD_C89, CM_KWGATE_STD },
    { "restrict",  CM_TOK_KW_RESTRICT, CM_STD_C99, CM_KWGATE_STD },
    { "return",    CM_TOK_KW_RETURN,   CM_STD_C89, CM_KWGATE_STD },
    { "short",     CM_TOK_KW_SHORT,    CM_STD_C89, CM_KWGATE_STD },
    { "signed",    CM_TOK_KW_SIGNED,   CM_STD_C89, CM_KWGATE_STD },
    { "sizeof",    CM_TOK_KW_SIZEOF,   CM_STD_C89, CM_KWGATE_STD },
    { "static",    CM_TOK_KW_STATIC,   CM_STD_C89, CM_KWGATE_STD },
    { "struct",    CM_TOK_KW_STRUCT,   CM_STD_C89, CM_KWGATE_STD },
    { "switch",    CM_TOK_KW_SWITCH,   CM_STD_C89, CM_KWGATE_STD },
    { "typedef",   CM_TOK_KW_TYPEDEF,  CM_STD_C89, CM_KWGATE_STD },
    { "union",     CM_TOK_KW_UNION,    CM_STD_C89, CM_KWGATE_STD },
    { "unsigned",  CM_TOK_KW_UNSIGNED, CM_STD_C89, CM_KWGATE_STD },
    { "void",      CM_TOK_KW_VOID,     CM_STD_C89, CM_KWGATE_STD },
    { "volatile",  CM_TOK_KW_VOLATILE, CM_STD_C89, CM_KWGATE_STD },
    { "while",     CM_TOK_KW_WHILE,    CM_STD_C89, CM_KWGATE_STD },

    // _Underscore spellings (always keywords from their introducing std).
    { "_Bool",          CM_TOK_KW_BOOL_,          CM_STD_C99, CM_KWGATE_STD },
    { "_Complex",       CM_TOK_KW_COMPLEX_,       CM_STD_C99, CM_KWGATE_STD },
    { "_Imaginary",     CM_TOK_KW_IMAGINARY_,     CM_STD_C99, CM_KWGATE_STD },
    { "_Alignas",       CM_TOK_KW_ALIGNAS_,       CM_STD_C11, CM_KWGATE_STD },
    { "_Alignof",       CM_TOK_KW_ALIGNOF_,       CM_STD_C11, CM_KWGATE_STD },
    { "_Atomic",        CM_TOK_KW_ATOMIC_,        CM_STD_C11, CM_KWGATE_STD },
    { "_Generic",       CM_TOK_KW_GENERIC_,       CM_STD_C11, CM_KWGATE_STD },
    { "_Noreturn",      CM_TOK_KW_NORETURN_,      CM_STD_C11, CM_KWGATE_STD },
    { "_Static_assert", CM_TOK_KW_STATIC_ASSERT_, CM_STD_C11, CM_KWGATE_STD },
    { "_Thread_local",  CM_TOK_KW_THREAD_LOCAL_,  CM_STD_C11, CM_KWGATE_STD },
    { "_BitInt",        CM_TOK_KW_BITINT_,        CM_STD_C23, CM_KWGATE_STD },
    { "_Decimal32",     CM_TOK_KW_DECIMAL32_,     CM_STD_C23, CM_KWGATE_STD },
    { "_Decimal64",     CM_TOK_KW_DECIMAL64_,     CM_STD_C23, CM_KWGATE_STD },
    { "_Decimal128",    CM_TOK_KW_DECIMAL128_,    CM_STD_C23, CM_KWGATE_STD },

    // C23 lowercase spellings.
    { "bool",          CM_TOK_KW_BOOL,          CM_STD_C23, CM_KWGATE_STD },
    { "true",          CM_TOK_KW_TRUE,          CM_STD_C23, CM_KWGATE_STD },
    { "false",         CM_TOK_KW_FALSE,         CM_STD_C23, CM_KWGATE_STD },
    { "nullptr",       CM_TOK_KW_NULLPTR,       CM_STD_C23, CM_KWGATE_STD },
    { "typeof",        CM_TOK_KW_TYPEOF,        CM_STD_C23, CM_KWGATE_STD },
    { "typeof_unqual", CM_TOK_KW_TYPEOF_UNQUAL, CM_STD_C23, CM_KWGATE_STD },
    { "static_assert", CM_TOK_KW_STATIC_ASSERT, CM_STD_C23, CM_KWGATE_STD },
    { "thread_local",  CM_TOK_KW_THREAD_LOCAL,  CM_STD_C23, CM_KWGATE_STD },
    { "alignas",       CM_TOK_KW_ALIGNAS,       CM_STD_C23, CM_KWGATE_STD },
    { "alignof",       CM_TOK_KW_ALIGNOF,       CM_STD_C23, CM_KWGATE_STD },
    { "constexpr",     CM_TOK_KW_CONSTEXPR,     CM_STD_C23, CM_KWGATE_STD },

    // GNU / common extensions. The double-underscore ("__"-prefixed) spellings
    // live in the implementation's reserved namespace and — exactly as clang and
    // gcc do — are recognized as keywords under EVERY -std (c* and gnu* alike),
    // because system headers reference them unconditionally (e.g. musl/gcc
    // freestanding headers use __attribute__, __inline, __restrict, __typeof__,
    // __builtin_va_list, ...). Only the NON-underscore spelling `asm` is gated on
    // gnu mode (it is not a reserved identifier under a strict -std=c*).
    { "__attribute__", CM_TOK_KW_ATTRIBUTE,   CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__attribute",   CM_TOK_KW_ATTRIBUTE,   CM_STD_C89, CM_KWGATE_ALWAYS },
    { "asm",           CM_TOK_KW_ASM,         CM_STD_C89, CM_KWGATE_GNU },
    { "__asm__",       CM_TOK_KW_ASM,         CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__asm",         CM_TOK_KW_ASM,         CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__typeof__",    CM_TOK_KW_TYPEOF_GNU,  CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__typeof",      CM_TOK_KW_TYPEOF_GNU,  CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__auto_type",   CM_TOK_KW_AUTO,        CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__int128",      CM_TOK_KW_INT128,      CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__thread",      CM_TOK_KW_THREAD_GNU,  CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__label__",     CM_TOK_KW_LABEL,       CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__builtin_va_arg", CM_TOK_KW_BUILTIN_VA_ARG, CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__builtin_va_list", CM_TOK_KW_BUILTIN_VA_LIST, CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__extension__", CM_TOK_KW_EXTENSION,   CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__real__",      CM_TOK_KW_REAL_GNU,    CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__real",        CM_TOK_KW_REAL_GNU,    CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__imag__",      CM_TOK_KW_IMAG_GNU,    CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__imag",        CM_TOK_KW_IMAG_GNU,    CM_STD_C89, CM_KWGATE_ALWAYS },
    // The __const__/__inline__/__volatile__/__restrict__/__signed__/__alignof__
    // alternates map to the standard keyword kinds and are likewise always on.
    { "__const__",     CM_TOK_KW_CONST,       CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__const",       CM_TOK_KW_CONST,       CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__inline__",    CM_TOK_KW_INLINE,      CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__inline",      CM_TOK_KW_INLINE,      CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__volatile__",  CM_TOK_KW_VOLATILE,    CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__volatile",    CM_TOK_KW_VOLATILE,    CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__restrict__",  CM_TOK_KW_RESTRICT,    CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__restrict",    CM_TOK_KW_RESTRICT,    CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__signed__",    CM_TOK_KW_SIGNED,      CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__signed",      CM_TOK_KW_SIGNED,      CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__alignof__",   CM_TOK_KW_ALIGNOF,     CM_STD_C89, CM_KWGATE_ALWAYS },
    { "__alignof",     CM_TOK_KW_ALIGNOF,     CM_STD_C89, CM_KWGATE_ALWAYS },

    // MS extensions (ms mode).
    { "__declspec",    CM_TOK_KW_DECLSPEC,    CM_STD_C89, CM_KWGATE_MS },
    { "__try",         CM_TOK_KW_TRY,         CM_STD_C89, CM_KWGATE_MS },
    { "__except",      CM_TOK_KW_EXCEPT,      CM_STD_C89, CM_KWGATE_MS },
    { "__finally",     CM_TOK_KW_FINALLY,     CM_STD_C89, CM_KWGATE_MS },
    { "__leave",       CM_TOK_KW_LEAVE,       CM_STD_C89, CM_KWGATE_MS },
};
static const size_t CM_KEYWORD_COUNT = sizeof CM_KEYWORDS / sizeof CM_KEYWORDS[0];

cm_tokkind cm_token_keyword_lookup(const cm_interner *in, const cm_langopts *lo,
                                   cm_strid id) {
    if (id == CM_STRID_NONE) return CM_TOK_IDENT;
    size_t len = 0;
    const char *s = cm_intern_str(in, id, &len);
    for (size_t i = 0; i < CM_KEYWORD_COUNT; i++) {
        const cm_kw_entry *e = &CM_KEYWORDS[i];
        if (strlen(e->spelling) != len || memcmp(e->spelling, s, len) != 0) {
            continue;
        }
        switch (e->gate) {
            case CM_KWGATE_GNU: if (!lo->gnu) continue; break;
            case CM_KWGATE_MS:  if (!lo->ms)  continue; break;
            case CM_KWGATE_STD:
                // GNU dialects (-std=gnu*) accept the C99/C11 keyword set as
                // extensions even at gnu89/gnu90: `inline`, `restrict`, `_Bool`,
                // `_Complex`, `_Imaginary`, `_Alignas`, etc. are all available,
                // matching GCC. (The C23 PLAIN-WORD spellings — bool/true/false/
                // nullptr/static_assert/... — stay gated so they don't shadow
                // identifiers in old code.) Non-GNU strict -std=c* keeps the exact
                // std boundary.
                if (lo->std < e->min_std) {
                    if (lo->gnu && e->min_std <= CM_STD_C11) break;
                    continue;
                }
                break;
            case CM_KWGATE_ALWAYS: break;   // implementation-namespace builtin
            default: continue;
        }
        return e->kind;
    }
    return CM_TOK_IDENT;
}

// ---------------------------------------------------------------------------
// Punctuator mapping: cm_punct_id -> cm_tokkind. `::` is not a pp-punctuator in
// M1's set; the parser assembles it from two ':' if needed, but we also accept a
// direct mapping placeholder. Digraphs already canonicalized by M1.
// ---------------------------------------------------------------------------
static cm_tokkind punct_to_tok(cm_punct_id p) {
    switch (p) {
        case CM_PUNCT_LBRACKET:   return CM_TOK_LBRACKET;
        case CM_PUNCT_RBRACKET:   return CM_TOK_RBRACKET;
        case CM_PUNCT_LPAREN:     return CM_TOK_LPAREN;
        case CM_PUNCT_RPAREN:     return CM_TOK_RPAREN;
        case CM_PUNCT_LBRACE:     return CM_TOK_LBRACE;
        case CM_PUNCT_RBRACE:     return CM_TOK_RBRACE;
        case CM_PUNCT_DOT:        return CM_TOK_DOT;
        case CM_PUNCT_ARROW:      return CM_TOK_ARROW;
        case CM_PUNCT_ELLIPSIS:   return CM_TOK_ELLIPSIS;
        case CM_PUNCT_SEMI:       return CM_TOK_SEMI;
        case CM_PUNCT_COMMA:      return CM_TOK_COMMA;
        case CM_PUNCT_COLON:      return CM_TOK_COLON;
        case CM_PUNCT_QUESTION:   return CM_TOK_QUESTION;
        case CM_PUNCT_PLUSPLUS:   return CM_TOK_PLUSPLUS;
        case CM_PUNCT_MINUSMINUS: return CM_TOK_MINUSMINUS;
        case CM_PUNCT_PLUS:       return CM_TOK_PLUS;
        case CM_PUNCT_MINUS:      return CM_TOK_MINUS;
        case CM_PUNCT_STAR:       return CM_TOK_STAR;
        case CM_PUNCT_SLASH:      return CM_TOK_SLASH;
        case CM_PUNCT_PERCENT:    return CM_TOK_PERCENT;
        case CM_PUNCT_AMP:        return CM_TOK_AMP;
        case CM_PUNCT_PIPE:       return CM_TOK_PIPE;
        case CM_PUNCT_CARET:      return CM_TOK_CARET;
        case CM_PUNCT_TILDE:      return CM_TOK_TILDE;
        case CM_PUNCT_BANG:       return CM_TOK_BANG;
        case CM_PUNCT_AMPAMP:     return CM_TOK_AMPAMP;
        case CM_PUNCT_PIPEPIPE:   return CM_TOK_PIPEPIPE;
        case CM_PUNCT_LSHIFT:     return CM_TOK_LSHIFT;
        case CM_PUNCT_RSHIFT:     return CM_TOK_RSHIFT;
        case CM_PUNCT_LT:         return CM_TOK_LT;
        case CM_PUNCT_GT:         return CM_TOK_GT;
        case CM_PUNCT_LE:         return CM_TOK_LE;
        case CM_PUNCT_GE:         return CM_TOK_GE;
        case CM_PUNCT_EQEQ:       return CM_TOK_EQEQ;
        case CM_PUNCT_NE:         return CM_TOK_NE;
        case CM_PUNCT_EQ:         return CM_TOK_EQ;
        case CM_PUNCT_PLUSEQ:     return CM_TOK_PLUSEQ;
        case CM_PUNCT_MINUSEQ:    return CM_TOK_MINUSEQ;
        case CM_PUNCT_STAREQ:     return CM_TOK_STAREQ;
        case CM_PUNCT_SLASHEQ:    return CM_TOK_SLASHEQ;
        case CM_PUNCT_PERCENTEQ:  return CM_TOK_PERCENTEQ;
        case CM_PUNCT_AMPEQ:      return CM_TOK_AMPEQ;
        case CM_PUNCT_PIPEEQ:     return CM_TOK_PIPEEQ;
        case CM_PUNCT_CARETEQ:    return CM_TOK_CARETEQ;
        case CM_PUNCT_LSHIFTEQ:   return CM_TOK_LSHIFTEQ;
        case CM_PUNCT_RSHIFTEQ:   return CM_TOK_RSHIFTEQ;
        // '#'/'##' are phase-4-only; they should not reach phase 7a. Map to EOF
        // so the parser treats a stray one as an error token via the diag path.
        case CM_PUNCT_HASH:
        case CM_PUNCT_HASHHASH:
        case CM_PUNCT_NONE:
        default:                  return CM_TOK_EOF;
    }
}

// ---------------------------------------------------------------------------
// The converter.
// ---------------------------------------------------------------------------
struct cm_token_converter {
    cm_arena         *arena;
    const cm_langopts *lo;
    cm_interner      *in;
    cm_diag_engine   *dg;
    cm_pptok_next_fn  src_next;
    void             *src_ctx;
    bool              have_pending;   // a pp-token pulled but not yet consumed
    cm_pptok          pending;
};

cm_status cm_token_converter_create(cm_token_converter **out, cm_arena *arena,
                                    const cm_langopts *lo, cm_interner *in,
                                    cm_diag_engine *dg,
                                    cm_pptok_next_fn src_next, void *src_ctx) {
    if (out == nullptr || arena == nullptr || lo == nullptr || in == nullptr ||
        src_next == nullptr) {
        return CM_ERR_INVALID_ARG;
    }
    cm_token_converter *cv = CM_ARENA_NEW(arena, cm_token_converter);
    *cv = (cm_token_converter){
        .arena = arena, .lo = lo, .in = in, .dg = dg,
        .src_next = src_next, .src_ctx = src_ctx,
    };
    *out = cv;
    return CM_OK;
}

// ---------------------------------------------------------------------------
// Integer pp-number decoding (docs/04 §6.1). Determines base + suffix flags and
// folds the integer value into lit->v.u64. Pure (no host strtoull into output):
// digit-by-digit accumulation in uint64_t with wraparound matching cm_apint at
// 64 bits (sema widens/diagnoses overflow against the chosen type later). This
// only FILLS previously-zero value/flags; the AST dump prints only `raw`, so M2
// goldens are unaffected.
static void decode_int_literal(const char *s, size_t len, cm_literal *lit) {
    size_t i = 0;
    unsigned base = 10;
    cm_litflags bflag = CM_LITF_NONE;
    if (len >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16; i = 2; bflag = CM_LITF_HEX;
    } else if (len >= 2 && s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) {
        base = 2; i = 2; bflag = CM_LITF_BINARY;
    } else if (len >= 1 && s[0] == '0') {
        // A lone "0" is decimal-valued but octal-form; flag only when >1 digit.
        base = 8; bflag = CM_LITF_OCTAL;
    }
    uint64_t v = 0;
    size_t digits_end = i;
    for (size_t j = i; j < len; ++j) {
        char c = s[j];
        unsigned d;
        if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a') + 10u;
        else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A') + 10u;
        else if (c == '\'') continue;   // C23 digit separator
        else break;                      // start of suffix
        if (d >= base) break;
        v = v * base + d;
        digits_end = j + 1;
    }
    // Suffix scan over the remainder (order-independent: u/l/ll/wb).
    cm_litflags sflag = CM_LITF_NONE;
    for (size_t j = digits_end; j < len; ++j) {
        char c = s[j];
        if (c == 'u' || c == 'U') sflag |= CM_LITF_U;
        else if (c == 'l' || c == 'L') {
            if (j + 1 < len && (s[j + 1] == 'l' || s[j + 1] == 'L')) {
                sflag |= CM_LITF_LL; ++j;
            } else sflag |= CM_LITF_L;
        } else if ((c == 'w' || c == 'W') &&
                   j + 1 < len && (s[j + 1] == 'b' || s[j + 1] == 'B')) {
            sflag |= CM_LITF_WB; ++j;
        }
    }
    lit->flags = bflag | sflag;
    lit->v.u64 = v;
}

// Character-constant code value (docs/04 §6.1). Handles the common single-char
// and simple escape forms; multichar packs big-endian per docs/13 §04-OQ5. This
// is best-effort for value folding; full UCN decoding is the token area's remit.
static void decode_char_literal(const char *s, size_t len, cm_literal *lit) {
    size_t i = 0;
    // Skip an encoding prefix (L, u, U, u8).
    if (i < len && (s[i] == 'L' || s[i] == 'u' || s[i] == 'U')) {
        if (s[i] == 'u' && i + 1 < len && s[i + 1] == '8') i += 2; else i += 1;
    }
    if (i < len && s[i] == '\'') ++i;
    uint64_t v = 0;
    unsigned count = 0;
    while (i < len && s[i] != '\'') {
        unsigned char ch;
        if (s[i] == '\\' && i + 1 < len) {
            ++i;
            char e = s[i++];
            switch (e) {
                case 'n': ch = '\n'; break;
                case 't': ch = '\t'; break;
                case 'r': ch = '\r'; break;
                case '0': ch = '\0'; break;
                case '\\': ch = '\\'; break;
                case '\'': ch = '\''; break;
                case '"': ch = '"'; break;
                case 'a': ch = '\a'; break;
                case 'b': ch = '\b'; break;
                case 'f': ch = '\f'; break;
                case 'v': ch = '\v'; break;
                default: ch = (unsigned char)e; break;
            }
        } else {
            ch = (unsigned char)s[i++];
        }
        v = (v << 8) | ch;   // big-endian multichar pack
        ++count;
    }
    (void)count;
    lit->v.u64 = v;
}

// Decode one string-literal spelling `s` (length `len`, including any encoding
// prefix and the surrounding double quotes) into narrow bytes, appending to
// *buf (grown from `arena`). *n is the current length; *cap the capacity.
// Escape sequences (\n, \t, \xNN, octal, etc.) are translated to single bytes.
// Only the body between the quotes is emitted; the terminating NUL is added by
// the caller once after all adjacent literals are concatenated.
static void decode_string_spelling(cm_arena *arena, const char *s, size_t len,
                                   uint8_t **buf, size_t *n, size_t *cap) {
    size_t i = 0;
    // Skip an encoding prefix (L, u, U, u8) before the opening quote.
    if (i < len && (s[i] == 'L' || s[i] == 'u' || s[i] == 'U')) {
        if (s[i] == 'u' && i + 1 < len && s[i + 1] == '8') i += 2; else i += 1;
    }
    if (i < len && s[i] == '"') ++i;
    while (i < len && s[i] != '"') {
        uint8_t ch;
        if (s[i] == '\\' && i + 1 < len) {
            ++i;
            char e = s[i++];
            switch (e) {
                case 'n': ch = '\n'; break;
                case 't': ch = '\t'; break;
                case 'r': ch = '\r'; break;
                case '\\': ch = '\\'; break;
                case '\'': ch = '\''; break;
                case '"': ch = '"'; break;
                case '?': ch = '?'; break;
                case 'a': ch = '\a'; break;
                case 'b': ch = '\b'; break;
                case 'f': ch = '\f'; break;
                case 'v': ch = '\v'; break;
                case 'x': {
                    unsigned v = 0;
                    while (i < len &&
                           ((s[i] >= '0' && s[i] <= '9') ||
                            (s[i] >= 'a' && s[i] <= 'f') ||
                            (s[i] >= 'A' && s[i] <= 'F'))) {
                        char h = s[i++];
                        unsigned d = h <= '9' ? (unsigned)(h - '0')
                                   : h <= 'F' ? (unsigned)(h - 'A' + 10)
                                              : (unsigned)(h - 'a' + 10);
                        v = v * 16u + d;
                    }
                    ch = (uint8_t)v;
                    break;
                }
                default:
                    if (e >= '0' && e <= '7') {
                        unsigned v = (unsigned)(e - '0');
                        unsigned k = 1;
                        while (k < 3 && i < len && s[i] >= '0' && s[i] <= '7') {
                            v = v * 8u + (unsigned)(s[i++] - '0'); ++k;
                        }
                        ch = (uint8_t)v;
                    } else {
                        ch = (uint8_t)e;
                    }
                    break;
            }
        } else {
            ch = (uint8_t)s[i++];
        }
        if (*n == *cap) {
            size_t nc = *cap ? *cap * 2 : 32;
            uint8_t *nb = cm_arena_alloc(arena, nc, 1);
            if (*n) memcpy(nb, *buf, *n);
            *buf = nb; *cap = nc;
        }
        (*buf)[(*n)++] = ch;
    }
}

static cm_pptok pull(cm_token_converter *cv) {
    if (cv->have_pending) {
        cv->have_pending = false;
        return cv->pending;
    }
    return cv->src_next(cv->src_ctx);
}

static void unpull(cm_token_converter *cv, cm_pptok t) {
    cv->pending = t;
    cv->have_pending = true;
}

cm_token cm_token_next(cm_token_converter *cv) {
    for (;;) {
        cm_pptok pt = pull(cv);
        cm_token tok = {
            .range = pt.range,
            .at_bol = pt.at_bol,
            .has_leading_space = pt.has_leading_space,
        };
        // A `#` at beginning-of-line surviving into phase 7a is a `#pragma`
        // line that the directive/cpp layer did not act on and re-emitted into
        // the token stream (e.g. `#pragma pack(...)`, `#pragma GCC ...`). Real
        // directives were already consumed; the only `#` that reaches here is
        // such a pragma remnant. The C standard says an unsupported pragma is
        // IGNORED — so skip the whole logical line up to (and including) its
        // terminating newline, then continue. Mapping `#` to EOF (as the
        // punctuator converter does for a stray `#`) would silently truncate
        // the rest of the translation unit at the first unhandled pragma.
        if (pt.kind == CM_PPTOK_PUNCT && pt.punct == CM_PUNCT_HASH &&
            pt.at_bol) {
            for (;;) {
                cm_pptok nx = pull(cv);
                if (nx.kind == CM_PPTOK_NEWLINE) break;
                if (nx.kind == CM_PPTOK_EOF) { unpull(cv, nx); break; }
            }
            continue;
        }
        switch (pt.kind) {
            case CM_PPTOK_EOF:
                tok.kind = CM_TOK_EOF;
                return tok;

            case CM_PPTOK_NEWLINE:
                // Phase 7a discards significant-newline markers (they mattered
                // only to the directive layer). Skip and continue.
                continue;

            case CM_PPTOK_IDENT: {
                cm_tokkind kw = cm_token_keyword_lookup(cv->in, cv->lo,
                                                        pt.spelling);
                tok.kind = kw;             // CM_TOK_IDENT if not a keyword
                tok.ident = pt.spelling;   // keyword nodes still carry spelling
                return tok;
            }

            case CM_PPTOK_NUMBER: {
                // Phase-2 token agent decodes/validates and types this. For the
                // skeleton: classify int vs float by a cheap spelling scan and
                // carry the raw spelling. Value left zero (pending sema/decode).
                size_t len = 0;
                const char *s = cm_intern_str(cv->in, pt.spelling, &len);
                bool is_float = false;
                for (size_t i = 0; i < len; i++) {
                    char c = s[i];
                    if (c == '.') { is_float = true; break; }
                    if ((c == 'e' || c == 'E') &&
                        !(len >= 2 && (s[0] == '0') &&
                          (s[1] == 'x' || s[1] == 'X'))) {
                        is_float = true; break;
                    }
                    if ((c == 'p' || c == 'P')) { is_float = true; break; }
                }
                tok.kind = is_float ? CM_TOK_FLOAT_LIT : CM_TOK_INT_LIT;
                tok.lit = (cm_literal){
                    .flags = is_float ? CM_LITF_FLOAT_FORM : CM_LITF_NONE,
                    .raw = pt.spelling,
                };
                if (!is_float)
                    decode_int_literal(s, len, &tok.lit);
                return tok;
            }

            case CM_PPTOK_CHARCONST: {
                tok.kind = CM_TOK_CHAR_LIT;
                tok.lit = (cm_literal){ .raw = pt.spelling, .unit_size = 1 };
                size_t clen = 0;
                const char *cs = cm_intern_str(cv->in, pt.spelling, &clen);
                decode_char_literal(cs, clen, &tok.lit);
                return tok;
            }

            case CM_PPTOK_STRINGLIT: {
                // Phase 6: concatenate adjacent string literals. The skeleton
                // gathers the run and records the count; value-array decoding is
                // the Phase-2 token agent's job. Mixing-prefix constraint checks
                // are deferred (M3/agent).
                tok.kind = CM_TOK_STRING_LIT;
                tok.lit = (cm_literal){ .raw = pt.spelling, .unit_size = 1 };
                // Decode this literal's bytes, then concatenate (C phase 6) the
                // bytes of every adjacent string literal into one buffer.
                uint8_t *bytes = nullptr; size_t blen = 0, bcap = 0;
                {
                    size_t sl = 0;
                    const char *ss = cm_intern_str(cv->in, pt.spelling, &sl);
                    decode_string_spelling(cv->arena, ss, sl, &bytes, &blen, &bcap);
                }
                for (;;) {
                    cm_pptok nx = pull(cv);
                    // Significant-newline markers are insignificant to phase 7a
                    // (see CM_PPTOK_NEWLINE above) and must NOT terminate an
                    // adjacent string-literal run: `"a"\n"b"` concatenates the
                    // same as `"a" "b"` (C translation phase 6). Skip them.
                    if (nx.kind == CM_PPTOK_NEWLINE) continue;
                    if (nx.kind == CM_PPTOK_STRINGLIT) {
                        size_t sl = 0;
                        const char *ss = cm_intern_str(cv->in, nx.spelling, &sl);
                        decode_string_spelling(cv->arena, ss, sl, &bytes, &blen, &bcap);
                        tok.range = cm_range_hull(tok.range, nx.range);
                        continue;
                    }
                    unpull(cv, nx);
                    break;
                }
                // Append the terminating NUL; unit_count INCLUDES it (cm_token.h).
                if (blen == bcap) {
                    size_t nc = bcap ? bcap + 1 : 1;
                    uint8_t *nb = cm_arena_alloc(cv->arena, nc, 1);
                    if (blen) memcpy(nb, bytes, blen);
                    bytes = nb; bcap = nc;
                }
                bytes[blen++] = 0;
                tok.lit.units = bytes;
                tok.lit.unit_count = blen;
                return tok;
            }

            case CM_PPTOK_PUNCT:
                tok.kind = punct_to_tok(pt.punct);
                // Assemble `::` from two adjacent ':' pp-punctuators (M1 does not
                // emit a `::` punctuator; it is a phase-7a token, used by C23
                // attribute namespaces `[[ns::name]]`). Adjacency is required:
                // the second ':' must have no intervening whitespace.
                if (tok.kind == CM_TOK_COLON) {
                    cm_pptok nx = pull(cv);
                    if (nx.kind == CM_PPTOK_PUNCT &&
                        punct_to_tok(nx.punct) == CM_TOK_COLON &&
                        !nx.has_leading_space) {
                        tok.kind = CM_TOK_COLONCOLON;
                        tok.range = cm_range_hull(pt.range, nx.range);
                    } else {
                        unpull(cv, nx);
                    }
                }
                return tok;

            case CM_PPTOK_HEADERNAME:
            case CM_PPTOK_OTHER:
            default:
                // A header-name should never reach phase 7a; a stray byte is an
                // error. Emit an EOF-classified error token's slot; the parser
                // surfaces a diagnostic. (Diag emission added with the converter
                // agent's real literal path.)
                tok.kind = CM_TOK_EOF;
                return tok;
        }
    }
}

const char *cm_tokkind_name(cm_tokkind k) {
    switch (k) {
        case CM_TOK_EOF:            return "eof";
        case CM_TOK_IDENT:          return "ident";
        case CM_TOK_TYPEDEF_NAME:   return "typedef-name";
        case CM_TOK_INT_LIT:        return "int-lit";
        case CM_TOK_FLOAT_LIT:      return "float-lit";
        case CM_TOK_CHAR_LIT:       return "char-lit";
        case CM_TOK_STRING_LIT:     return "string-lit";
        case CM_TOK_KW_AUTO:        return "auto";
        case CM_TOK_KW_BREAK:       return "break";
        case CM_TOK_KW_CASE:        return "case";
        case CM_TOK_KW_CHAR:        return "char";
        case CM_TOK_KW_CONST:       return "const";
        case CM_TOK_KW_CONTINUE:    return "continue";
        case CM_TOK_KW_DEFAULT:     return "default";
        case CM_TOK_KW_DO:          return "do";
        case CM_TOK_KW_DOUBLE:      return "double";
        case CM_TOK_KW_ELSE:        return "else";
        case CM_TOK_KW_ENUM:        return "enum";
        case CM_TOK_KW_EXTERN:      return "extern";
        case CM_TOK_KW_FLOAT:       return "float";
        case CM_TOK_KW_FOR:         return "for";
        case CM_TOK_KW_GOTO:        return "goto";
        case CM_TOK_KW_IF:          return "if";
        case CM_TOK_KW_INLINE:      return "inline";
        case CM_TOK_KW_INT:         return "int";
        case CM_TOK_KW_LONG:        return "long";
        case CM_TOK_KW_REGISTER:    return "register";
        case CM_TOK_KW_RESTRICT:    return "restrict";
        case CM_TOK_KW_RETURN:      return "return";
        case CM_TOK_KW_SHORT:       return "short";
        case CM_TOK_KW_SIGNED:      return "signed";
        case CM_TOK_KW_SIZEOF:      return "sizeof";
        case CM_TOK_KW_STATIC:      return "static";
        case CM_TOK_KW_STRUCT:      return "struct";
        case CM_TOK_KW_SWITCH:      return "switch";
        case CM_TOK_KW_TYPEDEF:     return "typedef";
        case CM_TOK_KW_UNION:       return "union";
        case CM_TOK_KW_UNSIGNED:    return "unsigned";
        case CM_TOK_KW_VOID:        return "void";
        case CM_TOK_KW_VOLATILE:    return "volatile";
        case CM_TOK_KW_WHILE:       return "while";
        case CM_TOK_KW_BOOL_:       return "_Bool";
        case CM_TOK_KW_COMPLEX_:    return "_Complex";
        case CM_TOK_KW_IMAGINARY_:  return "_Imaginary";
        case CM_TOK_KW_ALIGNAS_:    return "_Alignas";
        case CM_TOK_KW_ALIGNOF_:    return "_Alignof";
        case CM_TOK_KW_ATOMIC_:     return "_Atomic";
        case CM_TOK_KW_GENERIC_:    return "_Generic";
        case CM_TOK_KW_NORETURN_:   return "_Noreturn";
        case CM_TOK_KW_STATIC_ASSERT_: return "_Static_assert";
        case CM_TOK_KW_THREAD_LOCAL_:  return "_Thread_local";
        case CM_TOK_KW_BITINT_:     return "_BitInt";
        case CM_TOK_KW_DECIMAL32_:  return "_Decimal32";
        case CM_TOK_KW_DECIMAL64_:  return "_Decimal64";
        case CM_TOK_KW_DECIMAL128_: return "_Decimal128";
        case CM_TOK_KW_BOOL:        return "bool";
        case CM_TOK_KW_TRUE:        return "true";
        case CM_TOK_KW_FALSE:       return "false";
        case CM_TOK_KW_NULLPTR:     return "nullptr";
        case CM_TOK_KW_TYPEOF:      return "typeof";
        case CM_TOK_KW_TYPEOF_UNQUAL: return "typeof_unqual";
        case CM_TOK_KW_STATIC_ASSERT: return "static_assert";
        case CM_TOK_KW_THREAD_LOCAL:  return "thread_local";
        case CM_TOK_KW_ALIGNAS:     return "alignas";
        case CM_TOK_KW_ALIGNOF:     return "alignof";
        case CM_TOK_KW_CONSTEXPR:   return "constexpr";
        case CM_TOK_KW_ATTRIBUTE:   return "__attribute__";
        case CM_TOK_KW_ASM:         return "asm";
        case CM_TOK_KW_TYPEOF_GNU:  return "__typeof__";
        case CM_TOK_KW_INT128:      return "__int128";
        case CM_TOK_KW_THREAD_GNU:  return "__thread";
        case CM_TOK_KW_LABEL:       return "__label__";
        case CM_TOK_KW_BUILTIN_VA_ARG: return "__builtin_va_arg";
        case CM_TOK_KW_EXTENSION:   return "__extension__";
        case CM_TOK_KW_REAL_GNU:    return "__real__";
        case CM_TOK_KW_IMAG_GNU:    return "__imag__";
        case CM_TOK_KW_DECLSPEC:    return "__declspec";
        case CM_TOK_KW_TRY:         return "__try";
        case CM_TOK_KW_EXCEPT:      return "__except";
        case CM_TOK_KW_FINALLY:     return "__finally";
        case CM_TOK_KW_LEAVE:       return "__leave";
        case CM_TOK_KW_BUILTIN_VA_LIST: return "__builtin_va_list";
        case CM_TOK_LBRACKET:       return "[";
        case CM_TOK_RBRACKET:       return "]";
        case CM_TOK_LPAREN:         return "(";
        case CM_TOK_RPAREN:         return ")";
        case CM_TOK_LBRACE:         return "{";
        case CM_TOK_RBRACE:         return "}";
        case CM_TOK_DOT:            return ".";
        case CM_TOK_ARROW:          return "->";
        case CM_TOK_ELLIPSIS:       return "...";
        case CM_TOK_SEMI:           return ";";
        case CM_TOK_COMMA:          return ",";
        case CM_TOK_COLON:          return ":";
        case CM_TOK_COLONCOLON:     return "::";
        case CM_TOK_QUESTION:       return "?";
        case CM_TOK_PLUSPLUS:       return "++";
        case CM_TOK_MINUSMINUS:     return "--";
        case CM_TOK_PLUS:           return "+";
        case CM_TOK_MINUS:          return "-";
        case CM_TOK_STAR:           return "*";
        case CM_TOK_SLASH:          return "/";
        case CM_TOK_PERCENT:        return "%";
        case CM_TOK_AMP:            return "&";
        case CM_TOK_PIPE:           return "|";
        case CM_TOK_CARET:          return "^";
        case CM_TOK_TILDE:          return "~";
        case CM_TOK_BANG:           return "!";
        case CM_TOK_AMPAMP:         return "&&";
        case CM_TOK_PIPEPIPE:       return "||";
        case CM_TOK_LSHIFT:         return "<<";
        case CM_TOK_RSHIFT:         return ">>";
        case CM_TOK_LT:             return "<";
        case CM_TOK_GT:             return ">";
        case CM_TOK_LE:             return "<=";
        case CM_TOK_GE:             return ">=";
        case CM_TOK_EQEQ:           return "==";
        case CM_TOK_NE:             return "!=";
        case CM_TOK_EQ:             return "=";
        case CM_TOK_PLUSEQ:         return "+=";
        case CM_TOK_MINUSEQ:        return "-=";
        case CM_TOK_STAREQ:         return "*=";
        case CM_TOK_SLASHEQ:        return "/=";
        case CM_TOK_PERCENTEQ:      return "%=";
        case CM_TOK_AMPEQ:          return "&=";
        case CM_TOK_PIPEEQ:         return "|=";
        case CM_TOK_CARETEQ:        return "^=";
        case CM_TOK_LSHIFTEQ:       return "<<=";
        case CM_TOK_RSHIFTEQ:       return ">>=";
        case CM_TOK_LABEL_ADDR:     return "&&label";
        case CM_TOK__COUNT:         break;
    }
    return "<bad-tok-kind>";
}
