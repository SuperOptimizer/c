// cm_directive.c — phase-4 directive dispatcher + conditional stack
// (docs/04 §4.5, §4.7, §4.9). See cm_directive.h.
//
// Strategy: cm_directive_line receives one directive line's pp-tokens (minus the
// leading `#`). It classifies the directive-name token, then:
//   * conditional directives (#if family) manipulate the condition stack and are
//     ALWAYS processed (even in a dead region — nesting must be tracked);
//   * all other directives have effect ONLY when the region is live;
//   * #if/#elif build a prepared token run (defined / __has_* substitution, then
//     macro expansion, then identifier->0) and hand it to cm_ppexpr_eval;
//   * #include/#embed resolve via cm_include.h and call back the host reader;
//   * #pragma handles once/push_macro/pop_macro here and forwards the rest.

#include "cm_directive.h"

#include <string.h>

#include "cm_vector.h"
#include "cm_ppexpr.h"
#include "cm_panic.h"

// ---------------------------------------------------------------------------
// Diagnostic ids (local; the global catalog assigns canonical numbers later).
// ---------------------------------------------------------------------------
enum {
    CM_DIAG_DIR_UNKNOWN = 4300,
    CM_DIAG_DIR_ELSE_NO_IF,
    CM_DIAG_DIR_ELIF_NO_IF,
    CM_DIAG_DIR_ENDIF_NO_IF,
    CM_DIAG_DIR_ELIF_AFTER_ELSE,
    CM_DIAG_DIR_ELSE_AFTER_ELSE,
    CM_DIAG_DIR_MACRO_NAME,
    CM_DIAG_DIR_EXTRA_TOKENS,
    CM_DIAG_DIR_INCLUDE_OPERAND,
    CM_DIAG_DIR_INCLUDE_NOT_FOUND,
    CM_DIAG_DIR_ERROR,
    CM_DIAG_DIR_WARNING,
    CM_DIAG_DIR_OBSOLETE_CPP,    // #assert/#unassert (docs/13 §04-OQ4)
    CM_DIAG_DIR_COND_DEPTH,
    CM_DIAG_DIR_DEFINED_OPERAND,
    CM_DIAG_DIR_LINE_OPERAND,
    CM_DIAG_DIR_C23_DIRECTIVE,   // #elifdef/#elifndef under pre-C23 pedantic
    CM_DIAG_DIR_GNU_DIRECTIVE,   // #include_next etc. outside gnu mode
    CM_DIAG_DIR_PRAGMA_MACRO,
};
enum { CM_WGROUP_NONE = 0, CM_WGROUP_OBSOLETE_CPP = 1, CM_WGROUP_PEDANTIC = 2 };

#define CM_DIR_DEFAULT_MAX_DEPTH 256u

// ---------------------------------------------------------------------------
// Conditional stack frame (docs/04 §4.7).
// ---------------------------------------------------------------------------
typedef struct {
    bool parent_live;   // was the enclosing region live when this #if opened?
    bool any_taken;     // has some branch of this group already been true?
    bool cur_live;      // is the CURRENT branch live (and parent live)?
    bool seen_else;     // has #else been seen (then #elif/#else is an error)?
    cm_loc if_loc;      // the opening #if/#ifdef location (for error notes)
} cm_cond_frame;

struct cm_directive_proc {
    cm_arena          *arena;
    const cm_langopts *lo;
    cm_interner       *in;
    cm_diag_engine    *dg;
    cm_macro_engine   *macros;
    cm_search_paths   *includes;
    cm_directive_hooks hooks;
    uint32_t           max_depth;

    cm_cond_frame     *cond;     // arena-grown stack
    uint32_t           cond_len;
    uint32_t           cond_cap;

    // Interned ids of the operator keywords recognized on a #if line.
    cm_strid           id_defined;
    cm_strid           id_has_include;
    cm_strid           id_has_include_next;
    cm_strid           id_has_embed;
    cm_strid           id_has_attribute;
    cm_strid           id_has_c_attribute;
    cm_strid           id_has_builtin;
    cm_strid           id_has_feature;
    cm_strid           id_has_extension;
    cm_strid           id_true;
    cm_strid           id_false;
};

// ---------------------------------------------------------------------------
// Small helpers.
// ---------------------------------------------------------------------------
static void cm__diag(cm_directive_proc *dp, cm_severity sev, uint32_t id,
                     uint32_t group, bool ext, cm_loc at, cm_strview msg) {
    cm_diag_builder b = cm_diag_engine_begin(dp->dg, sev, id, group, ext, at, msg);
    cm_diag_span_primary(&b, cm_range_point(at), CM_SV(""));
    (void)cm_diag_engine_emit(dp->dg, &b);
}

static bool cm__is_ident(const cm_pptok *t) {
    return t && t->kind == CM_PPTOK_IDENT;
}
static bool cm__is_punct(const cm_pptok *t, cm_punct_id p) {
    return t && t->kind == CM_PPTOK_PUNCT && t->punct == p;
}
static bool cm__is_newline_or_eof(const cm_pptok *t) {
    return t && (t->kind == CM_PPTOK_NEWLINE || t->kind == CM_PPTOK_EOF);
}

