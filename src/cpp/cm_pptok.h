// cm_pptok.h — the preprocessing-token (pp-token) value type (docs/04 §5.1, §5.5).
//
// A pp-token is the output of translation phase 3 (the lexer, cm_lex.h) and the
// unit the preprocessor (phases 4-6, the macro engine + directive layer) consumes
// and produces. This header owns the SOLE definition of cm_pptok_kind and
// cm_pptok; every downstream component (macro expander, #-directive dispatcher,
// the -E reconstructor, and — after phase 7a — the parser's token converter)
// refers to these field names.
//
// Design notes (docs/04 §4.4, §5.1):
//   * The kind is the maximal-munch lexical class, NOT a validated constant. A
//     pp-number such as `0x1p+` or `1.2e+f` lexes as CM_PPTOK_NUMBER and is only
//     diagnosed at phase-7a conversion; this is mandated by the standard so that
//     `##` pasting can build numbers from fragments.
//   * `range` is a cm_range (cm_loc-based, docs/03 §3.1), already converted from
//     the lexer's internal packed (fileid,offset) form at token creation. The
//     internal cm_srcloc/cm_srcrange never escape into a pp-token.
//   * `spelling` is the interned lexeme bytes (cm_strid). Stringizing (`#`) and
//     pasting (`##`) operate on spelling, so it is retained verbatim — including
//     the original digraph spelling (`<:` not `[`) per docs/04 §4.6.
//   * Two whitespace flags (`at_bol`, `has_leading_space`) carry exactly the
//     information needed to (a) dispatch directives — a `#`/`%:` is a directive
//     introducer only when at_bol — and (b) faithfully reconstruct `-E` text and
//     evaluate `#`/`##` whitespace collapsing (docs/04 §4.4).
#ifndef CM_CPP_CM_PPTOK_H
#define CM_CPP_CM_PPTOK_H

#include <stdint.h>

#include "cm_loc.h"        // cm_loc, cm_range (docs/03 §3.1)
#include "cm_interner.h"   // cm_strid

// pp-token lexical class (docs/04 §5.1). uint8_t: a TU carries tens of millions.
typedef enum : uint8_t {
    CM_PPTOK_EOF = 0,    // end of the token stream (terminal)
    CM_PPTOK_IDENT,      // identifier (incl. UCNs, extended ids, GNU `$`)
    CM_PPTOK_NUMBER,     // pp-number (liberal superset; validated at phase 7a)
    CM_PPTOK_CHARCONST,  // character constant: '..' L'..' u'..' U'..' u8'..'
    CM_PPTOK_STRINGLIT,  // string literal: ".." L".." u8".." u".." U".."
    CM_PPTOK_PUNCT,      // punctuator or digraph (canonical id in `punct`)
    CM_PPTOK_HEADERNAME, // <...> or "..." — ONLY in #include header mode
    CM_PPTOK_NEWLINE,    // significant end-of-logical-line (directives need it)
    CM_PPTOK_OTHER,      // a single stray byte the grammar gives no token to
} cm_pptok_kind;

// Canonical punctuator id (docs/04 §5.4). Digraphs map to their canonical
// meaning here while `spelling` keeps the original bytes for `#`-stringizing.
// uint8_t fits the whole C punctuator set with room to spare.
typedef enum : uint8_t {
    CM_PUNCT_NONE = 0,
    // Brackets / grouping.
    CM_PUNCT_LBRACKET,    // [   (also digraph <:)
    CM_PUNCT_RBRACKET,    // ]   (also digraph :>)
    CM_PUNCT_LPAREN,      // (
    CM_PUNCT_RPAREN,      // )
    CM_PUNCT_LBRACE,      // {   (also digraph <%)
    CM_PUNCT_RBRACE,      // }   (also digraph %>)
    // Member / misc.
    CM_PUNCT_DOT,         // .
    CM_PUNCT_ARROW,       // ->
    CM_PUNCT_ELLIPSIS,    // ...
    CM_PUNCT_SEMI,        // ;
    CM_PUNCT_COMMA,       // ,
    CM_PUNCT_COLON,       // :
    CM_PUNCT_QUESTION,    // ?
    // Increment / decrement.
    CM_PUNCT_PLUSPLUS,    // ++
    CM_PUNCT_MINUSMINUS,  // --
    // Arithmetic.
    CM_PUNCT_PLUS,        // +
    CM_PUNCT_MINUS,       // -
    CM_PUNCT_STAR,        // *
    CM_PUNCT_SLASH,       // /
    CM_PUNCT_PERCENT,     // %
    // Bitwise / logical.
    CM_PUNCT_AMP,         // &
    CM_PUNCT_PIPE,        // |
    CM_PUNCT_CARET,       // ^
    CM_PUNCT_TILDE,       // ~
    CM_PUNCT_BANG,        // !
    CM_PUNCT_AMPAMP,      // &&
    CM_PUNCT_PIPEPIPE,    // ||
    CM_PUNCT_LSHIFT,      // <<
    CM_PUNCT_RSHIFT,      // >>
    // Relational / equality.
    CM_PUNCT_LT,          // <
    CM_PUNCT_GT,          // >
    CM_PUNCT_LE,          // <=
    CM_PUNCT_GE,          // >=
    CM_PUNCT_EQEQ,        // ==
    CM_PUNCT_NE,          // !=
    // Assignment.
    CM_PUNCT_EQ,          // =
    CM_PUNCT_PLUSEQ,      // +=
    CM_PUNCT_MINUSEQ,     // -=
    CM_PUNCT_STAREQ,      // *=
    CM_PUNCT_SLASHEQ,     // /=
    CM_PUNCT_PERCENTEQ,   // %=
    CM_PUNCT_AMPEQ,       // &=
    CM_PUNCT_PIPEEQ,      // |=
    CM_PUNCT_CARETEQ,     // ^=
    CM_PUNCT_LSHIFTEQ,    // <<=
    CM_PUNCT_RSHIFTEQ,    // >>=
    // Preprocessor-significant.
    CM_PUNCT_HASH,        // #   (also digraph %:)
    CM_PUNCT_HASHHASH,    // ##  (also digraph %:%:)
} cm_punct_id;

// The pp-token value (docs/04 §5.5). Plain data; trivially copyable by value,
// which is how cm_lex_next and cm_pp_next hand it back.
typedef struct {
    cm_pptok_kind kind;             // lexical class (above)
    cm_punct_id   punct;            // canonical punctuator (kind==CM_PPTOK_PUNCT)
    bool          at_bol;           // first pp-token of a logical line (docs/04 §4.4)
    bool          has_leading_space;// whitespace/comment preceded it (docs/04 §4.4)
    bool          from_digraph;     // PUNCT spelled with a digraph (docs/04 §4.6)
    bool          had_ucn;          // IDENT contained a \u/\U escape (diag/normalize)
    cm_range      range;            // source span [begin,end) in cm_loc terms
    cm_strid      spelling;         // interned verbatim lexeme bytes (CM_STRID_NONE for EOF)
} cm_pptok;

#endif // CM_CPP_CM_PPTOK_H
