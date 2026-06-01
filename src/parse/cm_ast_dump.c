// cm_ast_dump.c — deterministic textual AST dumper (docs/03 §7, docs/04 §9).
//
// The dump is a node printer ordered by structural traversal (which is node-id
// order, since ids are assigned in source order, docs/04 §9.7). Every byte goes
// through cm_textout/cm_bytesink — no host printf — so the result is byte-stable
// (docs/02 §7). No pointers, addresses, or timestamps ever appear; identity is
// the node's stable id. Map/set iteration into output never happens (the only
// "sets" here are the per-node kid arrays, which are already in deterministic
// declared order).
#include "cm_ast_dump.h"

#include "cm_textout.h"

// ---------------------------------------------------------------------------
// Small helpers.
// ---------------------------------------------------------------------------
static void put_strid(cm_bytes *out, const cm_interner *in, cm_strid id) {
    if (id == CM_STRID_NONE) { cm_text_puts(out, "(anon)"); return; }
    size_t len = 0;
    const char *s = cm_intern_str(in, id, &len);
    if (s == nullptr) { cm_text_puts(out, "(?)"); return; }
    cm_text_write(out, s, len);
}

static void put_indent(cm_bytes *out, unsigned depth) {
    for (unsigned i = 0; i < depth; i++) cm_text_puts(out, "  ");
}

static void put_quals(cm_bytes *out, uint8_t q) {
    if (q & CM_QUAL_CONST)    cm_text_puts(out, " const");
    if (q & CM_QUAL_VOLATILE) cm_text_puts(out, " volatile");
    if (q & CM_QUAL_RESTRICT) cm_text_puts(out, " restrict");
    if (q & CM_QUAL_ATOMIC)   cm_text_puts(out, " _Atomic");
}

// ---------------------------------------------------------------------------
// Compact one-line type rendering. Recursion is bounded by the parsed type
// shape; a cycle (which the M2 type model never builds for these arms) is
// guarded by a depth cap so the dumper can never loop. Expression children of
// types (array lengths, bitint widths held elsewhere) are NOT expanded here —
// the dump shows the type *shape*, deterministically.
// ---------------------------------------------------------------------------
static void put_type(cm_bytes *out, const cm_interner *in, const cm_type *t,
                     unsigned depth) {
    if (t == nullptr) { cm_text_puts(out, "<pending>"); return; }
    if (depth > 64) { cm_text_puts(out, "..."); return; }

    switch (t->kind) {
        case CM_TYPE_POINTER:
            cm_text_puts(out, "ptr");
            put_quals(out, t->quals);
            cm_text_puts(out, " to ");
            put_type(out, in, t->u.ptr.pointee, depth + 1);
            return;
        case CM_TYPE_ATOMIC:
            cm_text_puts(out, "_Atomic(");
            put_type(out, in, t->u.ptr.pointee, depth + 1);
            cm_text_putc(out, ')');
            return;
        case CM_TYPE_COMPLEX:
            cm_text_puts(out, "_Complex ");
            put_type(out, in, t->u.ptr.pointee, depth + 1);
            return;
        case CM_TYPE_IMAGINARY:
            cm_text_puts(out, "_Imaginary ");
            put_type(out, in, t->u.ptr.pointee, depth + 1);
            return;
        case CM_TYPE_ARRAY:
            cm_text_puts(out, "array");
            if (t->u.array.is_static) cm_text_puts(out, " static");
            put_quals(out, t->u.array.quals);
            cm_text_puts(out, t->u.array.length ? "[N]" : "[]");
            cm_text_puts(out, " of ");
            put_type(out, in, t->u.array.elem, depth + 1);
            return;
        case CM_TYPE_VLA:
            cm_text_puts(out, t->u.vla.is_star ? "vla[*]" : "vla[expr]");
            cm_text_puts(out, " of ");
            put_type(out, in, t->u.vla.elem, depth + 1);
            return;
        case CM_TYPE_FUNCTION:
            cm_text_puts(out, "func(");
            for (uint32_t i = 0; i < t->u.func.param_count; i++) {
                if (i) cm_text_puts(out, ", ");
                put_type(out, in, t->u.func.params[i].type, depth + 1);
            }
            if (t->u.func.variadic) {
                cm_text_puts(out, t->u.func.param_count ? ", ..." : "...");
            }
            if (t->u.func.unprototyped) cm_text_puts(out, "(unproto)");
            cm_text_puts(out, ") returning ");
            put_type(out, in, t->u.func.ret, depth + 1);
            return;
        case CM_TYPE_STRUCT:
        case CM_TYPE_UNION:
            cm_text_puts(out, t->kind == CM_TYPE_UNION ? "union " : "struct ");
            put_strid(out, in, t->u.record.tag);
            if (!t->u.record.is_complete) cm_text_puts(out, " (incomplete)");
            return;
        case CM_TYPE_ENUM:
            cm_text_puts(out, "enum ");
            put_strid(out, in, t->u.enum_.tag);
            return;
        case CM_TYPE_BITINT:
            cm_text_puts(out, t->u.bitint.is_signed ? "_BitInt(" : "unsigned _BitInt(");
            cm_text_u64(out, t->u.bitint.width);
            cm_text_putc(out, ')');
            return;
        case CM_TYPE_TYPEDEF:
            cm_text_puts(out, "typedef-name ");
            put_strid(out, in, t->u.typedef_.name);
            return;
        case CM_TYPE_TYPEOF:
            cm_text_puts(out, t->u.typeof_.unqual ? "typeof_unqual(...)" : "typeof(...)");
            return;
        default:
            // Builtin scalar / void / nullptr_t / none.
            cm_text_puts(out, cm_type_kind_name(t->kind));
            put_quals(out, t->quals);
            return;
    }
}