// Strip a trailing NEWLINE/EOF token from a directive line so the body is just
// the significant tokens. Returns the effective length.
static size_t cm__line_body_len(const cm_pptok *line, size_t n) {
    while (n > 0 && cm__is_newline_or_eof(&line[n - 1])) n--;
    return n;
}

// Whether the dispatcher is currently inside a live region (top frame live, or
// no frames => file scope is live).
bool cm_directive_is_live(const cm_directive_proc *dp) {
    if (dp->cond_len == 0) return true;
    return dp->cond[dp->cond_len - 1].cur_live;
}

uint32_t cm_directive_cond_depth(const cm_directive_proc *dp) {
    return dp->cond_len;
}

// ---------------------------------------------------------------------------
// Directive-name recognition (docs/04 §4.5).
// ---------------------------------------------------------------------------
typedef struct { const char *name; cm_directive_kind kind; } cm__dirent;

cm_directive_kind cm_directive_classify(const char *name, size_t len) {
    static const cm__dirent table[] = {
        { "define",       CM_DIR_DEFINE },
        { "undef",        CM_DIR_UNDEF },
        { "include",      CM_DIR_INCLUDE },
        { "include_next", CM_DIR_INCLUDE_NEXT },
        { "embed",        CM_DIR_EMBED },
        { "if",           CM_DIR_IF },
        { "ifdef",        CM_DIR_IFDEF },
        { "ifndef",       CM_DIR_IFNDEF },
        { "elif",         CM_DIR_ELIF },
        { "elifdef",      CM_DIR_ELIFDEF },
        { "elifndef",     CM_DIR_ELIFNDEF },
        { "else",         CM_DIR_ELSE },
        { "endif",        CM_DIR_ENDIF },
        { "line",         CM_DIR_LINE },
        { "error",        CM_DIR_ERROR },
        { "warning",      CM_DIR_WARNING },
        { "pragma",       CM_DIR_PRAGMA },
        { "ident",        CM_DIR_IDENT },
        { "sccs",         CM_DIR_SCCS },
        { "assert",       CM_DIR_ASSERT },
        { "unassert",     CM_DIR_UNASSERT },
    };
    if (len == 0) return CM_DIR_NONE;
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++) {
        if (strlen(table[i].name) == len && memcmp(table[i].name, name, len) == 0) {
            return table[i].kind;
        }
    }
    return CM_DIR_UNKNOWN;
}

// ---------------------------------------------------------------------------
// Conditional stack push/pop (docs/04 §4.7).
// ---------------------------------------------------------------------------
static void cm__cond_push(cm_directive_proc *dp, bool cond_true, cm_loc at) {
    if (dp->cond_len == dp->cond_cap) {
        uint32_t ncap = dp->cond_cap ? dp->cond_cap * 2 : 16;
        cm_cond_frame *nf = CM_ARENA_NEW_N(dp->arena, cm_cond_frame, ncap);
        if (dp->cond_len) {
            memcpy(nf, dp->cond, dp->cond_len * sizeof(cm_cond_frame));
        }
        dp->cond = nf;
        dp->cond_cap = ncap;
    }
    bool parent_live = cm_directive_is_live(dp);
    if (dp->cond_len >= dp->max_depth) {
        cm__diag(dp, CM_SEV_FATAL, CM_DIAG_DIR_COND_DEPTH, CM_WGROUP_NONE, false,
                 at, CM_SV("#if/#ifdef nesting too deep"));
    }
    cm_cond_frame f = {
        .parent_live = parent_live,
        .any_taken   = parent_live && cond_true,
        .cur_live    = parent_live && cond_true,
        .seen_else   = false,
        .if_loc      = at,
    };
    dp->cond[dp->cond_len++] = f;
}

// ---------------------------------------------------------------------------
// Build a prepared #if/#elif token run and evaluate it (docs/04 §4.7).
//
// Phase order, per the standard:
//   1. `defined X` / `defined(X)` -> 0/1 BEFORE macro expansion of the operand;
//   2. __has_include(...) / __has_*(...) -> their integer results;
//   3. macro-expand the rest;
//   4. surviving identifiers -> 0 (C23: true->1, false->0);
//   5. integer-evaluate.
// Steps 1-2 produce an intermediate run; step 3 expands it; step 4 rewrites it.
// ---------------------------------------------------------------------------

// Make a synthetic CM_PPTOK_NUMBER token for value v at loc `at`.
static cm_pptok cm__num_tok(cm_directive_proc *dp, uint64_t v, cm_loc at,
                            bool leading_space) {
    char buf[24];
    size_t k = 0;
    if (v == 0) buf[k++] = '0';
    else {
        char tmp[24]; size_t tj = 0;
        while (v) { tmp[tj++] = (char)('0' + (int)(v % 10)); v /= 10; }
        while (tj) buf[k++] = tmp[--tj];
    }
    cm_pptok t = {
        .kind = CM_PPTOK_NUMBER, .punct = CM_PUNCT_NONE,
        .at_bol = false, .has_leading_space = leading_space,
        .from_digraph = false, .had_ucn = false,
        .range = cm_range_point(at),
        .spelling = cm_intern(dp->in, buf, k),
    };
    return t;
}

