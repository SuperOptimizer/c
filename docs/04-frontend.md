# 04 — Frontend: preprocessor, lexer, parser, type system, sema

> Scope: everything from raw source bytes to a verified, fully-typed **AST**.
> The frontend is `cmcpp` (standalone preprocessor, `gcc -E` peer) plus the
> front half of `cmcc` (lex, parse, types, sema). Its single downstream
> consumer is the CMIR lowering stage; see **05-cmir.md**. It depends on
> **02-support-and-determinism.md** (arenas, containers, source manager,
> deterministic I/O) and **03-diagnostics.md** (the entire diagnostic spine).
> ABI-exact sizes/layouts are *parameterized here but defined in* **07-backend.md**.
> Standards/dialect gating policy is anchored in `DECISIONS.md`.

This is a **design document written before any implementation exists**. All
headers and prototypes below are illustrative C23 sketches, not real files.

---

## 0. Table of contents

1. Purpose & non-goals
2. Position in the pipeline & data flow
3. Standards lineage and dialect gating (the `cm_langopts` model)
4. `cmcpp` — preprocessor (translation phases 1–6)
5. Lexer (phase 3 token formation)
6. Parser (declarations, declarators, statements, expressions)
7. Type system
8. Sema (semantic analysis, constraints, constant evaluation, flow)
9. The AST as the contract to 05-cmir.md
10. Determinism, memory, and verification
11. Failure modes
12. Testing approach
13. Open questions

---

## 1. Purpose & non-goals

### 1.1 Purpose

The frontend turns a translation unit's bytes into a **typed, constraint-checked
AST** that faithfully represents one C translation unit per a selected
`-std=`/dialect, with diagnostics as the lead deliverable (per `DECISIONS.md` §
"Lead axis"). Concretely it must:

- Implement C **translation phases 1–8** (phases 1–6 are "preprocessing",
  phases 7–8 are "translation"; the frontend owns 1–7 inside `cmcc`, and 1–6 +
  emission of a preprocessed token stream inside `cmcpp`).
- Support the full standards lineage **C89/C90, C99, C11, C17, C23**, plus
  **GNU**, **MSVC**, and **freestanding** dialect surfaces, every divergence
  gated by an explicit flag/option bit.
- Produce machine-introspectable output at every sub-stage: `--dump-tokens`,
  `--dump-pp` (`-E`), `--dump-ast`, `--dump-ast-json`, `--dump-types`,
  `--dump-scopes`. (Rendering shared with 03-diagnostics.md.)
- Be **deterministic**: identical bytes in → identical AST and identical
  diagnostics out, on any host, honoring `SOURCE_DATE_EPOCH` for `__DATE__`/
  `__TIME__` (see § 4.10 and `DECISIONS.md` "Determinism contract").

### 1.2 Non-goals (belongs elsewhere)

- **Lowering / IR**: AST → CMIR is 05-cmir.md. The frontend never emits SSA.
- **Exact ABI sizes, struct packing rules, calling conventions**: 07-backend.md
  owns the `cm_target_abi` table; the frontend consumes it through an interface
  (§ 7.9) and must not hardcode e.g. `long == 8`.
