// cm_lex.c — translation phases 1-3 (docs/04 §4.2-4.4, §5). See cm_lex.h.
//
// Strategy: cm_lex_create runs phases 1-2 once, producing a normalized "logical"
// byte buffer `lb` (BOM stripped, \r\n / \r -> \n, trigraphs replaced if gated,
// backslash-newline splices removed). A parallel `map` array records, for each
// logical byte, the ORIGINAL source byte offset it came from, so every cm_range
// the scanner emits points at the real physical bytes (carets stay accurate
// across splices/trigraphs, docs/04 §4.3). Phase 3 then scans `lb` with no
// further charset concerns. UTF-8 validation happens in the phase-1 copy.

#include "cm_lex.h"

#include <string.h>

#include "cm_panic.h"

// ---------------------------------------------------------------------------
// Diagnostic ids/groups (local to the lexer; the global catalog in docs/03 will
// assign canonical numbers later — these are stable within this TU's output).
// ---------------------------------------------------------------------------
enum {
    CM_DIAG_LEX_INVALID_UTF8 = 4001,
    CM_DIAG_LEX_STRAY_BYTE,
    CM_DIAG_LEX_UNTERMINATED_COMMENT,
    CM_DIAG_LEX_UNTERMINATED_STRING,
    CM_DIAG_LEX_UNTERMINATED_CHAR,
    CM_DIAG_LEX_EMPTY_CHAR,
    CM_DIAG_LEX_BAD_UCN,
    CM_DIAG_LEX_UNTERMINATED_HEADER,
    CM_DIAG_LEX_TRAILING_BACKSLASH,
    CM_DIAG_LEX_MISSING_NEWLINE_EOF,
};
enum { CM_WGROUP_NONE = 0 };

// ---------------------------------------------------------------------------
// Lexer state.
// ---------------------------------------------------------------------------
struct cm_lexer {
    cm_arena       *arena;
    const cm_langopts *lo;
    cm_interner    *in;
    cm_diag_engine *dg;
    uint32_t        loc_base;

    const char     *lb;     // logical (phase-1/2 normalized) bytes
    size_t          lb_len;
    const uint32_t *map;     // map[i] = original source offset of logical byte i;
                             // map has lb_len+1 entries (map[lb_len] = end offset)
    size_t          pos;     // current logical offset

    bool            header_mode;
    bool            at_bol;  // next token begins a logical line
    bool            seen_space; // whitespace/comment pending before next token
};

// ---------------------------------------------------------------------------
// Phase 1 + 2: build the normalized logical buffer + offset map.
// ---------------------------------------------------------------------------

// Length (1-4) of a UTF-8 sequence by lead byte, or 0 if not a valid lead.
static int cm__utf8_len(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 0;
}

// Trigraph: given the char after "??", return its replacement, or 0 if none.
static char cm__trigraph(char c) {
    switch (c) {
        case '=':  return '#';
        case '(':  return '[';
        case '/':  return '\\';
        case ')':  return ']';
        case '\'': return '^';
        case '<':  return '{';
        case '!':  return '|';
        case '>':  return '}';
        case '-':  return '~';
        default:   return 0;
    }
}

