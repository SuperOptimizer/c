// cm_ast.h — the AST node model (docs/04 §9).
//
// Arena-owned nodes with stable monotonic uint32 ids (assigned in source/
// construction order, docs/04 §9.7), every node carrying a cm_srcrange (a
// cm_range in cm_loc terms) and a `type` pointer that is PENDING (null) at parse
// time and filled by sema (M3). Children are a compact arena-allocated array
// (NOT a hashmap, docs/04 §9.7) so iteration is deterministic.
//
// docs/04 §9 describes the FINAL post-M3 invariants (fully typed, conversions
// explicit, initializers normalized). M2 produces a "typed-BUT-NOT-YET-SEMA'd"
// AST: kinds and structure are correct; `type` may be null; no IMPLICIT_CONV
// nodes are synthesized yet. Parse correctly; defer meaning.
#ifndef CM_PARSE_CM_AST_H
#define CM_PARSE_CM_AST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_arena.h"
#include "cm_interner.h"
#include "cm_loc.h"
#include "cm_token.h"     // cm_literal, cm_tokkind (operator carrier)
#include "cm_type.h"      // cm_type

// ---------------------------------------------------------------------------
// AST node kinds (docs/04 §9). uint16_t. Superset of the §9 sketch with the GNU
// nodes M2 must parse. Ordering is stable; new kinds append before __COUNT.
// ---------------------------------------------------------------------------
typedef enum : uint16_t {
    CM_AST_NONE = 0,

    CM_AST_TU,                 // translation unit (root)

    // --- declarations ---
    CM_AST_VAR_DECL,
    CM_AST_FUNC_DECL,          // function declaration (with or without body)
    CM_AST_PARAM_DECL,
    CM_AST_TYPEDEF_DECL,
    CM_AST_RECORD_DECL,        // struct/union definition
    CM_AST_FIELD_DECL,
    CM_AST_ENUM_DECL,
    CM_AST_ENUMERATOR,
    CM_AST_STATIC_ASSERT,
    CM_AST_EMPTY_DECL,         // stray ';' / attribute-declaration (C23 [[..]];)
    CM_AST_ASM_DECL,           // top-level asm("...")

    // --- statements ---
    CM_AST_COMPOUND,
    CM_AST_IF,
    CM_AST_SWITCH,
    CM_AST_CASE,               // case expr: (and gnu case lo ... hi:)
    CM_AST_DEFAULT,
    CM_AST_WHILE,
    CM_AST_DO,
    CM_AST_FOR,
    CM_AST_GOTO,
    CM_AST_INDIRECT_GOTO,      // goto *expr; (gnu computed goto)
    CM_AST_LABEL,
    CM_AST_RETURN,
    CM_AST_BREAK,
    CM_AST_CONTINUE,
    CM_AST_EXPR_STMT,
    CM_AST_DECL_STMT,          // a declaration appearing as a statement
    CM_AST_ASM_STMT,           // extended asm (operands/clobbers/goto labels)
    CM_AST_SEH_TRY,            // __try/__except/__finally (ms)
    CM_AST_SEH_LEAVE,          // __leave (ms)
    CM_AST_NULL_STMT,          // ';'

    // --- expressions ---
    CM_AST_INT_LIT,
    CM_AST_FLOAT_LIT,
    CM_AST_STRING_LIT,
    CM_AST_CHAR_LIT,
    CM_AST_NULLPTR,            // nullptr (C23)
    CM_AST_BOOL_LIT,           // true / false (C23)
    CM_AST_DECLREF,            // identifier reference (unresolved at M2)
    CM_AST_MEMBER,             // a.b  /  a->b
    CM_AST_ARRAY_SUB,          // a[b]
    CM_AST_CALL,               // f(args...)
    CM_AST_UNARY,              // prefix/postfix unary (op in `tok_op`)
    CM_AST_BINARY,             // binary op (op in `tok_op`)
    CM_AST_ASSIGN,             // = and compound assignment (op in `tok_op`)
    CM_AST_COND,               // a ? b : c   (and gnu a ?: c)
    CM_AST_COMMA,              // a, b
    CM_AST_CAST,               // (type)expr
    CM_AST_IMPLICIT_CONV,      // synthesized by sema (M3); never by M2 parser
    CM_AST_SIZEOF,             // sizeof expr / sizeof(type)
    CM_AST_ALIGNOF,            // _Alignof/alignof(type)
    CM_AST_OFFSETOF,           // __builtin_offsetof(T, designator): kid 0 is the
                               // member-designator chain rooted at a TYPE_EXPR
    CM_AST_COMPOUND_LIT,       // (type){ init-list }
    CM_AST_GENERIC,            // _Generic(ctrl, assocs...)
    CM_AST_GENERIC_ASSOC,      // type-name : expr  /  default : expr
    CM_AST_STMT_EXPR,          // ({ ... }) gnu statement-expression
    CM_AST_INIT_LIST,          // { ... } braced initializer
    CM_AST_DESIGNATED_INIT,    // designation '=' initializer (one entry)
    CM_AST_DESIGNATOR_FIELD,   // .name
    CM_AST_DESIGNATOR_INDEX,   // [expr]  (and gnu [lo ... hi])
    CM_AST_LABEL_ADDR,         // &&label (gnu)
    CM_AST_VA_ARG,             // __builtin_va_arg(ap, type)
    CM_AST_TYPE_EXPR,          // a bare type-name used as a child (e.g. in _Generic,
                               // sizeof(type), va_arg) — carries `type`, no value

    // --- attributes ---
    CM_AST_ATTR_LIST,          // a unified attribute list
    CM_AST_ATTR,               // one attribute: (namespace?) name (args tokens)

    CM_AST_ERROR,              // error-recovery placeholder (docs/04 §6.9)

    CM_AST__COUNT,
} cm_ast_kind;

