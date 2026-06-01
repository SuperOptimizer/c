// cm_ppout.c — pp-token output buffer + faithful -E reconstruction. See
// cm_ppout.h (docs/04 §4.11).
//
// Rendering walks the token stream once, tracking the current presumed
// (file,line) position. A token whose presumed position is on a later line is
// reached either by emitting the right number of '\n's (a small forward gap) or,
// for a large gap or a file change, by emitting a GNU line marker
// `# N "file" flags`. NEWLINE/EOF tokens are structural: NEWLINE ends the
// current output line; EOF terminates. Whitespace between tokens is driven by
// `at_bol` / `has_leading_space` plus the paste-avoidance oracle.

#include "cm_ppout.h"

#include <string.h>

#include "cm_vector.h"
#include "cm_textout.h"

// ---------------------------------------------------------------------------
// Buffer.
// ---------------------------------------------------------------------------
struct cm_ppout {
    cm_arena    *arena;
    cm_interner *in;
    cm_vec       toks;   // cm_pptok, append order
};

[[nodiscard]] cm_status cm_ppout_create(cm_ppout **out, cm_arena *arena,
                                        cm_interner *in) {
    if (!out || !arena || !in) return CM_ERR_INVALID_ARG;
    cm_ppout *po = CM_ARENA_NEW(arena, cm_ppout);
    po->arena = arena;
    po->in = in;
    cm_vec_init(&po->toks, sizeof(cm_pptok), arena);
    *out = po;
    return CM_OK;
}

void cm_ppout_push(cm_ppout *po, cm_pptok t) {
    if (!po) return;
    cm_vec_push_value(&po->toks, &t);
}

void cm_ppout_push_n(cm_ppout *po, const cm_pptok *toks, size_t n) {
    if (!po || !toks) return;
    for (size_t i = 0; i < n; i++) cm_vec_push_value(&po->toks, &toks[i]);
}

[[nodiscard]] size_t cm_ppout_count(const cm_ppout *po) {
    return po ? po->toks.len : 0;
}

[[nodiscard]] const cm_pptok *cm_ppout_at(const cm_ppout *po, size_t idx) {
    return (const cm_pptok *)cm_vec_at((cm_vec *)&po->toks, idx);
}

// ---------------------------------------------------------------------------
// Paste-avoidance oracle (docs/04 §4.6 spelling rules; -E must stay re-lexable).
//
// We do not re-run the full maximal-munch DFA; instead we use the classic
// table-free rule set (matching gcc's cpp_avoid_paste): insert a space when the
// last char of `a`'s spelling and the first char of `b`'s spelling could form a
// longer token, or when `a` is a pp-number that could absorb `b`.
// ---------------------------------------------------------------------------

// First / last byte of an interned spelling (0 if empty).
static char cm__first(cm_interner *in, cm_strid s) {
    size_t n; const char *p = cm_intern_str(in, s, &n);
    return n ? p[0] : 0;
}
static char cm__last(cm_interner *in, cm_strid s) {
    size_t n; const char *p = cm_intern_str(in, s, &n);
    return n ? p[n - 1] : 0;
}

static bool cm__is_idchar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || (unsigned char)c >= 0x80;
}