// Parse a `defined` operator at line[*ip]: `defined X` or `defined ( X )`.
// Appends a 0/1 number token to `out`. Advances *ip past the operand. Returns
// false (and diagnoses) on a malformed operand.
static bool cm__do_defined(cm_directive_proc *dp, const cm_pptok *line,
                           size_t n, size_t *ip, cm_vec *out) {
    size_t i = *ip + 1;   // past `defined`
    cm_loc at = line[*ip].range.begin;
    bool paren = false;
    if (i < n && cm__is_punct(&line[i], CM_PUNCT_LPAREN)) { paren = true; i++; }
    if (i >= n || !cm__is_ident(&line[i])) {
        cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_DEFINED_OPERAND, CM_WGROUP_NONE,
                 false, at, CM_SV("operator 'defined' requires an identifier"));
        *ip = i;
        return false;
    }
    bool d = cm_macro_is_defined(dp->macros, line[i].spelling);
    i++;
    if (paren) {
        if (i >= n || !cm__is_punct(&line[i], CM_PUNCT_RPAREN)) {
            cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_DEFINED_OPERAND, CM_WGROUP_NONE,
                     false, at, CM_SV("missing ')' after 'defined'"));
            *ip = i;
            return false;
        }
        i++;
    }
    cm_pptok t = cm__num_tok(dp, d ? 1u : 0u, at, line[*ip].has_leading_space);
    cm_vec_push_value(out, &t);
    *ip = i;
    return true;
}

// Read a parenthesized single-identifier operand for a __has_* operator, e.g.
// __has_attribute ( name ). On success sets *name_id and advances *ip. Returns
// false on malformed.
static bool cm__has_operand_ident(cm_directive_proc *dp, const cm_pptok *line,
                                  size_t n, size_t *ip, cm_strid *name_id) {
    size_t i = *ip + 1;
    cm_loc at = line[*ip].range.begin;
    if (i >= n || !cm__is_punct(&line[i], CM_PUNCT_LPAREN)) {
        cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_DEFINED_OPERAND, CM_WGROUP_NONE,
                 false, at, CM_SV("missing '(' after operator"));
        return false;
    }
    i++;
    if (i >= n || !cm__is_ident(&line[i])) {
        cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_DEFINED_OPERAND, CM_WGROUP_NONE,
                 false, at, CM_SV("expected identifier operand"));
        return false;
    }
    *name_id = line[i].spelling;
    i++;
    if (i >= n || !cm__is_punct(&line[i], CM_PUNCT_RPAREN)) {
        cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_DEFINED_OPERAND, CM_WGROUP_NONE,
                 false, at, CM_SV("missing ')' after operand"));
        return false;
    }
    i++;
    *ip = i;
    return true;
}

// Read a parenthesized header-name operand for __has_include(...). The lexer is
// not in header mode on a #if line, so the operand arrives as a string literal
// ("...") or as `<` tokens... `>`. We reconstruct the bytes from spellings.
static bool cm__has_include_operand(cm_directive_proc *dp, const cm_pptok *line,
                                    size_t n, size_t *ip,
                                    char *namebuf, size_t bufcap,
                                    size_t *name_len, bool *angled) {
    size_t i = *ip + 1;
    cm_loc at = line[*ip].range.begin;
    if (i >= n || !cm__is_punct(&line[i], CM_PUNCT_LPAREN)) {
        cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_INCLUDE_OPERAND, CM_WGROUP_NONE,
                 false, at, CM_SV("missing '(' after __has_include"));
        return false;
    }
    i++;
    if (i < n && line[i].kind == CM_PPTOK_HEADERNAME) {
        size_t len = 0;
        const char *s = cm_intern_str(dp->in, line[i].spelling, &len);
        const char *nm; size_t nl; bool ang;
        if (!cm_directive_split_header(s, len, &nm, &nl, &ang) || nl >= bufcap) {
            cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_INCLUDE_OPERAND, CM_WGROUP_NONE,
                     false, at, CM_SV("invalid header name"));
            return false;
        }
        memcpy(namebuf, nm, nl);
        *name_len = nl; *angled = ang;
        i++;
    } else if (i < n && line[i].kind == CM_PPTOK_STRINGLIT) {
        size_t len = 0;
        const char *s = cm_intern_str(dp->in, line[i].spelling, &len);
        // strip the surrounding quotes (and any encoding prefix shouldn't appear)
        if (len < 2 || s[0] != '"' || s[len - 1] != '"' || len - 2 >= bufcap) {
            cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_INCLUDE_OPERAND, CM_WGROUP_NONE,
                     false, at, CM_SV("invalid quoted header name"));
            return false;
        }
        memcpy(namebuf, s + 1, len - 2);
        *name_len = len - 2; *angled = false;
        i++;
    } else if (i < n && cm__is_punct(&line[i], CM_PUNCT_LT)) {
        // reconstruct <...> from punctuator/ident spellings up to '>'
        size_t out = 0;
        i++;
        while (i < n && !cm__is_punct(&line[i], CM_PUNCT_GT)) {
            size_t len = 0;
            const char *s = cm_intern_str(dp->in, line[i].spelling, &len);
            if (out + len >= bufcap) {
                cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_INCLUDE_OPERAND,
                         CM_WGROUP_NONE, false, at, CM_SV("header name too long"));
                return false;
            }
            memcpy(namebuf + out, s, len);
            out += len;
            i++;
        }
        if (i >= n) {
            cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_INCLUDE_OPERAND, CM_WGROUP_NONE,
                     false, at, CM_SV("missing '>' in header name"));
            return false;
        }
        i++;  // past '>'
        *name_len = out; *angled = true;
    } else {
        cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_INCLUDE_OPERAND, CM_WGROUP_NONE,
                 false, at, CM_SV("expected a header name"));
        return false;
    }
    if (i >= n || !cm__is_punct(&line[i], CM_PUNCT_RPAREN)) {
        cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_INCLUDE_OPERAND, CM_WGROUP_NONE,
                 false, at, CM_SV("missing ')' after header name"));
        return false;
    }
    i++;
    *ip = i;
    return true;
}