// ---------------------------------------------------------------------------
// Per-kind one-line attribute payload (the `u` union). Children are NOT printed
// here (they recurse below); only leaf scalars and resolved names go on the
// header line so the structure stays one node per line.
// ---------------------------------------------------------------------------
static void put_decl_flags(cm_bytes *out, uint32_t f) {
    if (f & CM_DECLF_TYPEDEF)      cm_text_puts(out, " typedef");
    if (f & CM_DECLF_EXTERN)       cm_text_puts(out, " extern");
    if (f & CM_DECLF_STATIC)       cm_text_puts(out, " static");
    if (f & CM_DECLF_AUTO)         cm_text_puts(out, " auto");
    if (f & CM_DECLF_REGISTER)     cm_text_puts(out, " register");
    if (f & CM_DECLF_THREAD_LOCAL) cm_text_puts(out, " thread_local");
    if (f & CM_DECLF_INLINE)       cm_text_puts(out, " inline");
    if (f & CM_DECLF_NORETURN)     cm_text_puts(out, " _Noreturn");
    if (f & CM_DECLF_CONSTEXPR)    cm_text_puts(out, " constexpr");
}

static void put_node_attrs(cm_bytes *out, const cm_interner *in,
                           const cm_ast_node *n) {
    switch (n->kind) {
        case CM_AST_VAR_DECL:
        case CM_AST_FUNC_DECL:
        case CM_AST_PARAM_DECL:
        case CM_AST_TYPEDEF_DECL:
        case CM_AST_FIELD_DECL:
            cm_text_puts(out, " name=");
            put_strid(out, in, n->u.decl.name);
            put_decl_flags(out, n->u.decl.flags);
            if (n->u.decl.align_bytes) {
                cm_text_puts(out, " align=");
                cm_text_u64(out, n->u.decl.align_bytes);
            }
            cm_text_puts(out, " type=");
            put_type(out, in, n->u.decl.decl_type, 0);
            break;

        case CM_AST_RECORD_DECL:
        case CM_AST_ENUM_DECL:
            cm_text_puts(out, n->u.tag.su_kind == CM_TYPE_UNION ? " union tag=" :
                              n->u.tag.su_kind == CM_TYPE_ENUM  ? " enum tag="  :
                                                                  " struct tag=");
            put_strid(out, in, n->u.tag.tag);
            break;

        case CM_AST_ENUMERATOR:
        case CM_AST_DECLREF:
        case CM_AST_GOTO:
        case CM_AST_LABEL:
        case CM_AST_LABEL_ADDR:
            cm_text_puts(out, " name=");
            put_strid(out, in, n->u.declref.name);
            break;

        case CM_AST_MEMBER:
            cm_text_puts(out, n->u.member.arrow ? " -> " : " . ");
            put_strid(out, in, n->u.member.member);
            break;

        case CM_AST_UNARY:
            cm_text_puts(out, n->u.unary.is_postfix ? " postfix op=" : " op=");
            cm_text_puts(out, cm_tokkind_name(n->u.unary.op));
            break;

        case CM_AST_BINARY:
        case CM_AST_ASSIGN:
            cm_text_puts(out, " op=");
            cm_text_puts(out, cm_tokkind_name(n->u.binop.op));
            break;

        case CM_AST_INT_LIT:
        case CM_AST_FLOAT_LIT:
        case CM_AST_CHAR_LIT:
        case CM_AST_STRING_LIT:
            cm_text_puts(out, " raw=");
            put_strid(out, in, n->u.lit.raw);
            break;

        case CM_AST_BOOL_LIT:
            cm_text_puts(out, n->u.bool_value ? " true" : " false");
            break;

        case CM_AST_CASE:
        case CM_AST_DESIGNATOR_INDEX:
            if (n->u.case_.is_range) cm_text_puts(out, " range");
            break;

        case CM_AST_ASM_STMT:
            if (n->u.asm_.is_volatile) cm_text_puts(out, " volatile");
            if (n->u.asm_.is_goto)     cm_text_puts(out, " goto");
            if (n->u.asm_.is_inline)   cm_text_puts(out, " inline");
            break;

        case CM_AST_ATTR:
            cm_text_puts(out, " ");
            if (n->u.attr.ns != CM_STRID_NONE) {
                put_strid(out, in, n->u.attr.ns);
                cm_text_puts(out, "::");
            }
            put_strid(out, in, n->u.attr.name);
            if (n->u.attr.args_raw != CM_STRID_NONE) {
                cm_text_puts(out, "(");
                put_strid(out, in, n->u.attr.args_raw);
                cm_text_puts(out, ")");
            }
            break;

        case CM_AST_TYPE_EXPR:
        case CM_AST_CAST:
        case CM_AST_SIZEOF:
        case CM_AST_ALIGNOF:
        case CM_AST_COMPOUND_LIT:
        case CM_AST_VA_ARG:
            if (n->type != nullptr) {
                cm_text_puts(out, " type=");
                put_type(out, in, n->type, 0);
            }
            break;

        default:
            break;
    }
}