[[nodiscard]] bool cm_ppout_needs_space(cm_pptok a, cm_pptok b,
                                        cm_interner *in) {
    char la = cm__last(in, a.spelling);
    char fb = cm__first(in, b.spelling);
    if (la == 0 || fb == 0) return false;

    // Identifier / number followed by an id-char would merge into one token.
    bool a_word = (a.kind == CM_PPTOK_IDENT || a.kind == CM_PPTOK_NUMBER);
    if (a_word && cm__is_idchar(fb)) return true;

    // A pp-number ending in e/E/p/P followed by +/- (exponent merge), or a
    // number followed by '.' / a number.
    if (a.kind == CM_PPTOK_NUMBER) {
        if ((la == 'e' || la == 'E' || la == 'p' || la == 'P') &&
            (fb == '+' || fb == '-')) return true;
        if (fb == '.') return true;
    }
    // '.' before a number or '.' (could start '...' or a float).
    if (la == '.' && (fb == '.' || (fb >= '0' && fb <= '9'))) return true;

    // Punctuator/punctuator merges. Conservative pairs that form longer C
    // punctuators or comment introducers.
    if (a.kind == CM_PPTOK_PUNCT && b.kind == CM_PPTOK_PUNCT) {
        switch (la) {
            case '+': if (fb == '+' || fb == '=') return true; break;
            case '-': if (fb == '-' || fb == '=' || fb == '>') return true; break;
            case '*': if (fb == '=') return true; break;
            case '/': if (fb == '=' || fb == '/' || fb == '*') return true; break;
            case '%': if (fb == '=' || fb == '>' || fb == ':') return true; break;
            case '&': if (fb == '&' || fb == '=') return true; break;
            case '|': if (fb == '|' || fb == '=') return true; break;
            case '^': if (fb == '=') return true; break;
            case '=': if (fb == '=') return true; break;
            case '!': if (fb == '=') return true; break;
            case '<': if (fb == '<' || fb == '=' || fb == ':' || fb == '%') return true; break;
            case '>': if (fb == '>' || fb == '=') return true; break;
            case ':': if (fb == '>' || fb == ':') return true; break;
            case '#': if (fb == '#') return true; break;
            default: break;
        }
    }
    // '/' before '*' or '/' from ANY kind would open a comment.
    if (la == '/' && (fb == '*' || fb == '/')) return true;
    return false;
}

// ---------------------------------------------------------------------------
// -E rendering.
// ---------------------------------------------------------------------------

// Emit the bytes of a token's spelling.
static void cm__emit_spelling(cm_bytes *out, cm_interner *in, cm_strid s) {
    size_t n; const char *p = cm_intern_str(in, s, &n);
    cm_text_write(out, p, n);
}

// Emit a GNU line marker: `# N "file" flags\n` (docs/04 §4.11). `flag` is 0
// (none), 1 (new file), or 2 (return). System (3) is appended when `is_sys`.
static void cm__emit_marker(cm_bytes *out, uint32_t line,
                            const char *file, size_t file_len,
                            int flag, bool is_sys) {
    cm_text_puts(out, "# ");
    cm_text_u64(out, line);
    cm_text_puts(out, " \"");
    // Escape '"' and '\' in the file name so the marker is a valid string.
    for (size_t i = 0; i < file_len; i++) {
        char c = file[i];
        if (c == '"' || c == '\\') cm_text_putc(out, '\\');
        cm_text_putc(out, c);
    }
    cm_text_putc(out, '"');
    if (flag == 1) cm_text_puts(out, " 1");
    else if (flag == 2) cm_text_puts(out, " 2");
    if (is_sys) cm_text_puts(out, " 3");
    cm_text_putc(out, '\n');
}

// Render state.
typedef struct {
    const char *cur_file;      // current presumed file (interned-stable pointer)
    size_t      cur_file_len;
    uint32_t    cur_line;      // presumed line of the next byte to be written
    bool        at_line_start; // nothing written on the current physical line yet
    bool        have_prev;     // a previous real token was emitted (for paste)
    cm_pptok    prev;          // the previous emitted token
} cm__rstate;