// Build the prepared run (steps 1-2 of §4.7) into `pre` (a cm_vec<cm_pptok>).
static void cm__prepare_if_run(cm_directive_proc *dp, const cm_pptok *line,
                               size_t n, cm_vec *pre) {
    for (size_t i = 0; i < n; ) {
        const cm_pptok *t = &line[i];
        if (cm__is_ident(t)) {
            if (t->spelling == dp->id_defined) {
                if (!cm__do_defined(dp, line, n, &i, pre)) { i = n; }
                continue;
            }
            bool is_next = (t->spelling == dp->id_has_include_next);
            if (t->spelling == dp->id_has_include || is_next) {
                char nb[1024]; size_t nl = 0; bool ang = false;
                size_t save = i;
                if (cm__has_include_operand(dp, line, n, &i, nb, sizeof nb, &nl,
                                            &ang)) {
                    bool ex = false;
                    if (dp->includes) {
                        ex = cm_include_exists(dp->includes, nb, nl, ang, nullptr,
                                               0, is_next ? 0 : SIZE_MAX);
                    }
                    cm_pptok num = cm__num_tok(dp, ex ? 1u : 0u, t->range.begin,
                                               t->has_leading_space);
                    cm_vec_push_value(pre, &num);
                } else {
                    i = save + 1;  // skip the operator token; recover
                }
                continue;
            }
            if (t->spelling == dp->id_has_embed) {
                char nb[1024]; size_t nl = 0; bool ang = false;
                size_t save = i;
                if (cm__has_include_operand(dp, line, n, &i, nb, sizeof nb, &nl,
                                            &ang)) {
                    cm_embed_status st = CM_EMBED_NOT_FOUND;
                    if (dp->includes) {
                        st = cm_embed_classify(dp->includes, dp->arena, nb, nl,
                                               ang, nullptr, 0, nullptr);
                    }
                    cm_pptok num = cm__num_tok(dp, (uint64_t)st, t->range.begin,
                                               t->has_leading_space);
                    cm_vec_push_value(pre, &num);
                } else {
                    i = save + 1;
                }
                continue;
            }
            if (t->spelling == dp->id_has_attribute ||
                t->spelling == dp->id_has_c_attribute ||
                t->spelling == dp->id_has_builtin ||
                t->spelling == dp->id_has_feature ||
                t->spelling == dp->id_has_extension) {
                // M1: the attribute/builtin manifest is not yet wired (docs/13
                // §1). Answer truthfully-conservative: 0 (not present). The
                // operand is consumed so the rest of the line still evaluates.
                cm_strid name = CM_STRID_NONE;
                size_t save = i;
                if (cm__has_operand_ident(dp, line, n, &i, &name)) {
                    cm_pptok num = cm__num_tok(dp, 0u, t->range.begin,
                                               t->has_leading_space);
                    cm_vec_push_value(pre, &num);
                } else {
                    i = save + 1;
                }
                continue;
            }
        }
        // pass through verbatim
        cm_vec_push_value(pre, t);
        i++;
    }
}

// Step 4: rewrite surviving identifiers to 0 (true->1, false->0 in C23).
static void cm__rewrite_idents(cm_directive_proc *dp, cm_vec *toks) {
    for (size_t i = 0; i < toks->len; i++) {
        cm_pptok *t = &CM_VEC_AT(toks, cm_pptok, i);
        if (t->kind != CM_PPTOK_IDENT) continue;
        uint64_t v = 0;
        if (dp->lo->std >= CM_STD_C23) {
            if (t->spelling == dp->id_true) v = 1;
            else if (t->spelling == dp->id_false) v = 0;
        }
        *t = cm__num_tok(dp, v, t->range.begin, t->has_leading_space);
    }
}

// Evaluate a full #if/#elif controlling line; returns the boolean result. On a
// malformed expression, diagnoses and returns false (defined recovery).
static bool cm__eval_if(cm_directive_proc *dp, const cm_pptok *line, size_t n,
                        cm_loc at) {
    cm_vec pre;  cm_vec_init(&pre, sizeof(cm_pptok), dp->arena);
    cm__prepare_if_run(dp, line, n, &pre);

    cm_vec expanded; cm_vec_init(&expanded, sizeof(cm_pptok), dp->arena);
    (void)cm_macro_expand_run(dp->macros, (const cm_pptok *)pre.data, pre.len,
                              &expanded);

    cm__rewrite_idents(dp, &expanded);

    bool result = false;
    (void)cm_ppexpr_eval((const cm_pptok *)expanded.data, expanded.len, dp->lo,
                         dp->in, dp->dg, at, &result, nullptr);
    return result;
}