// Storage-class / function-specifier flags accumulated on a declaration
// (docs/04 §6.3). A bitset because they form an order-independent multiset.
enum {
    CM_DECLF_TYPEDEF      = 1u << 0,
    CM_DECLF_EXTERN       = 1u << 1,
    CM_DECLF_STATIC       = 1u << 2,
    CM_DECLF_AUTO         = 1u << 3,
    CM_DECLF_REGISTER     = 1u << 4,
    CM_DECLF_THREAD_LOCAL = 1u << 5,
    CM_DECLF_INLINE       = 1u << 6,
    CM_DECLF_NORETURN     = 1u << 7,
    CM_DECLF_CONSTEXPR    = 1u << 8,   // C23
};

// GNU extended inline asm payload (cm_ast.h). One template string plus three
// operand vectors (outputs, inputs, clobbers) and, for `asm goto`, a list of
// target label names. Output/input operands each carry a constraint string, an
// optional symbolic [name], and (for outputs/inputs) an expression. Arena-owned;
// referenced from CM_AST_ASM_STMT / CM_AST_ASM_DECL via u.asm_.data.
typedef struct cm_asm_operand {
    const char  *constraint;   // arena C string, e.g. "=r", "0", "r", "m"
    cm_strid     symname;      // [name] symbolic operand name, or CM_STRID_NONE
    cm_ast_node *expr;         // the C expression (lvalue for outputs)
} cm_asm_operand;

typedef struct cm_asm_data {
    const char     *templ;       // the assembly template string (arena, NUL-term)
    cm_asm_operand *outputs; uint32_t noutputs;
    cm_asm_operand *inputs;  uint32_t ninputs;
    const char    **clobbers; uint32_t nclobbers;   // arena strings, lowercased
    cm_strid       *labels;   uint32_t nlabels;      // asm-goto target label names
} cm_asm_data;

// ---------------------------------------------------------------------------
// The node (docs/04 §9). Compact: a kind, id, range, pending type, a generic
// child array, plus a small per-kind payload union for leaf data that is NOT a
// child node (literal values, operator token, names, flags). Child *nodes* live
// in `kids`; scalar attributes live in `u`.
// ---------------------------------------------------------------------------
struct cm_ast_node {
    cm_ast_kind  kind;
    uint32_t     id;          // stable, monotonic, source-order (docs/04 §9.7)
    cm_range     range;       // every node carries a span (docs/04 §9.6)
    cm_type     *type;        // PENDING (null) at M2; filled by sema (M3)

    cm_ast_node **kids;       // arena array of child pointers (deterministic order)
    uint32_t      kid_count;