// Move the output cursor to presumed (file,line), emitting newlines or a line
// marker as gcc -E does. `is_sys` marks a system header for the marker flag.
static void cm__advance_to(cm_bytes *out, cm__rstate *st,
                           const char *file, size_t file_len,
                           uint32_t line, bool is_sys, bool initial) {
    bool file_changed = !st->cur_file ||
                        file_len != st->cur_file_len ||
                        memcmp(file, st->cur_file, file_len) != 0;
    // Threshold for "small forward gap": emit blank lines rather than a marker
    // (gcc uses 8). Larger gaps / any backward jump / file change -> marker.
    const uint32_t kBlankRun = 8;

    if (file_changed) {
        if (!st->at_line_start) { cm_text_putc(out, '\n'); st->at_line_start = true; }
        // flag 1 (new file) unless this is the very first marker.
        cm__emit_marker(out, line, file, file_len, initial ? 0 : 1, is_sys);
        st->cur_file = file;
        st->cur_file_len = file_len;
        st->cur_line = line;
        st->at_line_start = true;
        return;
    }

    if (line == st->cur_line) return;

    if (line > st->cur_line && (line - st->cur_line) <= kBlankRun) {
        if (!st->at_line_start) { cm_text_putc(out, '\n'); }
        for (uint32_t i = st->cur_line + 1; i < line; i++) cm_text_putc(out, '\n');
        st->cur_line = line;
        st->at_line_start = true;
        return;
    }

    // Large or backward jump: line marker (no flag).
    if (!st->at_line_start) { cm_text_putc(out, '\n'); st->at_line_start = true; }
    cm__emit_marker(out, line, file, file_len, 0, is_sys);
    st->cur_line = line;
    st->at_line_start = true;
}

[[nodiscard]] cm_status cm_ppout_render(const cm_ppout *po, const cm_srcmgr *sm,
                                        cm_ppout_render_cfg cfg, cm_bytes *out) {
    if (!po || !out) return CM_ERR_INVALID_ARG;
    if (cfg.line_markers && !sm) return CM_ERR_INVALID_ARG;

    cm__rstate st = {
        .cur_file = nullptr, .cur_file_len = 0, .cur_line = 0,
        .at_line_start = true, .have_prev = false,
    };
    bool first_marker = true;

    size_t n = po->toks.len;
    for (size_t i = 0; i < n; i++) {
        cm_pptok t = CM_VEC_AT((cm_vec *)&po->toks, cm_pptok, i);

        if (t.kind == CM_PPTOK_EOF) break;

        if (t.kind == CM_PPTOK_NEWLINE) {
            // End the current physical line; advance presumed line by one.
            cm_text_putc(out, '\n');
            st.at_line_start = true;
            st.cur_line += 1;
            st.have_prev = false;
            continue;
        }

        // Position the cursor for line markers / blank runs.
        if (cfg.line_markers) {
            cm_pos pos = cfg.use_presumed ? cm_srcmgr_presumed(sm, t.range.begin)
                                          : cm_srcmgr_spelling(sm, t.range.begin);
            const char *file = pos.filename ? pos.filename : "<built-in>";
            size_t flen = strlen(file);
            uint32_t line = pos.line ? pos.line : 1;
            // at_bol tokens authoritatively start a new presumed line; if the
            // resolved line agrees we still go through advance for the marker.
            cm__advance_to(out, &st, file, flen, line, /*is_sys*/false,
                           first_marker);
            first_marker = false;
        } else if (t.at_bol && !st.at_line_start) {
            cm_text_putc(out, '\n');
            st.at_line_start = true;
            st.have_prev = false;
        }

        // Leading whitespace: a space if the token wants one, or if pasting it
        // against the previous token would change the token boundary. Never at
        // the very start of a physical line.
        if (!st.at_line_start) {
            bool space = t.has_leading_space;
            if (!space && st.have_prev &&
                cm_ppout_needs_space(st.prev, t, po->in)) {
                space = true;
            }
            if (space) cm_text_putc(out, ' ');
        }

        cm__emit_spelling(out, po->in, t.spelling);
        st.at_line_start = false;
        st.have_prev = true;
        st.prev = t;
    }

    // gcc -E ends with a trailing newline if the last line had content.
    if (!st.at_line_start) cm_text_putc(out, '\n');
    return CM_OK;
}
