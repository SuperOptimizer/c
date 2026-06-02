// cm_token.h — phase-7a tokens: the parser's input alphabet (docs/04 §6.1).
//
// Phase 7a converts the preprocessor's pp-tokens (cm_pptok, M1) into the
// parser's `cm_token`: one enum value per keyword, per punctuator, and per
// literal class. Keyword recognition is dialect-gated (docs/04 §5.2); pp-numbers
// become typed integer/float literals; char/string literals are decoded to their
// code-unit values; and adjacent string literals are concatenated (phase 6) if
// the preprocessor did not already do so.
//
// DETERMINISM: a token's `range` is in cm_loc terms (already converted at
// pp-token creation, docs/03 §3.1); identifiers/typedef-names carry a cm_strid;
// literal values are host-independent (no float printf reaches output).
//
// SCOPE (M2 is parse-only): the converter classifies keywords and DECODES
// literal *spellings* to values; it does NOT do semantic constraint checking.
// Literal *type selection* (rank tables, _BitInt minimal width) is recorded as a
// best-effort hint here so the parser can build literal nodes; sema (M3) is the
// authority that finalizes/validates the literal's cm_type.
#ifndef CM_PARSE_CM_TOKEN_H
#define CM_PARSE_CM_TOKEN_H

#include <stdbool.h>
#include <stdint.h>

#include "cm_arena.h"
#include "cm_diag_engine.h"
#include "cm_interner.h"
#include "cm_loc.h"
#include "cm_lex.h"        // cm_langopts, cm_std
#include "cm_pptok.h"     // cm_pptok