// Run phases 1-2 over [src,src+len). Allocates lb (NUL-terminated) and map in
// the arena. Reports invalid UTF-8 via dg. loc_base maps source offset -> cm_loc.
static cm_status cm__normalize(cm_lexer *lx, const char *src, size_t len) {
    // Worst case the logical buffer is no larger than the input (every transform
    // only deletes or 1:1-substitutes bytes). +1 for a trailing NUL sentinel.
    char     *out = (char *)cm_arena_alloc(lx->arena, len + 1, 1);
    uint32_t *map = CM_ARENA_NEW_N(lx->arena, uint32_t, len + 1);
    size_t    oi = 0;
    size_t    i  = 0;

    // BOM strip (docs/04 §4.2): a leading UTF-8 BOM EF BB BF.
    if (len >= 3 && (unsigned char)src[0] == 0xEF &&
        (unsigned char)src[1] == 0xBB && (unsigned char)src[2] == 0xBF) {
        i = 3;
    }

    while (i < len) {
        unsigned char c = (unsigned char)src[i];

        // Line endings: \r\n and lone \r -> \n (docs/04 §4.2).
        if (c == '\r') {
            map[oi] = (uint32_t)i;
            out[oi++] = '\n';
            i += (i + 1 < len && src[i + 1] == '\n') ? 2 : 1;
            continue;
        }

        // Trigraphs (gated; C23 removed them) (docs/04 §4.2).
        if (lx->lo->trigraphs && c == '?' && i + 2 < len && src[i + 1] == '?') {
            char r = cm__trigraph(src[i + 2]);
            if (r) {
                map[oi] = (uint32_t)i;
                out[oi++] = r;
                i += 3;
                continue;
            }
        }

        // Phase 2: backslash-newline splice (after trigraph ??/ became '\\').
        // Skip a backslash directly followed by a (normalized) newline. We must
        // account for \r\n / \r after the backslash too.
        if (c == '\\') {
            size_t j = i + 1;
            if (j < len && (src[j] == '\n' || src[j] == '\r')) {
                // consume backslash + the newline (in either spelling)
                if (src[j] == '\r' && j + 1 < len && src[j + 1] == '\n') i = j + 2;
                else i = j + 1;
                continue;
            }
            if (j == len) {
                // Trailing backslash at EOF (docs/04 §4.3): drop it, diagnose.
                cm_loc at = { .raw = lx->loc_base + (uint32_t)i };
                cm_diag_builder b = cm_diag_engine_begin(
                    lx->dg, CM_SEV_WARNING, CM_DIAG_LEX_TRAILING_BACKSLASH,
                    CM_WGROUP_NONE, false, at,
                    CM_SV("backslash-newline at end of file"));
                cm_diag_span_primary(&b, cm_range_point(at), CM_SV(""));
                (void)cm_diag_engine_emit(lx->dg, &b);
                i = len;
                continue;
            }
            // ordinary backslash; fall through to copy
        }

        // UTF-8 validation for multi-byte sequences (docs/04 §4.2). ASCII passes
        // straight through; a bad lead/continuation is a diagnostic and we copy
        // the single offending byte to keep scanning (recovery).
        if (c >= 0x80) {
            int n = cm__utf8_len(c);
            bool ok = (n >= 2);
            for (int k = 1; ok && k < n; k++) {
                if (i + (size_t)k >= len ||
                    ((unsigned char)src[i + (size_t)k] & 0xC0) != 0x80) {
                    ok = false;
                }
            }
            if (!ok) {
                cm_loc at = { .raw = lx->loc_base + (uint32_t)i };
                cm_diag_builder b = cm_diag_engine_begin(
                    lx->dg, CM_SEV_ERROR, CM_DIAG_LEX_INVALID_UTF8,
                    CM_WGROUP_NONE, false, at,
                    CM_SV("invalid UTF-8 byte in source"));
                cm_diag_span_primary(&b, cm_range_point(at), CM_SV(""));
                (void)cm_diag_engine_emit(lx->dg, &b);
                map[oi] = (uint32_t)i;
                out[oi++] = src[i++];
                continue;
            }
            for (int k = 0; k < n; k++) {
                map[oi] = (uint32_t)(i + (size_t)k);
                out[oi++] = src[i + (size_t)k];
            }
            i += (size_t)n;
            continue;
        }

        // Ordinary byte (incl. ordinary backslash, '\n').
        map[oi] = (uint32_t)i;
        out[oi++] = src[i++];
    }

    map[oi] = (uint32_t)len;   // end sentinel
    out[oi] = '\0';
    lx->lb = out;
    lx->lb_len = oi;
    lx->map = map;
    return CM_OK;
}

// ---------------------------------------------------------------------------
// Token building helpers.
// ---------------------------------------------------------------------------

// cm_loc for logical offset o (clamped to the end sentinel).
static cm_loc cm__loc_at(const cm_lexer *lx, size_t o) {
    if (o > lx->lb_len) o = lx->lb_len;
    return (cm_loc){ .raw = lx->loc_base + lx->map[o] };
}