    union {
        // literals
        cm_literal lit;              // INT/FLOAT/STRING/CHAR_LIT
        bool       bool_value;       // BOOL_LIT

        // names
        struct { cm_strid name; } declref;   // DECLREF / GOTO / LABEL target
        struct { cm_strid member; bool arrow; } member; // MEMBER (.x / ->x)

        // operators (token kind carries the specific operator)
        struct { cm_tokkind op; bool is_postfix; } unary;
        struct { cm_tokkind op; } binop;     // BINARY / ASSIGN

        // declaration payload
        struct {
            cm_strid name;           // declared name (CM_STRID_NONE if abstract)
            cm_type *decl_type;      // folded declarator type (best-effort M2)
            uint32_t flags;          // CM_DECLF_* storage/function specifiers
            uint32_t align_bytes;    // alignas value if folded, else 0
        } decl;

        // record/enum tag
        struct { cm_strid tag; cm_type_kind su_kind; } tag;

        // attribute leaf
        struct { cm_strid ns; cm_strid name; cm_strid args_raw; } attr;

        // case range (gnu): present iff `kids` carries lo (and hi for ranges).
        // `resolved` is set by sema once it has folded the label's integer
        // constant value(s) into lo_val/hi_val (== lo_val for a non-range case),
        // so the lowerer can build the switch table without re-evaluating.
        struct {
            bool    is_range;
            bool    resolved;
            int64_t lo_val;
            int64_t hi_val;
        } case_;

        // asm leaf: volatile/goto/inline qualifiers; structured operands in data.
        struct { bool is_volatile, is_goto, is_inline; cm_asm_data *data; } asm_;
    } u;
};

// ---------------------------------------------------------------------------
// The AST context (docs/04 §9.7): owns the arena, the node-id counter, the type
// context, and the interner reference. Single owner of monotonic ids => stable.
// ---------------------------------------------------------------------------
typedef struct cm_ast_ctx cm_ast_ctx;

// Create over `arena`. `in` is borrowed (string resolution for dumps). Allocates
// an internal cm_type_ctx sharing `arena`. Returns CM_ERR_INVALID_ARG on null.
[[nodiscard]] cm_status cm_ast_ctx_create(cm_ast_ctx **out, cm_arena *arena,
                                          cm_interner *in);

// The arena/type/interner reachable from the context (for the type constructors
// and child-array building done by the parser areas).
[[nodiscard]] cm_arena    *cm_ast_ctx_arena(cm_ast_ctx *ac);
[[nodiscard]] cm_type_ctx *cm_ast_ctx_types(cm_ast_ctx *ac);
[[nodiscard]] cm_interner *cm_ast_ctx_interner(cm_ast_ctx *ac);

// Allocate a node of `kind` with `range`, assigning the next monotonic id. The
// node's `type` is null (pending), `kids` empty. Never returns null (arena OOM
// aborts). This is the single id-assigning chokepoint => determinism.
[[nodiscard]] cm_ast_node *cm_ast_new(cm_ast_ctx *ac, cm_ast_kind kind,
                                      cm_range range);

// Attach a child array (copied into the arena) to `n`. Replaces any existing
// kids. `kids` may be null when `count` is 0.
void cm_ast_set_kids(cm_ast_ctx *ac, cm_ast_node *n,
                     cm_ast_node *const *kids, uint32_t count);

// Convenience: build a node and set its kids in one call.
[[nodiscard]] cm_ast_node *cm_ast_new_n(cm_ast_ctx *ac, cm_ast_kind kind,
                                        cm_range range,
                                        cm_ast_node *const *kids, uint32_t count);

// Make an error node spanning `range` (docs/04 §6.9). Used by recovery so sema
// can continue and the dump stays well-formed.
[[nodiscard]] cm_ast_node *cm_ast_error(cm_ast_ctx *ac, cm_range range);

// Number of nodes created so far (== next id). For verification/tests.
[[nodiscard]] uint32_t cm_ast_node_count(const cm_ast_ctx *ac);

// Stable ASCII name of a node kind (for --dump-ast). Static read-only data.
[[nodiscard]] const char *cm_ast_kind_name(cm_ast_kind k);

#endif // CM_PARSE_CM_AST_H