// ---------------------------------------------------------------------------
// Token kinds (docs/04 §6.1). uint16_t: keywords + punctuators + literal
// classes comfortably exceed 256. Ordering is stable; new kinds append.
// ---------------------------------------------------------------------------
typedef enum : uint16_t {
    CM_TOK_EOF = 0,

    // --- identifier / name classes ---
    CM_TOK_IDENT,          // ordinary identifier (not a typedef-name in scope)
    CM_TOK_TYPEDEF_NAME,   // identifier currently naming a typedef (via §6.2)

    // --- literal classes (value in `lit`) ---
    CM_TOK_INT_LIT,        // integer constant
    CM_TOK_FLOAT_LIT,      // floating constant (incl. hex-float, _Decimal*)
    CM_TOK_CHAR_LIT,       // character constant (any prefix)
    CM_TOK_STRING_LIT,     // string literal (any prefix; post-concatenation)

    // --- keywords: C89/C99/C11 core ---
    CM_TOK_KW_AUTO, CM_TOK_KW_BREAK, CM_TOK_KW_CASE, CM_TOK_KW_CHAR,
    CM_TOK_KW_CONST, CM_TOK_KW_CONTINUE, CM_TOK_KW_DEFAULT, CM_TOK_KW_DO,
    CM_TOK_KW_DOUBLE, CM_TOK_KW_ELSE, CM_TOK_KW_ENUM, CM_TOK_KW_EXTERN,
    CM_TOK_KW_FLOAT, CM_TOK_KW_FOR, CM_TOK_KW_GOTO, CM_TOK_KW_IF,
    CM_TOK_KW_INLINE,      // C99
    CM_TOK_KW_INT, CM_TOK_KW_LONG, CM_TOK_KW_REGISTER,
    CM_TOK_KW_RESTRICT,    // C99
    CM_TOK_KW_RETURN, CM_TOK_KW_SHORT, CM_TOK_KW_SIGNED, CM_TOK_KW_SIZEOF,
    CM_TOK_KW_STATIC, CM_TOK_KW_STRUCT, CM_TOK_KW_SWITCH, CM_TOK_KW_TYPEDEF,
    CM_TOK_KW_UNION, CM_TOK_KW_UNSIGNED, CM_TOK_KW_VOID, CM_TOK_KW_VOLATILE,
    CM_TOK_KW_WHILE,

    // --- keywords: _Underscore spellings (C99/C11/C23) ---
    CM_TOK_KW_BOOL_,       // _Bool        (C99)
    CM_TOK_KW_COMPLEX_,    // _Complex     (C99)
    CM_TOK_KW_IMAGINARY_,  // _Imaginary   (C99)
    CM_TOK_KW_ALIGNAS_,    // _Alignas     (C11)
    CM_TOK_KW_ALIGNOF_,    // _Alignof     (C11)
    CM_TOK_KW_ATOMIC_,     // _Atomic      (C11)
    CM_TOK_KW_GENERIC_,    // _Generic     (C11)
    CM_TOK_KW_NORETURN_,   // _Noreturn    (C11)
    CM_TOK_KW_STATIC_ASSERT_, // _Static_assert (C11)
    CM_TOK_KW_THREAD_LOCAL_,  // _Thread_local  (C11)
    CM_TOK_KW_BITINT_,     // _BitInt      (C23)
    CM_TOK_KW_DECIMAL32_,  // _Decimal32   (C23, gated)
    CM_TOK_KW_DECIMAL64_,  // _Decimal64   (C23, gated)
    CM_TOK_KW_DECIMAL128_, // _Decimal128  (C23, gated)

    // --- keywords: C23 lowercase spellings ---
    CM_TOK_KW_BOOL,        // bool         (C23)
    CM_TOK_KW_TRUE,        // true         (C23)
    CM_TOK_KW_FALSE,       // false        (C23)
    CM_TOK_KW_NULLPTR,     // nullptr      (C23)
    CM_TOK_KW_TYPEOF,      // typeof       (C23)
    CM_TOK_KW_TYPEOF_UNQUAL, // typeof_unqual (C23)
    CM_TOK_KW_STATIC_ASSERT, // static_assert (C23)
    CM_TOK_KW_THREAD_LOCAL,  // thread_local  (C23)
    CM_TOK_KW_ALIGNAS,     // alignas      (C23)
    CM_TOK_KW_ALIGNOF,     // alignof      (C23)
    CM_TOK_KW_CONSTEXPR,   // constexpr    (C23)

    // --- keywords: GNU / common extensions (gnu mode, any std) ---
    CM_TOK_KW_ATTRIBUTE,   // __attribute__ / __attribute
    CM_TOK_KW_ASM,         // asm / __asm__ / __asm
    CM_TOK_KW_TYPEOF_GNU,  // __typeof__ / __typeof  (alias of typeof)
    CM_TOK_KW_INT128,      // __int128
    CM_TOK_KW_THREAD_GNU,  // __thread
    CM_TOK_KW_LABEL,       // __label__ (gnu local labels)
    CM_TOK_KW_BUILTIN_VA_ARG, // __builtin_va_arg (recognized; spelled like a call)
    CM_TOK_KW_EXTENSION,   // __extension__
    CM_TOK_KW_REAL_GNU,    // __real / __real__
    CM_TOK_KW_IMAG_GNU,    // __imag / __imag__

    // --- keywords: MS extensions (ms mode) ---
    CM_TOK_KW_DECLSPEC,    // __declspec
    CM_TOK_KW_TRY,         // __try
    CM_TOK_KW_EXCEPT,      // __except
    CM_TOK_KW_FINALLY,     // __finally
    CM_TOK_KW_LEAVE,       // __leave

    // --- punctuators (1:1 with cm_punct_id where applicable) ---
    CM_TOK_LBRACKET,       // [
    CM_TOK_RBRACKET,       // ]
    CM_TOK_LPAREN,         // (
    CM_TOK_RPAREN,         // )
    CM_TOK_LBRACE,         // {
    CM_TOK_RBRACE,         // }
    CM_TOK_DOT,            // .
    CM_TOK_ARROW,          // ->
    CM_TOK_ELLIPSIS,       // ...
    CM_TOK_SEMI,           // ;
    CM_TOK_COMMA,          // ,
    CM_TOK_COLON,          // :
    CM_TOK_COLONCOLON,     // :: (C23 attribute prefix separator)
    CM_TOK_QUESTION,       // ?
    CM_TOK_PLUSPLUS,       // ++
    CM_TOK_MINUSMINUS,     // --
    CM_TOK_PLUS,           // +
    CM_TOK_MINUS,          // -
    CM_TOK_STAR,           // *
    CM_TOK_SLASH,          // /
    CM_TOK_PERCENT,        // %
    CM_TOK_AMP,            // &
    CM_TOK_PIPE,           // |
    CM_TOK_CARET,          // ^
    CM_TOK_TILDE,          // ~
    CM_TOK_BANG,           // !
    CM_TOK_AMPAMP,         // &&
    CM_TOK_PIPEPIPE,       // ||
    CM_TOK_LSHIFT,         // <<
    CM_TOK_RSHIFT,         // >>
    CM_TOK_LT,             // <
    CM_TOK_GT,             // >
    CM_TOK_LE,             // <=
    CM_TOK_GE,             // >=
    CM_TOK_EQEQ,           // ==
    CM_TOK_NE,             // !=
    CM_TOK_EQ,             // =
    CM_TOK_PLUSEQ,         // +=
    CM_TOK_MINUSEQ,        // -=
    CM_TOK_STAREQ,         // *=
    CM_TOK_SLASHEQ,        // /=
    CM_TOK_PERCENTEQ,      // %=
    CM_TOK_AMPEQ,          // &=
    CM_TOK_PIPEEQ,         // |=
    CM_TOK_CARETEQ,        // ^=
    CM_TOK_LSHIFTEQ,       // <<=
    CM_TOK_RSHIFTEQ,       // >>=
    CM_TOK_LABEL_ADDR,     // && as label-address introducer is the same token as
                           // CM_TOK_AMPAMP; this slot is reserved/unused so the
                           // parser disambiguates by context (kept for clarity).

    // Appended last to keep the numeric value of every existing kind stable
    // (the punctuator block must keep its values; see cm_token.c notes).
    CM_TOK_KW_BUILTIN_VA_LIST, // __builtin_va_list (a builtin type-specifier)

    CM_TOK__COUNT,         // sentinel: number of token kinds
} cm_tokkind;