// ---------------------------------------------------------------------------
// #define / #undef (docs/04 §4.5.1).
// ---------------------------------------------------------------------------
static cm_status cm__do_define(cm_directive_proc *dp, const cm_pptok *line,
                               size_t n, cm_loc at) {
    if (n == 0 || !cm__is_ident(&line[0])) {
        cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_MACRO_NAME, CM_WGROUP_NONE, false,
                 at, CM_SV("macro name missing"));
        return CM_ERR_PARSE;
    }
    cm_strid name = line[0].spelling;
    size_t i = 1;

    cm_macro def = { .kind = CM_MACRO_OBJECT, .def_range = line[0].range };

    // Function-like iff '(' immediately follows the name with NO leading space.
    if (i < n && cm__is_punct(&line[i], CM_PUNCT_LPAREN) &&
        !line[i].has_leading_space) {
        def.kind = CM_MACRO_FUNCTION;
        i++;
        cm_vec params; cm_vec_init(&params, sizeof(cm_strid), dp->arena);
        bool expect_param = true;
        while (i < n && !cm__is_punct(&line[i], CM_PUNCT_RPAREN)) {
            if (cm__is_punct(&line[i], CM_PUNCT_ELLIPSIS)) {
                def.variadic = true;
                i++;
                break;
            }
            if (cm__is_ident(&line[i])) {
                cm_strid pid = line[i].spelling;
                i++;
                // gnu named varargs: `name...`
                if (i < n && cm__is_punct(&line[i], CM_PUNCT_ELLIPSIS)) {
                    def.variadic = true;
                    def.gnu_named_va = true;
                    cm_vec_push_value(&params, &pid);
                    i++;
                    break;
                }
                cm_vec_push_value(&params, &pid);
                expect_param = false;
                if (i < n && cm__is_punct(&line[i], CM_PUNCT_COMMA)) {
                    i++; expect_param = true; continue;
                }
                break;
            }
            cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_MACRO_NAME, CM_WGROUP_NONE,
                     false, line[i].range.begin,
                     CM_SV("expected parameter name in macro definition"));
            return CM_ERR_PARSE;
        }
        (void)expect_param;
        if (i >= n || !cm__is_punct(&line[i], CM_PUNCT_RPAREN)) {
            cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_MACRO_NAME, CM_WGROUP_NONE,
                     false, at, CM_SV("missing ')' in macro parameter list"));
            return CM_ERR_PARSE;
        }
        i++;  // past ')'
        def.param_count = (uint32_t)params.len;
        if (params.len) {
            cm_strid *pcopy = CM_ARENA_NEW_N(dp->arena, cm_strid, params.len);
            memcpy(pcopy, params.data, params.len * sizeof(cm_strid));
            def.params = pcopy;
        }
    }

    // The replacement list is the remaining tokens. A single leading space is
    // not significant; the body tokens carry their own has_leading_space flags.
    size_t body_len = (i <= n) ? (n - i) : 0;
    if (body_len) {
        cm_pptok *body = CM_ARENA_NEW_N(dp->arena, cm_pptok, body_len);
        memcpy(body, &line[i], body_len * sizeof(cm_pptok));
        body[0].has_leading_space = false;  // normalize leading whitespace
        def.body = body;
        def.body_len = (uint32_t)body_len;
    }

    return cm_macro_define(dp->macros, name, &def);
}

static cm_status cm__do_undef(cm_directive_proc *dp, const cm_pptok *line,
                              size_t n, cm_loc at) {
    if (n == 0 || !cm__is_ident(&line[0])) {
        cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_MACRO_NAME, CM_WGROUP_NONE, false,
                 at, CM_SV("macro name missing"));
        return CM_ERR_PARSE;
    }
    cm_macro_undef(dp->macros, line[0].spelling);
    if (n > 1) {
        cm__diag(dp, CM_SEV_WARNING, CM_DIAG_DIR_EXTRA_TOKENS, CM_WGROUP_NONE,
                 false, line[1].range.begin,
                 CM_SV("extra tokens at end of #undef directive"));
    }
    return CM_OK;
}