// ---------------------------------------------------------------------------
// Recursive node printer. One node per line: `<indent><kind>#<id><attrs>`.
// Children follow, indented one level. Recursion is bounded by the tree shape;
// a defensive depth cap prevents a runaway on a malformed (cyclic) tree.
// ---------------------------------------------------------------------------
static void dump_node(cm_bytes *out, const cm_ast_node *n, const cm_interner *in,
                      unsigned depth, const cm_ast_dump_opts *opts) {
    put_indent(out, depth);
    if (n == nullptr) { cm_text_puts(out, "<null>\n"); return; }

    cm_text_puts(out, cm_ast_kind_name(n->kind));
    cm_text_putc(out, '#');
    cm_text_u64(out, n->id);

    put_node_attrs(out, in, n);

    if (opts != nullptr && opts->show_locs) {
        cm_text_puts(out, " @");
        cm_text_u64(out, n->range.begin.raw);
        cm_text_putc(out, ':');
        cm_text_u64(out, n->range.end.raw);
    }
    cm_text_putc(out, '\n');

    if (depth > 4096) return;   // defensive: never loop on a malformed tree

    // Struct/union members and enum enumerators live in the node's cm_type
    // (NOT in `kids`), so expand them here in declared order so the dump reflects
    // the full parsed shape deterministically. Member bit-widths / enumerator
    // values are AST exprs and recurse as children of their member line.
    if ((n->kind == CM_AST_RECORD_DECL || n->kind == CM_AST_FIELD_DECL) &&
        n->type != nullptr &&
        (n->type->kind == CM_TYPE_STRUCT || n->type->kind == CM_TYPE_UNION) &&
        n->type->u.record.is_complete) {
        const cm_type *rt = n->type;
        for (uint32_t i = 0; i < rt->u.record.member_count; i++) {
            const cm_member *m = &rt->u.record.members[i];
            put_indent(out, depth + 1);
            cm_text_puts(out, "field-member");
            if (m->is_anonymous) cm_text_puts(out, " (anon)");
            else { cm_text_puts(out, " name="); put_strid(out, in, m->name); }
            cm_text_puts(out, " type=");
            put_type(out, in, m->type, 0);
            if (m->bitwidth) cm_text_puts(out, " bitfield");
            cm_text_putc(out, '\n');
            if (m->bitwidth) dump_node(out, m->bitwidth, in, depth + 2, opts);
        }
    } else if (n->kind == CM_AST_ENUM_DECL && n->type != nullptr &&
               n->type->kind == CM_TYPE_ENUM &&
               n->type->u.enum_.is_complete) {
        const cm_type *et = n->type;
        for (uint32_t i = 0; i < et->u.enum_.enumerator_count; i++) {
            const cm_enumerator *en = &et->u.enum_.enumerators[i];
            put_indent(out, depth + 1);
            cm_text_puts(out, "enumerator name=");
            put_strid(out, in, en->name);
            cm_text_putc(out, '\n');
            if (en->value) dump_node(out, en->value, in, depth + 2, opts);
        }
    }

    for (uint32_t i = 0; i < n->kid_count; i++) {
        dump_node(out, n->kids[i], in, depth + 1, opts);
    }
}

void cm_ast_dump(cm_bytes *out, const cm_ast_node *root, const cm_interner *in,
                 const char *std, const char *target,
                 const cm_ast_dump_opts *opts) {
    // Self-describing header line (docs/03 §7.1 rule 3).
    cm_text_puts(out, ";; cm-dump ast v1 std=");
    cm_text_puts(out, std ? std : "?");
    cm_text_puts(out, " target=");
    cm_text_puts(out, target ? target : "?");
    cm_text_putc(out, '\n');

    if (root == nullptr) { cm_text_puts(out, "<empty>\n"); return; }
    dump_node(out, root, in, 0, opts);
}