// ---------------------------------------------------------------------------
// Literal suffix / encoding flags (docs/04 §5.3). Bitset; recorded verbatim so
// sema can validate. Distinct namespaces for integer/float/char/string but kept
// in one bitset for compactness.
// ---------------------------------------------------------------------------
typedef enum : uint16_t {
    CM_LITF_NONE      = 0,
    // integer/float suffixes
    CM_LITF_U         = 1u << 0,   // u/U
    CM_LITF_L         = 1u << 1,   // l/L  (one)
    CM_LITF_LL        = 1u << 2,   // ll/LL
    CM_LITF_F         = 1u << 3,   // f/F   (float)
    CM_LITF_WB        = 1u << 4,   // wb/WB (_BitInt literal, C23)
    CM_LITF_DF        = 1u << 5,   // df    (_Decimal32, C23)
    CM_LITF_DD        = 1u << 6,   // dd    (_Decimal64, C23)
    CM_LITF_DL        = 1u << 7,   // dl    (_Decimal128, C23)
    CM_LITF_IMAG      = 1u << 8,   // i/j   (gnu imaginary)
    // base / form (integer)
    CM_LITF_HEX       = 1u << 9,   // 0x / hex-float
    CM_LITF_OCTAL     = 1u << 10,  // leading 0
    CM_LITF_BINARY    = 1u << 11,  // 0b (C23)
    CM_LITF_FLOAT_FORM= 1u << 12,  // value lives in `f64` not `u64`
} cm_litflags;

// Character/string encoding prefix (docs/04 §5.3).
typedef enum : uint8_t {
    CM_ENC_NONE = 0,   // (plain)        char        / char
    CM_ENC_U8,         // u8             char8_t     / unsigned char
    CM_ENC_U16,        // u              char16_t
    CM_ENC_U32,        // U              char32_t
    CM_ENC_WIDE,       // L              wchar_t
} cm_lit_enc;