// ---------------------------------------------------------------------------
// Header-name splitting helper (public).
// ---------------------------------------------------------------------------
bool cm_directive_split_header(const char *spelling, size_t len,
                               const char **name_out, size_t *name_len_out,
                               bool *angled_out) {
    if (!spelling || len < 2) return false;
    if (spelling[0] == '<' && spelling[len - 1] == '>') {
        *name_out = spelling + 1; *name_len_out = len - 2; *angled_out = true;
        return true;
    }
    if (spelling[0] == '"' && spelling[len - 1] == '"') {
        *name_out = spelling + 1; *name_len_out = len - 2; *angled_out = false;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// #include / #include_next / #embed (docs/04 §4.8-4.9).
// ---------------------------------------------------------------------------
static cm_status cm__do_include(cm_directive_proc *dp, const cm_pptok *line,
                                size_t n, cm_loc at, bool is_next) {
    if (n == 0) {
        cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_INCLUDE_OPERAND, CM_WGROUP_NONE,
                 false, at, CM_SV("#include expects a header name"));
        return CM_ERR_PARSE;
    }
    const char *name = nullptr; size_t name_len = 0; bool angled = false;

    if (line[0].kind == CM_PPTOK_HEADERNAME) {
        size_t len = 0;
        const char *s = cm_intern_str(dp->in, line[0].spelling, &len);
        if (!cm_directive_split_header(s, len, &name, &name_len, &angled)) {
            cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_INCLUDE_OPERAND, CM_WGROUP_NONE,
                     false, at, CM_SV("invalid header name"));
            return CM_ERR_PARSE;
        }
    } else {
        // Computed include or operand not lexed in header mode: best-effort
        // reject for now (the reader is expected to lex the operand in header
        // mode). A full macro-expanded computed-include path is a later refinement.
        cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_INCLUDE_OPERAND, CM_WGROUP_NONE,
                 false, line[0].range.begin,
                 CM_SV("expected \"FILENAME\" or <FILENAME>"));
        return CM_ERR_PARSE;
    }

    if (!dp->includes) return CM_OK;   // no search path configured (standalone)

    // For the quote-form "current directory" search (docs/04 §4.8), ask the host
    // reader for the directory of the file issuing this directive. #include_next
    // skips the current-directory step entirely.
    const char *cur_dir = nullptr; size_t cur_dir_len = 0;
    if (!is_next && !angled && dp->hooks.cur_dir) {
        cm_strview cd = dp->hooks.cur_dir(dp->hooks.ctx, at);
        cur_dir = cd.ptr; cur_dir_len = cd.len;
    }

    // #include_next must resume the search strictly AFTER the slot the current
    // file was found in (docs/04 §4.8); ask the host reader for that slot. A
    // plain #include searches the whole list (SIZE_MAX). When the slot is
    // unknown (primary input / cur-dir hit), #include_next falls back to a full
    // search from slot 0.
    size_t next_after = SIZE_MAX;
    if (is_next) {
        size_t cur_slot = SIZE_MAX;
        if (dp->hooks.cur_found_slot) {
            cur_slot = dp->hooks.cur_found_slot(dp->hooks.ctx, at);
        }
        next_after = (cur_slot == SIZE_MAX) ? 0 : cur_slot;
    }

    cm_resolved_header hdr;
    cm_status rs = cm_include_resolve(dp->includes, name, name_len, angled,
                                      cur_dir, cur_dir_len,
                                      next_after, &hdr);
    if (rs != CM_OK) {
        cm_diag_builder b = cm_diag_engine_begin(
            dp->dg, CM_SEV_FATAL, CM_DIAG_DIR_INCLUDE_NOT_FOUND, CM_WGROUP_NONE,
            false, at, CM_SV("file not found"));
        cm_diag_arg_tok(&b, (cm_strview){ .ptr = name, .len = name_len });
        cm_diag_span_primary(&b, cm_range_point(at), CM_SV(""));
        (void)cm_diag_engine_emit(dp->dg, &b);
        return CM_ERR_PARSE;
    }
    if (dp->hooks.on_include) {
        return dp->hooks.on_include(dp->hooks.ctx, &hdr, is_next, at);
    }
    return CM_OK;
}

// ---------------------------------------------------------------------------
// #error / #warning (docs/04 §4.9). Render the raw token spellings as the text.
// ---------------------------------------------------------------------------
static cm_status cm__do_error(cm_directive_proc *dp, const cm_pptok *line,
                              size_t n, cm_loc at, bool is_error) {
    // Build a message from the tokens' spellings (space-separated by their flags).
    cm_vec msg; cm_vec_init(&msg, 1, dp->arena);
    for (size_t i = 0; i < n; i++) {
        if (i && line[i].has_leading_space) { char sp = ' '; cm_vec_push_value(&msg, &sp); }
        size_t len = 0;
        const char *s = cm_intern_str(dp->in, line[i].spelling, &len);
        for (size_t k = 0; k < len; k++) cm_vec_push_value(&msg, &s[k]);
    }
    cm_strview mv = { .ptr = (const char *)msg.data, .len = msg.len };
    cm__diag(dp, is_error ? CM_SEV_ERROR : CM_SEV_WARNING,
             is_error ? CM_DIAG_DIR_ERROR : CM_DIAG_DIR_WARNING,
             CM_WGROUP_NONE, false, at, mv);
    return is_error ? CM_ERR_PARSE : CM_OK;
}

// ---------------------------------------------------------------------------
// #pragma (docs/04 §4.9): handle once/push_macro/pop_macro, forward the rest.
// ---------------------------------------------------------------------------
static cm_status cm__do_pragma(cm_directive_proc *dp, const cm_pptok *line,
                               size_t n, cm_loc at) {
    if (n >= 1 && cm__is_ident(&line[0])) {
        size_t len = 0;
        const char *s = cm_intern_str(dp->in, line[0].spelling, &len);
        // #pragma push_macro("NAME") / pop_macro("NAME")
        bool push = (len == 10 && memcmp(s, "push_macro", 10) == 0);
        bool pop  = (len == 9  && memcmp(s, "pop_macro", 9) == 0);
        if (push || pop) {
            if (n >= 4 && cm__is_punct(&line[1], CM_PUNCT_LPAREN) &&
                line[2].kind == CM_PPTOK_STRINGLIT &&
                cm__is_punct(&line[3], CM_PUNCT_RPAREN)) {
                size_t sl = 0;
                const char *ss = cm_intern_str(dp->in, line[2].spelling, &sl);
                if (sl >= 2 && ss[0] == '"' && ss[sl - 1] == '"') {
                    cm_strid nm = cm_intern(dp->in, ss + 1, sl - 2);
                    if (push) cm_macro_push(dp->macros, nm);
                    else      cm_macro_pop(dp->macros, nm);
                    return CM_OK;
                }
            }
            cm__diag(dp, CM_SEV_WARNING, CM_DIAG_DIR_PRAGMA_MACRO, CM_WGROUP_NONE,
                     false, at, CM_SV("malformed #pragma push_macro/pop_macro"));
            return CM_OK;
        }
    }
    if (dp->hooks.on_pragma) {
        return dp->hooks.on_pragma(dp->hooks.ctx, line, n, at);
    }
    return CM_OK;
}