- **Optimization / UB exploitation**: 06-optimizer.md. The frontend *records*
  UB-relevant facts (e.g. "this is a strict-aliasing-relevant access", "signed
  add here") as AST/IR-bound tags but never weaponizes them.
- **Object/format I/O**: 08-formats-binutils.md.
- **Diagnostic engine internals** (caret rendering, fix-it application, JSON
  schema): 03-diagnostics.md. The frontend is the largest *client* of that API
  but does not define it.

---

## 2. Position in the pipeline & data flow

```
 bytes (file/stdin, -include, <built-in>)
   |
   v
[ phase 1 ] charset decode, BOM, trigraphs(gated), \r\n -> \n, UCN/extended-id normalize
   |
   v
[ phase 2 ] backslash-newline line splicing
   |
   v
[ phase 3 ] LEXER: pp-tokens + whitespace/newline flags + source ranges
   |                    (this is the lex/pp boundary; see § 5)
   v
[ phase 4 ] PREPROCESSOR: macro expansion, #include, conditionals,
   |          #pragma/_Pragma, #embed, #line, #error/#warning   (see § 4)
   |             (#include recurses into phases 1..4 of the included file)
   v
[ phase 5 ] escape-sequence + UCN value evaluation in char/string literals
   |
   v
[ phase 6 ] adjacent string-literal concatenation
   |
   +------------------------------> cmcpp emits text/token stream here (-E), DONE
   |
   v
[ phase 7a ] CONVERT pp-tokens -> tokens (keywords, typed numeric literals)
   |
   v
[ phase 7b ] PARSER: declarations + statements + expressions -> AST  (see § 6)
   |               interleaved with
[ phase 7c ] SEMA: scopes, types, constraints, const-eval, flow      (see § 7,8)
   |
   v
  AST  (typed, checked) ----> 05-cmir.md  (phase 8 = link is later docs)
```

Parsing and sema are **interleaved**, not sequential passes, because C is not
context-free: whether `A * B;` is a multiplication-expression-statement or a
declaration of a pointer depends on whether `A` is a `typedef`-name *in the
current scope at this point* (the "lexer hack" — here resolved by the parser
querying the symbol table, not by feeding back into the lexer; see § 6.2).

`cmcpp` and `cmcc` **share** phases 1–6 code (`libcm_support` + a `cm_pp`
module). `cmcpp` is a thin `main()` that runs phases 1–6 and serializes; `cmcc`
is `main()` that runs 1–7 and hands the AST to lowering.

---

## 3. Standards lineage and dialect gating — `cm_langopts`

Every standards/dialect decision is a bit or small enum in one immutable
`cm_langopts` struct, computed once from the command line and frozen for the
translation unit. Nothing in the frontend may branch on a `-std` string; it
branches on `cm_langopts` fields. This makes behavior auditable and testable and
keeps `DECISIONS.md` § "Standards & dialects" enforceable.

```c
// illustrative
typedef enum : uint8_t {
    CM_STD_C89, CM_STD_C99, CM_STD_C11, CM_STD_C17, CM_STD_C23,
} cm_std;

typedef struct {
    cm_std   std;            // base standard (the "c2x"/"c23" etc. selector)
    bool     gnu;            // -std=gnu* : GNU extensions enabled by default
    bool     ms;             // -fms-extensions / MSVC mode
    bool     freestanding;   // -ffreestanding
    bool     hosted;         // !freestanding (derived)
    bool     pedantic;       // -pedantic
    bool     pedantic_errors;// -pedantic-errors : extensions become errors

    // Fine-grained feature gates (each individually -f.../-fno-...):
    bool trigraphs;          // off by default except -std=c89 -trigraphs
    bool digraphs;           // on from C94/C99
    bool gnu_stmt_expr;      // ({ ... })
    bool gnu_computed_goto;  // goto *p;
    bool gnu_case_ranges;    // case 1 ... 5:
    bool gnu_nested_fn;      // nested functions
    bool gnu_typeof;         // __typeof__ (always); typeof keyword from C23
    bool vla;                // VLAs: mandatory C99, optional C11/C17, optional C23
    bool int128;             // __int128
    bool asm_keyword;        // 'asm'/'__asm__'
    bool ms_declspec;        // __declspec
    bool ms_seh;             // __try/__except/__finally
    // ... one field per gated divergence; see § 3.2
    bool short_enums;        // -fshort-enums (ABI-adjacent; talks to 07)
    bool signed_char;        // plainness of 'char' (target default, overridable)
    bool wchar_is_signed;    // target-dependent
} cm_langopts;
```

### 3.1 Lineage gating rules (selected, normative for the implementation)

| Feature | C89 | C99 | C11 | C17 | C23 | Notes |
|---|---|---|---|---|---|---|
| `//` comments | gnu/pedantic-warn | yes | yes | yes | yes | C89: extension |
| `long long` | gnu-ext | yes | yes | yes | yes | |
| `_Bool`/`bool` | no | `_Bool` | `_Bool` | `_Bool` | `bool` kw | C23 makes `bool/true/false` keywords |
| mixed decls/stmts | no | yes | yes | yes | yes | |
| VLAs | no | yes | optional | optional | optional | `__STDC_NO_VLA__` if disabled |
| `_Generic` | no | no | yes | yes | yes | |
| `_Static_assert` | no | no | 2-arg | 2-arg | 1-arg ok | `static_assert` kw in C23 |
| `_BitInt(N)` | no | no | no | no | yes | § 7.3 |
| `constexpr` (objects) | no | no | no | no | yes | § 8.6 |
| `typeof`/`typeof_unqual` kw | no | no | no | no | yes | `__typeof__` always (GNU) |
| `nullptr`/`nullptr_t` | no | no | no | no | yes | |
| `auto` type inference | no | no | no | no | yes | `auto` is storage-class pre-C23 |
| `#embed` | no | no | no | no | yes | § 4.9 |
| `[[attributes]]` | no | no | no | no | yes | `__attribute__` always (GNU) |
| binary `0b` literals | gnu-ext | gnu-ext | gnu-ext | gnu-ext | yes | |
| digit separators `'` | no | no | no | no | yes | § 5.3 |
| `__VA_OPT__` | no | no | no | no | yes | § 4.7 |
| `u8` char constant | no | no | no | no | yes | `u8'x'` |
| empty init `{}` | gnu-ext | gnu-ext | gnu-ext | gnu-ext | yes | |
| unnamed params decl | no | no | no | no | yes | + `()` means `(void)` in C23 |

When a feature is used outside its standard:
- in non-`gnu`, non-`pedantic` mode where it is a benign extension → **warn**
  under `-Wpedantic`-style group, accept;
- under `-pedantic-errors` → **error** (`DECISIONS.md`: "flags every extension");
- under `gnu` mode where it is a GNU extension → silently accept.

### 3.2 Gate granularity rule (load-bearing)

Each divergence is **independently toggleable**. `-std=gnu23` is *defined as* a
preset that flips a documented set of `bool`s; there is no monolithic "gnu" code
path. This mirrors the optimizer's per-assumption flag rule in `DECISIONS.md`
§ "UB / optimization policy" and is what lets us, e.g., build the Linux kernel
(which needs a specific subset of GNU features) with a precisely-known surface.

---

## 4. `cmcpp` — preprocessor (translation phases 1–6)

The preprocessor is a **token-stream transducer**: pp-tokens in (from the
lexer), pp-tokens out. It never re-reads characters except via `#include`
(which restarts at phase 1 for the new file). Output of phases 1–6 is either:
- handed to phase 7 (in `cmcc`), or
- pretty-printed as text / serialized as a token stream (`cmcpp -E`,
  `--dump-pp`, `-dM`, `-fdirectives-only`).

### 4.1 Source manager interface (from 02)

The canonical source-location handle is **`cm_loc`** and the canonical range is
**`cm_range`**, both owned and defined by **03-diagnostics.md** §3.1 (the diag
engine's location data model). Tokens and AST nodes carry `cm_loc`/`cm_range`;
the frontend implements the source-manager API (03 §3.2) that maps them to
positions.

`cm_srcloc`/`cm_srcrange` below are an **internal pre-`cm_loc` lexer detail**:
the raw scanner works in packed `(fileid, offset)` form for speed, and these are
**converted to `cm_loc`/`cm_range` at token creation** (the phase-3 handoff).
They never escape the lexer into token/AST nodes — those use `cm_loc`/`cm_range`.
Macro-expanded tokens additionally carry an **expansion stack** so diagnostics
can render "in expansion of macro FOO" chains; this provenance is exposed through
03's `cm_srcmgr_macro_step` API (03 §3.2). The frontend stores expansion
provenance as a side-table keyed by token id, never by mutable pointer, for
determinism.

```c
typedef uint32_t cm_fileid;
typedef uint32_t cm_srcloc;          // INTERNAL: packed (fileid, offset); lexer-only
typedef struct { cm_srcloc begin, end; } cm_srcrange; // INTERNAL; -> cm_range at token creation
```

### 4.2 Phase 1 — physical source → source character set

1. **Encoding**: input is treated as UTF-8 by default (`DECISIONS.md` is silent;
   we pick UTF-8 as the source charset, with `-finput-charset=` deferred). BOM
   stripped if present. Invalid UTF-8 in non-raw contexts is a diagnostic.
2. **Line endings**: `\r\n` and lone `\r` normalized to `\n`. Recorded so
   column math and the source map stay byte-accurate for carets.
3. **Trigraphs**: replaced **only** when `langopts.trigraphs` (off by default in
   C99+; C23 *removed* trigraphs entirely — so in C23 they are never replaced and
   `??=` etc. stay literal). The nine trigraphs (`??=` `??(` `??/` `??)` `??'`
   `??<` `??!` `??>` `??-`) map to `# [ \ ] ^ { | } ~`.
4. **Digraphs** are *not* a phase-1 substitution; they are **alternative
   spellings recognized by the lexer** (`<:` `:>` `<%` `%>` `%:` `%:%:` →
   `[ ] { } # ##`). Gated by `langopts.digraphs`. They preserve their original
   spelling for `#`/`##` stringization edge cases (§ 4.6).
5. **Extended characters / UCN normalization**: identifiers may contain
   `\uXXXX`/`\UXXXXXXXX` and (C99+) extended source characters. We canonicalize
   identifiers to a normalized form for comparison (NFC) while preserving the
   original spelling for diagnostics. C23 tightens allowed identifier chars
   (XID_Start/XID_Continue); gated by `std`.

### 4.3 Phase 2 — line splicing

Each backslash immediately followed by a newline is deleted, splicing physical
lines into logical lines. A trailing backslash at EOF and a non-empty last line
without newline get the standard diagnostics. We **track** the spliced columns so
a caret in a spliced line points at the right physical position
(03-diagnostics.md needs this).

### 4.4 Phase 3 — handoff to the lexer

The lexer (§ 5) produces **pp-tokens**, each tagged with:
- kind (identifier, pp-number, char-const, string-lit, punctuator, `other`),
- `cm_srcrange`,
- two flags: `at_bol` (begins a logical line) and `has_leading_space`
  (needed to reconstruct text faithfully in `-E` and to evaluate `##`/`#`).

Whitespace and comments become a single space (comments → space per the
standard). The lexer is the *same code* whether feeding pp or, after phase 7,
producing real tokens; the difference is the conversion step in § 7a.

### 4.5 Phase 4 — directives & macro expansion

The directive dispatcher fires on a `#` (or `%:`) that is the first pp-token of
a logical line. Directives:

```
#define #undef #include #include_next(gnu) #embed(C23)
#if #ifdef #ifndef #elif #elifdef(C23) #elifndef(C23) #else #endif
#line #error #warning(C23/gnu) #pragma
# (null directive)  #ident/#sccs(gnu, ignored-ish)  #assert/#unassert(gnu, gated)
```

Unknown directive in strict mode → error; under gnu, `#ident` etc. accepted.

#### 4.5.1 Macro tables

```c
typedef enum : uint8_t { CM_MACRO_OBJECT, CM_MACRO_FUNCTION } cm_macro_kind;

typedef struct {
    cm_macro_kind kind;
    bool          variadic;     // function-like with ... (or gnu named-varargs)
    bool          gnu_named_va; // #define M(args...) -> 'args' is the varargs id
    bool          builtin;      // __FILE__ etc. expanded specially (§ 4.10)
    uint32_t      param_count;
    cm_strid     *params;       // interned identifier ids
    cm_pptok     *body;         // replacement list as pp-tokens (interned)
    uint32_t      body_len;
    cm_srcrange   def_range;
} cm_macro;
```

Macros live in a hash map keyed by interned identifier id (02 provides the
interner). **Iteration order never affects output**: `-dM` dumps are emitted in
a stable sort by macro name (determinism contract).

#### 4.5.2 Object-like vs function-like expansion

- **Object-like**: on encountering the macro name (not painted blue, § 4.5.4),
  splice in the replacement list, then rescan.
- **Function-like**: the name expands **only if** the next non-whitespace
  pp-token (across newlines) is `(`. Arguments are collected balancing `()`,
  with commas at the top level separating args (commas inside `()`/`[]`/`{}` and
  inside the varargs tail do not split). Argument count must match (with C23
  allowing `M()` to pass one empty arg to a one-param macro; varargs may be
  empty in C23, a constraint pre-C23/diagnostic under pedantic).

#### 4.5.3 Argument prescan, `#`, `##`, `__VA_OPT__`

The replacement algorithm, in order, per the standard:

1. For each parameter **not** operand of `#` or `##`: fully macro-expand the
   corresponding argument ("argument prescan") *before* substitution.
2. `#param` → a single **string-literal** pp-token: stringize the *unexpanded*
   argument, collapsing internal whitespace to single spaces, escaping `\` and
   `"` inside char/string sub-tokens. Result must be a valid string literal or
   it's a constraint violation.
3. `a ## b` (token paste): concatenate the spellings of the last pp-token of the
   left operand's *unexpanded* substitution and the first of the right's; re-lex
   the result as a single pp-token. If it does not form one valid pp-token →
   **constraint violation** (error). `##` chains evaluate left-to-right.
4. **`__VA_OPT__(content)`** (C23, § gated): if the variadic arguments are
   present **and** expand to at least one token, `__VA_OPT__(content)` is
   replaced by `content` (which itself undergoes `#`/`##` as a sub-replacement
   list); otherwise it and its parentheses vanish. Interaction with `##` follows
   the C23 rules (a `##` adjacent to a vanished `__VA_OPT__` pastes with a
   placemarker).
5. **Placemarkers**: empty argument substitutions and vanished `__VA_OPT__`
   leave placemarker tokens so `##` pasting has something to consume; placemarkers
   are deleted after pasting.

GNU varargs spellings supported under gnu mode: named `args...` and the
`, ## __VA_ARGS__` comma-swallowing idiom (we emulate the GNU semantics; C23
code should prefer `__VA_OPT__`).

#### 4.5.4 "Blue paint" / hide sets (no infinite recursion)

Each expanded token carries a **hide set** (set of macro ids currently being
expanded that produced it). A macro is not re-expanded if its id is in the hide
set of its name token. We implement Prosser's algorithm hide-set semantics
(union on object-like, intersection-plus-self at the closing `)` for
function-like) rather than a global "currently expanding" flag, because the flag
approach mis-handles some pathological self-reference cases. Hide sets are
small immutable sorted id arrays (interned), keeping determinism and cheap
equality.

```
expand(token T with hideset HS):
  if T is a macro name M and M ∉ HS and (object-like, or '(' follows):
     collect args (function-like)
     produce replacement R with hidesets updated:
        object-like:   HS' = HS ∪ {M}
        function-like: HS' = (HS ∩ HS(')')) ∪ {M}
     rescan R prepended to the input stream
  else: emit T
```

### 4.6 Stringizing/pasting spelling rules

Stringization (`#`) and pasting (`##`) operate on **spelling**, so we keep the
original lexeme bytes for every pp-token (a slice into the source map, or, for
synthesized tokens, an interned spelling). Digraph operands keep their digraph
spelling for `#` (so `#` of `<:` stringizes to `"<:"`) but their canonical
meaning for grammar. Whitespace flags drive the single-space collapsing.

### 4.7 Conditional inclusion (`#if` family)

`#if`/`#elif` controlling expressions are evaluated by the **preprocessor
constant expression evaluator** — a restricted constant-expression engine
(distinct from but sharing core arithmetic with § 8.5's full evaluator) that:

- macro-expands the line first;
- handles the `defined X` / `defined(X)` operator (evaluated *before* macro
  expansion of its operand — order is specified and tested);
- replaces remaining identifiers (and, in C23, alternative-spelled keywords
  that are not macros) with `0`, except `true`→1/`false`→0 in C23;
- evaluates `__has_include(...)`, `__has_include_next(...)`,
  `__has_embed(...)` (C23), `__has_attribute(...)`, `__has_c_attribute(...)`
  (C23), `__has_builtin(...)`, `__has_feature/__has_extension` (clang-compat,
  gated) — these are recognized *in the controlling expression context*;
- computes in the widest integer type (`intmax_t`/`uintmax_t`), signedness per
  the operands, with the standard's rule that `#if` arithmetic uses the
  largest integer types;
- `#elifdef`/`#elifndef` are C23 sugar for `#elif defined`/`#elif !defined`.

`#ifdef`/`#ifndef` are pure macro-existence tests. Nesting is tracked on a
condition stack; `#elif` after `#else`, unmatched `#endif`, etc. are diagnosed
precisely with the matching `#if`'s location.

### 4.8 `#include` search

```
#include "q"   : quoted form  -> search "current file dir", then -iquote dirs,
                                 then the angle search path
#include <h>   : angle form   -> search -I dirs, then -isystem dirs,
                                 then builtin/sysroot system dirs
#include_next  : (gnu) resume search *after* the dir where the current file was found
```

- Path computation is **deterministic** and independent of filesystem iteration
  order (we never glob). System dirs come from a compiled-in default list
  modified by `-isysroot`/`--sysroot`, `-nostdinc`, `-nostdinc++` (n/a, C only).
- Include depth is capped (configurable, default e.g. 200) → fatal diagnostic on
  cycle/overflow, with the include stack rendered (03).
- `#pragma once` and the include-guard optimization (remember macro guard so a
  re-include is a no-op) are supported. Guard detection is conservative and must
  not change semantics.
- The included file restarts phases 1–4; its tokens are spliced into the parent
  stream with provenance recording the `#include` location for the expansion
  stack.
- `__has_include`/`__has_include_next` perform the *same* search but only test
  existence, with no side effects.

### 4.9 `#embed` (C23) and `#pragma`/`_Pragma`

**`#embed`** ( `DECISIONS.md` C23 list):

```
#embed <resource>            // or "resource", same search rules as #include
   limit(N)                  // at most N elements
   prefix(tokens) suffix(tokens)   // emitted iff resource non-empty
   if_empty(tokens)          // emitted iff resource empty
   /* gnu/vendor params via cm__... ignored if unknown unless strict */
```

`#embed` expands to a **comma-separated list of integer constant pp-tokens**
(each a value `0..UCHAR_MAX` for the default element width), suitable as
initializer data. We read the resource through the source manager (so it is in
the dependency set and honors determinism), apply `limit`, then emit
`prefix ... suffix` or `if_empty`. `__has_embed(...)` returns the C23 tri-state
(found/empty/not-found) constants in `#if` context.

**`#pragma`**: recognized pragmas are dispatched; unknown pragmas are preserved
(passed through in `-E`) and ignored in compilation with an optional
`-Wunknown-pragmas`. Frontend-relevant pragmas:
`#pragma once`, `#pragma push_macro/pop_macro`, `#pragma GCC diagnostic
push/pop/ignored/...` (drives 03), `#pragma GCC poison`, `#pragma pack`/
`#pragma GCC pack` (records packing for § 7.5; ABI math in 07),
`#pragma STDC FP_CONTRACT/FENV_ACCESS/CX_LIMITED_RANGE` (C99/C23 standard
pragmas; recorded as scoped state for sema/codegen), `#pragma message`.
**`_Pragma("...")`** is the operator form: its string-literal operand is
destringized into a `#pragma` directive and processed identically, and it may
appear from macro expansion.

### 4.10 Predefined macros

Predefined macros are installed into the macro table before phase 4, computed
from `langopts` + the target descriptor (§ 7.9). They are emitted in
`-dM`/`-E -dM` in stable sorted order. Categories:

- **Standard**: `__STDC__`=1, `__STDC_VERSION__` (e.g. `202311L` for C23,
  `201710L` C17, `201112L` C11, `199901L` C99; *undefined* under strict C89),
  `__STDC_HOSTED__` (0 in freestanding), `__FILE__`, `__LINE__`, `__DATE__`,
  `__TIME__` (both honor `SOURCE_DATE_EPOCH` — determinism), `__STDC_UTF_16__`,
  `__STDC_UTF_32__`, `__STDC_NO_VLA__`/`__STDC_NO_ATOMICS__`/
  `__STDC_NO_THREADS__`/`__STDC_NO_COMPLEX__` per langopts/target,
  `__STDC_ANALYZABLE__`, `__STDC_IEC_60559_*__` per target, `__STDC_EMBED_*__`
  (C23).
- **`__COUNTER__`**, `__BASE_FILE__`, `__INCLUDE_LEVEL__`, `__TIMESTAMP__`
  (gnu; `__TIMESTAMP__` honors SOURCE_DATE_EPOCH or is omitted for determinism).
- **Target macros** (from 07's descriptor): `__x86_64__`/`__aarch64__`,
  `__LP64__`, `__SIZEOF_INT__`/`__SIZEOF_LONG__`/`__SIZEOF_POINTER__`/...,
  `__CHAR_BIT__`, `__INT_MAX__` and the full `<limits.h>`-shadow set,
  `__BYTE_ORDER__`/`__ORDER_LITTLE_ENDIAN__`, `__SIZE_TYPE__`,
  `__PTRDIFF_TYPE__`, `__WCHAR_TYPE__`, `__WINT_TYPE__`, `__INTPTR_TYPE__`,
  `__UINTMAX_TYPE__`, the `__INTn_TYPE__`/`__*_MAX__` families,
  `__BIGGEST_ALIGNMENT__`, `__CHAR_UNSIGNED__` (if applicable).
- **Compiler identity**: `__cm__`, `__cm_major__`/`__cm_minor__`,
  `__VERSION__`. **GNU compat** (gated, on in gnu mode and often needed by
  system headers): `__GNUC__`=**13**, `__GNUC_MINOR__`=**0**,
  `__GNUC_PATCHLEVEL__`=**0** (claim GCC 13; fixed from M1 — see
  `13-resolutions.md` §0/§1), `__GNUC_STDC_INLINE__`. **MSVC compat**:
  `_MSC_VER` etc. only in `ms` mode.
- **Feature/extension**: not macros but the `__has_*` operators (§ 4.7). Per
  `13` §1, `__has_builtin`/`__has_attribute` answer **truthfully** from the
  builtin manifest (true only for fully-implemented entries), so headers that
  guard the modern GCC-13 paths degrade gracefully where a builtin is not yet
  implemented.

The advertised GCC version is **13** (decided — `13-resolutions.md` §0).

### 4.11 Preprocessor public API sketch

```c
typedef struct cm_pp cm_pp;

cm_pp *cm_pp_create(cm_ctx *ctx, const cm_langopts *lo,
                    const cm_target_layout *tgt, cm_diag_engine *dg,
                    cm_srcmgr *sm);

// Push the primary file (or -include files) ; returns false on open failure.
bool   cm_pp_enter_main(cm_pp *, cm_fileid main_file);

// Pull the next fully-preprocessed pp-token (phases 1..6 applied).
// Returns a token with kind==CM_PPTOK_EOF at end of translation unit.
cm_pptok cm_pp_next(cm_pp *);

// Programmatic define/undef (for -D/-U on the command line).
void   cm_pp_define_cmdline(cm_pp *, const char *spec); // "NAME" or "NAME=val"
void   cm_pp_undef_cmdline(cm_pp *, const char *name);

// Introspection (03/lead-axis):
void   cm_pp_dump_macros(cm_pp *, cm_outstream *);   // -dM, sorted
```

`cmcpp`'s `main` loops on `cm_pp_next`, reconstructing text (preserving
`has_leading_space`/`at_bol`, emitting `#line` markers like `gcc -E`), or
serializing the token stream for `-fdirectives-only`/token-dump modes.

---

## 5. Lexer (phase 3 token formation)

The lexer maps a logical-line byte range to pp-tokens, and (after phase 7a)
classifies them into real tokens. It is a hand-written DFA-ish scanner (not a
generated table) for diagnostics quality and speed.

### 5.1 pp-token kinds

```c
typedef enum : uint8_t {
    CM_PPTOK_EOF, CM_PPTOK_IDENT, CM_PPTOK_NUMBER /* pp-number */,
    CM_PPTOK_CHARCONST, CM_PPTOK_STRINGLIT, CM_PPTOK_PUNCT,
    CM_PPTOK_HEADERNAME /* only in #include context */,
    CM_PPTOK_NEWLINE, CM_PPTOK_OTHER /* stray ` @ $ etc. */,
} cm_pptok_kind;
```

A **pp-number** is the maximal-munch superset that includes things not yet
known to be valid numbers (`1.2e+f`, `0x1p+`); it is *validated* only at phase 7a
conversion (§ 5.3). This is the standard's design and matters for `##`.

### 5.2 Identifiers, UCNs, C23 keywords

- Identifier = `XID_Start XID_Continue*` plus `_`, `$` (gnu, gated), and UCNs
  `\uXXXX`/`\UXXXXXXXX`. The set of allowed code points is `std`-gated (C99 Annex
  D ranges; C23 switches to Unicode XID properties).
- Keywords are **not** distinguished by the lexer; an identifier becomes a
  keyword in phase 7a iff its spelling is in the keyword set **for the active
  `std`/dialect**. C23 adds keywords `bool true false nullptr typeof
  typeof_unqual static_assert thread_local alignas alignof constexpr` and the
  `_Decimal*`/`_BitInt` spellings; pre-C23 these may be ordinary identifiers, so
  gating is essential (a program may legally use `bool` as an identifier in C99).
- GNU/double-underscore alternates (`__inline__`, `__const__`, `__typeof__`,
  `__attribute__`, `__asm__`, `__restrict__`, `__alignof__`, `__volatile__`) are
  always recognized in gnu mode regardless of `std`.

### 5.3 Numeric, character, and string literals (full forms)

**Integer constants**: decimal/octal/hex, plus C23 **binary `0b`/`0B`**; C23
**digit separators** `'` (e.g. `1'000`, `0xDEAD'BEEF`) stripped before value
computation (gated). Suffixes: `u/U`, `l/L`, `ll/LL`, gnu `__int128` suffixes
nonstandard so via `(__int128)`; C23 `wb/WB` for `_BitInt` literals; combos in
any order, validated. Type selection follows the standard's rank tables per base
(octal/hex pick unsigned types when needed); `_BitInt` literal width is the
minimal width holding the value (§ 7.3).

**Floating constants**: decimal floats with `e` exponent; **hex-float**
`0x1.8p3` (mandatory mantissa-or-exponent rules, binary exponent required);
suffixes `f/F`, `l/L`, and C23 `_Decimal*` suffixes `df/dd/dl` (gated; decimal
FP is optional — `__STDC_NO_DEC_FP__`-style gating; keywords/types are parsed +
typechecked now, arithmetic *evaluation* deferred post-M9 per
`13-resolutions.md` §5). gnu `i`/`j` imaginary suffixes under gnu.

**Character constants**: `'x'`, `L'x'` (`wchar_t`), `u'x'` (`char16_t`),
`U'x'` (`char32_t`), C23 **`u8'x'`** (`char8_t`/`unsigned char`). Multi-char
constants `'ab'` are implementation-defined (we define a deterministic value and
warn). Escapes: simple (`\n\t\\\'\"\a\b\f\r\v\?\0`), octal `\ooo`, hex `\xhh...`
(arbitrary length, range-checked), and UCNs. Phase 5 evaluates these to values.

**String literals**: `""`, `L""`, `u8""` (C11), `u""`, `U""`. Phase 6
concatenates adjacent literals; mixing incompatible prefixes is a constraint
violation except the specified compatible combinations. We retain both the raw
spelling (for `#`) and the decoded code-unit array (for sema/codegen).

Each numeric/char literal carries a parsed value + computed type after phase 7a,
recorded on the AST literal node. Out-of-range, malformed escapes, empty char
constants, etc. are precise diagnostics with carets on the offending span.

### 5.4 Punctuators

All C punctuators including `...`, `->`, `<<=`, `>>=`, digraphs (§ 4.2), and the
phase-4-only significance of `#`/`##`. Maximal munch with the standard's one
documented exception handling (e.g. `a+++++b`). C23 `[[`/`]]` are recognized as
two `[`/`]` punctuators by the lexer and assembled by the parser (§ 6.6).

### 5.5 Lexer API sketch

```c
typedef struct {
    cm_pptok_kind kind;
    cm_srcrange   range;
    bool          at_bol, has_leading_space;
    cm_strid      spelling;   // interned lexeme bytes
} cm_pptok;

typedef struct cm_lexer cm_lexer;
cm_lexer *cm_lex_create(cm_ctx *, const cm_langopts *, cm_srcmgr *, cm_fileid);
cm_pptok  cm_lex_next(cm_lexer *);            // one pp-token
void      cm_lex_set_header_mode(cm_lexer *, bool); // for #include operand
```

---

## 6. Parser

A **recursive-descent** parser for declarations and statements, with a **Pratt
(precedence-climbing) expression parser** for the 16-ish C precedence levels.
Input is the post-phase-7a token stream; output is the AST (§ 9). Parsing and
sema are interleaved (§ 2).

### 6.1 Token conversion (phase 7a) and the token type

```c
typedef enum : uint16_t { /* one per keyword + punctuator + literal class */
    CM_TOK_EOF, CM_TOK_IDENT, CM_TOK_TYPEDEF_NAME, // resolved via symtab, see 6.2
    CM_TOK_INT_LIT, CM_TOK_FLOAT_LIT, CM_TOK_CHAR_LIT, CM_TOK_STRING_LIT,
    CM_TOK_KW_INT, CM_TOK_KW_STRUCT, /* ... */ CM_TOK_LPAREN, CM_TOK_ARROW, /*...*/
} cm_tokkind;

typedef struct {
    cm_tokkind  kind;
    cm_range    range;            // cm_loc-based (03 §3.1); converted at token creation
    union {
        cm_strid    ident;        // identifiers / typedef-names
        cm_literal  lit;          // decoded value + type for literals
    };
    // macro-expansion provenance is reachable from range's cm_loc via 03's
    // cm_srcmgr_macro_step (03 §3.2); the side-table is keyed by that cm_loc.
} cm_token;
```

### 6.2 The typedef-name problem (no lexer feedback)

`(A)*b` is a cast or a multiplication depending on whether `A` names a type.
Rather than feed type info back into the lexer (fragile across macro
boundaries), the parser **looks up identifiers in the symbol table on demand**.
When the parser needs to decide "is the next token a type-specifier", it queries
`cm_sema_is_typedef_name(scope, id)`. The symbol table is updated by sema as
declarations are parsed, so ordering is correct. C23's `typeof(expr)` further
blurs this; we resolve with bounded lookahead + the symbol table and, where the
grammar is genuinely ambiguous, apply the standard's disambiguation rules
(declaration-preferred in statement context per 6.8 "ambiguity" rules analog).

### 6.3 Declarations & the full declarator grammar

C's declarator grammar is the hard part. We parse:

```
declaration        := declaration-specifiers init-declarator-list? ';'
                    |  static_assert-declaration
                    |  attribute-declaration            (C23: [[...]] ;)
declaration-specifiers := (storage-class | type-specifier | type-qualifier
                          | function-specifier | alignment-specifier
                          | attribute-specifier)+        // order-independent set
init-declarator    := declarator ('=' initializer)?
declarator         := pointer? direct-declarator
pointer            := ('*' type-qualifier-list? attr?)*
direct-declarator  := (identifier | '(' declarator ')')
                      ( '[' array-decl ']'              // incl. VLA, static, qualifiers
                      | '(' parameter-type-list ')'     // incl. K&R identifier-list
                      )*
```

Key points:
- **Specifier accumulation**: declaration-specifiers form a *multiset*; we
  collect them, then resolve to a single canonical type with constraint checks
  (e.g. `long long int` ok, `long short` error, exactly-one base type,
  signed/unsigned only on integers). This avoids combinatorial grammar rules.
- **Abstract declarators** (for casts, `sizeof`, params, `_Generic`) share the
  same routine with an "identifier optional" flag.
- **Function declarators**: prototype form and (gated, pre-C23 only really)
  K&R identifier-list form with following parameter declarations; C23 redefines
  `()` to mean `(void)`.
- **Arrays**: constant length, `[]` incomplete, `[*]` (VLA of unspecified size
  in prototypes), `[static N]`, `[const N]` qualifiers in function params, and
  general **VLA** `[expr]` (gated by `langopts.vla`). VLA size expressions are
  evaluated at runtime; sema records the size expr on the type (§ 7.4).
- **Nesting** like `int (*(*f)(void))[3]` is handled naturally by the recursion;
  we build the type "inside-out" as the recursion unwinds (the classic
  declarator-to-type algorithm), so the parser returns a *declarator chain* that
  sema folds against the base specifier type.

### 6.4 Initializers — designated, nested, compound literals

```
initializer        := assignment-expr | '{' initializer-list ','? '}'
initializer-list   := designation? initializer (',' designation? initializer)*
designation        := designator+ '='
designator         := '[' constant-expr ']'            // array, C99
                    | '[' constant-expr '...' constant-expr ']'  // gnu range
                    | '.' identifier                   // member, C99
```

- Designated initializers (array and member, nested, mixed with positional) are
  parsed into a designator-annotated list; sema (§ 8.7) performs the bracketed
  "current object" walk to place each value and to diagnose overlap/overrun.
- **Compound literals** `(type){ init-list }` are parsed as a primary
  expression; their storage duration (automatic in block scope, static at file
  scope) and (C23) optional `constexpr`/`thread_local`-adjacent rules handled in
  sema.
- Empty `{}` initializer (gnu pre-C23, standard in C23): zero-initialize.
- String-literal initialization of `char[]`/`wchar_t[]`/`char8_t[]` etc.
  special-cased.

### 6.5 `_Generic`

```
_Generic ( assignment-expr , generic-assoc (',' generic-assoc)* )
generic-assoc := type-name ':' assignment-expr | 'default' ':' assignment-expr
```

Parsed straightforwardly; sema (§ 8) selects the association whose type is
**compatible** with the controlling expression's type after lvalue conversion
(the controlling operand is *not* evaluated; exactly one match or `default`,
else constraint error). C23 relaxes some rules (e.g. allowing the controlling
expression to have qualified/atomic type handling); gated.

### 6.6 Attributes — both `[[...]]` and `__attribute__`

Two syntaxes, unified into one internal attribute list:

```
// GNU (any std, gnu mode):
__attribute__ (( attr (',' attr)* ))   attr := name ( '(' arglist ')' )?
// C23 standard:
[[ attr (',' attr)* ]]                 attr := (prefix '::')? name ( '(' tokens ')' )?
```

- The parser collects attributes wherever the grammar permits (on declarations,
  declarators, types, statements (C23 `[[fallthrough]]` etc.), labels). It does
  **not** interpret unknown attributes' argument tokens deeply — it balances
  brackets and stores the token slice for the attribute handler.
- An **attribute registry** maps `(namespace, name)` → handler + applicability +
  whether known. Standard `[[nodiscard]]`, `[[maybe_unused]]`, `[[deprecated]]`,
  `[[fallthrough]]`, `[[noreturn]]`, `[[unsequenced]]`/`[[reproducible]]` (C23),
  and GNU `aligned`, `packed`, `section`, `alias`, `visibility`, `weak`,
  `noinline`/`always_inline`, `constructor`/`destructor`, `cleanup`, `used`,
  `format`, `nonnull`, `returns_twice`, `naked`, `mode`, etc. `__declspec(...)`
  (ms mode) and MSVC SEH map into the same registry.
- `__has_attribute`/`__has_c_attribute` (§ 4.7) answer from this registry, so the
  registry is the single source of truth.
- Unknown attribute → ignored with `-Wattributes`-style warning (or error under
  pedantic-errors for `[[ ]]` with an unknown *standard* namespace, per C23).

### 6.7 Statements & GNU statement features

All C statements plus, gated by `langopts`:
- **statement expressions** `({ ... })` (value is last expression);
- **computed goto** `goto *expr;` and `&&label` label-address expressions;
- **`case 1 ... 5:`** ranges;
- **`asm`/`__asm__`** statements incl. the full extended-asm operand/clobber/
  goto syntax (`asm goto`), parsed into an `AST_AsmStmt` carrying template
  string, output/input operand lists with constraint strings, clobbers, and goto
  labels. (Constraint *semantics*/register allocation are 07; the frontend only
  validates syntactic well-formedness and records the operands/expressions.)
- **`__try`/`__except`/`__finally`** and `__leave` (ms mode, SEH);
- C23 attribute-bearing statements/labels.

Labels (incl. `__label__` gnu local labels) and `goto` are resolved in a
function-scoped label table (§ 8.1).

### 6.8 Expression parser (Pratt)

Precedence-climbing over: comma, assignment (right-assoc, all compound ops),
conditional `?:` (right-assoc), `||`, `&&`, `|`, `^`, `&`, equality, relational,
shift, additive, multiplicative, casts, unary (`! ~ + - * & ++ -- sizeof
_Alignof/alignof typeof`), postfix (`() [] . -> ++ --`, compound-literal),
primary (identifiers, literals, `(expr)`, `_Generic`, statement-expr,
generic-selection, `nullptr`). Cast-vs-paren-expr disambiguation uses § 6.2.
`sizeof`/`alignof`/`typeof` distinguish the `(type-name)` and `expr` forms by
trying the type-name parse with backtracking-free lookahead via § 6.2.

Each expression node is immediately typed by sema (§ 7,8) as the parser builds
it, so cast/usual-arithmetic-conversion decisions are available bottom-up.

### 6.9 Error recovery

Recursive descent with **panic-mode recovery** anchored on synchronizing tokens
(`;`, `}`, top-level declaration starts). The parser inserts "error" AST nodes
so sema can continue and surface *multiple* diagnostics per compile (lead axis).
We cap cascading errors and de-duplicate. Recovery is deterministic.

### 6.10 Parser API sketch

```c
typedef struct cm_parser cm_parser;
cm_parser *cm_parse_create(cm_ctx *, cm_pp *, cm_sema *, const cm_langopts *);
cm_ast_tu *cm_parse_translation_unit(cm_parser *);   // returns the AST root
```

---

## 7. Type system

The type system is the heart of sema's correctness. Types are **interned,
immutable, content-addressed** values in an arena (02), so type equality on the
canonical form is pointer equality and the representation is deterministic.

### 7.1 Type representation

```c
typedef enum : uint8_t {
    CM_TYPE_VOID, CM_TYPE_BOOL, CM_TYPE_CHAR, CM_TYPE_SCHAR, CM_TYPE_UCHAR,
    CM_TYPE_SHORT, CM_TYPE_USHORT, CM_TYPE_INT, CM_TYPE_UINT,
    CM_TYPE_LONG, CM_TYPE_ULONG, CM_TYPE_LLONG, CM_TYPE_ULLONG,
    CM_TYPE_INT128, CM_TYPE_UINT128,            // gnu, gated
    CM_TYPE_BITINT,                             // _BitInt(N): N in payload
    CM_TYPE_FLOAT, CM_TYPE_DOUBLE, CM_TYPE_LDOUBLE,
    CM_TYPE_DECIMAL32, CM_TYPE_DECIMAL64, CM_TYPE_DECIMAL128, // gated
    CM_TYPE_COMPLEX, CM_TYPE_IMAGINARY,         // wraps a real float type
    CM_TYPE_NULLPTR_T,                          // C23
    CM_TYPE_POINTER, CM_TYPE_ARRAY, CM_TYPE_VLA,
    CM_TYPE_FUNCTION, CM_TYPE_STRUCT, CM_TYPE_UNION, CM_TYPE_ENUM,
    CM_TYPE_ATOMIC,                             // _Atomic(T)
    CM_TYPE_TYPEDEF /* sugar node, points to canonical */,
} cm_type_kind;

typedef struct cm_type cm_type;
struct cm_type {
    cm_type_kind kind;
    uint8_t      quals;        // CM_QUAL_CONST|VOLATILE|RESTRICT|ATOMIC bits
    // payload union: element/pointee/return type, params, members, BitInt width,
    // array length (constant) or size-expr id (VLA), enum underlying type, etc.
    // Cached *abstract* layout filled by § 7.9 from the target descriptor.
    uint32_t     size;         // CM_SIZE_UNKNOWN for incomplete/VLA
    uint32_t     align;
};
```

Qualifiers are carried as a small bitset on the type node; `const int` and
`int` are distinct interned nodes. A separate **"canonical" pointer** strips
typedef sugar for compatibility/equality while the sugared node is retained for
diagnostics ("`size_t` (aka `unsigned long`)").

### 7.2 Integer types: rank, promotion, usual arithmetic conversions

We implement, exactly per the standard:
- **Integer conversion rank** ordering (`bool` < `char`/`signed char`/`unsigned
  char` < `short` < `int` < `long` < `long long` < `__int128`(gnu, ranked above
  `long long`)), with `_BitInt(N)` ranked by N relative to standard types per
  C23 rules, and enum ranks following their underlying type.
- **Integer promotions**: types of rank < `int` promote to `int` (or `unsigned
  int` if `int` cannot represent all values — e.g. a wide bit-field/`unsigned
  short` on some targets). Applied to operands of most operators and to varargs.
- **Usual arithmetic conversions**: the full lattice — same type → done; else if
  either is a floating type pick the higher (incl. complex handling, `_Decimal*`
  ordering); else apply integer promotions, then sign/rank rules (equal rank
  signed/unsigned → unsigned; higher-rank unsigned wins; else higher-rank signed
  if it can represent the unsigned type else the corresponding unsigned). C23
  added `_BitInt` and `nullptr_t` cases handled explicitly.

These are pure functions `cm_type_promote(t)` and
`cm_type_uac(a, b)` returning the common type plus the conversions to insert.

### 7.3 `_BitInt(N)` (C23)

- `N >= 1` for unsigned, `N >= 2` for signed (sign bit), up to
  `BITINT_MAXWIDTH` (target-defined via 07). Diagnose out-of-range N.
- Has its own rank (between standard types by width), participates in UAC,
  promotions do **not** apply to `_BitInt` below `int` width (per C23 — they keep
  their type), and it has precise wrap semantics. Layout (size/align/padding
  bits) deferred to 07's ABI table (`_BitInt` ABI is target-specific).
- Constant evaluation uses an arbitrary-precision integer (§ 8.5) masked to N.

### 7.4 Arrays, VLAs

- Constant-length arrays: length is a constant expression evaluated by § 8.5.
- **VLAs**: length is a runtime expression; the type stores the *size-expression
  AST node id*. Sema enforces VLA constraints (no VLA with static/extern
  linkage, no VLA struct members, no `jump into scope` past a VLA decl, sizeof
  on a VLA is evaluated at runtime, etc.). Whether `goto`/`switch` jumps cross a
  VLA boundary is a flow constraint (§ 8.8). VLA gated by `langopts.vla`.

### 7.5 struct/union/enum & bit-fields

- struct/union types carry an ordered member list (name, type, optional
  bit-field width, attributes). Anonymous structs/unions (C11) and members are
  flattened for name lookup. Flexible array member (C99) is recognized and
  constrained (last member, incomplete array).
- **Bit-fields**: width is a constant expression; allowed declared types are
  `int`/`unsigned int`/`_Bool`/(impl-defined: other integer + `_BitInt`). A
  zero-width unnamed bit-field forces alignment to the next unit. The *actual bit
  allocation/packing/straddling* rules are **ABI-defined in 07**; the frontend
  records width + declared type and asks 07 to compute offsets. `#pragma pack`
  and `aligned`/`packed` attributes are recorded here and consumed by 07.
- **enum**: enumerators are `int`-typed pre-C23 unless they don't fit; C23 allows
  a **fixed underlying type** `enum E : T { ... }` and well-defined value typing.
  `-fshort-enums` (ABI) chooses the smallest type; recorded for 07.

### 7.6 Atomics & qualifiers

- Qualifiers `const`, `volatile`, `restrict`, and `_Atomic` (as qualifier and as
  `_Atomic(T)` specifier form). `restrict` applies only to pointers; sema checks.
- `_Atomic(T)` may differ in size/align from `T` (target/ABI; 07). `volatile`
  semantics (every access is observable) are *preserved as an access tag* into
  CMIR (05) and never optimized away regardless of `-O` (this is one of the few
  non-flag-gated guarantees).

### 7.7 Pointers, functions, nullptr

- Function types: return type + ordered parameter types + variadic flag +
  "prototype vs unprototyped (K&R)" flag. C23 removes unprototyped functions
  (empty `()` = `(void)`); pre-C23 keeps them, with the attendant default
  argument promotions and compatibility rules.
- `nullptr_t` (C23): its own type; `nullptr` is its only value; conversions to
  pointer and `bool` defined; sema handles `_Generic`/UAC special cases.

### 7.8 Type compatibility & composite types

- **Compatibility** is a structural relation (same type after sugar stripping;
  arrays compatible if element types compatible and both/either length known
  with equal constant lengths; functions compatible per prototype rules;
  qualified types must match qualifiers; cross-TU tag compatibility by tag+
  members). Enum compatible with its underlying integer type per rules.
- **Composite type** construction (e.g. combining a `[]` decl with a `[10]`
  decl across redeclarations, or merging prototype/non-prototype) is implemented
  as `cm_type_composite(a, b)` returning the composite or null if incompatible.
  Used at redeclaration merges, `?:` with pointer operands, etc.
- C23 tightened that struct/union/enum types with the **same tag and content**
  in different TUs are the *same* type, and added tag-compatibility nuances; the
  relation function is `std`-gated where they differ.

### 7.9 Target/ABI interface (sizes deferred to 07)

The full target descriptor **`cm_target_desc` is owned by 07-backend.md** (§7.1):
it carries the backend's `cm_arch`/`cm_os`/`cm_objfmt`/`cm_data_model`/`cm_cc_desc`,
instruction tables, and the call-ABI hook `classify_aggregate`. The frontend does
**not** redeclare it. Instead the frontend consumes a **narrower, read-only
sub-view**, `cm_target_layout`, projected out of 07's `cm_target_desc` — exactly
the fields the frontend needs for type sizing and record layout:

```c
// View into 07's cm_target_desc (07 §7.1). Frontend-facing, read-only.
typedef struct cm_target_layout {
    uint16_t size_of[CM_TYPE__BUILTIN_COUNT];  // bytes
    uint16_t align_of[CM_TYPE__BUILTIN_COUNT];
    uint8_t  char_bit;            // 8 on our targets
    bool     char_is_signed;
    cm_type_kind size_t_kind, ptrdiff_t_kind, wchar_kind, wint_kind;
    uint16_t bitint_maxwidth;
    uint8_t  pointer_size, pointer_align;
    uint8_t  biggest_alignment;
    cm_endianness endianness;
    // Frontend record-layout hook: compute aggregate layout & bit-field packing.
    // This is the *record-layout* hook (sizes/offsets/padding of struct/union
    // members), DISTINCT from 07's call-ABI hook `classify_aggregate` (07 §7.4),
    // which answers how an aggregate is *passed/returned* in registers/stack.
    // Both consult the same ABI; layout_record drives sizeof/offsetof/member
    // access, classify_aggregate drives call lowering in the backend.
    void (*layout_record)(const struct cm_target_layout*, cm_type *record);
} cm_target_layout;
```

Where this doc earlier refers to "the `cm_target_desc`" the frontend reads, it
means this `cm_target_layout` sub-view of 07's descriptor. The frontend **never
hardcodes** `sizeof(long)`; it reads this table. This keeps x86-64 (SysV) and
arm64 (AAPCS) co-equal (`DECISIONS.md` "Targets"). Aggregate layout, bit-field
straddling, `_BitInt`/`_Atomic` ABI sizes, `long double` format, and `__int128`
alignment are all computed by callbacks 07 supplies. `<stdint.h>`/`<limits.h>`
typedef choices flow from these.

---

## 8. Sema (semantic analysis)

Sema runs interleaved with parsing. It owns scopes/linkage, types every
expression, checks every **Constraint** clause of the standard, evaluates
constant expressions, checks initializers, and performs intra-procedural flow
analysis. Every diagnostic references the violated standard clause id where
applicable (lead-axis: traceable, gcc/clang-compatible messages).

### 8.1 Scopes, name spaces, linkage

- **Scopes**: file, block, function-prototype, and function (label) scope. A
  lexical scope stack of hash maps (02 containers; deterministic, no
  hash-ordered iteration affects output).
- **Four name spaces**: (1) labels, (2) tags (struct/union/enum), (3) struct/
  union members (per type), (4) ordinary identifiers (incl. typedef names,
  enum constants, objects, functions). Lookups are name-space-aware.
- **Linkage**: external / internal / none, computed from storage class +
  scope + prior declarations. `extern`, `static`, `inline`/`__inline`,
  C99 inline semantics vs gnu89 inline (gated by `__GNUC_STDC_INLINE__`/`std`),
  `_Thread_local`/`thread_local`. Tentative definitions and the
  one-definition merging across the TU handled here; the final emitted symbols
  and their visibility go to 05/07.
- Redeclaration merging uses composite types (§ 7.8) and diagnoses conflicts.

### 8.2 lvalues, rvalues, value categories

Each expression node records its **value category** (lvalue / non-lvalue
"rvalue" / function designator) and whether it is a **bit-field** lvalue,
**register**, or **modifiable lvalue**. Lvalue-to-rvalue conversion, array-to-
pointer decay, and function-to-pointer decay are inserted as explicit conversion
nodes by sema (so 05-cmir.md sees them explicitly and need not re-derive them).

### 8.3 Constraint checking (mapped to the standard)

Every "Constraints" paragraph becomes a checked rule with a stable diagnostic
id, e.g.:
- operand type rules for each operator (e.g. `%` requires integers; `+` pointer
  rules; `[]` one pointer one integer; assignment compatibility incl. the
  qualified-pointer and `void*` rules; comparison rules; `?:` operand rules);
- function call arity/argument compatibility (with prototype) and default
  promotions (without);
- duplicate `case`/`default`, `case` outside `switch`, `break`/`continue`
  outside loop/switch, `goto` to undefined label;
- storage-class/qualifier legality, multiple incompatible specifiers;
- `static_assert` (`_Static_assert`) controlling constant must be nonzero, with
  the (C23 optional) message;
- `restrict`/`_Atomic`/`_Noreturn` placement; FAM rules; etc.

Each yields a precise caret + (often) a fix-it (03). Constraint violations are
**errors** (the standard requires a diagnostic; we make them errors unless a
flag downgrades a specific one, matching gcc/clang `-W...=error` knobs).

### 8.4 Implicit conversions & sequencing

Sema inserts conversion nodes for: integer promotions/UAC (§ 7.2), assignment
conversions, argument conversions, return conversions, conditional-operator
result type, and pointer conversions. It records **signed-overflow-relevant**
and **strict-aliasing-relevant** sites as tags (§ 8.9) for the optimizer, never
acting on them. Sequencing/`-Wsequence-point`-style analysis (unsequenced
modification of the same object) is computed on the expression tree.

### 8.5 Constant-expression evaluator

A single evaluator core, used in (at least) four contexts with different
*allowed-form* masks:
1. `#if` (§ 4.7) — integer only, `intmax_t` width, no objects.
2. **Integer constant expressions** — array bounds, bit-field widths, enum
   values, `case` labels, `_Alignas`, `static_assert`, `_BitInt` literal width.
3. **Arithmetic / address constant expressions** — static-storage initializers
   (allow `&obj`, `(T*)integer`, string-literal addresses, offsetof-like forms).
4. **C23 `constexpr`** — see § 8.6.

The core uses an **arbitrary-precision integer** (`cm_apint`, width-tracked, for
`_BitInt`/`__int128`/`intmax`) and a target-faithful **float** evaluator
(`cm_apfloat`, IEEE-754 with correct rounding; honors the active
`FP_CONTRACT`/rounding-mode pragmas for what is permitted at translation time;
softfloat-style so results are bit-identical across hosts — determinism). It
folds, detects overflow (reporting it where it makes a non-constant or, in a
required ICE context, an error), and produces a typed constant value or a
"not a constant expression (reason)" diagnostic pointing at the offending
subexpression.

### 8.6 C23 `constexpr`

- `constexpr` object declarations must have a constant initializer; the object's
  value is usable in constant expressions. We evaluate the initializer with the
  full evaluator and store the folded value on the symbol.
- Constraints: `constexpr` requires a complete, non-VLA, non-atomic, suitably
  qualified type; pointer `constexpr` must be a null/address constant; nested
  aggregate `constexpr` initializers fully foldable; no narrowing that changes
  value (C23 forbids `constexpr` initializers that lose information). All these
  are constraint checks with dedicated diagnostics.

### 8.7 Initializer semantics

Implements the **current-object** algorithm for braced initialization:
- maintains a cursor over the (possibly nested) object being initialized;
- designators (`[i]`, `.m`, gnu `[lo ... hi]`) reposition the cursor;
- positional initializers advance it; nested braces open/close subobject
  contexts; missing initializers zero-initialize (static) or value/zero-init
  per storage;
- diagnoses excess initializers, incompatible element types, overlap, and
  (C23/gnu) partial overrides;
- string-literal-to-array, scalar-in-braces, and `{}` empty-init cases handled;
- compound-literal storage duration and constness assigned.
The result is a normalized, fully-positional initializer tree handed to 05 (so
the lowering stage does not re-run designator resolution).

### 8.8 Flow analysis (uninitialized / fallthrough / unreachable / return)

Intra-procedural, on a per-function CFG sketch built over the AST (a light CFG;
the *real* CFG is in 05/CMIR — we do not duplicate optimization-grade analysis):
- **Uninitialized use** (`-Wuninitialized`/`-Wmaybe-uninitialized`): definite-
  assignment-style dataflow flags reads of locals with no preceding store on
  some/all paths.
- **`switch` fallthrough** (`-Wimplicit-fallthrough`): warn on fallthrough not
  marked `[[fallthrough]]`/`__attribute__((fallthrough))`.
- **Unreachable code** (`-Wunreachable-code`): basic reachability.
- **Missing return** (`-Wreturn-type`): non-void function reaching the closing
  `}`; `_Noreturn`/`[[noreturn]]` functions that *do* return.
- **VLA / jump constraints**: `goto`/`switch` into the scope of a VLA or a
  variably-modified type is a constraint error (§ 7.4).
These are warnings by default (errors under the relevant `-Werror=` knob) and
their analysis is deterministic and independent of optimization level.

### 8.9 Strict-aliasing model as a *tagged assumption*

Per `DECISIONS.md` § "UB / optimization policy", strict aliasing is **not**
assumed by the frontend. Sema computes, for each memory access, its **effective
type / TBAA class** (the lvalue's type, with the `char`/`unsigned char`/
`std::byte`-analog escape, union access rules, and `may_alias` attribute) and
attaches it as a **tag** on the access node. The frontend itself makes **no
optimization** based on it. Whether the optimizer is *allowed* to exploit the
tag is decided by `-fstrict-aliasing`/`-fno-strict-aliasing` in 06-optimizer.md,
defaulting per `-O` level (off at `-O0`/`-O1`, on at `-Ofast`). Same pattern for
signed-overflow tags (`-fwrapv`/`-fstrict-overflow`) and pointer-provenance.
The frontend's job is only to **record the facts faithfully**.

### 8.10 Sema public API sketch

```c
typedef struct cm_sema cm_sema;
cm_sema *cm_sema_create(cm_ctx *, const cm_langopts *, const cm_target_layout *,
                        cm_diag_engine *);

// Queries used by the parser:
bool      cm_sema_is_typedef_name(cm_sema *, cm_scope *, cm_strid);
cm_scope *cm_sema_push_scope(cm_sema *, cm_scope_kind);
void      cm_sema_pop_scope(cm_sema *);

// Type/expr building (parser calls these as it builds nodes):
cm_expr  *cm_sema_build_binop(cm_sema *, cm_tokkind op, cm_expr *l, cm_expr *r);
cm_expr  *cm_sema_build_call (cm_sema *, cm_expr *fn, cm_expr **args, uint32_t n);
cm_decl  *cm_sema_act_on_declarator(cm_sema *, cm_declspec *, cm_declarator *);
bool      cm_sema_eval_iconst(cm_sema *, cm_expr *, cm_apint *out);

void      cm_sema_finish_tu(cm_sema *, cm_ast_tu *);  // final TU-level checks
```

---

## 9. The AST as the contract to 05-cmir.md

The AST is the **sole output** of the frontend and the **sole input** to CMIR
lowering. Its properties (a contract 05-cmir.md relies on):

1. **Fully typed**: every expression node has a non-null canonical `cm_type` and
   a value category. All implicit conversions, decays, and promotions are
   **explicit** conversion nodes — lowering never re-derives them.
2. **Constraint-clean**: if `cm_parse_translation_unit` returns "ok" (no errors),
   the AST satisfies all checked constraints. Lowering may *assert* this.
   (Error recovery may produce a non-ok AST containing `error` nodes; lowering is
   skipped in that case.)
3. **Initializers normalized**: positional, designators resolved (§ 8.7).
4. **Constants folded where required**: ICE contexts carry computed values;
   `constexpr` symbols carry folded values.
5. **Tags attached**: TBAA/effective-type, signed-overflow, volatile/atomic
   access, alignment, and attribute-derived facts are present on the relevant
   nodes for the optimizer to *optionally* consume (§ 8.9).
6. **Provenance**: every node carries a `cm_srcrange` and (if macro-derived) an
   expansion id, so 05/06/07 diagnostics and debug info (DWARF in 07) can map
   back to source.
7. **Deterministic & arena-owned**: the whole AST lives in arenas (02); node ids
   are assigned in source order; no pointers leak into hashed iteration order.

Sketch of node families (not exhaustive):

```c
typedef enum : uint16_t {
    CM_AST_TU,
    // decls:
    CM_AST_VAR_DECL, CM_AST_FUNC_DECL, CM_AST_PARAM_DECL, CM_AST_TYPEDEF_DECL,
    CM_AST_RECORD_DECL, CM_AST_FIELD_DECL, CM_AST_ENUM_DECL, CM_AST_ENUMERATOR,
    CM_AST_STATIC_ASSERT,
    // stmts:
    CM_AST_COMPOUND, CM_AST_IF, CM_AST_SWITCH, CM_AST_CASE, CM_AST_DEFAULT,
    CM_AST_WHILE, CM_AST_DO, CM_AST_FOR, CM_AST_GOTO, CM_AST_INDIRECT_GOTO,
    CM_AST_LABEL, CM_AST_RETURN, CM_AST_BREAK, CM_AST_CONTINUE, CM_AST_EXPR_STMT,
    CM_AST_ASM_STMT, CM_AST_DECL_STMT, CM_AST_SEH_TRY,
    // exprs:
    CM_AST_INT_LIT, CM_AST_FLOAT_LIT, CM_AST_STRING_LIT, CM_AST_CHAR_LIT,
    CM_AST_DECLREF, CM_AST_MEMBER, CM_AST_ARRAY_SUB, CM_AST_CALL,
    CM_AST_UNARY, CM_AST_BINARY, CM_AST_ASSIGN, CM_AST_COND, CM_AST_COMMA,
    CM_AST_CAST, CM_AST_IMPLICIT_CONV, CM_AST_SIZEOF, CM_AST_ALIGNOF,
    CM_AST_COMPOUND_LIT, CM_AST_GENERIC, CM_AST_STMT_EXPR, CM_AST_INIT_LIST,
    CM_AST_NULLPTR, CM_AST_ERROR,
} cm_ast_kind;
```

The textual/JSON AST dump format is shared with 03-diagnostics.md tooling and is
itself deterministic (a node printer ordered by node id).

---

## 10. Determinism, memory, and verification

- **Memory**: all frontend data (tokens kept for diagnostics, types, AST,
  macro bodies, interned strings) is arena-allocated via 02; the frontend frees
  nothing mid-TU and drops whole arenas at TU end. No global mutable state.
- **Determinism** (`DECISIONS.md` contract): interned-string ids are assigned in
  first-encounter (source) order; all map iterations that produce output are
  sorted by a stable key; `__DATE__`/`__TIME__`/`__TIMESTAMP__` honor
  `SOURCE_DATE_EPOCH`; float folding uses a softfloat core for host-independent
  results; no addresses or timestamps appear in any dump.
- **Verifier at the boundary** (lead axis): before handing the AST to 05, a
  `cm_ast_verify()` pass asserts the invariants of § 9 (every expr typed, every
  implicit conversion explicit, initializers normalized, no dangling decl refs,
  no `error` nodes). A malformed AST is a hard internal error, never silently
  lowered. This is the frontend's analog of the IR verifier in 05/06.

---

## 11. Failure modes

| Failure | Detection | Behavior |
|---|---|---|
| Invalid UTF-8 / bad encoding | phase 1 | diagnostic; continue with replacement where safe |
| Unterminated comment/string/char | lexer | error, recover at newline/EOF |
| Bad `##` paste (not one token) | phase 4 | constraint error, drop paste |
| Macro recursion / huge expansion | hide sets + caps | bounded; fatal on cap with stack |
| `#include` not found / cycle / too deep | phase 4 | fatal with include stack |
| Typedef/expression ambiguity | parser+symtab | standard disambiguation; diagnostic if truly invalid |
| Constraint violation | sema | error (downgradable per `-W` knob); AST marked non-ok |
| Non-constant in ICE context | const-eval | error pointing at offending subexpr |
| VLA where forbidden / bad jump | sema flow | error |
| Unknown attribute/pragma | registry | warn (error for unknown std `[[ ]]` under pedantic) |
| Feature used outside `-std` | langopts gate | warn, or error under `-pedantic-errors` |
| Internal invariant broken | `cm_ast_verify` | hard internal error (bug), never lowered |

All user-facing failures route through 03-diagnostics.md (caret, fix-it, macro
stack, JSON). The frontend distinguishes **fatal** (stop TU), **error**
(continue parsing for more diagnostics, suppress lowering), and **warning**.

---

## 12. Testing approach (frontend-specific)

Aligns with 11-build-and-test.md; component-specific suites:

- **Preprocessor golden tests**: input → `-E` output and `-dM` output compared
  byte-for-byte; cover macro corner cases (recursive, `#`/`##`, `__VA_OPT__`,
  placemarkers, hide-set pathologies), conditional inclusion order-of-`defined`,
  `#embed`, `#pragma`/`_Pragma`, include search, predefined macros per `-std`/
  target. Determinism test: identical output across two hosts + with
  `SOURCE_DATE_EPOCH`.
- **Lexer fuzzing**: feed random bytes; assert no crash, bounded output,
  deterministic tokenization; differential vs a reference where feasible.
- **Parser/sema conformance**: a large C89→C23 acceptance/rejection corpus; each
  rejection test pins the expected diagnostic id + caret span (so message
  regressions are caught). Adapt public conformance suites (e.g. the
  c-testsuite, gcc/clang torture *frontend-relevant* subsets) — readable as we
  may adapt GPL code (`DECISIONS.md` license note).
- **Type-system unit tests**: rank/promotion/UAC/compatibility/composite as pure
  function tables checked against the standard.
- **Const-eval tests**: ICE folding incl. `_BitInt`/`__int128`, hex-float,
  overflow detection, `constexpr` acceptance/rejection; cross-host float
  bit-identity.
- **AST/JSON dump golden tests** + the `cm_ast_verify` invariant as a runtime
  assertion enabled in all test builds.
- **Differential** against gcc/clang `-fsyntax-only` on a header/library corpus
  (accept/reject agreement; message format compatibility checks).
- **Dialect matrix**: every gated feature tested in both its accepting and
  rejecting `-std`/`-f` configuration to prove the gate works (§ 3.2).

---

## 13. Open questions

> **RESOLVED.** Every item below is adjudicated with a binding ruling in [`13-resolutions.md`](13-resolutions.md). The text is retained for rationale/traceability; where an item says "needs a decision / confirm / needs owner," read it as **decided in `13`** — consult that doc for the ruling.

1. **Advertised `__GNUC__` compatibility level.** System and library headers
   gate on `__GNUC__`/`__GNUC_MINOR__`. We must pick a version to claim. This
   trades off "headers take a good path" vs "headers assume features we lack."
   `DECISIONS.md` mandates GNU-extension support to build Linux but does not fix
   a version. Needs a decision (and possibly per-feature `__has_*` reliance).
2. **Decimal floating-point (`_Decimal32/64/128`) depth.** `DECISIONS.md` lists
   C23 features but not decimal FP explicitly. Full DFP (IEEE-754 decimal,
   `<stdfloat>`-ish) is large. Proposal: parse/typecheck the keywords, gate
   actual support behind a `__STDC_NO_DEC_FP__`-style flag initially. Confirm.
3. **Source input charset policy.** We assume UTF-8 source. `-finput-charset=`
   and EBCDIC-ish exotica are out of scope initially; confirm UTF-8-only is
   acceptable for the Linux-first slice.
4. **`#assert`/`#unassert` and other obscure GNU preprocessor features.** Rarely
   used; propose "recognize and ignore/warn" rather than implement, unless the
   kernel/glibc headers need them. Confirm scope.
5. **Multi-character constant value & plain-`char` signedness defaults** are
   implementation-defined; their concrete values are *target* decisions that
   live with 07's ABI table. Flagged so 07 and the frontend agree on one source
   of truth (07's `cm_target_desc`, §7.1, read here via the `cm_target_layout`
   sub-view).
6. **K&R (non-prototype) function support breadth.** C23 removes it; real-world
   pre-C23 code (and some kernel-adjacent code) still uses it. We support it
   under pre-C23 `-std`; confirm we need not support it under `gnu23`.
7. **Tension check**: `DECISIONS.md` says CMIR has "no C++ exception edges," but
   `__attribute__((cleanup))` and `setjmp`/`longjmp` need DWARF EH "as needed."
   The frontend must therefore mark `cleanup`-bearing scopes and `setjmp` calls
   so 05/07 can emit the limited EH. Noted here so 05-cmir.md exposes the needed
   AST→IR hook; not a contradiction, but a cross-doc dependency to confirm.
```