// ---------------------------------------------------------------------------
// A decoded literal value (docs/04 §6.1 `cm_literal`). Faithful representation
// for M2; sema finalizes the cm_type. Float bits are stored as the host double
// value reconstructed deterministically via softfloat-style decoding (no host
// strtod into output paths); for M2 we keep the decoded value + the raw spelling
// so M3/M9 can re-evaluate with the softfloat core if needed.
// ---------------------------------------------------------------------------
typedef struct {
    cm_litflags flags;       // suffix/base/form bits
    cm_lit_enc  enc;         // encoding prefix (char/string)
    uint32_t    bitint_width;// CM_LITF_WB: minimal width holding the value (hint)
    union {
        uint64_t    u64;     // integer / char-constant code value (form != FLOAT)
        double      f64;     // floating value (FLOAT_FORM)
    } v;
    // String/char literals retain the decoded code-unit array AND raw spelling.
    cm_strid    raw;         // interned verbatim spelling (for `#`, diagnostics)
    const void *units;       // decoded code units (string lit); arena-owned
    size_t      unit_count;  // number of code units (excludes implicit NUL? no:
                             // includes the terminating NUL for strings)
    uint8_t     unit_size;   // bytes per code unit: 1/2/4 by encoding
} cm_literal;

// ---------------------------------------------------------------------------
// The token (docs/04 §6.1). Plain data, trivially copyable.
// ---------------------------------------------------------------------------
typedef struct {
    cm_tokkind kind;
    cm_range   range;        // [begin,end) in cm_loc terms (docs/03 §3.1)
    bool       at_bol;          // first token of a logical line (provenance)
    bool       has_leading_space;
    union {
        cm_strid   ident;    // CM_TOK_IDENT / CM_TOK_TYPEDEF_NAME / keyword spelling
        cm_literal lit;      // CM_TOK_*_LIT
    };
} cm_token;

// ---------------------------------------------------------------------------
// The converter (phase 7a). Pulls pp-tokens from a source and yields cm_tokens.
//
// Because the parser needs typedef-name disambiguation (§6.2), the IDENT vs
// TYPEDEF_NAME decision is NOT made here — the converter always emits CM_TOK_IDENT
// for non-keyword identifiers; the parser reclassifies to CM_TOK_TYPEDEF_NAME on
// demand via cm_scope. Keyword recognition (gated) IS done here.
// ---------------------------------------------------------------------------
typedef struct cm_token_converter cm_token_converter;

// A pp-token source: returns the next pp-token by value. `cm_lex_next` matches
// this for a raw stream; the macro/directive pipeline wraps its output the same
// way. `ctx` is the source object.
typedef cm_pptok (*cm_pptok_next_fn)(void *ctx);

// Create a converter over a pp-token source. Storage is arena-owned. `lo`/`in`/
// `dg` are borrowed for the converter's lifetime. Returns CM_ERR_INVALID_ARG on
// null required args.
[[nodiscard]] cm_status cm_token_converter_create(cm_token_converter **out,
                                                  cm_arena *arena,
                                                  const cm_langopts *lo,
                                                  cm_interner *in,
                                                  cm_diag_engine *dg,
                                                  cm_pptok_next_fn src_next,
                                                  void *src_ctx);

// Produce the next real token (docs/04 §6.1). At end of input returns a token
// with kind == CM_TOK_EOF (returned indefinitely). Performs keyword recognition,
// pp-number validation/typing, char/string decoding, and adjacent string-literal
// concatenation (phase 6). Never fails on input: malformed literals are reported
// via the diag engine and a best-effort token is returned.
cm_token cm_token_next(cm_token_converter *cv);

// Classify a keyword spelling for the active dialect. Returns the keyword
// cm_tokkind, or CM_TOK_IDENT if `id` is not a keyword under `lo`. Exposed so the
// scope/parser layers and tests can share one gating table. `id` is the interned
// identifier spelling.
[[nodiscard]] cm_tokkind cm_token_keyword_lookup(const cm_interner *in,
                                                 const cm_langopts *lo,
                                                 cm_strid id);

// Stable, ASCII name for a token kind (for --dump-ast / diagnostics). Returns
// static read-only data; safe on any determinism path.
[[nodiscard]] const char *cm_tokkind_name(cm_tokkind k);

#endif // CM_PARSE_CM_TOKEN_H