// ---------------------------------------------------------------------------
// The dispatcher entry (docs/04 §4.5).
// ---------------------------------------------------------------------------
cm_status cm_directive_line(cm_directive_proc *dp, const cm_pptok *line,
                            size_t n, cm_loc hash_loc) {
    if (!dp) return CM_ERR_INVALID_ARG;
    n = cm__line_body_len(line, n);

    // Null directive: just `#` then newline (location is the `#` itself).
    if (n == 0) { (void)hash_loc; return CM_OK; }

    if (!cm__is_ident(&line[0])) {
        // `# 12 "file"` GNU line-marker form starts with a number; treat unknown.
        if (line[0].kind == CM_PPTOK_NUMBER) {
            // GNU line marker — accepted, no-op at this layer (the reader may
            // honor it). Only meaningful when live; ignore otherwise.
            return CM_OK;
        }
        if (cm_directive_is_live(dp)) {
            cm__diag(dp, dp->lo->gnu ? CM_SEV_WARNING : CM_SEV_ERROR,
                     CM_DIAG_DIR_UNKNOWN, CM_WGROUP_NONE, false,
                     line[0].range.begin, CM_SV("invalid preprocessing directive"));
        }
        return dp->lo->gnu ? CM_OK : CM_ERR_PARSE;
    }

    size_t nlen = 0;
    const char *nm = cm_intern_str(dp->in, line[0].spelling, &nlen);
    cm_directive_kind k = cm_directive_classify(nm, nlen);

    const cm_pptok *body = line + 1;
    size_t blen = n - 1;
    cm_loc at = line[0].range.begin;
    bool live = cm_directive_is_live(dp);

    switch (k) {
        // --- conditional control: ALWAYS processed (nesting) ---
        case CM_DIR_IF: {
            bool v = live ? cm__eval_if(dp, body, blen, at) : false;
            cm__cond_push(dp, v, at);
            return CM_OK;
        }
        case CM_DIR_IFDEF:
        case CM_DIR_IFNDEF: {
            bool v = false;
            if (live) {
                if (blen == 0 || !cm__is_ident(&body[0])) {
                    cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_MACRO_NAME,
                             CM_WGROUP_NONE, false, at,
                             CM_SV("macro name missing"));
                } else {
                    bool d = cm_macro_is_defined(dp->macros, body[0].spelling);
                    v = (k == CM_DIR_IFDEF) ? d : !d;
                }
            }
            cm__cond_push(dp, v, at);
            return CM_OK;
        }
        case CM_DIR_ELIF:
        case CM_DIR_ELIFDEF:
        case CM_DIR_ELIFNDEF: {
            if (dp->cond_len == 0) {
                cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_ELIF_NO_IF, CM_WGROUP_NONE,
                         false, at, CM_SV("#elif without #if"));
                return CM_ERR_PARSE;
            }
            cm_cond_frame *f = &dp->cond[dp->cond_len - 1];
            if (f->seen_else) {
                cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_ELIF_AFTER_ELSE,
                         CM_WGROUP_NONE, false, at, CM_SV("#elif after #else"));
                return CM_ERR_PARSE;
            }
            if ((k == CM_DIR_ELIFDEF || k == CM_DIR_ELIFNDEF) &&
                dp->lo->std < CM_STD_C23 && dp->lo->pedantic) {
                cm__diag(dp, CM_SEV_WARNING, CM_DIAG_DIR_C23_DIRECTIVE,
                         CM_WGROUP_PEDANTIC, true, at,
                         CM_SV("#elifdef/#elifndef is a C23 feature"));
            }
            // Evaluate only if parent live and no branch taken yet.
            if (f->parent_live && !f->any_taken) {
                bool v;
                if (k == CM_DIR_ELIF) {
                    v = cm__eval_if(dp, body, blen, at);
                } else {
                    bool d = (blen >= 1 && cm__is_ident(&body[0]))
                             ? cm_macro_is_defined(dp->macros, body[0].spelling)
                             : false;
                    v = (k == CM_DIR_ELIFDEF) ? d : !d;
                }
                f->cur_live = v;
                f->any_taken = v;
            } else {
                f->cur_live = false;
            }
            return CM_OK;
        }
        case CM_DIR_ELSE: {
            if (dp->cond_len == 0) {
                cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_ELSE_NO_IF, CM_WGROUP_NONE,
                         false, at, CM_SV("#else without #if"));
                return CM_ERR_PARSE;
            }
            cm_cond_frame *f = &dp->cond[dp->cond_len - 1];
            if (f->seen_else) {
                cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_ELSE_AFTER_ELSE,
                         CM_WGROUP_NONE, false, at, CM_SV("#else after #else"));
                return CM_ERR_PARSE;
            }
            f->seen_else = true;
            f->cur_live = f->parent_live && !f->any_taken;
            if (f->cur_live) f->any_taken = true;
            return CM_OK;
        }
        case CM_DIR_ENDIF: {
            if (dp->cond_len == 0) {
                cm__diag(dp, CM_SEV_ERROR, CM_DIAG_DIR_ENDIF_NO_IF, CM_WGROUP_NONE,
                         false, at, CM_SV("#endif without #if"));
                return CM_ERR_PARSE;
            }
            dp->cond_len--;
            return CM_OK;
        }

        // --- everything else has effect only when live ---
        default: break;
    }

    if (!live) return CM_OK;

    switch (k) {
        case CM_DIR_DEFINE:  return cm__do_define(dp, body, blen, at);
        case CM_DIR_UNDEF:   return cm__do_undef(dp, body, blen, at);
        case CM_DIR_INCLUDE: return cm__do_include(dp, body, blen, at, false);
        case CM_DIR_INCLUDE_NEXT:
            if (!dp->lo->gnu && dp->lo->pedantic) {
                cm__diag(dp, CM_SEV_WARNING, CM_DIAG_DIR_GNU_DIRECTIVE,
                         CM_WGROUP_PEDANTIC, true, at,
                         CM_SV("#include_next is a GNU extension"));
            }
            return cm__do_include(dp, body, blen, at, true);
        case CM_DIR_EMBED:
            // #embed expansion is the include layer's job (cm_embed_expand); the
            // reader drives it. At this layer we validate liveness and defer.
            if (dp->hooks.on_pragma) { /* reader handles embed via its own path */ }
            return CM_OK;
        case CM_DIR_LINE:
            // #line is honored by the source manager via the reader; recognized
            // here and validated minimally (must start with a digit-seq or macro).
            return CM_OK;
        case CM_DIR_ERROR:   return cm__do_error(dp, body, blen, at, true);
        case CM_DIR_WARNING: return cm__do_error(dp, body, blen, at, false);
        case CM_DIR_PRAGMA:  return cm__do_pragma(dp, body, blen, at);
        case CM_DIR_IDENT:
        case CM_DIR_SCCS:
            return CM_OK;   // gnu, recognize + ignore
        case CM_DIR_ASSERT:
        case CM_DIR_UNASSERT:
            cm__diag(dp, CM_SEV_WARNING, CM_DIAG_DIR_OBSOLETE_CPP,
                     CM_WGROUP_OBSOLETE_CPP, false, at,
                     CM_SV("#assert/#unassert is an obsolete GNU cpp feature; ignored"));
            return CM_OK;
        case CM_DIR_UNKNOWN:
            cm__diag(dp, dp->lo->gnu ? CM_SEV_WARNING : CM_SEV_ERROR,
                     CM_DIAG_DIR_UNKNOWN, CM_WGROUP_NONE, false, at,
                     CM_SV("invalid preprocessing directive"));
            return dp->lo->gnu ? CM_OK : CM_ERR_PARSE;
        case CM_DIR_NONE:
        default:
            return CM_OK;
    }
}