// Build a token of `kind` spanning logical [start,end), interning the spelling.
static cm_pptok cm__make(cm_lexer *lx, cm_pptok_kind kind,
                         size_t start, size_t end) {
    cm_pptok t = {
        .kind = kind,
        .punct = CM_PUNCT_NONE,
        .at_bol = lx->at_bol,
        .has_leading_space = lx->seen_space,
        .from_digraph = false,
        .had_ucn = false,
        .range = { .begin = cm__loc_at(lx, start), .end = cm__loc_at(lx, end) },
        .spelling = cm_intern(lx->in, lx->lb + start, end - start),
    };
    lx->at_bol = false;
    lx->seen_space = false;
    return t;
}

// ---------------------------------------------------------------------------
// Character classes (ASCII; the >=0x80 path treats extended bytes as ident
// constituents, which the C23 XID rules approximate for our UTF-8 slice).
// ---------------------------------------------------------------------------
static bool cm__is_id_start(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
           c >= 0x80;
}
static bool cm__is_id_cont(unsigned char c) {
    return cm__is_id_start(c) || (c >= '0' && c <= '9');
}
static bool cm__is_digit(unsigned char c) { return c >= '0' && c <= '9'; }
static bool cm__is_hex(unsigned char c) {
    return cm__is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// ---------------------------------------------------------------------------
// UCN scan: at lb[*p] == '\\' and next is 'u' or 'U'. Validates the hex digit
// count; on a bad UCN emits a diagnostic and still advances past what it can so
// the identifier scan recovers. Returns true if a (well- or ill-formed) UCN was
// consumed, advancing *p; sets *bad on malformedness.
// ---------------------------------------------------------------------------
static bool cm__scan_ucn(cm_lexer *lx, size_t *p, bool *bad) {
    size_t s = *p;
    if (lx->lb[s] != '\\') return false;
    char u = lx->lb[s + 1];
    if (u != 'u' && u != 'U') return false;
    int want = (u == 'u') ? 4 : 8;
    size_t q = s + 2;
    int got = 0;
    while (got < want && cm__is_hex((unsigned char)lx->lb[q])) { q++; got++; }
    if (got != want) {
        cm_loc at = cm__loc_at(lx, s);
        cm_diag_builder b = cm_diag_engine_begin(
            lx->dg, CM_SEV_ERROR, CM_DIAG_LEX_BAD_UCN, CM_WGROUP_NONE, false,
            at, CM_SV("incomplete universal character name"));
        cm_diag_span_primary(&b, (cm_range){ cm__loc_at(lx, s), cm__loc_at(lx, q) },
                             CM_SV(""));
        (void)cm_diag_engine_emit(lx->dg, &b);
        *bad = true;
    }
    *p = q;
    return true;
}

// ---------------------------------------------------------------------------
// Identifier (docs/04 §5.2): id-start id-continue*, with UCNs and (gnu) `$`.
// Assumes lb[start] is a valid id-start (or a `\u`/`\U` UCN start).
// ---------------------------------------------------------------------------
static cm_pptok cm__lex_ident(cm_lexer *lx, size_t start) {
    size_t p = start;
    bool had_ucn = false;
    for (;;) {
        unsigned char c = (unsigned char)lx->lb[p];
        if (c == '\\' && (lx->lb[p + 1] == 'u' || lx->lb[p + 1] == 'U')) {
            bool bad = false;
            if (cm__scan_ucn(lx, &p, &bad)) { had_ucn = true; continue; }
        }
        if (cm__is_id_cont(c)) { p++; continue; }
        if (c == '$' && lx->lo->dollar_in_ident) { p++; continue; }
        break;
    }
    cm_pptok t = cm__make(lx, CM_PPTOK_IDENT, start, p);
    t.had_ucn = had_ucn;
    lx->pos = p;
    return t;
}

// ---------------------------------------------------------------------------
// pp-number (docs/04 §5.3): the liberal maximal-munch superset. Grammar:
//   pp-number := ( . )? digit ( digit | id-nondigit | . | [eEpP][+-] | ' )*
// We start having already consumed an initial digit, or a '.' immediately
// followed by a digit. Digit separators ' and exponent sign-pairs are part of
// the lexeme; binary 0b and hex floats fall out of this naturally.
// ---------------------------------------------------------------------------
static cm_pptok cm__lex_number(cm_lexer *lx, size_t start) {
    size_t p = start;
    // consume the already-validated first char(s) below in the loop
    while (p < lx->lb_len) {
        unsigned char c = (unsigned char)lx->lb[p];
        if (c == 'e' || c == 'E' || c == 'p' || c == 'P') {
            char n = lx->lb[p + 1];
            if (n == '+' || n == '-') { p += 2; continue; }
            p++;
            continue;
        }
        // UCN as identifier-nondigit inside a pp-number is permitted.
        if (c == '\\' && (lx->lb[p + 1] == 'u' || lx->lb[p + 1] == 'U')) {
            bool bad = false;
            if (cm__scan_ucn(lx, &p, &bad)) continue;
        }
        if (cm__is_id_cont(c) || c == '.' || c == '\'') {
            // C23 digit separator: ' must sit between two pp-number constituents,
            // but the liberal lexer just absorbs it; phase 7a validates placement.
            p++;
            continue;
        }
        break;
    }
    cm_pptok t = cm__make(lx, CM_PPTOK_NUMBER, start, p);
    lx->pos = p;
    return t;
}

// ---------------------------------------------------------------------------
// Char/string literal body scan from the opening quote at lb[q] (q==' or ").
// Returns the offset just past the closing quote; on an unterminated literal
// (newline or EOF before close) returns that stopping offset and sets *unterm.
// Handles backslash escapes generically (the value isn't decoded until phase 5).
// ---------------------------------------------------------------------------
static size_t cm__scan_quoted(cm_lexer *lx, size_t q, char quote, bool *unterm) {
    size_t p = q + 1;
    while (p < lx->lb_len) {
        char c = lx->lb[p];
        if (c == '\\') {
            // An escape; skip the backslash and the next byte (if any). The
            // value/validity of the escape is a phase-5 concern.
            if (p + 1 < lx->lb_len && lx->lb[p + 1] != '\n') { p += 2; continue; }
            // backslash before newline/EOF -> unterminated
            *unterm = true;
            return p;
        }
        if (c == quote) return p + 1;
        if (c == '\n') { *unterm = true; return p; }
        p++;
    }
    *unterm = true;
    return p;
}

static cm_pptok cm__lex_string(cm_lexer *lx, size_t start, size_t quote_off) {
    bool unterm = false;
    size_t end = cm__scan_quoted(lx, quote_off, '"', &unterm);
    if (unterm) {
        cm_loc at = cm__loc_at(lx, start);
        cm_diag_builder b = cm_diag_engine_begin(
            lx->dg, CM_SEV_ERROR, CM_DIAG_LEX_UNTERMINATED_STRING,
            CM_WGROUP_NONE, false, at, CM_SV("unterminated string literal"));
        cm_diag_span_primary(&b, (cm_range){ cm__loc_at(lx, start), cm__loc_at(lx, end) },
                             CM_SV(""));
        (void)cm_diag_engine_emit(lx->dg, &b);
    }
    cm_pptok t = cm__make(lx, CM_PPTOK_STRINGLIT, start, end);
    lx->pos = end;
    return t;
}

static cm_pptok cm__lex_char(cm_lexer *lx, size_t start, size_t quote_off) {
    bool unterm = false;
    size_t end = cm__scan_quoted(lx, quote_off, '\'', &unterm);
    if (unterm) {
        cm_loc at = cm__loc_at(lx, start);
        cm_diag_builder b = cm_diag_engine_begin(
            lx->dg, CM_SEV_ERROR, CM_DIAG_LEX_UNTERMINATED_CHAR,
            CM_WGROUP_NONE, false, at, CM_SV("unterminated character constant"));
        cm_diag_span_primary(&b, (cm_range){ cm__loc_at(lx, start), cm__loc_at(lx, end) },
                             CM_SV(""));
        (void)cm_diag_engine_emit(lx->dg, &b);
    } else if (end == quote_off + 2) {
        // empty '' (docs/04 §5.3): a constraint violation.
        cm_loc at = cm__loc_at(lx, start);
        cm_diag_builder b = cm_diag_engine_begin(
            lx->dg, CM_SEV_ERROR, CM_DIAG_LEX_EMPTY_CHAR, CM_WGROUP_NONE, false,
            at, CM_SV("empty character constant"));
        cm_diag_span_primary(&b, (cm_range){ cm__loc_at(lx, start), cm__loc_at(lx, end) },
                             CM_SV(""));
        (void)cm_diag_engine_emit(lx->dg, &b);
    }
    cm_pptok t = cm__make(lx, CM_PPTOK_CHARCONST, start, end);
    lx->pos = end;
    return t;
}

// Recognize an encoding prefix at lb[p] for a following quote. Sets *quote_off
// to the quote's offset and returns true on match. Prefixes: u8 u U L (string);
// for char constants u8 is C23. We accept the lexical prefix regardless of std;
// std-gating of u8'' is a phase-7a concern.
static bool cm__match_prefix(cm_lexer *lx, size_t p, char quote, size_t *quote_off) {
    char c0 = lx->lb[p];
    if (c0 == 'u' && lx->lb[p + 1] == '8' && lx->lb[p + 2] == quote) {
        *quote_off = p + 2; return true;
    }
    if ((c0 == 'u' || c0 == 'U' || c0 == 'L') && lx->lb[p + 1] == quote) {
        *quote_off = p + 1; return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Header name (docs/04 §5.1): only in header mode, for #include/#embed operand.
// <...> up to the matching '>' (no escapes), or "..." up to the matching '"'.
// ---------------------------------------------------------------------------
static cm_pptok cm__lex_header(cm_lexer *lx, size_t start, char close) {
    size_t p = start + 1;
    while (p < lx->lb_len && lx->lb[p] != close && lx->lb[p] != '\n') p++;
    bool unterm = (p >= lx->lb_len || lx->lb[p] == '\n');
    size_t end = unterm ? p : p + 1;
    if (unterm) {
        cm_loc at = cm__loc_at(lx, start);
        cm_diag_builder b = cm_diag_engine_begin(
            lx->dg, CM_SEV_ERROR, CM_DIAG_LEX_UNTERMINATED_HEADER,
            CM_WGROUP_NONE, false, at, CM_SV("missing terminating character in header name"));
        cm_diag_span_primary(&b, (cm_range){ cm__loc_at(lx, start), cm__loc_at(lx, end) },
                             CM_SV(""));
        (void)cm_diag_engine_emit(lx->dg, &b);
    }
    cm_pptok t = cm__make(lx, CM_PPTOK_HEADERNAME, start, end);
    lx->pos = end;
    return t;
}

// ---------------------------------------------------------------------------
// Punctuator (docs/04 §5.4): maximal munch over all C punctuators + digraphs.
// Returns the canonical id and advances lx->pos; sets *from_digraph.
// ---------------------------------------------------------------------------
static cm_punct_id cm__lex_punct(cm_lexer *lx, size_t start, size_t *end_out,
                                 bool *from_digraph) {
    const char *s = lx->lb + start;
    size_t rem = lx->lb_len - start;
    *from_digraph = false;
    cm_punct_id id = CM_PUNCT_NONE;
    size_t n = 1;

    // Helper macros to test a fixed-length lexeme.
    #define CM__HAS(lit) (rem >= (sizeof(lit) - 1) && \
                          memcmp(s, (lit), sizeof(lit) - 1) == 0)

    switch (s[0]) {
        case '[': id = CM_PUNCT_LBRACKET; break;
        case ']': id = CM_PUNCT_RBRACKET; break;
        case '(': id = CM_PUNCT_LPAREN; break;
        case ')': id = CM_PUNCT_RPAREN; break;
        case '{': id = CM_PUNCT_LBRACE; break;
        case '}': id = CM_PUNCT_RBRACE; break;
        case ';': id = CM_PUNCT_SEMI; break;
        case ',': id = CM_PUNCT_COMMA; break;
        case '?': id = CM_PUNCT_QUESTION; break;
        case '~': id = CM_PUNCT_TILDE; break;
        case '.':
            if (CM__HAS("...")) { id = CM_PUNCT_ELLIPSIS; n = 3; }
            else { id = CM_PUNCT_DOT; }
            break;
        case '-':
            if (CM__HAS("->")) { id = CM_PUNCT_ARROW; n = 2; }
            else if (CM__HAS("--")) { id = CM_PUNCT_MINUSMINUS; n = 2; }
            else if (CM__HAS("-=")) { id = CM_PUNCT_MINUSEQ; n = 2; }
            else { id = CM_PUNCT_MINUS; }
            break;
        case '+':
            if (CM__HAS("++")) { id = CM_PUNCT_PLUSPLUS; n = 2; }
            else if (CM__HAS("+=")) { id = CM_PUNCT_PLUSEQ; n = 2; }
            else { id = CM_PUNCT_PLUS; }
            break;
        case '*':
            if (CM__HAS("*=")) { id = CM_PUNCT_STAREQ; n = 2; }
            else { id = CM_PUNCT_STAR; }
            break;
        case '/':
            if (CM__HAS("/=")) { id = CM_PUNCT_SLASHEQ; n = 2; }
            else { id = CM_PUNCT_SLASH; }
            break;
        case '%':
            if (CM__HAS("%:%:")) { id = CM_PUNCT_HASHHASH; n = 4; *from_digraph = true; }
            else if (CM__HAS("%:")) { id = CM_PUNCT_HASH; n = 2; *from_digraph = true; }
            else if (CM__HAS("%>")) { id = CM_PUNCT_RBRACE; n = 2; *from_digraph = true; }
            else if (CM__HAS("%=")) { id = CM_PUNCT_PERCENTEQ; n = 2; }
            else { id = CM_PUNCT_PERCENT; }
            break;
        case '&':
            if (CM__HAS("&&")) { id = CM_PUNCT_AMPAMP; n = 2; }
            else if (CM__HAS("&=")) { id = CM_PUNCT_AMPEQ; n = 2; }
            else { id = CM_PUNCT_AMP; }
            break;
        case '|':
            if (CM__HAS("||")) { id = CM_PUNCT_PIPEPIPE; n = 2; }
            else if (CM__HAS("|=")) { id = CM_PUNCT_PIPEEQ; n = 2; }
            else { id = CM_PUNCT_PIPE; }
            break;
        case '^':
            if (CM__HAS("^=")) { id = CM_PUNCT_CARETEQ; n = 2; }
            else { id = CM_PUNCT_CARET; }
            break;
        case '!':
            if (CM__HAS("!=")) { id = CM_PUNCT_NE; n = 2; }
            else { id = CM_PUNCT_BANG; }
            break;
        case '=':
            if (CM__HAS("==")) { id = CM_PUNCT_EQEQ; n = 2; }
            else { id = CM_PUNCT_EQ; }
            break;
        case ':':
            if (CM__HAS(":>")) { id = CM_PUNCT_RBRACKET; n = 2; *from_digraph = true; }
            else { id = CM_PUNCT_COLON; }
            break;
        case '#':
            if (CM__HAS("##")) { id = CM_PUNCT_HASHHASH; n = 2; }
            else { id = CM_PUNCT_HASH; }
            break;
        case '<':
            if (CM__HAS("<<=")) { id = CM_PUNCT_LSHIFTEQ; n = 3; }
            else if (CM__HAS("<<")) { id = CM_PUNCT_LSHIFT; n = 2; }
            else if (CM__HAS("<=")) { id = CM_PUNCT_LE; n = 2; }
            else if (CM__HAS("<:")) { id = CM_PUNCT_LBRACKET; n = 2; *from_digraph = true; }
            else if (CM__HAS("<%")) { id = CM_PUNCT_LBRACE; n = 2; *from_digraph = true; }
            else { id = CM_PUNCT_LT; }
            break;
        case '>':
            if (CM__HAS(">>=")) { id = CM_PUNCT_RSHIFTEQ; n = 3; }
            else if (CM__HAS(">>")) { id = CM_PUNCT_RSHIFT; n = 2; }
            else if (CM__HAS(">=")) { id = CM_PUNCT_GE; n = 2; }
            else { id = CM_PUNCT_GT; }
            break;
        default:
            id = CM_PUNCT_NONE; // not a punctuator
            break;
    }
    #undef CM__HAS

    // Digraphs are only punctuators when enabled; otherwise treat the lead byte
    // as itself (e.g. a lone '%' stays CM_PUNCT_PERCENT, '<' stays CM_PUNCT_LT).
    if (*from_digraph && !lx->lo->digraphs) {
        *from_digraph = false;
        switch (s[0]) {
            case '%': id = CM_PUNCT_PERCENT; n = 1; break;
            case '<': id = CM_PUNCT_LT; n = 1; break;
            case ':': id = CM_PUNCT_COLON; n = 1; break;
            default: break;
        }
        // re-derive a non-digraph two-char op for '%' (e.g. %=)
        if (s[0] == '%' && rem >= 2 && s[1] == '=') { id = CM_PUNCT_PERCENTEQ; n = 2; }
    }

    *end_out = start + n;
    return id;
}

// ---------------------------------------------------------------------------
// Whitespace + comments: consume them, setting lx->seen_space; newlines are NOT
// consumed here (they are significant tokens). Returns when lx->pos sits on a
// non-whitespace, non-comment byte or a newline.
// ---------------------------------------------------------------------------
static void cm__skip_ws(cm_lexer *lx) {
    for (;;) {
        char c = lx->lb[lx->pos];
        if (c == ' ' || c == '\t' || c == '\f' || c == '\v') {
            lx->seen_space = true;
            lx->pos++;
            continue;
        }
        if (c == '/' && lx->lb[lx->pos + 1] == '/') {
            // line comment: to end of line (newline not consumed)
            lx->pos += 2;
            while (lx->pos < lx->lb_len && lx->lb[lx->pos] != '\n') lx->pos++;
            lx->seen_space = true;
            continue;
        }
        if (c == '/' && lx->lb[lx->pos + 1] == '*') {
            size_t cstart = lx->pos;
            lx->pos += 2;
            bool closed = false;
            while (lx->pos < lx->lb_len) {
                if (lx->lb[lx->pos] == '*' && lx->lb[lx->pos + 1] == '/') {
                    lx->pos += 2;
                    closed = true;
                    break;
                }
                lx->pos++;
            }
            if (!closed) {
                cm_loc at = cm__loc_at(lx, cstart);
                cm_diag_builder b = cm_diag_engine_begin(
                    lx->dg, CM_SEV_ERROR, CM_DIAG_LEX_UNTERMINATED_COMMENT,
                    CM_WGROUP_NONE, false, at, CM_SV("unterminated /* comment"));
                cm_diag_span_primary(&b,
                    (cm_range){ cm__loc_at(lx, cstart), cm__loc_at(lx, lx->pos) },
                    CM_SV(""));
                (void)cm_diag_engine_emit(lx->dg, &b);
            }
            lx->seen_space = true;  // a comment becomes a single space (docs/04 §4.4)
            continue;
        }
        return;
    }
}

// ---------------------------------------------------------------------------
// Public API.
// ---------------------------------------------------------------------------
cm_status cm_lex_create(cm_lexer **out, cm_arena *arena, const cm_langopts *lo,
                        cm_interner *in, cm_diag_engine *dg,
                        const char *src, size_t len, uint32_t loc_base) {
    if (!out || !arena || !lo || !in || !dg || (!src && len)) {
        return CM_ERR_INVALID_ARG;
    }
    cm_lexer *lx = CM_ARENA_NEW(arena, cm_lexer);
    *lx = (cm_lexer){
        .arena = arena, .lo = lo, .in = in, .dg = dg, .loc_base = loc_base,
        .pos = 0, .header_mode = false, .at_bol = true, .seen_space = false,
    };
    if (!src) { src = ""; len = 0; }
    CM_TRY(cm__normalize(lx, src, len));
    *out = lx;
    return CM_OK;
}

void cm_lex_set_header_mode(cm_lexer *lx, bool on) { lx->header_mode = on; }

cm_pptok cm_lex_next(cm_lexer *lx) {
    cm__skip_ws(lx);
    size_t start = lx->pos;

    // End of input.
    if (start >= lx->lb_len) {
        cm_pptok t = cm__make(lx, CM_PPTOK_EOF, lx->lb_len, lx->lb_len);
        return t;
    }

    char c = lx->lb[start];

    // Newline: a significant token; the next token starts a logical line.
    if (c == '\n') {
        cm_pptok t = cm__make(lx, CM_PPTOK_NEWLINE, start, start + 1);
        lx->pos = start + 1;
        lx->at_bol = true;
        lx->seen_space = false;
        return t;
    }

    // Header-name mode (#include/#embed operand).
    if (lx->header_mode) {
        if (c == '<') return cm__lex_header(lx, start, '>');
        if (c == '"') return cm__lex_header(lx, start, '"');
        // otherwise fall through to normal lexing
    }

    // Encoding-prefixed string / char literal: u8" u" U" L" and the '' variants.
    size_t quote_off;
    if ((c == 'u' || c == 'U' || c == 'L') &&
        cm__match_prefix(lx, start, '"', &quote_off)) {
        return cm__lex_string(lx, start, quote_off);
    }
    if ((c == 'u' || c == 'U' || c == 'L') &&
        cm__match_prefix(lx, start, '\'', &quote_off)) {
        return cm__lex_char(lx, start, quote_off);
    }

    // Plain string / char literal.
    if (c == '"') return cm__lex_string(lx, start, start);
    if (c == '\'') return cm__lex_char(lx, start, start);

    // pp-number: digit, or '.' immediately followed by a digit.
    if (cm__is_digit((unsigned char)c) ||
        (c == '.' && cm__is_digit((unsigned char)lx->lb[start + 1]))) {
        return cm__lex_number(lx, start);
    }

    // Identifier (incl. UCN start \u/\U and extended/UTF-8 bytes).
    if (cm__is_id_start((unsigned char)c) ||
        (c == '$' && lx->lo->dollar_in_ident)) {
        return cm__lex_ident(lx, start);
    }
    if (c == '\\' && (lx->lb[start + 1] == 'u' || lx->lb[start + 1] == 'U')) {
        return cm__lex_ident(lx, start);
    }

    // Punctuator / digraph.
    {
        size_t end;
        bool from_digraph;
        cm_punct_id id = cm__lex_punct(lx, start, &end, &from_digraph);
        if (id != CM_PUNCT_NONE) {
            cm_pptok t = cm__make(lx, CM_PPTOK_PUNCT, start, end);
            t.punct = id;
            t.from_digraph = from_digraph;
            lx->pos = end;
            return t;
        }
    }

    // Stray byte (e.g. lone '\\' not starting a UCN, '@', '`'): CM_PPTOK_OTHER.
    {
        cm_loc at = cm__loc_at(lx, start);
        cm_diag_builder b = cm_diag_engine_begin(
            lx->dg, CM_SEV_WARNING, CM_DIAG_LEX_STRAY_BYTE, CM_WGROUP_NONE, false,
            at, CM_SV("stray character in program"));
        cm_diag_span_primary(&b, cm_range_point(at), CM_SV(""));
        (void)cm_diag_engine_emit(lx->dg, &b);
        cm_pptok t = cm__make(lx, CM_PPTOK_OTHER, start, start + 1);
        lx->pos = start + 1;
        return t;
    }
}