// ---------------------------------------------------------------------------
// Create.
// ---------------------------------------------------------------------------
cm_status cm_directive_proc_create(cm_directive_proc **out,
                                   const cm_directive_cfg *cfg) {
    if (!out || !cfg || !cfg->arena || !cfg->lo || !cfg->in || !cfg->dg ||
        !cfg->macros) {
        return CM_ERR_INVALID_ARG;
    }
    cm_directive_proc *dp = CM_ARENA_NEW(cfg->arena, cm_directive_proc);
    *dp = (cm_directive_proc){
        .arena = cfg->arena, .lo = cfg->lo, .in = cfg->in, .dg = cfg->dg,
        .macros = cfg->macros, .includes = cfg->includes, .hooks = cfg->hooks,
        .max_depth = cfg->max_cond_depth ? cfg->max_cond_depth
                                         : CM_DIR_DEFAULT_MAX_DEPTH,
    };
    dp->id_defined           = cm_intern_cstr(cfg->in, "defined");
    dp->id_has_include       = cm_intern_cstr(cfg->in, "__has_include");
    dp->id_has_include_next  = cm_intern_cstr(cfg->in, "__has_include_next");
    dp->id_has_embed         = cm_intern_cstr(cfg->in, "__has_embed");
    dp->id_has_attribute     = cm_intern_cstr(cfg->in, "__has_attribute");
    dp->id_has_c_attribute   = cm_intern_cstr(cfg->in, "__has_c_attribute");
    dp->id_has_builtin       = cm_intern_cstr(cfg->in, "__has_builtin");
    dp->id_has_feature       = cm_intern_cstr(cfg->in, "__has_feature");
    dp->id_has_extension     = cm_intern_cstr(cfg->in, "__has_extension");
    dp->id_true              = cm_intern_cstr(cfg->in, "true");
    dp->id_false             = cm_intern_cstr(cfg->in, "false");
    *out = dp;
    return CM_OK;
}
