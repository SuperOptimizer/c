// cm_lower.c — AST -> CMIR lowering implementation (docs/05; docs/12 M4 gate).
//
// See cm_lower.h for the contract. -O0, naive-but-correct: every param/local is
// an entry-block `alloca`; reads load, writes store. No UB weaponization at -O0
// (docs/13). Frontend cm_type -> CMIR cm_type via the target layout; signedness
// for div/rem/shr/icmp and integer casts via cm_type_int_is_signed. Diagnostics
// for out-of-slice constructs are clean `not yet lowered: X` hard errors; never a
// crash, never silent wrong code.

#include "cm_lower.h"

#include <stdio.h>
#include <string.h>

#include "cm_panic.h"
#include "cm_irbuilder.h"
#include "cm_source.h"   // cm_srcmgr_presumed: resolve a cm_loc for UBSan reports

// Local diag ids (codegen/lowering range). The diag engine treats diag_id as an
// opaque stable key; we only need distinct values within this TU.
enum {
    CM_DIAG_LOWER          = 7000,
    CM_DIAG_LOWER_WGROUP_NONE = 0,
};

// ===========================================================================
// Lowering context.
// ===========================================================================

// A name binding active in the current scope: a local/param object lives in an
// alloca slot. `slot` is the alloca pointer value; `obj_ty` is the CMIR type of
// the stored object (so loads/stores know their access type + alignment).
typedef struct {
    cm_strid       name;
    const cm_value *slot;     // CM_VAL_INST result of an alloca
    const cm_type *obj_ty;    // CMIR object type held in the slot
    uint32_t       align;
} cm_lower_binding;

typedef struct {
    cm_arena               *arena;
    cm_type_ctx            *types;
    cm_interner            *in;
    const cm_target_layout *target;
    cm_diag_engine         *diag;
    cm_module              *module;

    // Per-function builder + state.
    cm_func    *func;
    cm_builder *b;
    cm_block   *entry;        // entry block (where allocas accumulate)

    // Scoped name table (flat stack with scope marks). Bindings are appended on
    // declaration; a scope pop truncates back to its saved length.
    cm_lower_binding *binds;
    uint32_t          nbinds, cap_binds;

    // Loop targets for break/continue (M4: not yet exercised, but kept so the
    // loop lowering is structurally complete and break/continue are reachable).
    cm_block *break_target;
    cm_block *continue_target;

    // Monotone counter for generating UNIQUE block names. The lowerer emits the
    // same base label (e.g. "if.then") for every if/loop; without a unique suffix
    // two blocks would collide on one name and break the printer's name-keyed
    // round-trip (print->parse->print). Suffixing keeps every label unique while
    // remaining a single read_ident token (digits are valid name characters).
    uint32_t block_seq;

    // Named-label -> block map for goto/labeled-statement (C labels share one
    // function-wide namespace; labels may be forward-referenced, so a goto
    // get-or-creates the target block and the label binds the same block).
    struct { cm_strid name; cm_block *block; } *labels;
    uint32_t nlabels, cap_labels;

    // Address-taken labels for GNU computed goto. Populated by a pre-scan of the
    // function body; &&L lowers to that label's stable index, and `goto *e`
    // lowers to a switch over the index targeting each label's block.
    cm_strid *addr_labels;
    uint32_t  n_addr_labels, cap_addr_labels;

    bool had_error;

    // -fsanitize=undefined check bits (CM_SAN_* from cm_lower.h). 0 => no
    // instrumentation; the lowering is byte-identical to the pre-sanitizer path.
    uint32_t sanitize;

    // ASan global registry: the names of redzoned data globals + their logical
    // sizes, accumulated during pass 1a; flushed at module end into an
    // asan_global[] + a constructor calling __asan_register_globals.
    struct { const char *name; uint32_t size; } *asan_globals;
    uint32_t n_asan_globals, cap_asan_globals;

    // ASan per-function stack-redzone records: each is a (slot, objsize, rz) the
    // entry poisons and every `ret` unpoisons. Reset per function.
    struct { const cm_value *slot; uint32_t objsz; uint32_t rz; } *asan_stack;
    uint32_t n_asan_stack, cap_asan_stack;
} cm_lower_ctx;

// Create a uniquely-named block: "<base>.<seq>". The numeric suffix guarantees
// label uniqueness across nested/repeated control-flow constructs.
static cm_block *mk_block(cm_lower_ctx *c, const char *base) {
    char buf[64];
    uint32_t seq = c->block_seq++;
    size_t bl = 0;
    while (base[bl] && bl < sizeof buf - 12) { buf[bl] = base[bl]; bl++; }
    buf[bl++] = '.';
    // Append seq decimal.
    char tmp[12]; size_t tn = 0;
    if (seq == 0) tmp[tn++] = '0';
    while (seq) { tmp[tn++] = (char)('0' + seq % 10u); seq /= 10u; }
    while (tn) buf[bl++] = tmp[--tn];
    buf[bl] = '\0';
    return cm_block_create(c->func, buf);
}

// Get (or lazily create) the block bound to a named C label. Forward gotos
// create the block before the labeled statement is lowered; the label site then
// reuses the same block. The block name is "<label>.<seq>" to stay unique.
static cm_block *label_block(cm_lower_ctx *c, cm_strid name) {
    for (uint32_t i = 0; i < c->nlabels; i++)
        if (c->labels[i].name == name) return c->labels[i].block;
    if (c->nlabels == c->cap_labels) {
        uint32_t nc = c->cap_labels ? c->cap_labels * 2u : 8u;
        void *na = cm_arena_alloc(c->arena, (size_t)nc * sizeof *c->labels,
                                  alignof(cm_block *));
        if (c->nlabels)
            memcpy(na, c->labels, (size_t)c->nlabels * sizeof *c->labels);
        c->labels = na;
        c->cap_labels = nc;
    }
    cm_block *blk = mk_block(c, "label");
    c->labels[c->nlabels].name  = name;
    c->labels[c->nlabels].block = blk;
    c->nlabels++;
    return blk;
}

// Return the stable index of an address-taken label, registering it on first
// use. Indices are 0-based and used as the integer encoding of &&label.
static uint32_t addr_label_index(cm_lower_ctx *c, cm_strid name) {
    for (uint32_t i = 0; i < c->n_addr_labels; i++)
        if (c->addr_labels[i] == name) return i;
    if (c->n_addr_labels == c->cap_addr_labels) {
        uint32_t nc = c->cap_addr_labels ? c->cap_addr_labels * 2u : 8u;
        void *na = cm_arena_alloc(c->arena, (size_t)nc * sizeof *c->addr_labels,
                                  alignof(cm_strid));
        if (c->n_addr_labels)
            memcpy(na, c->addr_labels,
                   (size_t)c->n_addr_labels * sizeof *c->addr_labels);
        c->addr_labels = na;
        c->cap_addr_labels = nc;
    }
    c->addr_labels[c->n_addr_labels] = name;
    return c->n_addr_labels++;
}

// Pre-scan: walk the AST subtree collecting every &&label so the address-taken
// label set is complete before any &&L or `goto *e` is lowered (a `goto *e` may
// textually precede the &&L that names its destination).
static void scan_addr_labels(cm_lower_ctx *c, cm_ast_node *n) {
    if (!n) return;
    if (n->kind == CM_AST_LABEL_ADDR && n->u.declref.name != CM_STRID_NONE)
        (void)addr_label_index(c, n->u.declref.name);
    for (uint32_t i = 0; i < n->kid_count; i++)
        scan_addr_labels(c, n->kids[i]);
}

// Reorder f->blocks[] into reverse-postorder from entry (the canonical CMIR
// block-order invariant, docs/05 §3 / cm_ir.h). The lowerer naturally emits
// blocks in SOURCE order (e.g. for.inc before the if.then/if.end nested inside
// the loop body), which is NOT RPO; downstream consumers that assume layout==RPO
// — the naive backend liveness/regalloc and the verifier's idom — then break on
// loop-carried values. Canonicalizing here fixes all of them at the source and
// keeps the lowered IR deterministic (successors visited in terminator order).
static void reorder_blocks_rpo(cm_lower_ctx *c, cm_func *f) {
    uint32_t n = f->nblocks;
    if (n <= 1) return;
    cm_arena *a = c->arena;
    // Map block id -> index in f->blocks[].
    uint32_t maxid = 0;
    for (uint32_t i = 0; i < n; i++) if (f->blocks[i]->id > maxid) maxid = f->blocks[i]->id;
    uint32_t dim = maxid + 1u;
    uint32_t *idx_of = CM_ARENA_NEW_N(a, uint32_t, dim);
    for (uint32_t i = 0; i < dim; i++) idx_of[i] = UINT32_MAX;
    for (uint32_t i = 0; i < n; i++) idx_of[f->blocks[i]->id] = i;

    uint8_t  *state = CM_ARENA_NEW_N(a, uint8_t, n);   // 0=unseen,1=on-stack,2=done
    for (uint32_t i = 0; i < n; i++) state[i] = 0;
    uint32_t *post = CM_ARENA_NEW_N(a, uint32_t, n);   // postorder indices
    uint32_t  npost = 0;
    // Iterative DFS from entry (index 0), visiting successors in terminator order.
    uint32_t *stk = CM_ARENA_NEW_N(a, uint32_t, n);
    uint32_t *si  = CM_ARENA_NEW_N(a, uint32_t, n);    // successor cursor per frame
    uint32_t sp = 0;
    stk[sp] = 0; si[sp] = 0; state[0] = 1; sp++;
    while (sp > 0) {
        uint32_t bi = stk[sp - 1];
        cm_block *b = f->blocks[bi];
        cm_inst *t = b->last;
        // Build the successor list lazily by cursor.
        cm_block *succ = nullptr;
        uint32_t cur = si[sp - 1];
        // Count the terminator's own successors so asm-goto label targets can be
        // enumerated immediately after them.
        uint32_t nterm = 0;
        if (t) {
            if (t->op == CM_OP_BR) nterm = 1;
            else if (t->op == CM_OP_CONDBR) nterm = 2;
            else if (t->op == CM_OP_SWITCH) nterm = 1u + t->x.sw.ncases;
        }
        if (t) {
            if (t->op == CM_OP_BR) { if (cur == 0) succ = t->x.br.dest; }
            else if (t->op == CM_OP_CONDBR) {
                if (cur == 0) succ = t->x.condbr.t; else if (cur == 1) succ = t->x.condbr.f;
            } else if (t->op == CM_OP_SWITCH) {
                if (cur == 0) succ = t->x.sw.default_dest;
                else if (cur - 1 < t->x.sw.ncases) succ = t->x.sw.cases[cur - 1].dest;
            }
        }
        // GNU `asm goto`: any INLINE_ASM in this block adds its label blocks as
        // successors (they are reachable only via the asm's embedded branches and
        // would otherwise be pruned as unreachable). Enumerated after `nterm`.
        if (!succ && cur >= nterm) {
            uint32_t want = cur - nterm;
            uint32_t seen = 0;
            for (cm_inst *in = b->first; in && !succ; in = in->next) {
                if (in->op != CM_OP_INLINE_ASM || !in->x.asm_) continue;
                const cm_ir_asm *a2 = in->x.asm_;
                for (uint32_t li = 0; li < a2->nlabels; li++) {
                    if (seen == want) { succ = a2->labels[li]; break; }
                    seen++;
                }
            }
        }
        si[sp - 1]++;
        if (succ) {
            uint32_t syi = (succ->id < dim) ? idx_of[succ->id] : UINT32_MAX;
            if (syi != UINT32_MAX && state[syi] == 0) {
                state[syi] = 1; stk[sp] = syi; si[sp] = 0; sp++;
            }
        } else {
            state[bi] = 2; post[npost++] = bi; sp--;
        }
    }
    // RPO = reverse(postorder). Unreachable blocks (state != 2) are DROPPED:
    // at -O0 no DCE runs, so a block with no path from entry (e.g. the dead
    // tail after `for(;;){}`, or statements after a return) would otherwise
    // reach isel/regalloc still referencing values that have no definition on
    // any reaching path — the naive backend then encodes a mov of an unassigned
    // operand and faults. They are dead by construction, so removing them is
    // correct and keeps the lowered CFG well-formed for codegen.
    cm_block **nb = CM_ARENA_NEW_N(a, cm_block *, n);
    uint32_t w = 0;
    for (uint32_t i = 0; i < npost; i++) nb[w++] = f->blocks[post[npost - 1 - i]];
    for (uint32_t i = 0; i < w; i++) f->blocks[i] = nb[i];
    f->nblocks = w;
}

// ---------------------------------------------------------------------------
// Diagnostics.
// ---------------------------------------------------------------------------
static void lower_errf(cm_lower_ctx *c, cm_ast_node *at, const char *what) {
    c->had_error = true;
    if (!c->diag) return;
    cm_range r = at ? at->range : (cm_range){ 0 };
    // Compose "not yet lowered: <what>" into an arena buffer so the message is a
    // stable, owned view for the engine.
    const char *prefix = "not yet lowered: ";
    size_t pl = strlen(prefix), wl = what ? strlen(what) : 0;
    char *msg = cm_arena_alloc(c->arena, pl + wl + 1, 1);
    memcpy(msg, prefix, pl);
    if (wl) memcpy(msg + pl, what, wl);
    msg[pl + wl] = '\0';
    cm_strview m = { .ptr = msg, .len = pl + wl };
    cm_diag_builder db = cm_diag_engine_begin(c->diag, CM_SEV_ERROR,
                                              CM_DIAG_LOWER,
                                              CM_DIAG_LOWER_WGROUP_NONE, false,
                                              r.begin, m);
    cm_diag_span_primary(&db, r, CM_SV(""));
    (void)cm_diag_engine_emit(c->diag, &db);
}

// ---------------------------------------------------------------------------
// Name + value helpers.
// ---------------------------------------------------------------------------

// Resolve a cm_strid to a NUL-terminated arena copy (so the module's strdup gets
// a clean C string). Returns "" for CM_STRID_NONE.
static const char *cm_lower_strid(cm_lower_ctx *c, cm_strid id, size_t *len_out) {
    size_t l = 0;
    const char *s = (id != CM_STRID_NONE)
        ? cm_intern_str(c->in, id, &l) : nullptr;
    if (!s) { if (len_out) *len_out = 0; return ""; }
    char *copy = cm_arena_alloc(c->arena, l + 1, 1);
    memcpy(copy, s, l);
    copy[l] = '\0';
    if (len_out) *len_out = l;
    return copy;
}

// ---------------------------------------------------------------------------
// slice 3b — applied attributes. Scan a decl node's CM_AST_ATTR_LIST kid (the
// parser attaches the merged leading/specifier/declarator attribute list last)
// and extract the codegen-relevant ones: section("name"), weak, used,
// visibility(hidden/default/protected), noreturn, always_inline, noinline,
// cold, hot. The attr `name`/`args_raw` are interned strids; args_raw for
// section() is the raw token text inside the parens (a quoted string literal).
// ---------------------------------------------------------------------------
typedef struct {
    const char    *section;   // null if none
    bool           weak;
    bool           used;
    bool           noreturn;
    bool           always_inline, noinline, cold, hot;
    bool           have_vis;
    cm_visibility  vis;
} cm_applied_attrs;

// Strip surrounding quotes/whitespace from a section("...") argument; returns an
// arena copy of the inner name, or null when empty/absent.
static const char *attr_unquote(cm_lower_ctx *c, const char *raw) {
    if (!raw) return nullptr;
    while (*raw == ' ' || *raw == '\t') raw++;
    size_t n = strlen(raw);
    while (n && (raw[n-1] == ' ' || raw[n-1] == '\t')) n--;
    if (n >= 2 && raw[0] == '"' && raw[n-1] == '"') { raw++; n -= 2; }
    if (n == 0) return nullptr;
    char *s = cm_arena_alloc(c->arena, n + 1, 1);
    memcpy(s, raw, n); s[n] = '\0';
    return s;
}

static bool attr_name_is(cm_lower_ctx *c, cm_strid id, const char *want) {
    if (id == CM_STRID_NONE) return false;
    size_t l = 0;
    const char *s = cm_intern_str(c->in, id, &l);
    if (!s) return false;
    // Accept both the bare and __gnu__-style spellings (__section__ etc).
    size_t wl = strlen(want);
    if (l == wl && memcmp(s, want, wl) == 0) return true;
    if (l == wl + 4 && s[0]=='_'&&s[1]=='_'&&s[l-1]=='_'&&s[l-2]=='_' &&
        memcmp(s + 2, want, wl) == 0) return true;
    return false;
}

static cm_applied_attrs lower_collect_attrs(cm_lower_ctx *c, cm_ast_node *decl) {
    cm_applied_attrs a = (cm_applied_attrs){ 0 };
    if (!decl) return a;
    cm_ast_node *list = nullptr;
    for (uint32_t i = 0; i < decl->kid_count; i++)
        if (decl->kids[i] && decl->kids[i]->kind == CM_AST_ATTR_LIST)
            list = decl->kids[i];
    if (!list) return a;
    for (uint32_t i = 0; i < list->kid_count; i++) {
        cm_ast_node *at = list->kids[i];
        if (!at || at->kind != CM_AST_ATTR) continue;
        cm_strid nm = at->u.attr.name;
        const char *raw = (at->u.attr.args_raw != CM_STRID_NONE)
            ? cm_lower_strid(c, at->u.attr.args_raw, nullptr) : nullptr;
        if (attr_name_is(c, nm, "section"))           a.section = attr_unquote(c, raw);
        else if (attr_name_is(c, nm, "weak"))         a.weak = true;
        else if (attr_name_is(c, nm, "used"))         a.used = true;
        else if (attr_name_is(c, nm, "noreturn") ||
                 attr_name_is(c, nm, "_Noreturn"))    a.noreturn = true;
        else if (attr_name_is(c, nm, "always_inline")) a.always_inline = true;
        else if (attr_name_is(c, nm, "noinline"))     a.noinline = true;
        else if (attr_name_is(c, nm, "cold"))         a.cold = true;
        else if (attr_name_is(c, nm, "hot"))          a.hot = true;
        else if (attr_name_is(c, nm, "visibility")) {
            const char *v = attr_unquote(c, raw);
            a.have_vis = true;
            if (v && strcmp(v, "hidden") == 0)         a.vis = CM_VIS_HIDDEN;
            else if (v && strcmp(v, "protected") == 0) a.vis = CM_VIS_PROTECTED;
            else                                       a.vis = CM_VIS_DEFAULT;
        }
    }
    return a;
}

// A callee value referencing a function `f`: a CM_VAL_GLOBAL pointer carrying a
// cm_global stub named after the function (mirrors the IR text round-trip path).
static const cm_value *cm_func_ref(cm_lower_ctx *c, cm_func *f) {
    cm_global *stub = cm_arena_alloc(c->arena, sizeof *stub, alignof(cm_global));
    *stub = (cm_global){ .module = c->module, .name = f->name, .type = f->type,
                         .linkage = f->linkage };
    return cm_global_ref(c->module, stub);
}

static uint32_t fe_align_of(cm_lower_ctx *c, cm_fe_type *t);
static const cm_type *map_type(cm_lower_ctx *c, cm_fe_type *t, cm_ast_node *node);
static bool lower_eval_iconst(cm_lower_ctx *c, cm_ast_node *e, int64_t *out);

// Volatile access flag for a scalar load/store of the lvalue expression `e`
// (MMIO-critical: docs/04). A volatile-qualified object's accesses must carry
// CM_FLAG_VOLATILE so the optimizer (mem2reg/gvn/licm/dce) treats them as
// barriers and never elides/reorders/coalesces them. The qualifier may sit on
// the object's own type or be reached through a typedef, so query the merged
// qualifier set (cm_type_quals_of desugars typedefs and merges quals). An
// _Atomic-qualified object is likewise never speculated, so it implies the
// volatile barrier here as well. Returns CM_FLAG_VOLATILE or 0.
static uint32_t lower_access_volatile(cm_lower_ctx *c, cm_ast_node *e) {
    if (!e || !e->type) return 0u;
    uint8_t q = cm_type_quals_of(c->types, e->type);
    return (q & (CM_QUAL_VOLATILE | CM_QUAL_ATOMIC)) ? CM_FLAG_VOLATILE : 0u;
}

// Resolve a DECLREF name that is NOT a local binding to a module-level object:
// an already-emitted global, a defined/declared function, or (failing both) a
// synthesized external global declaration. Returns a CM_VAL_GLOBAL pointer to the
// object and, via out params, the CMIR object (element) type + alignment so the
// surrounding load/store accesses it correctly. Returns nullptr only on a hard
// internal error (never for "merely undeclared" — that becomes an extern decl).
static const cm_value *lower_global_ref(cm_lower_ctx *c, cm_ast_node *e,
                                        const cm_type **out_obj_ty,
                                        uint32_t *out_align) {
    size_t nl = 0;
    const char *nm = cm_lower_strid(c, e->u.declref.name, &nl);
    if (!nm) return nullptr;

    // A defined-or-declared function: its symbol address.
    for (cm_func *f = c->module->funcs; f; f = f->next) {
        if (f->name && strcmp(f->name, nm) == 0) {
            if (out_obj_ty) *out_obj_ty = f->type;   // function type
            if (out_align)  *out_align  = 1u;
            return cm_func_ref(c, f);
        }
    }
    // An already-emitted (or previously referenced) module global.
    for (cm_global *g = c->module->globals; g; g = g->next) {
        if (g->name && strcmp(g->name, nm) == 0) {
            if (out_obj_ty) *out_obj_ty = g->type;
            if (out_align)  *out_align  = g->align ? g->align : 1u;
            return cm_global_ref(c->module, g);
        }
    }
    // Undeclared at IR level: synthesize an external global of the ref's type.
    const cm_type *obj = e->type ? map_type(c, e->type, e) : nullptr;
    if (!obj) { lower_errf(c, e, "reference to non-local object"); return nullptr; }
    uint32_t al = e->type ? fe_align_of(c, e->type) : 1u;
    cm_global *g = cm_global_create(c->module, nm, obj, CM_LINK_EXTERNAL, false);
    if (!g) { lower_errf(c, e, "reference to non-local object"); return nullptr; }
    g->align = al;
    g->is_declaration = true;   // an undefined reference until a def appears
    if (out_obj_ty) *out_obj_ty = obj;
    if (out_align)  *out_align  = al;
    return cm_global_ref(c->module, g);
}

// Build a cm_apfloat for a host double constant in `fmt`. The value is a data
// constant (never fed to host printf), so a bit-faithful binary64 carrier with a
// coarse classification is sufficient and deterministic.
static cm_apfloat cm_apfloat_from_double(cm_lower_ctx *c, double d,
                                         cm_apfloat_format fmt) {
    (void)c;
    uint64_t bits;
    memcpy(&bits, &d, sizeof bits);
    bool neg = (bits >> 63) != 0;
    uint64_t exp = (bits >> 52) & 0x7ffu;
    uint64_t man = bits & 0xfffffffffffffu;
    cm_fp_class cls;
    if (exp == 0)          cls = man ? CM_FP_SUBNORMAL : CM_FP_ZERO;
    else if (exp == 0x7ff) cls = man ? CM_FP_NAN : CM_FP_INF;
    else                   cls = CM_FP_NORMAL;
    return (cm_apfloat){ .format = fmt, .is_neg = neg, .cls = cls,
                         .bits64 = bits };
}

// Forward decl: floating '%' is not valid C; report cleanly if it appears.
static const cm_value *cm_build_frem_unsupported(cm_lower_ctx *c, cm_ast_node *e);

// ---------------------------------------------------------------------------
// Scoped binding table.
// ---------------------------------------------------------------------------
// Record a source-level debug local on the current function's side table (-g).
// Only meaningful for objects living in an entry-block ALLOCA slot; module-level
// (global) bindings are skipped. The IR object type is taken from the alloca's
// element type at emit time. This never affects emitted IR/asm text.
static void dbg_local_push(cm_lower_ctx *c, cm_strid name, const cm_value *slot,
                           bool is_param) {
    cm_func *f = c->func;
    if (!f || !slot || slot->kind != CM_VAL_INST) return;
    if (!slot->u.inst || slot->u.inst->op != CM_OP_ALLOCA) return;
    size_t nlen = 0;
    const char *nm = cm_intern_str(c->in, name, &nlen);
    if (!nm) return;
    if (f->n_dbg_locals == f->cap_dbg_locals) {
        uint32_t ncap = f->cap_dbg_locals ? f->cap_dbg_locals * 2u : 8u;
        cm_dbg_local *nl = cm_arena_alloc(c->arena, (size_t)ncap * sizeof *nl,
                                          alignof(cm_dbg_local));
        if (f->n_dbg_locals) memcpy(nl, f->dbg_locals,
                                    (size_t)f->n_dbg_locals * sizeof *nl);
        f->dbg_locals = nl; f->cap_dbg_locals = ncap;
    }
    f->dbg_locals[f->n_dbg_locals++] = (cm_dbg_local){
        .name = cm_arena_strdup(c->arena, nm), .alloca = slot,
        .is_param = is_param, .loc = slot->loc };
}

static void binds_push(cm_lower_ctx *c, cm_strid name, const cm_value *slot,
                       const cm_type *obj_ty, uint32_t align) {
    if (c->nbinds == c->cap_binds) {
        uint32_t ncap = c->cap_binds ? c->cap_binds * 2u : 16u;
        cm_lower_binding *nb = cm_arena_alloc(c->arena,
                                              (size_t)ncap * sizeof *nb,
                                              alignof(cm_lower_binding));
        if (c->nbinds) memcpy(nb, c->binds, (size_t)c->nbinds * sizeof *nb);
        c->binds = nb;
        c->cap_binds = ncap;
    }
    c->binds[c->nbinds++] = (cm_lower_binding){ name, slot, obj_ty, align };
}

// Innermost-first lookup (a shadowing local wins over an outer one).
static const cm_lower_binding *binds_find(cm_lower_ctx *c, cm_strid name) {
    for (uint32_t i = c->nbinds; i-- > 0;) {
        if (c->binds[i].name == name) return &c->binds[i];
    }
    return nullptr;
}

// ===========================================================================
// Type mapping: frontend cm_type -> CMIR cm_type.
// ===========================================================================

// Object size of a frontend type in bytes (best-effort from the layout view).
// On-demand record layout (docs/04 §7.5). A complete struct/union that was
// reached only THROUGH A POINTER member is never laid out by sema's
// complete_record (that recursion deliberately stops at pointers to allow
// self-referential lists). When the lowerer later needs such a record's size
// (e.g. subscripting `p[i]` where p points to an anonymous struct), its
// d->size is still CM_SIZE_UNKNOWN. Lay it out here using the same standard-C
// rules complete_record uses, caching d->size / d->align so the result is
// stable and matches sema for any record sema DID lay out. Recursion into
// nested record/array-of-record members is guarded by the cached size, and —
// like sema — stops at pointer members (their pointee is laid out lazily only
// when it is itself dereferenced). Returns 0 if the record cannot be sized.
static uint32_t fe_size_of(cm_lower_ctx *c, cm_fe_type *t);
static uint32_t fe_align_of(cm_lower_ctx *c, cm_fe_type *t);

static uint32_t lower_align_up(uint32_t v, uint32_t a) {
    if (a <= 1) return v;
    return (v + (a - 1u)) & ~(a - 1u);
}

// Lay out a complete record whose size is still UNKNOWN. Idempotent (the cached
// size guards re-entry, which also breaks cycles via array/embedded members).
static void lower_layout_record(cm_lower_ctx *c, cm_fe_type *d) {
    if (!d || (d->kind != CM_TYPE_STRUCT && d->kind != CM_TYPE_UNION)) return;
    if (!d->u.record.is_complete) return;
    if (d->size != CM_SIZE_UNKNOWN) return;     // already laid out

    // Set a provisional size FIRST to break self-reference through an embedded
    // member cycle (ill-formed in C, but must not infinite-loop the lowerer).
    d->size = 0; d->align = 1;

    bool is_union = (d->kind == CM_TYPE_UNION);
    uint32_t offset = 0, max_size = 0, rec_align = 1;
    uint32_t bit_used = 0, unit_size = 0;   // bit-field packing cursor
    uint32_t n = d->u.record.member_count;
    for (uint32_t i = 0; i < n; i++) {
        cm_member *mem = &d->u.record.members[i];
        cm_fe_type *md = cm_type_canonical(c->types, mem->type);

        // Bit-field: mirror sema's little-endian packing so size/align (and the
        // member offset/bit_offset already filled by sema) stay consistent.
        if (mem->bit_width > 0 || (mem->bitwidth && !mem->name)) {
            uint32_t usz = fe_size_of(c, mem->type);
            uint32_t ual = fe_align_of(c, mem->type);
            if (usz == 0) usz = 4; if (ual == 0) ual = 1;
            uint32_t unit_bits = usz * 8u;
            uint32_t bw = mem->bit_width;
            if (ual > rec_align) rec_align = ual;
            if (is_union) { if (usz > max_size) max_size = usz; continue; }
            if (bw == 0) {
                if (bit_used > 0) { offset += unit_size; bit_used = 0; unit_size = 0; }
                offset = lower_align_up(offset, ual);
                continue;
            }
            bool fits = (unit_size == usz) && (bit_used + bw <= unit_bits);
            if (!fits) {
                if (bit_used > 0) offset += unit_size;
                offset = lower_align_up(offset, ual);
                bit_used = 0; unit_size = usz;
            }
            bit_used += bw;
            continue;
        }
        if (!is_union && bit_used > 0) { offset += unit_size; bit_used = 0; unit_size = 0; }

        // Flexible array member: contributes element alignment, zero size.
        bool is_flex = md && md->kind == CM_TYPE_ARRAY && !md->u.array.length;
        uint32_t msz, mal;
        if (is_flex) {
            msz = 0;
            mal = fe_align_of(c, md->u.array.elem);
        } else {
            msz = fe_size_of(c, mem->type);
            mal = fe_align_of(c, mem->type);
        }
        if (mal == 0) mal = 1;
        if (mal > rec_align) rec_align = mal;
        if (is_union) {
            if (msz > max_size) max_size = msz;
        } else {
            offset = lower_align_up(offset, mal);
            offset += msz;
        }
    }
    if (!is_union && bit_used > 0) offset += unit_size;
    uint32_t total = is_union ? max_size : offset;
    total = lower_align_up(total, rec_align);
    d->align = rec_align;
    d->size = total;       // set LAST: doubles as the "laid out" guard.
}

// Falls back to the cached t->size when set. Returns 0 if unknown.
static uint32_t fe_size_of(cm_lower_ctx *c, cm_fe_type *t) {
    cm_fe_type *d = cm_type_canonical(c->types, t);
    if (!d) return 0;
    if (d->kind == CM_TYPE_POINTER || d->kind == CM_TYPE_NULLPTR_T)
        return c->target->pointer_size;
    if (d->kind < CM_TYPE__BUILTIN_COUNT && c->target->size_of[d->kind])
        return c->target->size_of[d->kind];
    if (d->size == CM_SIZE_UNKNOWN &&
        (d->kind == CM_TYPE_STRUCT || d->kind == CM_TYPE_UNION))
        lower_layout_record(c, d);
    if (d->size != CM_SIZE_UNKNOWN) return d->size;
    return 0;
}

static uint32_t fe_align_of(cm_lower_ctx *c, cm_fe_type *t) {
    cm_fe_type *d = cm_type_canonical(c->types, t);
    if (!d) return 1;
    if (d->kind == CM_TYPE_POINTER || d->kind == CM_TYPE_NULLPTR_T)
        return c->target->pointer_align;
    if (d->kind < CM_TYPE__BUILTIN_COUNT && c->target->align_of[d->kind])
        return c->target->align_of[d->kind];
    if (!d->align && d->size == CM_SIZE_UNKNOWN &&
        (d->kind == CM_TYPE_STRUCT || d->kind == CM_TYPE_UNION))
        lower_layout_record(c, d);
    if (d->align) return d->align;
    return 1;
}

static bool fe_is_signed(cm_lower_ctx *c, cm_fe_type *t) {
    return cm_type_int_is_signed(c->types, c->target, t);
}

// Pick the CMIR floating kind for a frontend floating type, honoring the target's
// long-double format (x87-80 on x86, binary128 on arm64).
static cm_fpkind fp_kind_for(cm_lower_ctx *c, cm_fe_type *d) {
    switch (d->kind) {
        case CM_TYPE_FLOAT:  return CM_FP_F32;
        case CM_TYPE_DOUBLE: return CM_FP_F64;
        case CM_TYPE_LDOUBLE:
            return c->target->id == CM_TARGET_X86_64_LINUX ? CM_FP_F80
                                                           : CM_FP_F128;
        default:             return CM_FP_F64;
    }
}

// Map a frontend type to a CMIR type. Returns null (and diagnoses) for shapes
// outside the M4 slice. `node` is for diagnostics only.
static const cm_type *map_type(cm_lower_ctx *c, cm_fe_type *t, cm_ast_node *node) {
    cm_module *m = c->module;
    cm_fe_type *d = cm_type_canonical(c->types, t);
    if (!d) { lower_errf(c, node, "type (unresolved)"); return nullptr; }

    switch (d->kind) {
        case CM_TYPE_VOID:
            return cm_ty_void(m);
        case CM_TYPE_BOOL:
            return cm_ty_int(m, 1);
        case CM_TYPE_CHAR: case CM_TYPE_SCHAR: case CM_TYPE_UCHAR:
        case CM_TYPE_SHORT: case CM_TYPE_USHORT:
        case CM_TYPE_INT: case CM_TYPE_UINT:
        case CM_TYPE_LONG: case CM_TYPE_ULONG:
        case CM_TYPE_LLONG: case CM_TYPE_ULLONG:
        case CM_TYPE_INT128: case CM_TYPE_UINT128: {
            uint32_t sz = fe_size_of(c, d);
            if (!sz) { lower_errf(c, node, "integer type (unsized)"); return nullptr; }
            return cm_ty_int(m, sz * 8u);
        }
        case CM_TYPE_BITINT: {
            uint32_t w = d->u.bitint.width;
            if (!w) { lower_errf(c, node, "_BitInt(0)"); return nullptr; }
            return cm_ty_int(m, w);
        }
        case CM_TYPE_ENUM: {
            // Lower as the underlying integer (sema fixes the width); default int.
            uint32_t sz = fe_size_of(c, d);
            return cm_ty_int(m, (sz ? sz : 4u) * 8u);
        }
        case CM_TYPE_FLOAT: case CM_TYPE_DOUBLE: case CM_TYPE_LDOUBLE:
            return cm_ty_float(m, fp_kind_for(c, d));
        case CM_TYPE_POINTER: case CM_TYPE_NULLPTR_T:
            return cm_ty_ptr(m, 0);
        case CM_TYPE_ARRAY: {
            const cm_type *elt = map_type(c, d->u.array.elem, node);
            if (!elt) return nullptr;
            uint64_t n = 0;
            uint32_t esz = fe_size_of(c, d->u.array.elem);
            if (d->size != CM_SIZE_UNKNOWN && esz) {
                n = d->size / esz;
            } else if (d->u.array.length) {
                // The frontend array type's cached size can be UNKNOWN here for
                // an aggregate-element array (element size computed lazily). Fold
                // the (constant) length expression directly so the alloca slot
                // gets the correct count — a wrong count under-sizes the slot and
                // corrupts the frame. esz==0 only for an incomplete element,
                // which sema rejects before lowering.
                int64_t len = 0;
                if (lower_eval_iconst(c, d->u.array.length, &len) && len > 0)
                    n = (uint64_t)len;
            }
            return cm_ty_array(m, elt, n);
        }
        case CM_TYPE_FUNCTION: {
            const cm_type *ret = map_type(c, d->u.func.ret, node);
            if (!ret) return nullptr;
            uint32_t np = d->u.func.param_count;
            const cm_type **ps = np
                ? cm_arena_alloc(c->arena, (size_t)np * sizeof *ps,
                                 alignof(const cm_type *))
                : nullptr;
            for (uint32_t i = 0; i < np; i++) {
                const cm_type *pt = map_type(c, d->u.func.params[i].type, node);
                if (!pt) return nullptr;
                ps[i] = pt;
            }
            return cm_ty_func(m, ret, ps, np, d->u.func.variadic);
        }
        case CM_TYPE_STRUCT: case CM_TYPE_UNION: {
            // Map a frontend record to a CMIR struct. For a UNION (and for any
            // record we only need as an opaque blob with the right size/align at
            // -O0), we model the storage as a single i8 array of the record's
            // laid-out size: member access never indexes CMIR fields (it GEPs by
            // the frontend byte offset onto an i8 base, see lower_member), so the
            // exact CMIR field list is immaterial — only the total size/align of
            // the alloca slot matters, and an i8[size] gives the correct size.
            // Alignment is carried by the alloca instruction (fe_align_of), so
            // i8 element alignment is fine.
            uint32_t sz = fe_size_of(c, d);
            if (sz == 0 && d->kind == CM_TYPE_STRUCT && d->u.record.is_complete
                && d->u.record.member_count == 0)
                sz = 1;                          // gnu empty struct: 1 byte
            if (sz == 0) {
                lower_errf(c, node, "aggregate (struct/union) type");
                return nullptr;
            }
            return cm_ty_array(m, cm_ty_int(m, 8), sz);
        }
        default:
            lower_errf(c, node, "type");
            return nullptr;
    }
}

// ===========================================================================
// Constant helpers.
// ===========================================================================
static const cm_value *const_int_node(cm_lower_ctx *c, cm_ast_node *n,
                                      const cm_type *iN) {
    // sema decoded the integer value into n->u.lit.v.u64 (form != FLOAT).
    return cm_const_int_u64(c->module, iN, n->u.lit.v.u64);
}

// Build an integer zero of CMIR type iN (for boolean-result widening etc.).
static const cm_value *const_zero(cm_lower_ctx *c, const cm_type *iN) {
    return cm_const_int_u64(c->module, iN, 0);
}

static cm_ast_node *kid(cm_ast_node *n, uint32_t i);

// ---------------------------------------------------------------------------
// Integer constant-expression evaluation (for switch case labels). Sema has
// already verified these are integer constant expressions; this is a faithful
// re-evaluation over the typed AST so the lowerer is self-contained (it does
// not retain the sema symbol table). Returns false if the form is one we do
// not evaluate (the caller then reports a clean `not yet lowered`). All math is
// done in 64-bit two's-complement, which is exact for every C int constant that
// fits the controlling type of a switch (<= 64 bits).
static bool lower_eval_iconst(cm_lower_ctx *c, cm_ast_node *e, int64_t *out);

// Resolve an enum-constant by name within an enum type: fold the enumerators in
// declaration order, applying the implicit +1 progression, and return the value
// bound to `name`. Returns false if the name is not found or a value expr fails
// to fold.
static bool lower_eval_enum_const(cm_lower_ctx *c, cm_fe_type *enum_ty,
                                  cm_strid name, int64_t *out) {
    cm_fe_type *d = cm_type_canonical(c->types, enum_ty);
    if (!d || d->kind != CM_TYPE_ENUM) return false;
    int64_t next = 0;
    for (uint32_t i = 0; i < d->u.enum_.enumerator_count; i++) {
        const cm_enumerator *en = &d->u.enum_.enumerators[i];
        int64_t v;
        if (en->value) {
            if (!lower_eval_iconst(c, en->value, &v)) return false;
        } else {
            v = next;
        }
        next = v + 1;
        if (en->name == name) { *out = v; return true; }
    }
    return false;
}

static bool lower_eval_iconst(cm_lower_ctx *c, cm_ast_node *e, int64_t *out) {
    if (!e) return false;
    switch (e->kind) {
        case CM_AST_INT_LIT:
        case CM_AST_CHAR_LIT:
            *out = (int64_t)e->u.lit.v.u64;
            return true;
        case CM_AST_BOOL_LIT:
            *out = e->u.bool_value ? 1 : 0;
            return true;
        case CM_AST_IMPLICIT_CONV:
        case CM_AST_CAST:
            return lower_eval_iconst(c, kid(e, e->kid_count ? e->kid_count - 1 : 0),
                                     out);
        case CM_AST_COND: {
            int64_t cnd;
            if (!lower_eval_iconst(c, kid(e, 0), &cnd)) return false;
            return lower_eval_iconst(c, kid(e, cnd ? 1 : 2), out);
        }
        case CM_AST_DECLREF: {
            // An enum constant: resolve through its (enum) type.
            if (!e->type) return false;
            return lower_eval_enum_const(c, e->type, e->u.declref.name, out);
        }
        case CM_AST_SIZEOF:
        case CM_AST_ALIGNOF: {
            // sizeof/_Alignof fold to the operand TYPE's size/align. The operand
            // child carries the type (TYPE_EXPR for sizeof(type), else the
            // expression's type). No operand evaluation (C: unevaluated).
            cm_ast_node *op = kid(e, 0);
            cm_fe_type *t = op ? op->type : nullptr;
            if (!t) return false;
            // sizeof a string literal: sema models the operand as an UNSIZED
            // char array (size 0), so size from the decoded unit count instead.
            if (op && op->kind == CM_AST_STRING_LIT &&
                e->kind == CM_AST_SIZEOF) {
                *out = (int64_t)(op->u.lit.unit_count *
                                 (op->u.lit.unit_size ? op->u.lit.unit_size : 1u));
                return *out != 0;
            }
            uint32_t v = e->kind == CM_AST_ALIGNOF ? fe_align_of(c, t)
                                                   : fe_size_of(c, t);
            if (v == 0) return false;
            *out = (int64_t)v;
            return true;
        }
        case CM_AST_UNARY: {
            int64_t v;
            if (!lower_eval_iconst(c, kid(e, 0), &v)) return false;
            switch (e->u.unary.op) {
                case CM_TOK_PLUS:  *out = v;   return true;
                case CM_TOK_MINUS: *out = -v;  return true;
                case CM_TOK_TILDE: *out = ~v;  return true;
                case CM_TOK_BANG:  *out = !v;  return true;
                default: return false;
            }
        }
        case CM_AST_BINARY: {
            int64_t a, b;
            if (!lower_eval_iconst(c, kid(e, 0), &a)) return false;
            if (!lower_eval_iconst(c, kid(e, 1), &b)) return false;
            switch (e->u.binop.op) {
                case CM_TOK_PLUS:    *out = a + b; return true;
                case CM_TOK_MINUS:   *out = a - b; return true;
                case CM_TOK_STAR:    *out = a * b; return true;
                case CM_TOK_SLASH:   if (b == 0) return false; *out = a / b; return true;
                case CM_TOK_PERCENT: if (b == 0) return false; *out = a % b; return true;
                case CM_TOK_AMP:     *out = a & b; return true;
                case CM_TOK_PIPE:    *out = a | b; return true;
                case CM_TOK_CARET:   *out = a ^ b; return true;
                case CM_TOK_LSHIFT:  *out = (int64_t)((uint64_t)a << (b & 63)); return true;
                case CM_TOK_RSHIFT:  *out = a >> (b & 63); return true;
                case CM_TOK_LT:      *out = a <  b; return true;
                case CM_TOK_GT:      *out = a >  b; return true;
                case CM_TOK_LE:      *out = a <= b; return true;
                case CM_TOK_GE:      *out = a >= b; return true;
                case CM_TOK_EQEQ:    *out = a == b; return true;
                case CM_TOK_NE:      *out = a != b; return true;
                case CM_TOK_AMPAMP:  *out = a && b; return true;
                case CM_TOK_PIPEPIPE:*out = a || b; return true;
                default: return false;
            }
        }
        default:
            return false;
    }
}

// ===========================================================================
// Expression lowering. Two modes:
//   lower_rvalue  -> the loaded/computed VALUE of an expression.
//   lower_lvalue  -> the ADDRESS (a pointer cm_value) of an lvalue expression.
// ===========================================================================
static const cm_value *lower_rvalue(cm_lower_ctx *c, cm_ast_node *e);
static const cm_value *lower_lvalue(cm_lower_ctx *c, cm_ast_node *e,
                                    const cm_type **out_obj_ty,
                                    uint32_t *out_align);
static cm_status lower_stmt(cm_lower_ctx *c, cm_ast_node *s);
static bool stmt_is_label(const cm_ast_node *s);
static const cm_value *lower_compound_lit(cm_lower_ctx *c, cm_ast_node *e,
                                          const cm_type **out_obj_ty,
                                          uint32_t *out_align);
static bool fold_int_const(cm_ast_node *e, uint64_t *out);
static const cm_value *to_i1(cm_lower_ctx *c, const cm_value *v);
static bool cur_terminated(cm_lower_ctx *c);

// UBSan (-fsanitize=undefined) instrumentation (defined after lower_string_global).
static void ub_emit_check(cm_lower_ctx *c, const cm_value *fail,
                          cm_ast_node *node, const char *handler);
static void ub_check_arith(cm_lower_ctx *c, cm_ast_node *e, cm_tokkind op,
                           const cm_value *l, const cm_value *r,
                           const cm_value *res, bool sgn);
static void ub_check_shift(cm_lower_ctx *c, cm_ast_node *e,
                           const cm_value *l, const cm_value *r);
static void ub_check_ptr_access(cm_lower_ctx *c, cm_ast_node *node,
                                const cm_value *ptr, uint32_t align);
// ASan (-fsanitize=address) shadow probe before a memory access (defined later).
static void asan_check_access(cm_lower_ctx *c, const cm_value *ptr,
                              uint32_t size, bool is_write);
static void asan_check_typed(cm_lower_ctx *c, const cm_value *addr,
                             const cm_type *oty, bool is_write);
static void asan_emit_register_globals(cm_lower_ctx *c);
static void asan_emit_init(cm_lower_ctx *c);
static void asan_poison_stack_slot(cm_lower_ctx *c, const cm_value *slot,
                                   uint32_t objsz, uint32_t rz);
static void asan_unpoison_stack_all(cm_lower_ctx *c);

// Get the CMIR type of an expression node from its (sema-filled) frontend type.
static const cm_type *expr_cmty(cm_lower_ctx *c, cm_ast_node *e) {
    if (!e || !e->type) { lower_errf(c, e, "expression (untyped)"); return nullptr; }
    return map_type(c, e->type, e);
}

// Find member `name` in (possibly anonymous-flattened) frontend record `rec`,
// accumulating the byte offset from `rec`'s base into *acc_off. On success
// returns the member's frontend type and adds the member's offset (and any
// enclosing anonymous-member offsets) to *acc_off. Mirrors sema's find_member;
// offsets come from the PHASE 1 record layout (cm_member.offset). Returns null
// if not found (sema already validated existence, so this is defensive).
static cm_fe_type *member_offset(cm_lower_ctx *c, cm_fe_type *rec,
                                 cm_strid name, uint32_t *acc_off,
                                 cm_member **out_mem) {
    rec = cm_type_canonical(c->types, rec);
    if (!rec || (rec->kind != CM_TYPE_STRUCT && rec->kind != CM_TYPE_UNION))
        return nullptr;
    for (uint32_t i = 0; i < rec->u.record.member_count; ++i) {
        cm_member *m = &rec->u.record.members[i];
        if (m->name == name) {
            if (m->offset != CM_SIZE_UNKNOWN) *acc_off += m->offset;
            if (out_mem) *out_mem = m;
            return m->type;
        }
    }
    // Transparent lookup into anonymous struct/union members (C11 §6.7.2.1).
    for (uint32_t i = 0; i < rec->u.record.member_count; ++i) {
        cm_member *m = &rec->u.record.members[i];
        if (m->is_anonymous) {
            uint32_t inner = (m->offset != CM_SIZE_UNKNOWN) ? m->offset : 0u;
            uint32_t save = *acc_off;
            *acc_off += inner;
            cm_fe_type *t = member_offset(c, m->type, name, acc_off, out_mem);
            if (t) return t;
            *acc_off = save;
        }
    }
    return nullptr;
}

// Emit a byte-faithful copy of `nbytes` from `src` (ptr) to `dst` (ptr) using a
// straight-line sequence of pointer-sized (then 4/2/1) load+store pairs. Used
// for struct/array assignment and aggregate initialization at -O0. Correct for
// any size; not size-optimal (no loop) which is fine for the small records the
// toolchain uses. Both pointers must be suitably aligned for `align`.
static void emit_mem_copy(cm_lower_ctx *c, const cm_value *dst,
                          const cm_value *src, uint32_t nbytes, uint32_t align) {
    const cm_type *i8 = cm_ty_int(c->module, 8);
    const cm_type *i64idx = cm_ty_int(c->module, 64);
    uint32_t chunk = (align >= 8) ? 8u : (align >= 4) ? 4u : (align >= 2) ? 2u : 1u;
    uint32_t off = 0;
    while (off < nbytes) {
        uint32_t step = chunk;
        while (step > (nbytes - off)) step >>= 1;     // shrink to fit the tail
        if (step == 0) step = 1;
        const cm_type *it = cm_ty_int(c->module, step * 8u);
        const cm_value *idx = cm_const_int_u64(c->module, i64idx, off);
        const cm_value *sp = cm_build_gep(c->b, i8, src, &idx, 1, 0);
        const cm_value *dp = cm_build_gep(c->b, i8, dst, &idx, 1, 0);
        const cm_value *v = cm_build_load(c->b, it, sp, step, 0);
        cm_build_store(c->b, v, dp, step, 0);
        off += step;
    }
}

// ---------------------------------------------------------------------------
// Bit-field extraction / insertion (little-endian SysV/GCC layout).
// `unit` is the storage value loaded from the field's allocation unit (an
// integer of the member's declared width). `bit_off`/`bit_w` locate the field's
// bits; `is_signed` selects sign- vs zero-extension. We extract by shifting the
// field's MSB to the unit's MSB, then a single (arithmetic|logical) shift right
// back down — this both isolates and extends in two shifts.
// ---------------------------------------------------------------------------
static const cm_value *bitfield_extract(cm_lower_ctx *c, const cm_value *unit,
                                        uint32_t bit_off, uint32_t bit_w,
                                        bool is_signed) {
    const cm_type *ut = cm_value_type(unit);
    uint32_t uw = (ut && ut->kind == CM_TY_INT) ? ut->u.i.bits : 0u;
    if (uw == 0 || bit_w == 0 || bit_w >= uw) return unit;
    uint32_t left = uw - (bit_off + bit_w);     // bits above the field
    uint32_t right = left + bit_off;            // total to shift back down
    const cm_value *shl_amt = cm_const_int_u64(c->module, ut, left);
    const cm_value *shr_amt = cm_const_int_u64(c->module, ut, right);
    const cm_value *hi = cm_build_shl(c->b, unit, shl_amt, 0);
    if (!hi) return nullptr;
    return is_signed ? cm_build_ashr(c->b, hi, shr_amt, 0)
                     : cm_build_lshr(c->b, hi, shr_amt, 0);
}

// Insert the low `bit_w` bits of `val` into `unit` at `bit_off`, returning the
// new unit value: (unit & ~(mask<<off)) | ((val & mask) << off).
static const cm_value *bitfield_insert(cm_lower_ctx *c, const cm_value *unit,
                                       const cm_value *val, uint32_t bit_off,
                                       uint32_t bit_w) {
    const cm_type *ut = cm_value_type(unit);
    uint32_t uw = (ut && ut->kind == CM_TY_INT) ? ut->u.i.bits : 0u;
    if (uw == 0 || bit_w == 0) return unit;
    uint64_t maskv = (bit_w >= 64) ? ~0ull : ((1ull << bit_w) - 1ull);
    uint64_t mshift = (bit_off >= 64) ? 0ull : (maskv << bit_off);
    const cm_value *clear = cm_const_int_u64(c->module, ut, ~mshift);
    const cm_value *kept = cm_build_and(c->b, unit, clear);
    const cm_value *fmask = cm_const_int_u64(c->module, ut, maskv);
    const cm_value *vlow = cm_build_and(c->b, val, fmask);
    const cm_value *off = cm_const_int_u64(c->module, ut, bit_off);
    const cm_value *vshift = cm_build_shl(c->b, vlow, off, 0);
    if (!kept || !vshift) return nullptr;
    return cm_build_or(c->b, kept, vshift);
}

// Lower a member access `base.field` / `base->field` to the field's ADDRESS plus
// its CMIR object type and alignment. Used by both lvalue and rvalue paths. The
// record storage is an opaque i8[] blob (see map_type); the field address is
// `gep i8, base_addr, [byte_offset]`. For `.` the base is itself an lvalue whose
// address we take; for `->` the base is a pointer rvalue.
static const cm_value *lower_member_addr(cm_lower_ctx *c, cm_ast_node *e,
                                         const cm_type **out_obj_ty,
                                         uint32_t *out_align,
                                         cm_member **out_mem) {
    cm_ast_node *base = kid(e, 0);
    if (!base) { lower_errf(c, e, "member (no base)"); return nullptr; }
    bool arrow = e->u.member.arrow;

    // Address of the record object.
    const cm_value *rec_addr;
    cm_fe_type *rec_fe;
    if (arrow) {
        // base is a pointer-to-record rvalue.
        rec_addr = lower_rvalue(c, base);
        if (!rec_addr) return nullptr;
        cm_fe_type *bt = base->type ? cm_type_canonical(c->types, base->type)
                                    : nullptr;
        if (!bt || bt->kind != CM_TYPE_POINTER) {
            lower_errf(c, e, "member access (-> on non-pointer)"); return nullptr;
        }
        rec_fe = bt->u.ptr.pointee;
    } else {
        // `.` on a base. Normally the base is an lvalue whose address we take.
        // But the base may be a struct/union *rvalue* — e.g. `f().m` where f
        // returns a struct, a compound literal, or a ?: / comma yielding an
        // aggregate. For those, lower_rvalue materializes the aggregate and
        // yields its address (the aggregate-rvalue == address invariant), which
        // is exactly the record address we need.
        cm_fe_type *bt = base->type ? cm_type_canonical(c->types, base->type)
                                    : nullptr;
        bool base_is_lvalue =
            base->kind == CM_AST_DECLREF || base->kind == CM_AST_MEMBER ||
            base->kind == CM_AST_ARRAY_SUB || base->kind == CM_AST_COMPOUND_LIT ||
            (base->kind == CM_AST_UNARY && base->u.unary.op == CM_TOK_STAR) ||
            base->kind == CM_AST_IMPLICIT_CONV;
        if (!base_is_lvalue && bt &&
            (bt->kind == CM_TYPE_STRUCT || bt->kind == CM_TYPE_UNION)) {
            rec_addr = lower_rvalue(c, base);
            if (!rec_addr) return nullptr;
        } else {
            const cm_type *bo; uint32_t ba;
            rec_addr = lower_lvalue(c, base, &bo, &ba);
            if (!rec_addr) return nullptr;
        }
        rec_fe = base->type;
    }

    uint32_t off = 0;
    cm_member *mem = nullptr;
    cm_fe_type *mt = member_offset(c, rec_fe, e->u.member.member, &off, &mem);
    if (!mt) { lower_errf(c, e, "member (not found)"); return nullptr; }
    if (out_mem) *out_mem = mem;

    // Field address = gep i8, rec_addr, [off]. (off may be 0 for the first
    // member / a union member: GEP with a zero index is still well-formed.)
    const cm_type *i8 = cm_ty_int(c->module, 8);
    const cm_type *idx_ty = cm_ty_int(c->module, 64);
    const cm_value *idx = cm_const_int_u64(c->module, idx_ty, off);
    const cm_value *fld = cm_build_gep(c->b, i8, rec_addr, &idx, 1, 0);
    if (!fld) { lower_errf(c, e, "member (gep)"); return nullptr; }

    if (out_obj_ty) {
        const cm_type *ot = map_type(c, mt, e);
        if (!ot) return nullptr;
        *out_obj_ty = ot;
    }
    if (out_align) *out_align = fe_align_of(c, mt);
    return fld;
}

// True if the (canonical) frontend type of `e` is a floating type.
static bool expr_is_float(cm_lower_ctx *c, cm_ast_node *e) {
    if (!e || !e->type) return false;
    cm_fe_type *d = cm_type_canonical(c->types, e->type);
    return d && cm_type_is_floating(d);
}
static bool expr_is_signed(cm_lower_ctx *c, cm_ast_node *e) {
    return e && e->type && fe_is_signed(c, e->type);
}

// Map an AST comparison op + signedness to an icmp predicate.
static bool icmp_pred_for(cm_tokkind op, bool is_signed, cm_icmp_pred *out) {
    switch (op) {
        case CM_TOK_EQEQ: *out = CM_ICMP_EQ; return true;
        case CM_TOK_NE:   *out = CM_ICMP_NE; return true;
        case CM_TOK_LT:   *out = is_signed ? CM_ICMP_SLT : CM_ICMP_ULT; return true;
        case CM_TOK_GT:   *out = is_signed ? CM_ICMP_SGT : CM_ICMP_UGT; return true;
        case CM_TOK_LE:   *out = is_signed ? CM_ICMP_SLE : CM_ICMP_ULE; return true;
        case CM_TOK_GE:   *out = is_signed ? CM_ICMP_SGE : CM_ICMP_UGE; return true;
        default: return false;
    }
}
static bool fcmp_pred_for(cm_tokkind op, cm_fcmp_pred *out) {
    // Ordered predicates (C: comparisons are quiet, false-on-unordered for </>/==).
    switch (op) {
        case CM_TOK_EQEQ: *out = CM_FCMP_OEQ; return true;
        case CM_TOK_NE:   *out = CM_FCMP_UNE; return true;
        case CM_TOK_LT:   *out = CM_FCMP_OLT; return true;
        case CM_TOK_GT:   *out = CM_FCMP_OGT; return true;
        case CM_TOK_LE:   *out = CM_FCMP_OLE; return true;
        case CM_TOK_GE:   *out = CM_FCMP_OGE; return true;
        default: return false;
    }
}

static cm_ast_node *kid(cm_ast_node *n, uint32_t i) {
    return (n && i < n->kid_count) ? n->kids[i] : nullptr;
}

// The initializer kid of a var-decl, skipping the trailing CM_AST_ATTR_LIST that
// the parser attaches for applied attributes (slice 3b). Returns null when the
// declaration has no initializer.
static cm_ast_node *decl_init_kid(cm_ast_node *vd) {
    if (!vd) return nullptr;
    for (uint32_t i = 0; i < vd->kid_count; i++)
        if (vd->kids[i] && vd->kids[i]->kind != CM_AST_ATTR_LIST)
            return vd->kids[i];
    return nullptr;
}

// Apply a plain arithmetic/bitwise/shift binary op to two already-lowered
// values. `op` is the BASE operator token (CM_TOK_PLUS, ..., CM_TOK_RSHIFT);
// `flt`/`sgn` select fp vs int and signed vs unsigned. Returns null (and emits a
// diagnostic via `e`) for an unsupported operator. Comparisons are NOT handled
// here (they need result-type widening); see lower_binary.
static const cm_value *apply_arith(cm_lower_ctx *c, cm_ast_node *e,
                                   cm_tokkind op, const cm_value *l,
                                   const cm_value *r, bool flt, bool sgn) {
    // UBSan: for integer div/rem the check must run BEFORE the divide (a real
    // divide-by-zero or INT_MIN/-1 traps the CPU). For add/sub/mul we check the
    // computed result, so those checks are emitted just after the op below.
    bool san_int = !flt && c->sanitize &&
                   (c->sanitize & (CM_SAN_SIGNED_OVERFLOW | CM_SAN_DIVIDE));
    if (san_int && (op == CM_TOK_SLASH || op == CM_TOK_PERCENT))
        ub_check_arith(c, e, op, l, r, nullptr, sgn);

    switch (op) {
        case CM_TOK_PLUS: {
            if (flt) return cm_build_fadd(c->b, l, r, 0);
            const cm_value *res = cm_build_add(c->b, l, r, 0);
            if (san_int) ub_check_arith(c, e, op, l, r, res, sgn);
            return res;
        }
        case CM_TOK_MINUS: {
            if (flt) return cm_build_fsub(c->b, l, r, 0);
            const cm_value *res = cm_build_sub(c->b, l, r, 0);
            if (san_int) ub_check_arith(c, e, op, l, r, res, sgn);
            return res;
        }
        case CM_TOK_STAR: {
            if (flt) return cm_build_fmul(c->b, l, r, 0);
            const cm_value *res = cm_build_mul(c->b, l, r, 0);
            if (san_int) ub_check_arith(c, e, op, l, r, res, sgn);
            return res;
        }
        case CM_TOK_SLASH:
            return flt ? cm_build_fdiv(c->b, l, r, 0)
                       : (sgn ? cm_build_sdiv(c->b, l, r, 0)
                              : cm_build_udiv(c->b, l, r, 0));
        case CM_TOK_PERCENT:
            return flt ? cm_build_frem_unsupported(c, e)
                       : (sgn ? cm_build_srem(c->b, l, r)
                              : cm_build_urem(c->b, l, r));
        case CM_TOK_AMP:    return cm_build_and(c->b, l, r);
        case CM_TOK_PIPE:   return cm_build_or(c->b, l, r);
        case CM_TOK_CARET:  return cm_build_xor(c->b, l, r);
        case CM_TOK_LSHIFT:
        case CM_TOK_RSHIFT: {
            // C shift operands are promoted INDEPENDENTLY (6.5.7): the result
            // type is that of the promoted left operand and the count keeps its
            // own (possibly wider/narrower) type, so sema inserts no common
            // conversion. CMIR requires a shift's operands and result to share
            // one integer type (cm_irverify §11.1). Coerce the count to the
            // value's int type here. Shifting by a count >= width is UB, so any
            // truncation/extension that changes the count only affects UB cases.
            const cm_type *lt = cm_value_type(l);
            const cm_type *rt = cm_value_type(r);
            if (lt && rt && lt->kind == CM_TY_INT && rt->kind == CM_TY_INT &&
                lt != rt) {
                uint32_t lw = lt->u.i.bits, rw = rt->u.i.bits;
                // Defined shifts have a non-negative count in [0,width), so
                // zero-extension preserves the count value; a negative count is
                // UB and its exact extended bits do not matter.
                if (rw > lw) r = cm_build_cast(c->b, CM_OP_TRUNC, r, lt);
                else if (rw < lw) r = cm_build_cast(c->b, CM_OP_ZEXT, r, lt);
                else r = cm_build_cast(c->b, CM_OP_BITCAST, r, lt);
                if (!r) return nullptr;
            }
            ub_check_shift(c, e, l, r);
            if (op == CM_TOK_LSHIFT) return cm_build_shl(c->b, l, r, 0);
            return sgn ? cm_build_ashr(c->b, l, r, 0)
                       : cm_build_lshr(c->b, l, r, 0);
        }
        default:
            lower_errf(c, e, "binary operator");
            return nullptr;
    }
}

// Map a compound-assignment token (+=, <<=, ...) to its base operator token.
static bool compound_base_op(cm_tokkind op, cm_tokkind *out) {
    switch (op) {
        case CM_TOK_PLUSEQ:    *out = CM_TOK_PLUS;    return true;
        case CM_TOK_MINUSEQ:   *out = CM_TOK_MINUS;   return true;
        case CM_TOK_STAREQ:    *out = CM_TOK_STAR;    return true;
        case CM_TOK_SLASHEQ:   *out = CM_TOK_SLASH;   return true;
        case CM_TOK_PERCENTEQ: *out = CM_TOK_PERCENT; return true;
        case CM_TOK_AMPEQ:     *out = CM_TOK_AMP;     return true;
        case CM_TOK_PIPEEQ:    *out = CM_TOK_PIPE;    return true;
        case CM_TOK_CARETEQ:   *out = CM_TOK_CARET;   return true;
        case CM_TOK_LSHIFTEQ:  *out = CM_TOK_LSHIFT;  return true;
        case CM_TOK_RSHIFTEQ:  *out = CM_TOK_RSHIFT;  return true;
        default: return false;
    }
}

// Lower an arithmetic/bitwise/relational binary op.
static const cm_value *lower_binary(cm_lower_ctx *c, cm_ast_node *e) {
    cm_ast_node *lhs = kid(e, 0), *rhs = kid(e, 1);
    cm_tokkind op = e->u.binop.op;

    // Logical && / || are short-circuiting control flow; the RHS is evaluated
    // only when it is needed. Result is `int` 0/1, merged via a stack slot.
    if (op == CM_TOK_AMPAMP || op == CM_TOK_PIPEPIPE) {
        const cm_type *rt = expr_cmty(c, e);
        if (!rt || rt->kind != CM_TY_INT) rt = cm_ty_int(c->module, 32);
        cm_value *slot = cm_build_alloca(c->b, rt, nullptr, rt->u.i.bits / 8u);

        const cm_value *l = lower_rvalue(c, lhs);
        if (!l) return nullptr;
        const cm_value *l1 = to_i1(c, l);
        // Short-circuit value: && yields 0 when lhs false; || yields 1 when true.
        bool is_and = op == CM_TOK_AMPAMP;
        cm_build_store(c->b, cm_const_int_u64(c->module, rt, is_and ? 0u : 1u),
                       slot, rt->u.i.bits / 8u, 0);
        cm_block *evalb = mk_block(c, "sc.rhs");
        cm_block *cont  = mk_block(c, "sc.end");
        // && : if lhs true -> eval rhs, else skip (store 0 already done).
        // || : if lhs true -> skip (store 1), else eval rhs.
        if (is_and) cm_build_condbr(c->b, l1, evalb, cont);
        else        cm_build_condbr(c->b, l1, cont, evalb);

        cm_builder_set_insert(c->b, evalb);
        const cm_value *r = lower_rvalue(c, rhs);
        if (!r) return nullptr;
        const cm_value *r1 = to_i1(c, r);
        const cm_value *rz = cm_build_cast(c->b, CM_OP_ZEXT, r1, rt);
        cm_build_store(c->b, rz, slot, rt->u.i.bits / 8u, 0);
        if (!cur_terminated(c)) cm_build_br(c->b, cont);

        cm_builder_set_insert(c->b, cont);
        return cm_build_load(c->b, rt, slot, rt->u.i.bits / 8u, 0);
    }

    bool flt = expr_is_float(c, lhs) || expr_is_float(c, rhs);
    bool sgn = expr_is_signed(c, lhs);

    const cm_value *l = lower_rvalue(c, lhs);
    const cm_value *r = lower_rvalue(c, rhs);
    if (!l || !r) return nullptr;

    // Pointer arithmetic: `ptr + int`, `int + ptr`, `ptr - int`, `ptr - ptr`.
    // These must lower to a scaled GEP (or a scaled difference), never an integer
    // add on a pointer value. Detected from the operand frontend types.
    if (op == CM_TOK_PLUS || op == CM_TOK_MINUS) {
        cm_fe_type *lt = lhs->type ? cm_type_canonical(c->types, lhs->type) : nullptr;
        cm_fe_type *rt = rhs->type ? cm_type_canonical(c->types, rhs->type) : nullptr;
        bool l_ptr = lt && (lt->kind == CM_TYPE_POINTER || lt->kind == CM_TYPE_ARRAY);
        bool r_ptr = rt && (rt->kind == CM_TYPE_POINTER || rt->kind == CM_TYPE_ARRAY);

        if (op == CM_TOK_MINUS && l_ptr && r_ptr) {
            // ptr - ptr == (byte distance) / sizeof(element). Both operands are
            // pointer values; take their integer difference and divide by the
            // element size. Result type is the C ptrdiff (e->type).
            const cm_type *rty = e->type ? map_type(c, e->type, e) : nullptr;
            if (!rty || rty->kind != CM_TY_INT) rty = cm_ty_int(c->module, 64);
            const cm_value *li = cm_build_cast(c->b, CM_OP_PTRTOINT, l, rty);
            const cm_value *ri = cm_build_cast(c->b, CM_OP_PTRTOINT, r, rty);
            if (!li || !ri) return nullptr;
            const cm_value *diff = cm_build_sub(c->b, li, ri, 0);
            cm_fe_type *pe = lt->kind == CM_TYPE_POINTER ? lt->u.ptr.pointee
                                                         : lt->u.array.elem;
            uint32_t esz = pe ? fe_size_of(c, pe) : 1u;
            if (esz <= 1u) return diff;
            const cm_value *szc = cm_const_int_u64(c->module, rty, esz);
            return cm_build_sdiv(c->b, diff, szc, 0);
        }

        if (l_ptr != r_ptr) {
            // One pointer operand, one integer. GEP the pointer by (possibly
            // negated) integer index, scaled by the element size.
            const cm_value *base = l_ptr ? l : r;
            const cm_value *iv   = l_ptr ? r : l;
            cm_fe_type *pt = l_ptr ? lt : rt;
            cm_fe_type *pe = pt->kind == CM_TYPE_POINTER ? pt->u.ptr.pointee
                                                         : pt->u.array.elem;
            const cm_type *et = pe ? map_type(c, pe, e) : cm_ty_int(c->module, 8);
            if (!et) return nullptr;
            // `ptr - int`: negate the index (only the pointer-minus-int form; the
            // int-minus-ptr form is not valid C, so l_ptr is true here).
            if (op == CM_TOK_MINUS) {
                const cm_value *z = const_zero(c, cm_value_type(iv));
                iv = cm_build_sub(c->b, z, iv, 0);
                if (!iv) return nullptr;
            }
            const cm_value *addr = cm_build_gep(c->b, et, base, &iv, 1, 0);
            if (!addr) { lower_errf(c, e, "pointer arithmetic (gep)"); return nullptr; }
            return addr;
        }
    }

    switch (op) {
        case CM_TOK_PLUS: case CM_TOK_MINUS: case CM_TOK_STAR:
        case CM_TOK_SLASH: case CM_TOK_PERCENT:
        case CM_TOK_AMP: case CM_TOK_PIPE: case CM_TOK_CARET:
        case CM_TOK_LSHIFT: case CM_TOK_RSHIFT:
            return apply_arith(c, e, op, l, r, flt, sgn);
        case CM_TOK_LT: case CM_TOK_GT: case CM_TOK_LE: case CM_TOK_GE:
        case CM_TOK_EQEQ: case CM_TOK_NE: {
            const cm_value *cmp;
            if (flt) {
                cm_fcmp_pred p;
                if (!fcmp_pred_for(op, &p)) { lower_errf(c, e, "fcmp"); return nullptr; }
                cmp = cm_build_fcmp(c->b, p, l, r);
            } else {
                cm_icmp_pred p;
                bool cs = sgn || expr_is_signed(c, rhs);
                if (!icmp_pred_for(op, cs, &p)) { lower_errf(c, e, "icmp"); return nullptr; }
                cmp = cm_build_icmp(c->b, p, l, r);
            }
            // icmp/fcmp produce i1; the C result type is `int`. Widen via zext.
            const cm_type *rt = expr_cmty(c, e);
            if (!rt) return nullptr;
            if (rt->kind == CM_TY_INT && rt->u.i.bits > 1)
                return cm_build_cast(c->b, CM_OP_ZEXT, cmp, rt);
            return cmp;
        }
        default:
            lower_errf(c, e, "binary operator");
            return nullptr;
    }
}

// frem placeholder: floating '%' is not valid C; report cleanly if it appears.
static const cm_value *cm_build_frem_unsupported(cm_lower_ctx *c, cm_ast_node *e) {
    lower_errf(c, e, "floating remainder");
    return nullptr;
}

// Lower a cast/implicit-conv from a source value to a destination CMIR type,
// using the source/destination FRONTEND types for the cast-kind decision.
// CMIR-only conversion fallback used when the frontend source type is missing
// (a known sema gap: some explicit-cast operands are left untyped). Classifies
// purely on the CMIR value type and target CMIR type. Signedness for an integer
// WIDENING is taken from `src_signed` (caller's best knowledge); narrowing /
// fp / ptr conversions do not need it.
static const cm_value *lower_conv_cmir(cm_lower_ctx *c, cm_ast_node *node,
                                       const cm_value *src, const cm_type *to,
                                       bool src_signed) {
    const cm_type *ft = cm_value_type(src);
    if (!ft || !to) { lower_errf(c, node, "conversion (unresolved)"); return nullptr; }
    if (ft == to) return src;
    // Scalar -> _Bool (CMIR i1): C23 6.3.2.2 requires "(x != 0)" (pointer:
    // "x != NULL"), NOT a representation truncation. to_i1() does exactly this.
    if (to->kind == CM_TY_INT && to->u.i.bits == 1) return to_i1(c, src);
    if (ft->kind == CM_TY_INT && to->kind == CM_TY_INT) {
        uint32_t fw = ft->u.i.bits, tw = to->u.i.bits;
        if (tw < fw) return cm_build_cast(c->b, CM_OP_TRUNC, src, to);
        if (tw > fw) return cm_build_cast(c->b, src_signed ? CM_OP_SEXT : CM_OP_ZEXT, src, to);
        return src;
    }
    if (ft->kind == CM_TY_FLOAT && to->kind == CM_TY_FLOAT) {
        uint8_t fk = ft->u.f.fp, tk = to->u.f.fp;
        if (tk < fk) return cm_build_cast(c->b, CM_OP_FPTRUNC, src, to);
        if (tk > fk) return cm_build_cast(c->b, CM_OP_FPEXT, src, to);
        return src;
    }
    if (ft->kind == CM_TY_INT && to->kind == CM_TY_FLOAT)
        return cm_build_cast(c->b, src_signed ? CM_OP_SITOFP : CM_OP_UITOFP, src, to);
    if (ft->kind == CM_TY_FLOAT && to->kind == CM_TY_INT)
        return cm_build_cast(c->b, CM_OP_FPTOSI, src, to);
    if (ft->kind == CM_TY_PTR && to->kind == CM_TY_PTR)
        return cm_build_cast(c->b, CM_OP_BITCAST, src, to);
    if (ft->kind == CM_TY_PTR && to->kind == CM_TY_INT)
        return cm_build_cast(c->b, CM_OP_PTRTOINT, src, to);
    if (ft->kind == CM_TY_INT && to->kind == CM_TY_PTR)
        return cm_build_cast(c->b, CM_OP_INTTOPTR, src, to);
    lower_errf(c, node, "conversion");
    return nullptr;
}

static const cm_value *lower_conv(cm_lower_ctx *c, cm_ast_node *node,
                                  const cm_value *src,
                                  cm_fe_type *from_fe, cm_fe_type *to_fe) {
    if (!src) return nullptr;
    // Cast to void: the value is evaluated for side effects and discarded
    // (C23 6.3.2.2). There is no destination CMIR type; just yield the source
    // (the result is unused by any value-consuming context).
    {
        cm_fe_type *tdv = to_fe ? cm_type_canonical(c->types, to_fe) : nullptr;
        if (tdv && tdv->kind == CM_TYPE_VOID) return src;
    }
    const cm_type *to = map_type(c, to_fe, node);
    if (!to) return nullptr;

    cm_fe_type *fd = from_fe ? cm_type_canonical(c->types, from_fe) : nullptr;
    cm_fe_type *td = cm_type_canonical(c->types, to_fe);
    if (!td) { lower_errf(c, node, "conversion (unresolved)"); return nullptr; }
    // Source frontend type unavailable (sema gap on some cast operands): fall
    // back to a CMIR-type-driven conversion. Use the target's signedness as the
    // best guess for any widening (rare/benign for the M4 exec subset).
    if (!fd) return lower_conv_cmir(c, node, src, to, fe_is_signed(c, to_fe));

    bool from_flt = cm_type_is_floating(fd);
    bool to_flt   = cm_type_is_floating(td);
    bool from_int = cm_type_is_integer(fd) || fd->kind == CM_TYPE_BOOL ||
                    fd->kind == CM_TYPE_ENUM;
    bool to_int   = cm_type_is_integer(td) || td->kind == CM_TYPE_BOOL ||
                    td->kind == CM_TYPE_ENUM;
    bool from_ptr = fd->kind == CM_TYPE_POINTER || fd->kind == CM_TYPE_NULLPTR_T;
    bool to_ptr   = td->kind == CM_TYPE_POINTER || td->kind == CM_TYPE_NULLPTR_T;

    // No-op conversion: same CMIR type.
    if (cm_value_type(src) == to) return src;

    // Scalar -> _Bool (CMIR i1): C23 6.3.2.2 requires "(x != 0)" (pointer:
    // "x != NULL"), NEVER a TRUNC/PTRTOINT to one bit. to_i1() does this for
    // int/ptr/float; src already i1 is returned unchanged.
    if (to->kind == CM_TY_INT && to->u.i.bits == 1) return to_i1(c, src);

    // Aggregate (struct/union/array) identity conversion: the source and target
    // map to the same laid-out blob, but the aggregate rvalue is carried as an
    // ADDRESS (cm_value_type(src) is a pointer, not the blob), so the equality
    // check above misses it. A struct/array "conversion" is otherwise an
    // identity (no representation change), so yield the source address.
    if ((td->kind == CM_TYPE_STRUCT || td->kind == CM_TYPE_UNION ||
         td->kind == CM_TYPE_ARRAY) &&
        (to->kind == CM_TY_STRUCT || to->kind == CM_TY_ARRAY))
        return src;

    if (from_int && to_int) {
        uint32_t fw = src->type->kind == CM_TY_INT ? src->type->u.i.bits : 0;
        uint32_t tw = to->u.i.bits;
        if (tw < fw)  return cm_build_cast(c->b, CM_OP_TRUNC, src, to);
        if (tw > fw)  return cm_build_cast(c->b,
                                           fe_is_signed(c, from_fe) ? CM_OP_SEXT
                                                                    : CM_OP_ZEXT,
                                           src, to);
        return src; // same width
    }
    if (from_flt && to_flt) {
        // Compare fp widths by kind ordering (F16<BF16<F32<F64<F80<F128).
        uint8_t fk = src->type->u.f.fp, tk = to->u.f.fp;
        if (tk < fk) return cm_build_cast(c->b, CM_OP_FPTRUNC, src, to);
        if (tk > fk) return cm_build_cast(c->b, CM_OP_FPEXT, src, to);
        return src;
    }
    if (from_int && to_flt)
        return cm_build_cast(c->b, fe_is_signed(c, from_fe) ? CM_OP_SITOFP
                                                            : CM_OP_UITOFP,
                             src, to);
    if (from_flt && to_int)
        return cm_build_cast(c->b, fe_is_signed(c, to_fe) ? CM_OP_FPTOSI
                                                          : CM_OP_FPTOUI,
                             src, to);
    if (from_ptr && to_ptr)
        return cm_build_cast(c->b, CM_OP_BITCAST, src, to);
    if (from_ptr && to_int)
        return cm_build_cast(c->b, CM_OP_PTRTOINT, src, to);
    if (from_int && to_ptr)
        return cm_build_cast(c->b, CM_OP_INTTOPTR, src, to);

    lower_errf(c, node, "conversion");
    return nullptr;
}

// Lower a unary expression as an rvalue.
static const cm_value *lower_unary(cm_lower_ctx *c, cm_ast_node *e) {
    cm_tokkind op = e->u.unary.op;
    cm_ast_node *sub = kid(e, 0);

    switch (op) {
        case CM_TOK_AMP: {                 // &lvalue -> address
            const cm_type *oty; uint32_t al;
            return lower_lvalue(c, sub, &oty, &al);
        }
        case CM_TOK_STAR: {                // *ptr -> load
            const cm_type *oty; uint32_t al;
            const cm_value *addr = lower_lvalue(c, e, &oty, &al);
            if (!addr || !oty) return nullptr;
            // Aggregate deref as an rvalue (e.g. *ptr_to_array): yield its
            // ADDRESS, preserving the "aggregate rvalue == address" invariant —
            // never load a whole array/struct into an SSA value.
            if (oty->kind == CM_TY_ARRAY || oty->kind == CM_TY_STRUCT)
                return addr;
            asan_check_typed(c, addr, oty, false);
            return cm_build_load(c->b, oty, addr, al,
                                 lower_access_volatile(c, e));
        }
        case CM_TOK_PLUS:                  // unary + : value unchanged
            return lower_rvalue(c, sub);
        case CM_TOK_MINUS: {               // unary - : 0 - x  / fneg
            const cm_value *v = lower_rvalue(c, sub);
            if (!v) return nullptr;
            if (expr_is_float(c, sub)) return cm_build_fneg(c->b, v, 0);
            const cm_type *vt = cm_value_type(v);
            const cm_value *res = cm_build_sub(c->b, const_zero(c, vt), v, 0);
            // UBSan: -INT_MIN overflows. For a signed N-bit value, negation
            // overflows iff v == INT_MIN (the only value with no positive twin).
            if ((c->sanitize & CM_SAN_SIGNED_OVERFLOW) &&
                expr_is_signed(c, sub) && vt && vt->kind == CM_TY_INT &&
                vt->u.i.bits >= 2 && vt->u.i.bits <= 64) {
                uint32_t w = vt->u.i.bits;
                uint64_t imin = (w >= 64) ? (1ull << 63) : (1ull << (w - 1));
                const cm_value *cmin = cm_const_int_u64(c->module, vt, imin);
                const cm_value *ov = cm_build_icmp(c->b, CM_ICMP_EQ, v, cmin);
                ub_emit_check(c, ov, e, "__ubsan_handle_negate_overflow");
            }
            return res;
        }
        case CM_TOK_TILDE: {               // ~x : x ^ -1
            const cm_value *v = lower_rvalue(c, sub);
            if (!v) return nullptr;
            const cm_type *vt = cm_value_type(v);
            return cm_build_xor(c->b, v, cm_const_int_u64(c->module, vt, UINT64_MAX));
        }
        case CM_TOK_BANG: {                // !x : (x == 0) widened to int
            const cm_value *v = lower_rvalue(c, sub);
            if (!v) return nullptr;
            const cm_value *cmp;
            if (expr_is_float(c, sub)) {
                cm_apfloat z = cm_apfloat_zero(CM_APFLOAT_BINARY64, false);
                const cm_value *zero = cm_const_fp(c->module, cm_value_type(v), z);
                cmp = cm_build_fcmp(c->b, CM_FCMP_OEQ, v, zero);
            } else {
                cmp = cm_build_icmp(c->b, CM_ICMP_EQ, v,
                                    const_zero(c, cm_value_type(v)));
            }
            const cm_type *rt = expr_cmty(c, e);
            if (rt && rt->kind == CM_TY_INT && rt->u.i.bits > 1)
                return cm_build_cast(c->b, CM_OP_ZEXT, cmp, rt);
            return cmp;
        }
        case CM_TOK_PLUSPLUS:
        case CM_TOK_MINUSMINUS: {
            // Pre/post increment/decrement of an lvalue. Load the object, add or
            // subtract one (scaled by the pointee size for pointers, 1.0 for
            // floats), store the result back. The expression value is the OLD
            // contents for the postfix form and the NEW contents for prefix.
            const cm_type *oty; uint32_t al;
            // Bit-field ++/--: read-modify-write the field within its storage
            // unit, keeping packed neighbors intact.
            if (sub->kind == CM_AST_MEMBER) {
                cm_member *im = nullptr;
                const cm_value *ia = lower_member_addr(c, sub, &oty, &al, &im);
                if (ia && im && im->bit_width > 0 && oty &&
                    oty->kind == CM_TY_INT) {
                    uint32_t ivf = lower_access_volatile(c, sub);
                    bool isgn = fe_is_signed(c, im->type);
                    const cm_value *unit = cm_build_load(c->b, oty, ia, al, ivf);
                    if (!unit) return nullptr;
                    const cm_value *old = bitfield_extract(
                        c, unit, im->bit_offset, im->bit_width, isgn);
                    const cm_value *step = cm_const_int_u64(c->module, oty, 1u);
                    const cm_value *nv = (op == CM_TOK_MINUSMINUS)
                        ? cm_build_sub(c->b, old, step, 0)
                        : cm_build_add(c->b, old, step, 0);
                    if (!old || !nv) return nullptr;
                    const cm_value *nu = bitfield_insert(
                        c, unit, nv, im->bit_offset, im->bit_width);
                    if (!nu) return nullptr;
                    cm_build_store(c->b, nu, ia, al, ivf);
                    const cm_value *newf = bitfield_extract(
                        c, nu, im->bit_offset, im->bit_width, isgn);
                    return e->u.unary.is_postfix ? old : newf;
                }
            }
            const cm_value *addr = lower_lvalue(c, sub, &oty, &al);
            if (!addr || !oty) return nullptr;
            uint32_t vf = lower_access_volatile(c, sub);
            const cm_value *cur = cm_build_load(c->b, oty, addr, al, vf);
            if (!cur) return nullptr;

            bool dec = (op == CM_TOK_MINUSMINUS);
            const cm_value *res;
            if (expr_is_float(c, sub)) {
                cm_apfloat one = cm_apfloat_from_i64(1, CM_APFLOAT_BINARY64);
                const cm_value *step = cm_const_fp(c->module, oty, one);
                res = dec ? cm_build_fsub(c->b, cur, step, 0)
                          : cm_build_fadd(c->b, cur, step, 0);
            } else {
                cm_fe_type *sd = sub->type
                    ? cm_type_canonical(c->types, sub->type) : nullptr;
                if (sd && sd->kind == CM_TYPE_POINTER) {
                    // Pointer ++/--: GEP the current pointer by +/-1 element.
                    cm_fe_type *pe = sd->u.ptr.pointee;
                    const cm_type *et = pe ? map_type(c, pe, e)
                                           : cm_ty_int(c->module, 8);
                    if (!et) return nullptr;
                    const cm_type *i64 = cm_ty_int(c->module, 64);
                    const cm_value *one =
                        cm_const_int_u64(c->module, i64, dec ? (uint64_t)-1 : 1u);
                    res = cm_build_gep(c->b, et, cur, &one, 1, 0);
                    if (!res) { lower_errf(c, e, "pointer inc/dec (gep)");
                                return nullptr; }
                } else {
                    // Integer object: add or subtract one of the object's width.
                    const cm_value *step = cm_const_int_u64(c->module, oty, 1u);
                    res = dec ? cm_build_sub(c->b, cur, step, 0)
                              : cm_build_add(c->b, cur, step, 0);
                }
            }
            if (!res) return nullptr;
            cm_build_store(c->b, res, addr, al, vf);
            return e->u.unary.is_postfix ? cur : res;
        }
        default:
            lower_errf(c, e, "unary operator");
            return nullptr;
    }
}

// Lower a call expression.
// Lower a GNU __builtin_* intrinsic that sema typed but did not fold (the call
// still carries its __builtin_ name). Returns a value, or sets *handled=false to
// fall through to an ordinary call (covers __builtin names aliased to libc fns).
static const cm_value *lower_atomic(cm_lower_ctx *c, cm_ast_node *e,
                                    const char *nm, size_t nlen, bool *handled);

// __builtin_return_address(0)/__builtin_frame_address(0): read the current
// frame's saved return address ([fp+8]) or frame pointer (fp) via a standard GNU
// inline-asm with a single register output and a verbatim instruction string.
// Reuses the existing inline-asm register-allocation + assembly path (no new
// opcode, so self-host stays byte-identical). Returns a void* value.
static const cm_value *lower_frame_addr(cm_lower_ctx *c, bool want_return) {
    bool x86 = (c->target->id == CM_TARGET_X86_64_LINUX);
    const cm_type *pty = cm_ty_ptr(c->module, 0);
    // Read the frame pointer into a register via a simple reg-to-reg inline asm
    // (avoids a memory-operand template the inline-asm assembler may not parse).
    cm_value *slot = cm_build_alloca(c->b, pty, nullptr, 8);
    const char *templ = x86 ? "movq %%rbp, %0" : "mov %0, x29";
    cm_asm_constraint *cons = cm_arena_alloc(c->arena,
        sizeof *cons, alignof(cm_asm_constraint));
    cons[0] = (cm_asm_constraint){ .str = "=r", .type = pty,
                                   .is_output = true, .tied_to = -1 };
    const cm_value *ops[1] = { slot };
    cm_ir_asm *ia = cm_arena_alloc(c->arena, sizeof *ia, alignof(cm_ir_asm));
    *ia = (cm_ir_asm){ .templ = cm_arena_strdup(c->arena, templ),
                       .constraints = cons, .nconstraints = 1, .noutputs = 1,
                       .is_volatile = true };
    cm_build_inline_asm(c->b, ia, ops, 1);
    const cm_value *fp = cm_build_load(c->b, pty, slot, 8, 0);
    if (!want_return) return fp;
    // return_address(0): the saved return address lives one pointer above the
    // frame pointer (x86 [rbp+8]; aarch64 [x29+8]). GEP + load in plain IR.
    const cm_type *i8 = cm_ty_int(c->module, 8);
    const cm_value *off = cm_const_int_u64(c->module, cm_ty_int(c->module, 64), 8);
    const cm_value *idx[1] = { off };
    const cm_value *ra_ptr = cm_build_gep(c->b, i8, fp, idx, 1, 0);
    return cm_build_load(c->b, pty, ra_ptr, 8, 0);
}

// Loop-based bit-builtin lowering. The fully-unrolled select-chain form (one
// SELECT per bit position, all simultaneously live) produced O(width) live SSA
// values per builtin, so 8+ bit-builtins in one function exhausted aarch64's
// register file (a guest SIGSEGV). Instead we emit a single counted loop whose
// accumulator and induction variable live in stack slots (mem2reg promotes them
// to one phi each) — register pressure is O(1) regardless of how many of these
// appear in a function. `kind`: 0=popcount, 1=ffs, 2=clz, 3=ctz.
static const cm_value *lower_bitcount_loop(cm_lower_ctx *c, const cm_value *x,
                                           uint32_t w, int kind) {
    const cm_type *iw  = cm_ty_int(c->module, w);
    const cm_type *i32 = cm_ty_int(c->module, 32);
    // Stack slots: acc (the result-so-far) and i (the loop index 0..w-1).
    cm_value *acc = cm_build_alloca(c->b, i32, nullptr, 4);
    cm_value *iv  = cm_build_alloca(c->b, i32, nullptr, 4);
    // popcount/ffs/ctz scan low->high; clz scans high->low (so the *last* set bit
    // we record is the most-significant). Initial acc: popcount 0; ffs/clz/ctz w
    // (ffs: 0-if-none via +1 offset handled below; clz/ctz: width-if-none, but
    // ffs sentinel is 0). Use: popcount acc=0; ffs acc=0; clz acc=w; ctz acc=w.
    uint32_t acc0 = (kind == 0 || kind == 1) ? 0u : w;
    cm_build_store(c->b, cm_const_int_u64(c->module, i32, acc0), acc, 4, 0);
    cm_build_store(c->b, cm_const_int_u64(c->module, i32, 0), iv, 4, 0);

    cm_block *head = mk_block(c, "bit.head");
    cm_block *body = mk_block(c, "bit.body");
    cm_block *cont = mk_block(c, "bit.end");
    cm_build_br(c->b, head);

    // head: while (i < w)
    cm_builder_set_insert(c->b, head);
    const cm_value *icur = cm_build_load(c->b, i32, iv, 4, 0);
    const cm_value *lt = cm_build_icmp(c->b, CM_ICMP_ULT, icur,
                                       cm_const_int_u64(c->module, i32, w));
    cm_build_condbr(c->b, lt, body, cont);

    // body: test bit i; update acc per kind; i++
    cm_builder_set_insert(c->b, body);
    const cm_value *i_b = cm_build_load(c->b, i32, iv, 4, 0);
    const cm_value *sh = (w > 32u)
        ? cm_build_cast(c->b, CM_OP_ZEXT, i_b, iw)
        : (w < 32u ? cm_build_cast(c->b, CM_OP_TRUNC, i_b, iw) : i_b);
    const cm_value *bit = cm_build_and(c->b, cm_build_lshr(c->b, x, sh, 0),
                                       cm_const_int_u64(c->module, iw, 1));
    const cm_value *set = cm_build_icmp(c->b, CM_ICMP_NE, bit,
                                        cm_const_int_u64(c->module, iw, 0));
    const cm_value *a_b = cm_build_load(c->b, i32, acc, 4, 0);
    const cm_value *newacc = a_b;
    switch (kind) {
        case 0: // popcount: acc += (bit set)
            newacc = cm_build_add(c->b, a_b,
                cm_build_cast(c->b, CM_OP_ZEXT, set, i32), 0);
            break;
        case 1: // ffs: first low set bit -> i+1; keep first only (acc still 0)
        case 3: // ctz: first low set bit -> i; keep first only (acc still w)
        {
            uint32_t sentinel = (kind == 1) ? 0u : w;
            const cm_value *unset = cm_build_icmp(c->b, CM_ICMP_EQ, a_b,
                cm_const_int_u64(c->module, i32, sentinel));
            const cm_value *take = cm_build_and(c->b,
                cm_build_cast(c->b, CM_OP_ZEXT, set, i32),
                cm_build_cast(c->b, CM_OP_ZEXT, unset, i32));
            const cm_value *takeb = cm_build_icmp(c->b, CM_ICMP_NE, take,
                cm_const_int_u64(c->module, i32, 0));
            const cm_value *val = (kind == 1)
                ? cm_build_add(c->b, i_b, cm_const_int_u64(c->module, i32, 1), 0)
                : i_b;
            newacc = cm_build_select(c->b, takeb, val, a_b);
            break;
        }
        case 2: // clz: last (highest) set bit wins -> acc = w-1-i each time set
            newacc = cm_build_select(c->b, set,
                cm_build_sub(c->b,
                    cm_const_int_u64(c->module, i32, w - 1), i_b, 0), a_b);
            break;
        default: break;
    }
    cm_build_store(c->b, newacc, acc, 4, 0);
    const cm_value *inext = cm_build_add(c->b, i_b,
        cm_const_int_u64(c->module, i32, 1), 0);
    cm_build_store(c->b, inext, iv, 4, 0);
    cm_build_br(c->b, head);

    cm_builder_set_insert(c->b, cont);
    return cm_build_load(c->b, i32, acc, 4, 0);
}

static const cm_value *lower_builtin(cm_lower_ctx *c, cm_ast_node *e,
                                     const char *b, size_t blen, bool *handled) {
    *handled = true;
    uint32_t nargs = e->kid_count > 1 ? e->kid_count - 1 : 0;
    #define BIS(lit) (blen == sizeof(lit) - 1 && memcmp(b, lit, blen) == 0)

    // unreachable / trap: terminate the current block.
    if (BIS("unreachable")) {
        // UBSan: reaching this point is UB. Report unconditionally (the check's
        // condition is a constant true), then keep the unreachable terminator.
        if (c->sanitize & CM_SAN_UNREACHABLE) {
            const cm_type *i1 = cm_ty_int(c->module, 1);
            ub_emit_check(c, cm_const_int_u64(c->module, i1, 1), e,
                          "__ubsan_handle_unreachable");
        }
        cm_build_unreachable(c->b);
        cm_builder_set_insert(c->b, mk_block(c, "unreach.after")); return nullptr; }
    if (BIS("trap")) {
        // Architecture-neutral trap: an unconditional indirect store to address 0
        // faults deterministically (SIGSEGV) like gcc's __builtin_trap on targets
        // without a dedicated trap encoding in our IR.
        const cm_type *i32 = cm_ty_int(c->module, 32);
        const cm_type *pty = cm_ty_ptr(c->module, 0);
        const cm_value *nullp = cm_const_null(c->module, pty);
        cm_build_store(c->b, cm_const_int_u64(c->module, i32, 0), nullp, 1, 0);
        cm_build_unreachable(c->b);
        cm_builder_set_insert(c->b, mk_block(c, "trap.after"));
        return nullptr;
    }

    // bswap16/32/64: byte reversal via shift/mask/or at the operand width.
    if (BIS("bswap16") || BIS("bswap32") || BIS("bswap64")) {
        uint32_t w = BIS("bswap16") ? 16u : BIS("bswap32") ? 32u : 64u;
        const cm_type *iw = cm_ty_int(c->module, w);
        const cm_value *x = nargs >= 1 ? lower_rvalue(c, kid(e, 1)) : nullptr;
        if (!x) { lower_errf(c, e, "bswap (operand)"); return nullptr; }
        if (cm_value_type(x) != iw) {
            const cm_type *xt = cm_value_type(x);
            uint32_t xw = xt && xt->kind == CM_TY_INT ? xt->u.i.bits : w;
            x = xw > w ? cm_build_cast(c->b, CM_OP_TRUNC, x, iw)
                       : xw < w ? cm_build_cast(c->b, CM_OP_ZEXT, x, iw) : x;
        }
        const cm_value *res = nullptr;
        for (uint32_t byte = 0; byte < w / 8u; byte++) {
            uint32_t src_sh = byte * 8u;
            uint32_t dst_sh = (w - 8u) - byte * 8u;
            const cm_value *sh = cm_const_int_u64(c->module, iw, src_sh);
            const cm_value *bt = cm_build_lshr(c->b, x, sh, 0);
            bt = cm_build_and(c->b, bt, cm_const_int_u64(c->module, iw, 0xFFu));
            const cm_value *dsh = cm_const_int_u64(c->module, iw, dst_sh);
            bt = cm_build_shl(c->b, bt, dsh, 0);
            res = res ? cm_build_or(c->b, res, bt) : bt;
        }
        return res;
    }

    // popcount family: SWAR-free simple loop-free bit accumulation via repeated
    // (x & 1) summation is O(width); instead use the classic parallel popcount on
    // the operand width promoted to its natural unsigned width.
    if (BIS("popcount") || BIS("popcountl") || BIS("popcountll")) {
        uint32_t w = BIS("popcount") ? 32u : 64u;
        const cm_type *iw = cm_ty_int(c->module, w);
        const cm_value *x = nargs >= 1 ? lower_rvalue(c, kid(e, 1)) : nullptr;
        if (!x) { lower_errf(c, e, "popcount (operand)"); return nullptr; }
        if (cm_value_type(x) != iw) x = cm_build_cast(c->b, CM_OP_ZEXT, x, iw);
        return lower_bitcount_loop(c, x, w, /*popcount*/0);
    }

    // ffs(x): index (1-based) of least-significant set bit, 0 if x==0.
    if (BIS("ffs") || BIS("ffsl") || BIS("ffsll")) {
        uint32_t w = BIS("ffs") ? 32u : 64u;
        const cm_type *iw = cm_ty_int(c->module, w);
        const cm_value *x = nargs >= 1 ? lower_rvalue(c, kid(e, 1)) : nullptr;
        if (!x) { lower_errf(c, e, "ffs (operand)"); return nullptr; }
        if (cm_value_type(x) != iw) x = cm_build_cast(c->b, CM_OP_SEXT, x, iw);
        return lower_bitcount_loop(c, x, w, /*ffs*/1);
    }

    // clz(x): leading zeros (x != 0). ctz(x): trailing zeros (x != 0).
    if (BIS("clz") || BIS("clzl") || BIS("clzll") ||
        BIS("ctz") || BIS("ctzl") || BIS("ctzll")) {
        bool is_clz = b[0] == 'c' && b[1] == 'l';
        uint32_t w = (BIS("clz") || BIS("ctz")) ? 32u : 64u;
        const cm_type *iw = cm_ty_int(c->module, w);
        const cm_value *x = nargs >= 1 ? lower_rvalue(c, kid(e, 1)) : nullptr;
        if (!x) { lower_errf(c, e, "clz/ctz (operand)"); return nullptr; }
        if (cm_value_type(x) != iw) x = cm_build_cast(c->b, CM_OP_ZEXT, x, iw);
        return lower_bitcount_loop(c, x, w, is_clz ? /*clz*/2 : /*ctz*/3);
    }

    // alloca(size): a dynamic stack allocation. cm_build_alloca with a runtime
    // `count` of i8 elements yields a pointer to `size` bytes whose lifetime is
    // the enclosing function (GCC __builtin_alloca semantics). The backends model
    // this as a frame region; dynamic-count allocas grow the frame.
    if (BIS("alloca")) {
        const cm_value *n = nargs >= 1 ? lower_rvalue(c, kid(e, 1)) : nullptr;
        if (!n) { lower_errf(c, e, "alloca (size)"); return nullptr; }
        const cm_type *i8 = cm_ty_int(c->module, 8);
        cm_value *p = cm_build_alloca(c->b, i8, n, 16);
        return p;
    }

    // return_address(0)/frame_address(0): the current frame's saved return
    // address / frame pointer, read via a GNU inline-asm carrier that the existing
    // asm machinery register-allocates and the encoders emit verbatim:
    //   x86_64:  mov %0, [rbp+8]  (ret) / mov %0, rbp  (frame)
    //   aarch64: ldr %0, [x29,#8] (ret) / mov %0, x29  (frame)
    // Non-zero levels are best-effort null (cm does not walk caller frames).
    if (BIS("return_address") || BIS("frame_address")) {
        int64_t lvl = 0;
        bool lvl_const = nargs >= 1 && lower_eval_iconst(c, kid(e, 1), &lvl);
        for (uint32_t i = 0; i < nargs; i++) (void)lower_rvalue(c, kid(e, i + 1));
        if (!lvl_const || lvl != 0)
            return cm_const_null(c->module, cm_ty_ptr(c->module, 0));
        const cm_value *r = lower_frame_addr(c, BIS("return_address"));
        return r ? r : cm_const_null(c->module, cm_ty_ptr(c->module, 0));
    }

    #undef BIS
    *handled = false;
    return nullptr;
}

// ---------------------------------------------------------------------------
// Atomic builtins (__atomic_* / __sync_*) -> real atomic machine instructions.
//
// cm carries the lock-free atomic operation as a CM_OP_INLINE_ASM block whose
// template begins with the private sentinel byte 0x01 followed by an ASCII
// descriptor "<mnemonic>,<size>,<order>". The integrated object encoders (x86
// and arm64) recognize that sentinel and emit the exact atomic byte/word
// sequence (x86: lock-prefixed xadd/cmpxchg/xchg + mfence; aarch64: ldaxr/stlxr
// retry loops + dmb) using the post-register-allocation registers assigned to
// the block's operands. Modeling them as inline-asm reuses the existing
// operand-liveness, register-allocation, and serialization machinery without a
// new IR opcode (so self-host stays byte-identical).
//
// Operand convention (outputs first, then inputs), all "=r"/"r" general regs:
//   out[0] : result destination POINTER (the op's return value is stored here)
//   out[1] : a scratch destination POINTER (CAS-loop temporary; ignored result)
//   in[0]  : the target object POINTER
//   in[1]  : the value operand (add/sub/and/or/xor/exchange/store/cas-desired)
//   in[2]  : the compare/expected value (compare-exchange only)
// Forms that take no value (load) or no result (store/fence) omit those.
//
// `order` is the C11 memory_order (0 relaxed .. 5 seq_cst); unknown/non-constant
// orders are treated as seq_cst (a valid strengthening — never weaker).
struct atom_desc { const char *mnem; bool need_val; bool need_cmp;
                   bool has_result; bool ret_void; };

// Append a literal "=r"/"r" operand (a fresh temp slot's address for outputs,
// a value for inputs) to the growing inline-asm operand arrays.
static int32_t atom_const_order(cm_lower_ctx *c, cm_ast_node *e, uint32_t idx) {
    if (idx >= e->kid_count) return 5;          // missing -> seq_cst
    int64_t v;
    if (lower_eval_iconst(c, kid(e, idx), &v) && v >= 0 && v <= 5) return (int32_t)v;
    return 5;                                    // non-constant -> seq_cst
}

static const cm_value *lower_atomic(cm_lower_ctx *c, cm_ast_node *e,
                                    const char *nm, size_t nlen, bool *handled) {
    *handled = true;
    bool is_sync = nlen > 7 && memcmp(nm, "__sync_", 7) == 0;
    const char *b = is_sync ? nm + 7 : nm + 9;
    size_t blen = is_sync ? nlen - 7 : nlen - 9;
    #define AM(lit) (blen == sizeof(lit) - 1 && memcmp(b, lit, blen) == 0)

    // Standalone fences: no memory operand.
    const char *fence_mnem = nullptr;
    int32_t fence_ord = 5;
    if (!is_sync && (AM("thread_fence") || AM("signal_fence"))) {
        fence_mnem = AM("signal_fence") ? "sfence_compiler" : "fence";
        fence_ord = atom_const_order(c, e, 1);
    } else if (is_sync && AM("synchronize")) {
        fence_mnem = "fence"; fence_ord = 5;
    }
    if (fence_mnem) {
        char templ[48];
        (void)snprintf(templ, sizeof templ, "\x01%s,%d,%d", fence_mnem, 8, fence_ord);
        cm_ir_asm *ia = cm_arena_alloc(c->arena, sizeof *ia, alignof(cm_ir_asm));
        *ia = (cm_ir_asm){ .templ = cm_arena_strdup(c->arena, templ),
                           .is_volatile = true };
        static const char *memclob[1] = { "memory" };
        ia->clobbers = memclob; ia->nclobbers = 1;
        cm_build_inline_asm(c->b, ia, nullptr, 0);
        return nullptr;
    }

    // The object pointer is arg 1; its pointee size sets the access width.
    cm_ast_node *parg = e->kid_count > 1 ? kid(e, 1) : nullptr;
    const cm_value *ptr = parg ? lower_rvalue(c, parg) : nullptr;
    if (!ptr) { lower_errf(c, e, "atomic (pointer operand)"); return nullptr; }
    cm_fe_type *pf = parg && parg->type ? cm_type_canonical(c->types, parg->type)
                                        : nullptr;
    cm_fe_type *vfe = (pf && pf->kind == CM_TYPE_POINTER) ? pf->u.ptr.pointee : nullptr;
    const cm_type *vty = vfe ? map_type(c, vfe, e) : cm_ty_int(c->module, 32);
    if (!vty || vty->kind != CM_TY_INT) vty = cm_ty_int(c->module, 32);
    uint32_t sz = vty->u.i.bits / 8u; if (sz == 0 || sz > 8) sz = 4;
    uint32_t al = vfe ? fe_align_of(c, vfe) : sz;

    // Classify the operation -> (mnemonic, operand needs). `fetch`/`sync`
    // semantics differ only in whether the OLD (fetch_*) or NEW (*_fetch) value
    // is returned; the encoder uses the same RMW and adjusts the returned value.
    struct atom_desc d = { .has_result = true };
    bool ret_new = false;          // *_fetch / __sync_*_and_fetch return new value
    if (AM("load") || AM("load_n"))           { d.mnem = "ld"; }
    else if (AM("store") || AM("store_n"))    { d.mnem = "st"; d.need_val = true;
                                                d.has_result = false; d.ret_void = true; }
    else if (AM("exchange_n") || AM("lock_test_and_set"))
                                              { d.mnem = "xchg"; d.need_val = true; }
    else if (AM("fetch_add")  || AM("fetch_and_add"))  { d.mnem = "add"; d.need_val = true; }
    else if (AM("add_fetch")  || AM("add_and_fetch"))  { d.mnem = "add"; d.need_val = true; ret_new = true; }
    else if (AM("fetch_sub")  || AM("fetch_and_sub"))  { d.mnem = "sub"; d.need_val = true; }
    else if (AM("sub_fetch")  || AM("sub_and_fetch"))  { d.mnem = "sub"; d.need_val = true; ret_new = true; }
    else if (AM("fetch_and")  || AM("fetch_and_and"))  { d.mnem = "and"; d.need_val = true; }
    else if (AM("and_fetch")  || AM("and_and_fetch"))  { d.mnem = "and"; d.need_val = true; ret_new = true; }
    else if (AM("fetch_or")   || AM("fetch_and_or"))   { d.mnem = "or";  d.need_val = true; }
    else if (AM("or_fetch")   || AM("or_and_fetch"))   { d.mnem = "or";  d.need_val = true; ret_new = true; }
    else if (AM("fetch_xor")  || AM("fetch_and_xor"))  { d.mnem = "xor"; d.need_val = true; }
    else if (AM("xor_fetch")  || AM("xor_and_fetch"))  { d.mnem = "xor"; d.need_val = true; ret_new = true; }
    else if (AM("compare_exchange_n") || AM("compare_exchange"))
                                              { d.mnem = "cas"; d.need_val = true; d.need_cmp = true; }
    else if (AM("bool_compare_and_swap"))     { d.mnem = "casb"; d.need_val = true; d.need_cmp = true; }
    else if (AM("val_compare_and_swap"))      { d.mnem = "casv"; d.need_val = true; d.need_cmp = true; }
    else if (AM("lock_release"))              { d.mnem = "st"; d.has_result = false; d.ret_void = true; }
    else { *handled = false; return nullptr; }

    // Memory order: __sync_* are always full barriers (seq_cst); __atomic_* take
    // an order argument whose position is the LAST integer argument.
    int32_t ord = 5;
    if (!is_sync) {
        uint32_t oidx = e->kid_count - 1;   // last arg is the (success) order
        if (d.mnem[0] == 'c' && d.mnem[1] == 'a' && d.mnem[2] == 's' &&
            !d.mnem[3] /* "cas" with weak+two orders */ )
            oidx = e->kid_count >= 3 ? e->kid_count - 2 : e->kid_count - 1;
        ord = atom_const_order(c, e, oidx);
    }

    // Gather the value / compare operands (already typed to the access width by
    // sema for the *_n / __sync forms; coerce defensively to vty).
    const cm_value *val = nullptr, *cmpv = nullptr; const cm_value *expp = nullptr;
    if (d.mnem[0]=='c' && d.mnem[1]=='a' && d.mnem[2]=='s') {
        // CAS forms. __atomic_compare_exchange_n(ptr, &expected, desired, weak,
        // succ, fail) -> bool. __sync_*_compare_and_swap(ptr, old, new).
        if (!is_sync && !d.mnem[3]) {
            expp = e->kid_count > 2 ? lower_rvalue(c, kid(e, 2)) : nullptr;  // &expected
            val  = e->kid_count > 3 ? lower_rvalue(c, kid(e, 3)) : nullptr;  // desired
        } else {
            cmpv = e->kid_count > 2 ? lower_rvalue(c, kid(e, 2)) : nullptr;  // old
            val  = e->kid_count > 3 ? lower_rvalue(c, kid(e, 3)) : nullptr;  // new
        }
    } else if (d.need_val) {
        val = e->kid_count > 2 ? lower_rvalue(c, kid(e, 2)) : nullptr;
    }
    if (d.need_val && !val) { lower_errf(c, e, "atomic (value operand)"); return nullptr; }

    // Build the inline-asm carrier. Allocate result/scratch temp slots.
    const cm_value *res_slot = nullptr, *scr_slot = nullptr;
    const cm_type *i64 = cm_ty_int(c->module, 64);
    if (d.has_result) res_slot = cm_build_alloca(c->b, vty, nullptr, al ? al : sz);
    scr_slot = cm_build_alloca(c->b, i64, nullptr, 8);   // CAS-loop scratch

    uint32_t no = (d.has_result ? 1u : 0u) + 1u;         // result? + scratch
    // inputs: ptr, [val], [cmpv | expp]
    uint32_t ni = 1u + (val ? 1u : 0u) + ((cmpv || expp) ? 1u : 0u);
    uint32_t ncon = no + ni;
    cm_asm_constraint *cons = cm_arena_alloc(c->arena,
        (size_t)ncon * sizeof *cons, alignof(cm_asm_constraint));
    const cm_value **ops = cm_arena_alloc(c->arena,
        (size_t)ncon * sizeof(const cm_value *), alignof(const cm_value *));
    // On x86 the atomic byte emitter expects each operand in a FIXED register so
    // the post-RA encoding is unambiguous (RAX is the cmpxchg accumulator and is
    // clobbered): ptr->RDI ("D"), value->RSI ("S"), expected/compare->RDX ("d").
    // arm64 ignores these letters and uses the generic vreg the operand carries.
    // RESULT->RCX ("=c"), ptr->RDI ("D"), value->RSI ("S"), compare->RDX ("d");
    // RAX (accumulator) and R11 (scratch) are clobbered. All five distinct and
    // none is RAX/R11, so the encoder's fixed-register sequence is unambiguous.
    bool x86 = (c->target->id == CM_TARGET_X86_64_LINUX);
    const char *rc = x86 ? "=c" : "=r";      // result
    const char *pc = x86 ? "rD" : "r";       // ptr
    const char *vc = x86 ? "rS" : "r";       // value
    const char *cc = x86 ? "rd" : "r";       // compare/expected
    uint32_t k = 0;
    if (d.has_result) {
        cons[k] = (cm_asm_constraint){ .str = rc, .type = vty, .is_output = true, .tied_to = -1 };
        ops[k++] = res_slot;
    }
    cons[k] = (cm_asm_constraint){ .str = "=r", .type = i64, .is_output = true, .tied_to = -1 };
    ops[k++] = scr_slot;
    cons[k] = (cm_asm_constraint){ .str = pc, .type = cm_ty_ptr(c->module, 0), .tied_to = -1 };
    ops[k++] = ptr;
    if (val)  { cons[k] = (cm_asm_constraint){ .str = vc, .type = vty, .tied_to = -1 }; ops[k++] = val; }
    if (cmpv || expp) {
        cons[k] = (cm_asm_constraint){ .str = cc, .type = expp ? cm_ty_ptr(c->module,0) : vty, .tied_to = -1 };
        ops[k++] = expp ? expp : cmpv;
    }

    char templ[64];
    (void)snprintf(templ, sizeof templ, "\x01%s%s,%u,%d",
                   d.mnem, ret_new ? "+" : "", sz, ord);
    cm_ir_asm *ia = cm_arena_alloc(c->arena, sizeof *ia, alignof(cm_ir_asm));
    *ia = (cm_ir_asm){ .templ = cm_arena_strdup(c->arena, templ),
                       .constraints = cons, .nconstraints = ncon, .noutputs = no,
                       .is_volatile = true };
    // Target-specific scratch clobbers so the allocator holds no live value in the
    // registers the atomic byte/word emitter uses as fixed temps. x86: RAX (the
    // cmpxchg accumulator) + R11 (relocation scratch). arm64: x17 (LL/SC status)
    // and x16 (CAS store-status; also the isel output-writeback temp, used only
    // after this block). "memory" forbids reordering loads/stores across the op.
    static const char *clob_x86[3]  = { "memory", "ax", "r11" };
    static const char *clob_a64[3]  = { "memory", "x16", "x17" };
    ia->clobbers = x86 ? clob_x86 : clob_a64; ia->nclobbers = 3;
    cm_build_inline_asm(c->b, ia, ops, ncon);

    // The expression value: load the result temp. For void ops, nothing.
    if (d.ret_void) return nullptr;
    const cm_type *rt = e->type ? map_type(c, e->type, e) : vty;
    const cm_value *r = cm_build_load(c->b, vty, res_slot, al ? al : sz, 0);
    if (rt && rt != vty && rt->kind == CM_TY_INT && r) {
        r = (rt->u.i.bits < vty->u.i.bits)
            ? cm_build_cast(c->b, CM_OP_TRUNC, r, rt)
            : (rt->u.i.bits > vty->u.i.bits)
                ? cm_build_cast(c->b, CM_OP_ZEXT, r, rt) : r;
    }
    #undef AM
    return r;
}

static const cm_value *lower_call(cm_lower_ctx *c, cm_ast_node *e) {
    // kid[0] is the callee (often wrapped in an implicit fn->ptr conv); the rest
    // are the arguments.
    cm_ast_node *callee = kid(e, 0);
    if (!callee) { lower_errf(c, e, "call (no callee)"); return nullptr; }

    // GNU __builtin_* intrinsics: sema gives these a __builtin_ name + a result
    // type. Intercept and emit the operation directly.
    {
        cm_ast_node *cr = callee;
        while (cr && cr->kind == CM_AST_IMPLICIT_CONV) cr = kid(cr, 0);
        if (cr && cr->kind == CM_AST_DECLREF) {
            size_t nl = 0;
            const char *nm = cm_lower_strid(c, cr->u.declref.name, &nl);
            if (nm && nl > 10 && memcmp(nm, "__builtin_", 10) == 0) {
                bool handled = false;
                const cm_value *r = lower_builtin(c, e, nm + 10, nl - 10, &handled);
                if (handled) return r;
            }
            // Atomic builtins (__atomic_* / __sync_*): emit real atomic insns.
            if (nm && ((nl > 9 && memcmp(nm, "__atomic_", 9) == 0) ||
                       (nl > 7 && memcmp(nm, "__sync_", 7) == 0))) {
                bool handled = false;
                const cm_value *r = lower_atomic(c, e, nm, nl, &handled);
                if (handled) return r;
            }
        }
    }

    // Unwrap implicit-conv around the callee to reach the underlying expression
    // (the source-level fn->ptr decay, etc.).
    cm_ast_node *cref = callee;
    while (cref && cref->kind == CM_AST_IMPLICIT_CONV) cref = kid(cref, 0);
    if (!cref) { lower_errf(c, e, "call (no callee)"); return nullptr; }

    // Resolve the function type from the callee's frontend type. The callee may
    // be a function or a pointer-to-function; peel one pointer level.
    cm_fe_type *fe_callee = cref->type ? cm_type_canonical(c->types, cref->type)
                                    : nullptr;
    if (fe_callee && fe_callee->kind == CM_TYPE_POINTER)
        fe_callee = cm_type_canonical(c->types, fe_callee->u.ptr.pointee);
    if (!fe_callee || fe_callee->kind != CM_TYPE_FUNCTION) {
        lower_errf(c, e, "call (non-function callee)");
        return nullptr;
    }
    const cm_type *fnty = map_type(c, fe_callee, e);
    if (!fnty) return nullptr;

    // K&R / unprototyped callee: the declared type carries no parameter info, so
    // a call may legitimately pass any number of arguments (C 6.5.2.2p6, default
    // argument promotions apply). Model the CALL's signature as variadic with
    // zero fixed params so the IR verifier accepts the actual argument count and
    // the backend ABI lowers each promoted argument positionally.
    if (fnty->kind == CM_TY_FUNC && fe_callee->u.func.unprototyped) {
        fnty = cm_ty_func(c->module, fnty->u.fn.ret, nullptr, 0, /*variadic=*/true);
    }

    // Direct call: the callee is a plain reference whose canonical type is a
    // function (not a function-pointer object). Emit a global symbol reference so
    // the backend uses a direct call. Otherwise (function-pointer value,
    // member/array element, dereference, etc.) lower the callee as an rvalue and
    // call through that pointer value (indirect call).
    cm_fe_type *cref_ty = cref->type ? cm_type_canonical(c->types, cref->type)
                                     : nullptr;
    bool direct = cref->kind == CM_AST_DECLREF && cref_ty &&
                  cref_ty->kind == CM_TYPE_FUNCTION;
    const cm_value *callee_val = nullptr;
    if (direct) {
        size_t nl = 0;
        const char *fname = cm_lower_strid(c, cref->u.declref.name, &nl);
        cm_func *target = nullptr;
        for (cm_func *f = c->module->funcs; f; f = f->next) {
            if (f->name && strcmp(f->name, fname) == 0) { target = f; break; }
        }
        if (!target) {
            // Forward/undeclared at IR level: synthesize an external decl.
            target = cm_func_create(c->module, fname, fnty, CM_LINK_EXTERNAL,
                                    false);
            if (!target) { lower_errf(c, e, "call target"); return nullptr; }
        }
        callee_val = cm_func_ref(c, target);
    } else {
        // Indirect call: evaluate the function-pointer value (use the original
        // callee node so any decay/conversion wrapper is honored).
        callee_val = lower_rvalue(c, callee);
    }
    if (!callee_val) return nullptr;

    uint32_t nargs = e->kid_count > 1 ? e->kid_count - 1 : 0;
    const cm_value **args = nargs
        ? cm_arena_alloc(c->arena, (size_t)nargs * sizeof *args,
                         alignof(const cm_value *))
        : nullptr;
    for (uint32_t i = 0; i < nargs; i++) {
        // Aggregate arguments are passed by value: lower_rvalue yields the
        // object's ADDRESS (a pointer value) under the "aggregate rvalue ==
        // address" invariant; the backend ABI reads the eightbytes through it.
        const cm_value *a = lower_rvalue(c, kid(e, i + 1));
        if (!a) return nullptr;
        args[i] = a;
    }

    // By-value aggregate return: allocate the caller-side destination object
    // BEFORE the call (so its address slot is materialized when the backend
    // lowers the call's sret), then record it on the call. The returned VALUE of
    // the expression is that destination's ADDRESS (a pointer), keeping struct
    // rvalues uniformly address-typed for consuming copy/init/assign contexts.
    const cm_type *rty = fnty->u.fn.ret;
    const cm_value *dest = nullptr;
    if (rty && (rty->kind == CM_TY_STRUCT || rty->kind == CM_TY_ARRAY)) {
        dest = cm_build_alloca(c->b, rty, nullptr, 8);
        if (!dest) { lower_errf(c, e, "aggregate return slot"); return nullptr; }
    }

    const cm_value *res = cm_build_call(c->b, fnty, callee_val, args, nargs, nullptr);
    if (!res && !dest) return res;

    if (dest) {
        if (res && res->kind == CM_VAL_INST)
            res->u.inst->x.call.sret = dest;
        return dest;
    }
    return res;
}

// ===========================================================================
// Lvalue lowering: returns a pointer cm_value to the object, plus its object
// CMIR type and alignment (for the surrounding load/store).
// ===========================================================================
static const cm_value *lower_lvalue(cm_lower_ctx *c, cm_ast_node *e,
                                    const cm_type **out_obj_ty,
                                    uint32_t *out_align) {
    if (!e) { lower_errf(c, e, "lvalue (null)"); return nullptr; }
    switch (e->kind) {
        case CM_AST_DECLREF: {
            const cm_lower_binding *bd = binds_find(c, e->u.declref.name);
            if (!bd) {
                // Not a local: resolve as a module-level (global/function) object.
                return lower_global_ref(c, e, out_obj_ty, out_align);
            }
            if (out_obj_ty) *out_obj_ty = bd->obj_ty;
            if (out_align)  *out_align  = bd->align;
            return bd->slot;
        }
        case CM_AST_UNARY:
            if (e->u.unary.op == CM_TOK_STAR) {
                // *p : the address IS the rvalue of p.
                cm_ast_node *sub = kid(e, 0);
                const cm_value *p = lower_rvalue(c, sub);
                if (!p) return nullptr;
                uint32_t al = e->type ? fe_align_of(c, e->type) : 1u;
                if (out_obj_ty) {
                    const cm_type *ot = e->type ? map_type(c, e->type, e) : nullptr;
                    *out_obj_ty = ot;
                }
                if (out_align) *out_align = al;
                // UBSan: the access through *p is about to happen at this address.
                if (c->sanitize & (CM_SAN_NULL | CM_SAN_ALIGNMENT))
                    ub_check_ptr_access(c, e, p, al);
                return p;
            }
            lower_errf(c, e, "lvalue (unary)");
            return nullptr;
        case CM_AST_MEMBER:
            return lower_member_addr(c, e, out_obj_ty, out_align, nullptr);
        case CM_AST_ARRAY_SUB: {
            // a[i] == *(a + i). sema decays an array base to a pointer rvalue, so
            // lower_rvalue(base) yields the element-base pointer (for an array
            // lvalue that is its address; for a pointer it is the loaded value).
            // The element address is `gep elem, baseptr, [i]` which scales i by
            // the element size on both backends. e->type is the element type.
            cm_ast_node *base = kid(e, 0);
            cm_ast_node *idx  = kid(e, 1);
            if (!base || !idx) { lower_errf(c, e, "subscript (operands)"); return nullptr; }
            // Determine which operand is the pointer (commutative in C).
            cm_fe_type *bt = base->type ? cm_type_canonical(c->types, base->type) : nullptr;
            cm_ast_node *ptr_n = base, *idx_n = idx;
            if (!(bt && (bt->kind == CM_TYPE_POINTER || bt->kind == CM_TYPE_ARRAY))) {
                ptr_n = idx; idx_n = base;        // pointer is the other operand
            }
            const cm_value *bp = lower_rvalue(c, ptr_n);
            const cm_value *iv = lower_rvalue(c, idx_n);
            if (!bp || !iv) return nullptr;
            // UBSan bounds: when the base has a statically-known array extent,
            // report a subscript outside [0, n). Only the array (not decayed
            // pointer) case carries a usable bound. Compare on the index value's
            // own integer type: idx < 0 (signed) OR idx >= n.
            // Peel the array->pointer decay conv sema inserts on the base so we
            // recover the original array type (and thus its static extent).
            cm_ast_node *arr_base = ptr_n;
            while (arr_base && arr_base->kind == CM_AST_IMPLICIT_CONV)
                arr_base = kid(arr_base, 0);
            cm_fe_type *pcanon = (arr_base && arr_base->type)
                ? cm_type_canonical(c->types, arr_base->type) : nullptr;
            int64_t arr_n = 0;
            if ((c->sanitize & CM_SAN_BOUNDS) && pcanon &&
                pcanon->kind == CM_TYPE_ARRAY && pcanon->u.array.length &&
                lower_eval_iconst(c, pcanon->u.array.length, &arr_n) &&
                arr_n > 0) {
                const cm_type *it = cm_value_type(iv);
                if (it && it->kind == CM_TY_INT) {
                    uint64_t n = (uint64_t)arr_n;
                    const cm_value *nc = cm_const_int_u64(c->module, it, n);
                    const cm_value *ge = cm_build_icmp(c->b,
                        fe_is_signed(c, idx_n->type) ? CM_ICMP_SGE : CM_ICMP_UGE,
                        iv, nc);
                    const cm_value *fail = ge;
                    if (fe_is_signed(c, idx_n->type)) {
                        const cm_value *zc = cm_const_int_u64(c->module, it, 0);
                        const cm_value *lt0 =
                            cm_build_icmp(c->b, CM_ICMP_SLT, iv, zc);
                        fail = cm_build_or(c->b, ge, lt0);
                    }
                    ub_emit_check(c, fail, e, "__ubsan_handle_out_of_bounds");
                }
            }
            const cm_type *et = e->type ? map_type(c, e->type, e) : nullptr;
            if (!et) { lower_errf(c, e, "subscript (element type)"); return nullptr; }
            const cm_value *addr = cm_build_gep(c->b, et, bp, &iv, 1, 0);
            if (!addr) { lower_errf(c, e, "subscript (gep)"); return nullptr; }
            if (out_obj_ty) *out_obj_ty = et;
            if (out_align)  *out_align  = e->type ? fe_align_of(c, e->type) : 1u;
            return addr;
        }
        case CM_AST_IMPLICIT_CONV:
            // An lvalue should not normally be conv-wrapped; peel for safety.
            return lower_lvalue(c, kid(e, 0), out_obj_ty, out_align);
        case CM_AST_COMPOUND_LIT:
            // A compound literal is an lvalue: materialize the anonymous object
            // and yield its address.
            return lower_compound_lit(c, e, out_obj_ty, out_align);
        default:
            lower_errf(c, e, "lvalue");
            return nullptr;
    }
}

static bool cur_terminated(cm_lower_ctx *c);

// Reduce an integer/pointer value to an i1 boolean (`v != 0`). A value already
// of width 1 is returned unchanged. Used for short-circuit / ternary conditions.
static const cm_value *to_i1(cm_lower_ctx *c, const cm_value *v) {
    const cm_type *vt = cm_value_type(v);
    if (vt->kind == CM_TY_INT && vt->u.i.bits == 1) return v;
    if (vt->kind == CM_TY_PTR)
        return cm_build_icmp(c->b, CM_ICMP_NE, v, cm_const_null(c->module, vt));
    if (vt->kind == CM_TY_FLOAT) {
        cm_apfloat z = cm_apfloat_from_double(c, 0.0,
            vt->u.f.fp == CM_FP_F32 ? CM_APFLOAT_BINARY32 : CM_APFLOAT_BINARY64);
        return cm_build_fcmp(c->b, CM_FCMP_UNE, v, cm_const_fp(c->module, vt, z));
    }
    return cm_build_icmp(c->b, CM_ICMP_NE, v, const_zero(c, vt));
}

// Intern a string-literal constant global holding `bytes` (length `len`,
// NUL already included by the decoder). Identical contents are deduplicated
// deterministically by linear scan so repeated literals share one symbol and
// stage2==stage3 stays byte-identical. Returns a CM_VAL_GLOBAL pointer (the
// array's address) of pointer type.
static const cm_value *lower_string_global(cm_lower_ctx *c, const uint8_t *bytes,
                                           uint64_t len) {
    // Dedup against an existing constant string global with the same bytes.
    for (cm_global *g = c->module->globals; g; g = g->next) {
        if (g->is_constant && g->init_bytes && g->init_len == len &&
            memcmp(g->init_bytes, bytes, (size_t)len) == 0)
            return cm_global_ref(c->module, g);
    }
    char nm[24];
    uint32_t seq = c->block_seq++;
    size_t p = 0;
    const char *pre = ".Lstr.";
    while (pre[p]) { nm[p] = pre[p]; p++; }
    char tmp[12]; size_t tn = 0;
    if (seq == 0) tmp[tn++] = '0';
    while (seq) { tmp[tn++] = (char)('0' + seq % 10u); seq /= 10u; }
    while (tn) nm[p++] = tmp[--tn];
    nm[p] = '\0';
    const cm_type *i8 = cm_ty_int(c->module, 8);
    const cm_type *arrT = cm_ty_array(c->module, i8, len);
    cm_global *g = cm_global_create(c->module, cm_arena_strdup(c->arena, nm),
                                    arrT, CM_LINK_INTERNAL, true);
    if (!g) return nullptr;
    uint8_t *buf = cm_arena_alloc(c->arena, (size_t)(len ? len : 1), 1);
    if (len) memcpy(buf, bytes, (size_t)len);
    g->init_bytes = buf;
    g->init_len   = len;
    g->align      = 1u;
    return cm_global_ref(c->module, g);
}

// ===========================================================================
// UBSan instrumentation (-fsanitize=undefined). Each check is a cheap hot-path
// compare feeding a cold-path branch to a __ubsan_handle_<kind>(loc) call. The
// `loc` argument is the address of a per-site constant { const char *file; u32
// line; u32 col; } global; the handler (src/rt/cmlibc/ubsan.c) prints
// "<file>:<line>:<col>: runtime error: <kind>" and recovers (or aborts under
// -fsanitize-trap). OPT-IN: every entry point early-returns when the relevant
// CM_SAN_* bit is clear, so a non-sanitized build is byte-identical.
// ===========================================================================

// Build (once per distinct file/line/col) a constant location-descriptor global
// and return a pointer value to it. The filename is a deduplicated string global;
// the descriptor's first pointer-sized slot is relocated to point at it.
static const cm_value *ub_loc_desc(cm_lower_ctx *c, cm_ast_node *node) {
    const char *file = "<unknown>";
    uint32_t line = 0, col = 0;
    if (node && c->diag && c->diag->srcmgr) {
        cm_pos p = cm_srcmgr_presumed(c->diag->srcmgr, node->range.begin);
        if (p.filename) file = p.filename;
        line = p.line; col = p.col;
    }
    // Intern the filename as a NUL-terminated constant string global; remember
    // its symbol name for the descriptor's relocation.
    size_t flen = strlen(file) + 1;
    const cm_value *fref = lower_string_global(c, (const uint8_t *)file, flen);
    if (!fref || fref->kind != CM_VAL_GLOBAL) return nullptr;
    const char *fname = fref->u.global->name;

    // Descriptor layout (LP64): off 0 = char* file (reloc), off 8 = u32 line,
    // off 12 = u32 col. 16 bytes, 8-aligned. Emitted as an i8[16] blob so it
    // needs no record type; a single reloc fills the pointer slot.
    uint8_t *blob = cm_arena_alloc(c->arena, 16, 8);
    memset(blob, 0, 16);
    blob[8]  = (uint8_t)(line & 0xffu);
    blob[9]  = (uint8_t)((line >> 8) & 0xffu);
    blob[10] = (uint8_t)((line >> 16) & 0xffu);
    blob[11] = (uint8_t)((line >> 24) & 0xffu);
    blob[12] = (uint8_t)(col & 0xffu);
    blob[13] = (uint8_t)((col >> 8) & 0xffu);
    blob[14] = (uint8_t)((col >> 16) & 0xffu);
    blob[15] = (uint8_t)((col >> 24) & 0xffu);

    char nm[28];
    uint32_t seq = c->block_seq++;
    size_t p2 = 0;
    const char *pre = ".Lubloc.";
    while (pre[p2]) { nm[p2] = pre[p2]; p2++; }
    char tmp[12]; size_t tn = 0;
    if (seq == 0) tmp[tn++] = '0';
    while (seq) { tmp[tn++] = (char)('0' + seq % 10u); seq /= 10u; }
    while (tn) nm[p2++] = tmp[--tn];
    nm[p2] = '\0';

    const cm_type *i8 = cm_ty_int(c->module, 8);
    const cm_type *arrT = cm_ty_array(c->module, i8, 16);
    cm_global *g = cm_global_create(c->module, cm_arena_strdup(c->arena, nm),
                                    arrT, CM_LINK_INTERNAL, true);
    if (!g) return nullptr;
    g->init_bytes = blob;
    g->init_len   = 16;
    g->align      = 8u;
    cm_global_reloc *r = cm_arena_alloc(c->arena, sizeof *r, alignof(cm_global_reloc));
    r->offset = 0; r->target_name = fname; r->addend = 0;
    g->init_relocs = r;
    g->n_init_relocs = 1;
    return cm_global_ref(c->module, g);
}

// Get-or-create the void(ptr) external handler `name`. Returns its callee ref
// and writes the handler's CMIR function type to *out_fnty (needed by the call).
static const cm_value *ub_handler_ref(cm_lower_ctx *c, const char *name,
                                      const cm_type **out_fnty) {
    cm_func *target = nullptr;
    for (cm_func *f = c->module->funcs; f; f = f->next)
        if (f->name && strcmp(f->name, name) == 0) { target = f; break; }
    if (!target) {
        const cm_type *vt = cm_ty_void(c->module);
        const cm_type *pt = cm_ty_ptr(c->module, 0);
        const cm_type *params[1] = { pt };
        const cm_type *fnty = cm_ty_func(c->module, vt, params, 1, false);
        target = cm_func_create(c->module, cm_arena_strdup(c->arena, name),
                                fnty, CM_LINK_EXTERNAL, false);
        if (!target) return nullptr;
    }
    if (out_fnty) *out_fnty = target->type;
    return cm_func_ref(c, target);
}

// Emit, at the current insert point: `if (fail) { handler(loc); }  cont:`.
// `fail` is an i1 that is true exactly when the operation is UB. Control falls
// through to a fresh block where lowering of the (still-performed) operation
// continues — UBSan REPORTS but does not change the program's value (recover
// mode); under trap mode the handler aborts, so the fall-through is dead.
static void ub_emit_check(cm_lower_ctx *c, const cm_value *fail,
                          cm_ast_node *node, const char *handler) {
    if (!fail) return;
    const cm_value *loc = ub_loc_desc(c, node);
    const cm_type  *fnty = nullptr;
    const cm_value *fn  = ub_handler_ref(c, handler, &fnty);
    if (!loc || !fn || !fnty) return;
    cm_block *report = mk_block(c, "ubsan.report");
    cm_block *cont   = mk_block(c, "ubsan.cont");
    cm_build_condbr(c->b, fail, report, cont);
    cm_builder_set_insert(c->b, report);
    const cm_value *args[1] = { loc };
    (void)cm_build_call(c->b, fnty, fn, args, 1, nullptr);
    cm_build_br(c->b, cont);
    cm_builder_set_insert(c->b, cont);
}

// Signed integer overflow + divide checks for a freshly-computed `res = l op r`.
// `op` is the C operator; `sgn` is the operand signedness. Emits a report when:
//   +  : (l^res) & (r^res) < 0          (operands agree in sign, result differs)
//   -  : (l^r) & (l^res) < 0
//   *  : recompute via a 2x-wide product and compare to a sign-extended res
//   / %: divisor == 0, or (signed) l == INT_MIN && r == -1
// All checks run only when the matching CM_SAN_* bit is set; res is used as-is
// (recover mode keeps the program's defined-for-the-non-UB-case value).
static void ub_check_arith(cm_lower_ctx *c, cm_ast_node *e, cm_tokkind op,
                           const cm_value *l, const cm_value *r,
                           const cm_value *res, bool sgn) {
    const cm_type *t = cm_value_type(l);
    if (!t || t->kind != CM_TY_INT) return;
    uint32_t w = t->u.i.bits;
    if (w < 2 || w > 64) return;
    const cm_value *zero = cm_const_int_u64(c->module, t, 0);

    // Divide-by-zero + INT_MIN/-1 (signed) overflow.
    if ((op == CM_TOK_SLASH || op == CM_TOK_PERCENT)) {
        if (c->sanitize & CM_SAN_DIVIDE) {
            const cm_value *isz = cm_build_icmp(c->b, CM_ICMP_EQ, r, zero);
            ub_emit_check(c, isz, e, "__ubsan_handle_divrem_zero");
            if (sgn) {
                uint64_t imin = (w >= 64) ? (1ull << 63) : (1ull << (w - 1));
                const cm_value *cmin = cm_const_int_u64(c->module, t, imin);
                const cm_value *cneg1 = cm_const_int_u64(c->module, t, ~0ull);
                const cm_value *lmin = cm_build_icmp(c->b, CM_ICMP_EQ, l, cmin);
                const cm_value *rm1  = cm_build_icmp(c->b, CM_ICMP_EQ, r, cneg1);
                const cm_value *ov   = cm_build_and(c->b, lmin, rm1);
                ub_emit_check(c, ov, e, "__ubsan_handle_divrem_overflow");
            }
        }
        return;
    }

    if (!sgn || !(c->sanitize & CM_SAN_SIGNED_OVERFLOW)) return;
    if (!res) return;

    if (op == CM_TOK_PLUS || op == CM_TOK_MINUS) {
        // overflow <=> sign bit of ((x^res)&(y^res)) or ((l^r)&(l^res)) is set.
        const cm_value *a, *b;
        if (op == CM_TOK_PLUS) {
            a = cm_build_xor(c->b, l, res);
            b = cm_build_xor(c->b, r, res);
        } else {
            a = cm_build_xor(c->b, l, r);
            b = cm_build_xor(c->b, l, res);
        }
        const cm_value *m = cm_build_and(c->b, a, b);
        const cm_value *ov = cm_build_icmp(c->b, CM_ICMP_SLT, m, zero);
        ub_emit_check(c, ov, e,
            op == CM_TOK_PLUS ? "__ubsan_handle_add_overflow"
                              : "__ubsan_handle_sub_overflow");
        return;
    }

    if (op == CM_TOK_STAR) {
        // Recompute in 2x width and verify the result sign-extends to the wide
        // product. Widths <= 32 use a 64-bit product (always exact). For 64-bit
        // operands fall back to the divide check: r != 0 && res/r != l.
        if (w <= 32) {
            const cm_type *wt = cm_ty_int(c->module, w * 2u);
            const cm_value *lw = cm_build_cast(c->b, CM_OP_SEXT, l, wt);
            const cm_value *rw = cm_build_cast(c->b, CM_OP_SEXT, r, wt);
            const cm_value *pw = cm_build_mul(c->b, lw, rw, 0);
            const cm_value *rw2 = cm_build_cast(c->b, CM_OP_SEXT, res, wt);
            const cm_value *ov = cm_build_icmp(c->b, CM_ICMP_NE, pw, rw2);
            ub_emit_check(c, ov, e, "__ubsan_handle_mul_overflow");
        } else {
            const cm_value *rnz = cm_build_icmp(c->b, CM_ICMP_NE, r, zero);
            const cm_value *q = cm_build_sdiv(c->b, res, r, 0);
            const cm_value *bad = cm_build_icmp(c->b, CM_ICMP_NE, q, l);
            const cm_value *ov = cm_build_and(c->b, rnz, bad);
            ub_emit_check(c, ov, e, "__ubsan_handle_mul_overflow");
        }
    }
}

// Shift-amount check: report when the (post-coercion) count is negative or >=
// the value's bit width. `l`,`r` share the value's int type (apply_arith already
// coerced the count). Only fires under CM_SAN_SHIFT.
static void ub_check_shift(cm_lower_ctx *c, cm_ast_node *e,
                           const cm_value *l, const cm_value *r) {
    if (!(c->sanitize & CM_SAN_SHIFT)) return;
    const cm_type *t = cm_value_type(l);
    if (!t || t->kind != CM_TY_INT) return;
    uint32_t w = t->u.i.bits;
    // count >= width  (unsigned compare also catches a negative count, whose
    // unsigned reinterpretation is huge).
    const cm_value *wc = cm_const_int_u64(c->module, cm_value_type(r), w);
    const cm_value *bad = cm_build_icmp(c->b, CM_ICMP_UGE, r, wc);
    ub_emit_check(c, bad, e, "__ubsan_handle_shift_oob");
}

// Null + alignment check for a pointer about to be loaded/stored through.
// `align` is the access's required alignment (1 => no alignment constraint).
static void ub_check_ptr_access(cm_lower_ctx *c, cm_ast_node *node,
                                const cm_value *ptr, uint32_t align) {
    if (!ptr) return;
    const cm_type *pt = cm_value_type(ptr);
    if (!pt || pt->kind != CM_TY_PTR) return;
    const cm_type *i64 = cm_ty_int(c->module, 64);
    const cm_value *pi = nullptr;
    if (c->sanitize & CM_SAN_NULL) {
        const cm_value *nul = cm_const_null(c->module, pt);
        const cm_value *isn = cm_build_icmp(c->b, CM_ICMP_EQ, ptr, nul);
        ub_emit_check(c, isn, node, "__ubsan_handle_null_deref");
    }
    if ((c->sanitize & CM_SAN_ALIGNMENT) && align > 1u) {
        pi = cm_build_cast(c->b, CM_OP_PTRTOINT, ptr, i64);
        const cm_value *mask = cm_const_int_u64(c->module, i64, align - 1u);
        const cm_value *lowbits = cm_build_and(c->b, pi, mask);
        const cm_value *z = cm_const_int_u64(c->module, i64, 0);
        const cm_value *mis = cm_build_icmp(c->b, CM_ICMP_NE, lowbits, z);
        ub_emit_check(c, mis, node, "__ubsan_handle_misaligned");
    }
}

// ===========================================================================
// ASan instrumentation (-fsanitize=address). Before every instrumented memory
// access the lowerer emits an inline shadow probe:
//
//     si    = ptrtoint ptr
//     shadr = (si >> 3) + 0x7fff8000
//     sb    = load i8 [shadr]                       ; shadow byte (signed)
//     if (sb != 0) {                                ; fast path: usually 0
//        last = trunc_i8((si & 7) + size - 1)
//        if (last >= sb)  __asan_report_{load,store}N(si)   ; cold
//     }
//
// `sb` is interpreted as a signed i8: a negative poison code makes `last >= sb`
// false only when last is also negative (never), so we OR in a `sb < 0` test to
// catch full-granule poison. OPT-IN: guarded by CM_SAN_ADDRESS, so the default
// path is untouched.
// ===========================================================================
#define CM_ASAN_SHADOW_OFFSET 0x7fff8000ull

// Get-or-create the void(i64) report handler `__asan_report_<kind><size>`.
static const cm_value *asan_report_ref(cm_lower_ctx *c, bool is_write,
                                       uint32_t size, const cm_type **out_fnty) {
    char nm[40];
    const char *base = is_write ? "__asan_report_store" : "__asan_report_load";
    size_t p = 0;
    while (base[p]) { nm[p] = base[p]; p++; }
    // size suffix (1/2/4/8/16) or "_n"
    if (size == 1 || size == 2 || size == 4 || size == 8 || size == 16) {
        char tmp[4]; size_t tn = 0; uint32_t s = size;
        if (s == 0) tmp[tn++] = '0';
        while (s) { tmp[tn++] = (char)('0' + s % 10u); s /= 10u; }
        while (tn) nm[p++] = tmp[--tn];
    } else { nm[p++] = '_'; nm[p++] = 'n'; }
    nm[p] = '\0';

    cm_func *target = nullptr;
    for (cm_func *f = c->module->funcs; f; f = f->next)
        if (f->name && strcmp(f->name, nm) == 0) { target = f; break; }
    if (!target) {
        const cm_type *vt = cm_ty_void(c->module);
        const cm_type *i64 = cm_ty_int(c->module, 64);
        const cm_type *params[1] = { i64 };
        const cm_type *fnty = cm_ty_func(c->module, vt, params, 1, false);
        target = cm_func_create(c->module, cm_arena_strdup(c->arena, nm),
                                fnty, CM_LINK_EXTERNAL, false);
        if (!target) return nullptr;
    }
    if (out_fnty) *out_fnty = target->type;
    return cm_func_ref(c, target);
}

// Emit the shadow probe + cold report call before an access of `size` bytes at
// `ptr`. Only fires under CM_SAN_ADDRESS.
static void asan_check_access(cm_lower_ctx *c, const cm_value *ptr,
                              uint32_t size, bool is_write) {
    if (!(c->sanitize & CM_SAN_ADDRESS) || !ptr || size == 0) return;
    const cm_type *pt = cm_value_type(ptr);
    if (!pt || pt->kind != CM_TY_PTR) return;
    const cm_type *i64 = cm_ty_int(c->module, 64);
    const cm_type *i8  = cm_ty_int(c->module, 8);

    const cm_value *si = cm_build_cast(c->b, CM_OP_PTRTOINT, ptr, i64);
    // shadow address = (si >> 3) + OFFSET
    const cm_value *three = cm_const_int_u64(c->module, i64, 3);
    const cm_value *sh = cm_build_lshr(c->b, si, three, 0);
    const cm_value *off = cm_const_int_u64(c->module, i64, CM_ASAN_SHADOW_OFFSET);
    const cm_value *shadr_i = cm_build_add(c->b, sh, off, 0);
    const cm_value *shadr = cm_build_cast(c->b, CM_OP_INTTOPTR, shadr_i, pt);
    const cm_value *sb = cm_build_load(c->b, i8, shadr, 1, 0);   // signed i8

    // Fast path: sb == 0 => fully addressable, skip the detailed test.
    const cm_value *zero8 = cm_const_int_u64(c->module, i8, 0);
    const cm_value *nz = cm_build_icmp(c->b, CM_ICMP_NE, sb, zero8);

    cm_block *slow = mk_block(c, "asan.slow");
    cm_block *cont = mk_block(c, "asan.cont");
    cm_build_condbr(c->b, nz, slow, cont);

    // slow: compute last accessed byte's granule offset and compare to sb.
    cm_builder_set_insert(c->b, slow);
    const cm_value *seven = cm_const_int_u64(c->module, i64, 7);
    const cm_value *lowbits = cm_build_and(c->b, si, seven);
    const cm_value *szm1 = cm_const_int_u64(c->module, i64, size - 1u);
    const cm_value *last64 = cm_build_add(c->b, lowbits, szm1, 0);
    const cm_value *last8 = cm_build_cast(c->b, CM_OP_TRUNC, last64, i8);
    // poison if (sb < 0) || (last8 >= sb)   [signed]
    const cm_value *sneg = cm_build_icmp(c->b, CM_ICMP_SLT, sb, zero8);
    const cm_value *ge   = cm_build_icmp(c->b, CM_ICMP_SGE, last8, sb);
    const cm_value *bad  = cm_build_or(c->b, sneg, ge);

    cm_block *report = mk_block(c, "asan.report");
    cm_build_condbr(c->b, bad, report, cont);
    cm_builder_set_insert(c->b, report);
    const cm_type *fnty = nullptr;
    const cm_value *fn = asan_report_ref(c, is_write, size, &fnty);
    if (fn && fnty) {
        const cm_value *args[1] = { si };
        (void)cm_build_call(c->b, fnty, fn, args, 1, nullptr);
    }
    cm_build_br(c->b, cont);
    cm_builder_set_insert(c->b, cont);
}

// Convenience: ASan-check a scalar access to object type `oty` at `addr`. The
// access size is the type's byte width clamped to the {1,2,4,8,16} fast classes
// (anything else routes to the _n report). No-op unless CM_SAN_ADDRESS.
static void asan_check_typed(cm_lower_ctx *c, const cm_value *addr,
                             const cm_type *oty, bool is_write) {
    if (!(c->sanitize & CM_SAN_ADDRESS) || !addr || !oty) return;
    uint32_t sz = 0;
    switch (oty->kind) {
        case CM_TY_INT: sz = (oty->u.i.bits + 7u) / 8u; break;
        case CM_TY_PTR: sz = 8u; break;
        case CM_TY_FLOAT:
            switch (oty->u.f.fp) {
                case CM_FP_F16: case CM_FP_BF16: sz = 2u; break;
                case CM_FP_F32: sz = 4u; break;
                case CM_FP_F64: sz = 8u; break;
                case CM_FP_F80: sz = 16u; break;   // 80-bit stored in 16 bytes
                case CM_FP_F128: sz = 16u; break;
            }
            break;
        default: return;   // aggregates/void/func: no scalar access here
    }
    if (sz == 0) return;
    asan_check_access(c, addr, sz, is_write);
}

// Emit, at the current insert point (top of main), the global-redzone registry:
// a constant asan_global[] (entries { u64 beg; u64 size; u64 size_rz; ptr name })
// and a call __asan_register_globals(&arr, n). `beg` and `name` are filled by
// relocations against the global's symbol.
static void asan_emit_register_globals(cm_lower_ctx *c) {
    uint32_t n = c->n_asan_globals;
    if (n == 0) return;
    const uint32_t RZ = 32u, ENT = 32u;   // entry size, redzone size
    uint8_t *blob = cm_arena_alloc(c->arena, (size_t)n * ENT, 16);
    memset(blob, 0, (size_t)n * ENT);
    cm_global_reloc *rel = cm_arena_alloc(c->arena,
        (size_t)n * 2u * sizeof *rel, alignof(cm_global_reloc));
    uint32_t nrel = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t *e = blob + (size_t)i * ENT;
        uint64_t sz = c->asan_globals[i].size;
        uint64_t szrz = sz + RZ;
        // off 0: beg (reloc to symbol). off 8: size. off16: size_rz. off24: name.
        for (int b = 0; b < 8; b++) e[8 + b]  = (uint8_t)(sz   >> (b * 8));
        for (int b = 0; b < 8; b++) e[16 + b] = (uint8_t)(szrz >> (b * 8));
        rel[nrel++] = (cm_global_reloc){ .offset = (uint64_t)i * ENT,
            .target_name = c->asan_globals[i].name, .addend = 0 };
    }
    const cm_type *i8 = cm_ty_int(c->module, 8);
    const cm_type *arrT = cm_ty_array(c->module, i8, (uint64_t)n * ENT);
    cm_global *g = cm_global_create(c->module,
        cm_arena_strdup(c->arena, ".Lasan.globals"), arrT, CM_LINK_INTERNAL, false);
    if (!g) return;
    g->init_bytes = blob; g->init_len = (uint64_t)n * ENT; g->align = 16u;
    g->init_relocs = rel; g->n_init_relocs = nrel;
    const cm_value *arr = cm_global_ref(c->module, g);

    // void __asan_register_globals(ptr, i64)
    cm_func *target = nullptr;
    for (cm_func *f = c->module->funcs; f; f = f->next)
        if (f->name && strcmp(f->name, "__asan_register_globals") == 0) {
            target = f; break; }
    if (!target) {
        const cm_type *vt = cm_ty_void(c->module);
        const cm_type *pt = cm_ty_ptr(c->module, 0);
        const cm_type *i64 = cm_ty_int(c->module, 64);
        const cm_type *params[2] = { pt, i64 };
        const cm_type *fnty = cm_ty_func(c->module, vt, params, 2, false);
        target = cm_func_create(c->module,
            cm_arena_strdup(c->arena, "__asan_register_globals"), fnty,
            CM_LINK_EXTERNAL, false);
        if (!target) return;
    }
    const cm_value *fn = cm_func_ref(c, target);
    const cm_type *i64 = cm_ty_int(c->module, 64);
    const cm_value *nc = cm_const_int_u64(c->module, i64, n);
    const cm_value *args[2] = { arr, nc };
    (void)cm_build_call(c->b, target->type, fn, args, 2, nullptr);
}

// Emit a `__asan_init()` call (maps the shadow region). No-args external.
static void asan_emit_init(cm_lower_ctx *c) {
    cm_func *target = nullptr;
    for (cm_func *f = c->module->funcs; f; f = f->next)
        if (f->name && strcmp(f->name, "__asan_init") == 0) { target = f; break; }
    if (!target) {
        const cm_type *vt = cm_ty_void(c->module);
        const cm_type *fnty = cm_ty_func(c->module, vt, nullptr, 0, false);
        target = cm_func_create(c->module, cm_arena_strdup(c->arena, "__asan_init"),
                                fnty, CM_LINK_EXTERNAL, false);
        if (!target) return;
    }
    const cm_value *fn = cm_func_ref(c, target);
    (void)cm_build_call(c->b, target->type, fn, nullptr, 0, nullptr);
}

// Get-or-create the void(i64,i64) stack poison/unpoison helper.
static const cm_value *asan_stack_fn(cm_lower_ctx *c, bool poison,
                                     const cm_type **out_fnty) {
    const char *name = poison ? "__asan_poison_stack_memory"
                              : "__asan_unpoison_stack_memory";
    cm_func *target = nullptr;
    for (cm_func *f = c->module->funcs; f; f = f->next)
        if (f->name && strcmp(f->name, name) == 0) { target = f; break; }
    if (!target) {
        const cm_type *vt = cm_ty_void(c->module);
        const cm_type *i64 = cm_ty_int(c->module, 64);
        const cm_type *params[2] = { i64, i64 };
        const cm_type *fnty = cm_ty_func(c->module, vt, params, 2, false);
        target = cm_func_create(c->module, cm_arena_strdup(c->arena, name),
                                fnty, CM_LINK_EXTERNAL, false);
        if (!target) return nullptr;
    }
    if (out_fnty) *out_fnty = target->type;
    return cm_func_ref(c, target);
}

// Record the slot and poison its trailing redzone [base+objsz_rounded, +rz).
static void asan_poison_stack_slot(cm_lower_ctx *c, const cm_value *slot,
                                   uint32_t objsz, uint32_t rz) {
    if (!(c->sanitize & CM_SAN_ADDRESS) || !slot) return;
    if (c->n_asan_stack == c->cap_asan_stack) {
        uint32_t ncap = c->cap_asan_stack ? c->cap_asan_stack * 2u : 8u;
        void *nb = cm_arena_alloc(c->arena, ncap * sizeof *c->asan_stack,
                                  alignof(typeof(*c->asan_stack)));
        if (c->asan_stack)
            memcpy(nb, c->asan_stack, c->n_asan_stack * sizeof *c->asan_stack);
        c->asan_stack = nb; c->cap_asan_stack = ncap;
    }
    c->asan_stack[c->n_asan_stack].slot = slot;
    c->asan_stack[c->n_asan_stack].objsz = objsz;
    c->asan_stack[c->n_asan_stack].rz = rz;
    c->n_asan_stack++;

    const cm_type *i64 = cm_ty_int(c->module, 64);
    const cm_value *base = cm_build_cast(c->b, CM_OP_PTRTOINT, slot, i64);
    uint32_t off = (objsz + 7u) & ~7u;
    const cm_value *rzaddr = cm_build_add(c->b, base,
        cm_const_int_u64(c->module, i64, off), 0);
    const cm_type *fnty = nullptr;
    const cm_value *fn = asan_stack_fn(c, true, &fnty);
    if (fn && fnty) {
        const cm_value *args[2] = { rzaddr,
            cm_const_int_u64(c->module, i64, rz) };
        (void)cm_build_call(c->b, fnty, fn, args, 2, nullptr);
    }
}

// Before a `ret`, unpoison every recorded stack slot's whole buffer so the
// reused stack memory is clean for the next frame (no stale-poison false pos).
static void asan_unpoison_stack_all(cm_lower_ctx *c) {
    if (!(c->sanitize & CM_SAN_ADDRESS) || c->n_asan_stack == 0) return;
    const cm_type *i64 = cm_ty_int(c->module, 64);
    const cm_type *fnty = nullptr;
    const cm_value *fn = asan_stack_fn(c, false, &fnty);
    if (!fn || !fnty) return;
    for (uint32_t i = 0; i < c->n_asan_stack; i++) {
        const cm_value *base = cm_build_cast(c->b, CM_OP_PTRTOINT,
                                             c->asan_stack[i].slot, i64);
        uint32_t total = ((c->asan_stack[i].objsz + 7u) & ~7u) +
                         c->asan_stack[i].rz;
        const cm_value *args[2] = { base,
            cm_const_int_u64(c->module, i64, total) };
        (void)cm_build_call(c->b, fnty, fn, args, 2, nullptr);
    }
}

// ===========================================================================
// Rvalue lowering.
// ===========================================================================
static const cm_value *lower_rvalue(cm_lower_ctx *c, cm_ast_node *e) {
    if (!e) { lower_errf(c, e, "expression (null)"); return nullptr; }
    switch (e->kind) {
        case CM_AST_INT_LIT: {
            const cm_type *it = expr_cmty(c, e);
            if (!it) return nullptr;
            return const_int_node(c, e, it);
        }
        case CM_AST_BOOL_LIT: {
            const cm_type *it = expr_cmty(c, e);
            if (!it) return nullptr;
            return cm_const_int_u64(c->module, it, e->u.bool_value ? 1u : 0u);
        }
        case CM_AST_CHAR_LIT: {
            const cm_type *it = expr_cmty(c, e);
            if (!it) return nullptr;
            return cm_const_int_u64(c->module, it, e->u.lit.v.u64);
        }
        case CM_AST_STRING_LIT: {
            // Emit/intern a .rodata-style constant holding the decoded code
            // units (NUL included by the decoder); the rvalue is its address.
            const uint8_t *bytes = (const uint8_t *)e->u.lit.units;
            uint64_t len = (uint64_t)e->u.lit.unit_count *
                           (e->u.lit.unit_size ? e->u.lit.unit_size : 1u);
            if (!bytes || len == 0) { lower_errf(c, e, "string literal (empty)");
                                      return nullptr; }
            return lower_string_global(c, bytes, len);
        }
        case CM_AST_SIZEOF:
        case CM_AST_ALIGNOF: {
            int64_t v;
            if (!lower_eval_iconst(c, e, &v)) {
                lower_errf(c, e, e->kind == CM_AST_ALIGNOF ? "alignof" : "sizeof");
                return nullptr;
            }
            const cm_type *rt = expr_cmty(c, e);
            if (!rt) return nullptr;
            return cm_const_int_u64(c->module, rt, (uint64_t)v);
        }
        case CM_AST_COND: {
            // a ? b : c — evaluate exactly one arm; merge via a stack slot.
            cm_ast_node *cnd = kid(e, 0), *tn = kid(e, 1), *fn = kid(e, 2);
            const cm_value *cv = lower_rvalue(c, cnd);
            if (!cv) return nullptr;
            const cm_value *c1 = to_i1(c, cv);
            const cm_type *rt = e->type ? map_type(c, e->type, e) : nullptr;
            bool is_void = !rt || rt->kind == CM_TY_VOID;
            // Aggregate result: each arm yields an ADDRESS; the merge slot holds
            // the value, copied byte-wise (the ternary's value is the slot's
            // address, per the aggregate-rvalue == address invariant).
            bool is_agg = rt && (rt->kind == CM_TY_STRUCT || rt->kind == CM_TY_ARRAY);
            uint32_t aggsz = is_agg && e->type ? fe_size_of(c, e->type) : 0u;
            cm_value *slot = nullptr; uint32_t al = 1u;
            if (!is_void) {
                al = e->type ? fe_align_of(c, e->type) : 1u;
                slot = cm_build_alloca(c->b, rt, nullptr, al);
            }
            cm_block *tb = mk_block(c, "cond.true");
            cm_block *fb = mk_block(c, "cond.false");
            cm_block *cont = mk_block(c, "cond.end");
            cm_build_condbr(c->b, c1, tb, fb);

            cm_builder_set_insert(c->b, tb);
            const cm_value *tv = lower_rvalue(c, tn);
            if (!tv) return nullptr;
            if (!is_void) {
                if (is_agg) {
                    emit_mem_copy(c, slot, tv, aggsz, al);
                } else {
                    if (cm_value_type(tv) != rt)
                        tv = lower_conv(c, tn, tv, tn->type ? tn->type : e->type,
                                        e->type);
                    if (!tv) return nullptr;
                    cm_build_store(c->b, tv, slot, al, 0);
                }
            }
            if (!cur_terminated(c)) cm_build_br(c->b, cont);

            cm_builder_set_insert(c->b, fb);
            const cm_value *fv = lower_rvalue(c, fn);
            if (!fv) return nullptr;
            if (!is_void) {
                if (is_agg) {
                    emit_mem_copy(c, slot, fv, aggsz, al);
                } else {
                    if (cm_value_type(fv) != rt)
                        fv = lower_conv(c, fn, fv, fn->type ? fn->type : e->type,
                                        e->type);
                    if (!fv) return nullptr;
                    cm_build_store(c->b, fv, slot, al, 0);
                }
            }
            if (!cur_terminated(c)) cm_build_br(c->b, cont);

            cm_builder_set_insert(c->b, cont);
            if (is_void) return cm_const_int_u64(c->module, cm_ty_int(c->module, 32), 0);
            if (is_agg) return slot;
            return cm_build_load(c->b, rt, slot, al, 0);
        }
        case CM_AST_FLOAT_LIT: {
            const cm_type *ft = expr_cmty(c, e);
            if (!ft || ft->kind != CM_TY_FLOAT) {
                lower_errf(c, e, "float literal"); return nullptr;
            }
            cm_apfloat_format fmt =
                ft->u.f.fp == CM_FP_F32 ? CM_APFLOAT_BINARY32 :
                ft->u.f.fp == CM_FP_F80 ? CM_APFLOAT_X87_F80  :
                ft->u.f.fp == CM_FP_F128 ? CM_APFLOAT_BINARY128 :
                                          CM_APFLOAT_BINARY64;
            // The scanner leaves lit.v.f64 == 0 (value pending decode); decode the
            // raw spelling here with the softfloat core, mirroring cm_sema_const's
            // constant-expression path, so any float literal in any expression
            // context gets its true value (not 0).
            const cm_literal *lit = &e->u.lit;
            size_t rlen = 0;
            const char *raw = lit->raw ? cm_intern_str(c->in, lit->raw, &rlen)
                                       : nullptr;
            if (raw && rlen) {
                size_t scan = rlen;
                while (scan > 0) {
                    char ch = raw[scan - 1];
                    if (ch == 'f' || ch == 'F' || ch == 'l' || ch == 'L' ||
                        ch == 'd' || ch == 'D') scan--;
                    else break;
                }
                cm_apfloat f; cm_status st;
                if (lit->flags & CM_LITF_HEX)
                    st = cm_apfloat_from_hex(raw, scan, fmt, CM_RM_NEAREST_EVEN, &f);
                else
                    st = cm_apfloat_from_decimal(raw, scan, fmt, CM_RM_NEAREST_EVEN, &f);
                if (st == CM_OK) return cm_const_fp(c->module, ft, f);
            }
            cm_apfloat v = cm_apfloat_from_double(c, e->u.lit.v.f64, fmt);
            return cm_const_fp(c->module, ft, v);
        }
        case CM_AST_NULLPTR: {
            const cm_type *pt = expr_cmty(c, e);
            if (!pt) return nullptr;
            return cm_const_null(c->module, pt);
        }
        case CM_AST_DECLREF: {
            const cm_lower_binding *bd = binds_find(c, e->u.declref.name);
            if (!bd) {
                // An enum constant is a compile-time integer, not an object: fold
                // it to a constant of its (enum's underlying) integer type rather
                // than emitting an undefined symbol reference.
                cm_fe_type *et = e->type ? cm_type_canonical(c->types, e->type)
                                         : nullptr;
                if (et && et->kind == CM_TYPE_ENUM) {
                    int64_t ev;
                    if (lower_eval_enum_const(c, et, e->u.declref.name, &ev)) {
                        const cm_type *it = map_type(c, et, e);
                        if (it) return cm_const_int_u64(c->module, it, (uint64_t)ev);
                    }
                }
                // Module-level object. A function name decays to its address (the
                // CM_VAL_GLOBAL pointer itself, no load); a data object is loaded.
                const cm_type *obj_ty = nullptr; uint32_t al = 1u;
                const cm_value *addr = lower_global_ref(c, e, &obj_ty, &al);
                if (!addr) return nullptr;
                if (obj_ty && obj_ty->kind == CM_TY_FUNC) return addr;
                // An aggregate object as an rvalue: its ADDRESS (it is copied by
                // the consuming context, e.g. struct assignment), never loaded.
                if (obj_ty && (obj_ty->kind == CM_TY_ARRAY ||
                               obj_ty->kind == CM_TY_STRUCT)) return addr;
                return cm_build_load(c->b, obj_ty, addr, al,
                                     lower_access_volatile(c, e));
            }
            if (bd->obj_ty && (bd->obj_ty->kind == CM_TY_ARRAY ||
                               bd->obj_ty->kind == CM_TY_STRUCT))
                return bd->slot;   // aggregate rvalue == its address
            return cm_build_load(c->b, bd->obj_ty, bd->slot, bd->align,
                                 lower_access_volatile(c, e));
        }
        case CM_AST_IMPLICIT_CONV: case CM_AST_CAST: {
            // IMPLICIT_CONV wraps its operand as the sole child; an explicit
            // CM_AST_CAST has [type-expr, operand], so the operand is the LAST
            // child in both spellings.
            cm_ast_node *sub = kid(e, e->kid_count ? e->kid_count - 1 : 0);
            if (!sub) { lower_errf(c, e, "cast (no operand)"); return nullptr; }
            // A function-designator decaying to a pointer: lower the designator,
            // which yields the function's address (a CM_VAL_GLOBAL func ref).
            // That pointer IS the function-pointer value; no conversion needed.
            if (sub->type) {
                cm_fe_type *sd = cm_type_canonical(c->types, sub->type);
                if (sd && sd->kind == CM_TYPE_FUNCTION)
                    return lower_rvalue(c, sub);
            }
            const cm_value *v = lower_rvalue(c, sub);
            if (!v) return nullptr;
            return lower_conv(c, e, v, sub->type, e->type);
        }
        case CM_AST_MEMBER: {
            const cm_type *oty; uint32_t al; cm_member *mem = nullptr;
            const cm_value *addr = lower_member_addr(c, e, &oty, &al, &mem);
            if (!addr || !oty) return nullptr;
            // Aggregate-typed member as an rvalue: at -O0 within a single
            // function this only arises when the whole aggregate is copied; the
            // caller (struct assignment) wants its ADDRESS, not a scalar load.
            if (oty->kind == CM_TY_ARRAY || oty->kind == CM_TY_STRUCT)
                return addr;
            asan_check_typed(c, addr, oty, false);
            const cm_value *v = cm_build_load(c->b, oty, addr, al,
                                              lower_access_volatile(c, e));
            // Bit-field: extract the field's bits from the loaded storage unit,
            // sign- or zero-extending to the unit width, then narrow/widen to the
            // expression's (integer-promoted) type — a bit-field of a wide type
            // (e.g. `long long:12`) promotes to `int`, so the extracted i64 must
            // be truncated to i32 to match the node type used by callers.
            if (v && mem && mem->bit_width > 0) {
                v = bitfield_extract(c, v, mem->bit_offset, mem->bit_width,
                                     fe_is_signed(c, mem->type));
                if (v && e->type) {
                    const cm_type *et = map_type(c, e->type, e);
                    if (et && et->kind == CM_TY_INT && cm_value_type(v) != et)
                        v = lower_conv_cmir(c, e, v, et,
                                            fe_is_signed(c, mem->type));
                }
            }
            return v;
        }
        case CM_AST_ARRAY_SUB: {
            const cm_type *oty; uint32_t al;
            const cm_value *addr = lower_lvalue(c, e, &oty, &al);
            if (!addr || !oty) return nullptr;
            // Aggregate element (array of structs / multidim): yield its address.
            if (oty->kind == CM_TY_ARRAY || oty->kind == CM_TY_STRUCT)
                return addr;
            asan_check_typed(c, addr, oty, false);
            return cm_build_load(c->b, oty, addr, al,
                                 lower_access_volatile(c, e));
        }
        case CM_AST_UNARY:
            return lower_unary(c, e);
        case CM_AST_BINARY:
            return lower_binary(c, e);
        case CM_AST_CALL:
            return lower_call(c, e);
        case CM_AST_ASSIGN: {
            cm_ast_node *lhs = kid(e, 0), *rhs = kid(e, 1);
            const cm_type *oty; uint32_t al;
            // Bit-field destination: load the storage unit, splice the new field
            // value in (read-modify-write), store the unit back. Handles both `=`
            // and compound `OP=` (which first reads the current field value).
            cm_member *bfm = nullptr;
            const cm_value *bfaddr = (lhs->kind == CM_AST_MEMBER)
                ? lower_member_addr(c, lhs, &oty, &al, &bfm) : nullptr;
            if (bfaddr && bfm && bfm->bit_width > 0 && oty &&
                oty->kind == CM_TY_INT) {
                uint32_t vfb = lower_access_volatile(c, lhs);
                const cm_value *unit = cm_build_load(c->b, oty, bfaddr, al, vfb);
                if (!unit) return nullptr;
                bool sgn = fe_is_signed(c, bfm->type);
                const cm_value *newfield;
                if (e->u.binop.op == CM_TOK_EQ) {
                    const cm_value *rv = lower_rvalue(c, rhs);
                    if (!rv) return nullptr;
                    if (cm_value_type(rv) != oty)
                        rv = lower_conv_cmir(c, rhs, rv, oty,
                                             expr_is_signed(c, rhs));
                    if (!rv) return nullptr;
                    newfield = rv;
                } else {
                    cm_tokkind bop;
                    if (!compound_base_op(e->u.binop.op, &bop)) {
                        lower_errf(c, e, "bit-field compound assignment");
                        return nullptr;
                    }
                    const cm_value *cur = bitfield_extract(
                        c, unit, bfm->bit_offset, bfm->bit_width, sgn);
                    const cm_value *rv = lower_rvalue(c, rhs);
                    if (!cur || !rv) return nullptr;
                    if (cm_value_type(rv) != oty)
                        rv = lower_conv_cmir(c, rhs, rv, oty,
                                             expr_is_signed(c, rhs));
                    if (!rv) return nullptr;
                    newfield = apply_arith(c, e, bop, cur, rv, false, sgn);
                    if (!newfield) return nullptr;
                }
                const cm_value *nu = bitfield_insert(
                    c, unit, newfield, bfm->bit_offset, bfm->bit_width);
                if (!nu) return nullptr;
                cm_build_store(c->b, nu, bfaddr, al, vfb);
                // Value of the assignment is the stored field, re-extracted so
                // truncation/sign-extension matches a subsequent read.
                return bitfield_extract(c, nu, bfm->bit_offset, bfm->bit_width,
                                        sgn);
            }
            const cm_value *addr = lower_lvalue(c, lhs, &oty, &al);
            if (!addr || !oty) return nullptr;
            // Volatile MMIO destination: every load/store this assignment emits
            // through `addr` must carry the volatile barrier flag.
            uint32_t vf = lower_access_volatile(c, lhs);

            if (e->u.binop.op == CM_TOK_EQ) {
                // Aggregate assignment: byte-copy from the rhs object's address
                // (the rhs is an lvalue: another struct/array variable or member)
                // rather than scalar load+store.
                if (oty->kind == CM_TY_ARRAY || oty->kind == CM_TY_STRUCT) {
                    // The rhs source address: an lvalue (struct/member) or a
                    // struct-returning call (yields its sret pointer). Use
                    // lower_rvalue so both spellings produce the source address.
                    const cm_value *raddr = lower_rvalue(c, rhs);
                    if (!raddr) return nullptr;
                    // The lhs frontend type carries the laid-out (padded) size.
                    uint32_t sz = lhs->type ? fe_size_of(c, lhs->type) : 0u;
                    if (sz == 0) { lower_errf(c, e, "aggregate assignment (unsized)");
                                   return nullptr; }
                    emit_mem_copy(c, addr, raddr, sz, al ? al : 1u);
                    return raddr;   // value of an aggregate assignment (address)
                }
                const cm_value *val = lower_rvalue(c, rhs);
                if (!val) return nullptr;
                asan_check_typed(c, addr, oty, true);
                cm_build_store(c->b, val, addr, al, vf);
                return val;   // the value of an assignment expression
            }

            // Compound assignment `lhs OP= rhs`: load lhs, apply OP, store back.
            // At -O0 we operate at the object type's width (the operands carry
            // the C-arithmetic-converted types via sema's implicit-conv nodes).
            cm_tokkind base;
            if (!compound_base_op(e->u.binop.op, &base)) {
                lower_errf(c, e, "compound assignment");
                return nullptr;
            }
            asan_check_typed(c, addr, oty, true);
            const cm_value *cur = cm_build_load(c->b, oty, addr, al, vf);
            const cm_value *rv  = lower_rvalue(c, rhs);
            if (!cur || !rv) return nullptr;

            // Pointer arithmetic compound assignment `p += n` / `p -= n`: GEP
            // the loaded pointer by the (possibly negated) integer index scaled
            // by the pointee size, then store the new pointer back. Mirrors the
            // binary `p + n` path; never an integer add at pointer width.
            if (oty->kind == CM_TY_PTR &&
                (base == CM_TOK_PLUS || base == CM_TOK_MINUS)) {
                cm_fe_type *lf = lhs->type ? cm_type_canonical(c->types, lhs->type)
                                           : nullptr;
                cm_fe_type *pe = (lf && lf->kind == CM_TYPE_POINTER)
                                     ? lf->u.ptr.pointee
                                     : (lf && lf->kind == CM_TYPE_ARRAY)
                                         ? lf->u.array.elem : nullptr;
                const cm_type *et = pe ? map_type(c, pe, e)
                                       : cm_ty_int(c->module, 8);
                if (!et) return nullptr;
                const cm_value *iv = rv;
                if (base == CM_TOK_MINUS) {
                    const cm_value *z = const_zero(c, cm_value_type(iv));
                    iv = cm_build_sub(c->b, z, iv, 0);
                    if (!iv) return nullptr;
                }
                const cm_value *naddr = cm_build_gep(c->b, et, cur, &iv, 1, 0);
                if (!naddr) { lower_errf(c, e, "pointer compound assign (gep)");
                              return nullptr; }
                cm_build_store(c->b, naddr, addr, al, vf);
                return naddr;
            }

            bool flt = expr_is_float(c, lhs) || expr_is_float(c, rhs);
            bool sgn = expr_is_signed(c, lhs);
            // The op runs at the object's width: load `cur` is already `oty`, but
            // the rhs may carry a narrower/wider scalar (e.g. `long *= 2` where the
            // literal is `int`). Reconcile `rv` to `oty` so the binop operands share
            // one type (§11.1). Signedness of any widening follows the rhs.
            if (cm_value_type(rv) != oty) {
                const cm_value *cv =
                    lower_conv_cmir(c, rhs, rv, oty, expr_is_signed(c, rhs));
                if (!cv) return nullptr;
                rv = cv;
            }
            const cm_value *res = apply_arith(c, e, base, cur, rv, flt, sgn);
            if (!res) return nullptr;
            cm_build_store(c->b, res, addr, al, vf);
            return res;
        }
        case CM_AST_COMPOUND_LIT: {
            const cm_type *oty; uint32_t al;
            const cm_value *addr = lower_compound_lit(c, e, &oty, &al);
            if (!addr || !oty) return nullptr;
            // Aggregate compound literal as an rvalue: its ADDRESS (copied by the
            // consuming context), matching DECLREF/MEMBER aggregate handling.
            if (oty->kind == CM_TY_ARRAY || oty->kind == CM_TY_STRUCT)
                return addr;
            return cm_build_load(c->b, oty, addr, al, 0);
        }
        case CM_AST_COMMA: {
            (void)lower_rvalue(c, kid(e, 0));
            return lower_rvalue(c, kid(e, 1));
        }
        case CM_AST_STMT_EXPR: {
            // GNU ({ stmts; value; }): lower the compound body; the construct's
            // value is the rvalue of the final expression-statement (if any).
            cm_ast_node *body = kid(e, 0);
            if (!body || body->kind != CM_AST_COMPOUND) {
                lower_errf(c, e, "stmt-expr (malformed body)");
                return nullptr;
            }
            uint32_t mark = c->nbinds;             // scope enter
            const cm_value *val = nullptr;
            for (uint32_t i = 0; i < body->kid_count; i++) {
                cm_ast_node *bi = body->kids[i];
                bool is_last = (i + 1 == body->kid_count);
                if (cur_terminated(c) && !stmt_is_label(bi)) continue;
                if (is_last && bi && bi->kind == CM_AST_EXPR_STMT &&
                    bi->kid_count > 0 && bi->kids[0]) {
                    val = lower_rvalue(c, bi->kids[0]);
                    if (!val && !c->had_error) {
                        lower_errf(c, e, "stmt-expr (value)");
                        return nullptr;
                    }
                } else {
                    if (lower_stmt(c, bi) != CM_OK) return nullptr;
                }
            }
            c->nbinds = mark;                      // scope leave
            return val;
        }
        case CM_AST_LABEL_ADDR: {
            // &&label (GNU): encode as the label's stable index, as a void*. The
            // matching `goto *e` switches on this integer over the label blocks.
            uint32_t idx = addr_label_index(c, e->u.declref.name);
            const cm_type *iptr = cm_ty_int(c->module, 64);
            const cm_type *pty  = cm_ty_ptr(c->module, 0);
            const cm_value *iv = cm_const_int_u64(c->module, iptr, idx);
            return cm_build_cast(c->b, CM_OP_INTTOPTR, iv, pty);
        }
        case CM_AST_ERROR:
            lower_errf(c, e, "error node");
            return nullptr;
        default:
            lower_errf(c, e, cm_ast_kind_name(e->kind));
            return nullptr;
    }
}

// ===========================================================================
// Statement lowering.
// ===========================================================================
static cm_status lower_stmt(cm_lower_ctx *c, cm_ast_node *s);

// Store the scalar value of `expr` (converted to declared scalar type `fe`/CMIR
// `oty`) at byte offset `off` from base pointer `base`. Helper for aggregate
// initializer element stores.
static cm_status store_scalar_at(cm_lower_ctx *c, const cm_value *base,
                                 uint32_t off, cm_fe_type *fe,
                                 const cm_type *oty, uint32_t al,
                                 cm_ast_node *expr) {
    const cm_type *i8 = cm_ty_int(c->module, 8);
    const cm_type *i64idx = cm_ty_int(c->module, 64);
    const cm_value *idx = cm_const_int_u64(c->module, i64idx, off);
    const cm_value *p = cm_build_gep(c->b, i8, base, &idx, 1, 0);
    if (!p) return CM_ERR_UNSUPPORTED;
    if (!expr->type) expr->type = fe;
    const cm_value *v = lower_rvalue(c, expr);
    if (!v) return CM_ERR_UNSUPPORTED;
    if (cm_value_type(v) != oty) {
        const cm_value *cv = lower_conv(c, expr, v, expr->type ? expr->type : fe, fe);
        if (!cv) return CM_ERR_UNSUPPORTED;
        v = cv;
    }
    cm_build_store(c->b, v, p, al, 0);
    return CM_OK;
}

// Zero-fill `nbytes` at byte offset `off` from `base` (for omitted aggregate
// elements / trailing members). Straight-line stores in 8/4/2/1 chunks.
static void zero_fill_at(cm_lower_ctx *c, const cm_value *base, uint32_t off,
                         uint32_t nbytes, uint32_t align) {
    const cm_type *i8 = cm_ty_int(c->module, 8);
    const cm_type *i64idx = cm_ty_int(c->module, 64);
    uint32_t chunk = (align >= 8) ? 8u : (align >= 4) ? 4u : (align >= 2) ? 2u : 1u;
    uint32_t p = 0;
    while (p < nbytes) {
        uint32_t step = chunk;
        while (step > (nbytes - p)) step >>= 1;
        if (step == 0) step = 1;
        const cm_type *it = cm_ty_int(c->module, step * 8u);
        const cm_value *idx = cm_const_int_u64(c->module, i64idx, off + p);
        const cm_value *dp = cm_build_gep(c->b, i8, base, &idx, 1, 0);
        cm_build_store(c->b, const_zero(c, it), dp, step, 0);
        p += step;
    }
}

// Resolve a designator CHAIN (e.g. `.u.vreg`, `[3].x`, `.a[2]`) against an
// aggregate type. `desig[0..n)` are CM_AST_DESIGNATOR_FIELD / _INDEX nodes; the
// chain descends through nested members/array elements. On success returns the
// innermost frontend type and accumulates the byte offset (relative to the
// enclosing aggregate `fe`) into *out_off. Returns null on any unsupported or
// malformed component (caller emits a clean "not yet lowered" diagnostic).
static cm_fe_type *resolve_designator_chain(cm_lower_ctx *c, cm_fe_type *fe,
                                            cm_ast_node **desig, uint32_t n,
                                            uint32_t *out_off) {
    uint32_t off = 0;
    cm_fe_type *cur = fe;
    for (uint32_t di = 0; di < n; ++di) {
        cm_fe_type *cd = cm_type_canonical(c->types, cur);
        if (!cd) return nullptr;
        cm_ast_node *dz = desig[di];
        if (dz->kind == CM_AST_DESIGNATOR_FIELD) {
            if (cd->kind != CM_TYPE_STRUCT && cd->kind != CM_TYPE_UNION)
                return nullptr;
            uint32_t nm = cd->u.record.member_count;
            uint32_t found = nm;
            for (uint32_t k = 0; k < nm; ++k) {
                if (cd->u.record.members[k].name == dz->u.declref.name) {
                    found = k; break;
                }
            }
            if (found == nm) return nullptr;
            cm_member *m = &cd->u.record.members[found];
            off += (m->offset != CM_SIZE_UNKNOWN) ? m->offset : 0u;
            cur = m->type;
        } else if (dz->kind == CM_AST_DESIGNATOR_INDEX) {
            if (cd->kind != CM_TYPE_ARRAY) return nullptr;
            uint64_t ix = 0;
            if (!fold_int_const(dz->kid_count ? dz->kids[0] : nullptr, &ix))
                return nullptr;
            cm_fe_type *et = cd->u.array.elem;
            off += (uint32_t)ix * fe_size_of(c, et);
            cur = et;
        } else {
            return nullptr;
        }
    }
    *out_off = off;
    return cur;
}

// Store the value `val` at byte offset `off` from `base`, where the target has
// frontend type `ft`. Dispatches to a scalar store or a recursive aggregate
// init depending on `ft`. `outer_al` is the enclosing object's alignment, used
// as a conservative bound for nested stores.
static cm_status lower_init_at(cm_lower_ctx *c, const cm_value *base,
                               uint32_t off, cm_fe_type *ft,
                               uint32_t outer_al, cm_ast_node *val);

// Find the leftmost scalar subobject of an aggregate type `agg`, accumulating
// its byte offset into *out_off. Used for brace-elided scalar initialization of
// an aggregate member/element: `(struct{struct{int x;} a;}){ 0 }` initializes
// the leftmost scalar (a.x) with the scalar; the surrounding object is already
// zero-filled. Returns the scalar leaf's frontend type, or null for an empty
// aggregate (nothing to store).
static cm_fe_type *leftmost_scalar_leaf(cm_lower_ctx *c, cm_fe_type *agg,
                                        uint32_t *out_off) {
    cm_fe_type *d = cm_type_canonical(c->types, agg);
    while (d) {
        if (d->kind == CM_TYPE_STRUCT || d->kind == CM_TYPE_UNION) {
            if (d->u.record.member_count == 0) return nullptr;
            cm_member *m = &d->u.record.members[0];
            if (m->offset != CM_SIZE_UNKNOWN) *out_off += m->offset;
            d = cm_type_canonical(c->types, m->type);
            continue;
        }
        if (d->kind == CM_TYPE_ARRAY) {
            d = cm_type_canonical(c->types, d->u.array.elem);
            continue;   // element offset 0
        }
        return d;   // scalar leaf
    }
    return nullptr;
}

// Lower an initializer for an AGGREGATE object held at `base` (a pointer to the
// alloca), of frontend type `fe` / CMIR type `obj`. Handles: copy-init from
// another aggregate lvalue (`= other`), and positional brace lists for structs
// and arrays (recursing into nested aggregate members/elements). Omitted tail
// elements are zero-filled (C requires zero-init of the remainder). Designated
// initializers and other shapes outside this slice produce a clean
// `not yet lowered` error. `base`'s region is `fe`-sized.
static cm_status lower_aggregate_init(cm_lower_ctx *c, const cm_value *base,
                                      cm_fe_type *fe, const cm_type *obj,
                                      uint32_t al, cm_ast_node *init) {
    (void)obj;
    uint32_t total = fe_size_of(c, fe);
    // Copy-init: `struct S a = expr;` where expr is not a brace list. The source
    // may be an lvalue (another struct/member) OR a struct-returning call; in
    // both cases lower_rvalue yields the source object's ADDRESS (aggregate
    // rvalue == address, and a struct-returning call returns its sret pointer).
    if (init->kind != CM_AST_INIT_LIST) {
        const cm_value *src = lower_rvalue(c, init);
        if (!src) return CM_ERR_UNSUPPORTED;
        if (total == 0) { lower_errf(c, init, "aggregate copy-init (unsized)");
                          return CM_ERR_UNSUPPORTED; }
        emit_mem_copy(c, base, src, total, al ? al : 1u);
        return CM_OK;
    }

    cm_fe_type *d = cm_type_canonical(c->types, fe);
    if (!d) { lower_errf(c, init, "aggregate initializer (untyped)"); return CM_ERR_UNSUPPORTED; }

    // Empty braces `{}` / `{0}`-style: zero the whole object first, then fill.
    // We zero-fill the entire region up front so any omitted element is zero,
    // then overwrite the provided positional elements. Simple and correct.
    if (total) zero_fill_at(c, base, 0, total, al ? al : 1u);
    if (init->kid_count == 0) return CM_OK;

    if (d->kind == CM_TYPE_ARRAY) {
        cm_fe_type *et = d->u.array.elem;
        uint32_t esz = fe_size_of(c, et);
        if (esz == 0) { lower_errf(c, init, "array initializer (unsized element)");
                        return CM_ERR_UNSUPPORTED; }
        const cm_type *eoty = map_type(c, et, init);
        if (!eoty) return CM_ERR_UNSUPPORTED;
        uint32_t eal = fe_align_of(c, et);
        cm_fe_type *ed = cm_type_canonical(c->types, et);
        bool elem_agg = ed && (ed->kind == CM_TYPE_STRUCT ||
                               ed->kind == CM_TYPE_UNION ||
                               ed->kind == CM_TYPE_ARRAY);
        // `pos` is the next array index to fill; an `[i]` designator repositions
        // it (subsequent undesignated elements continue from there, per C).
        uint32_t pos = 0;
        for (uint32_t i = 0; i < init->kid_count; ++i) {
            cm_ast_node *el = init->kids[i];
            if (el && el->kind == CM_AST_DESIGNATED_INIT) {
                if (el->kid_count < 2) {
                    lower_errf(c, el, "designated initializer (array shape)");
                    return CM_ERR_UNSUPPORTED;
                }
                cm_ast_node *dz = el->kids[0];
                if (dz->kind != CM_AST_DESIGNATOR_INDEX) {
                    lower_errf(c, el, "designated initializer (array shape)");
                    return CM_ERR_UNSUPPORTED;
                }
                uint64_t ix = 0;
                if (!fold_int_const(dz->kid_count ? dz->kids[0] : nullptr, &ix)) {
                    lower_errf(c, dz, "array designator (non-constant index)");
                    return CM_ERR_UNSUPPORTED;
                }
                pos = (uint32_t)ix;
                cm_ast_node *val = el->kids[el->kid_count - 1];
                uint32_t ndesig = el->kid_count - 1;
                if (ndesig > 1) {
                    // Nested chain like `[i].field = x`: descend from the element
                    // type and init at the resolved sub-offset.
                    uint32_t sub_off = 0;
                    cm_fe_type *tgt = resolve_designator_chain(
                        c, et, &el->kids[1], ndesig - 1, &sub_off);
                    if (!tgt) {
                        lower_errf(c, el, "designated initializer (array shape)");
                        return CM_ERR_UNSUPPORTED;
                    }
                    cm_status st = lower_init_at(c, base, pos * esz + sub_off,
                                                 tgt, eal, val);
                    if (st != CM_OK) return st;
                    pos++;
                    continue;
                }
                el = val;
            }
            uint32_t off = pos * esz;
            bool ael_is_scalar = el->type &&
                cm_type_is_scalar(cm_type_canonical(c->types, el->type));
            if (elem_agg && el->kind != CM_AST_INIT_LIST && ael_is_scalar) {
                // Brace elision: a scalar initializing an aggregate element fills
                // that element's leftmost scalar subobject (C23 6.7.10p20).
                uint32_t leaf_off = off;
                cm_fe_type *leaf = leftmost_scalar_leaf(c, et, &leaf_off);
                if (leaf) {
                    const cm_type *loty = map_type(c, leaf, init);
                    if (!loty) return CM_ERR_UNSUPPORTED;
                    cm_status st = store_scalar_at(c, base, leaf_off, leaf, loty,
                                                   eal, el);
                    if (st != CM_OK) return st;
                }
            } else if (elem_agg) {
                const cm_type *i8 = cm_ty_int(c->module, 8);
                const cm_type *i64idx = cm_ty_int(c->module, 64);
                const cm_value *idx = cm_const_int_u64(c->module, i64idx, off);
                const cm_value *p = cm_build_gep(c->b, i8, base, &idx, 1, 0);
                if (!p) return CM_ERR_UNSUPPORTED;
                cm_status st = lower_aggregate_init(c, p, et, eoty, eal, el);
                if (st != CM_OK) return st;
            } else {
                cm_ast_node *ve = el;
                if (ve->kind == CM_AST_INIT_LIST && ve->kid_count == 1)
                    ve = ve->kids[0];   // { x } around a scalar element
                cm_status st = store_scalar_at(c, base, off, et, eoty, eal, ve);
                if (st != CM_OK) return st;
            }
            pos++;
        }
        return CM_OK;
    }

    if (d->kind == CM_TYPE_STRUCT || d->kind == CM_TYPE_UNION) {
        uint32_t nm = d->u.record.member_count;
        // `pos` is the next member index to fill; a `.field` designator repositions
        // it. A union with a designator selects the named member directly.
        uint32_t pos = 0;
        for (uint32_t i = 0; i < init->kid_count; ++i) {
            cm_ast_node *el = init->kids[i];
            if (el && el->kind == CM_AST_DESIGNATED_INIT) {
                // Designation: a chain of designators ([...] / .field) followed
                // by the initializer value (the last kid). The first component
                // must be a field selecting a member of THIS struct/union; any
                // further components descend into that member (e.g. `.u.vreg`).
                if (el->kid_count < 2) {
                    lower_errf(c, el, "designated initializer (struct shape)");
                    return CM_ERR_UNSUPPORTED;
                }
                cm_ast_node *dz = el->kids[0];
                if (dz->kind != CM_AST_DESIGNATOR_FIELD) {
                    lower_errf(c, el, "designated initializer (struct shape)");
                    return CM_ERR_UNSUPPORTED;
                }
                uint32_t found = nm;
                for (uint32_t k = 0; k < nm; ++k) {
                    if (d->u.record.members[k].name == dz->u.declref.name) {
                        found = k; break;
                    }
                }
                if (found == nm) {
                    lower_errf(c, dz, "field designator (unknown member)");
                    return CM_ERR_UNSUPPORTED;
                }
                pos = found;
                cm_ast_node *val = el->kids[el->kid_count - 1];
                uint32_t ndesig = el->kid_count - 1;
                if (ndesig > 1) {
                    // Nested designator chain: resolve the full path to a byte
                    // offset and target type, then init there directly.
                    cm_member *m0 = &d->u.record.members[found];
                    uint32_t base_off =
                        (m0->offset != CM_SIZE_UNKNOWN) ? m0->offset : 0u;
                    uint32_t sub_off = 0;
                    cm_fe_type *tgt = resolve_designator_chain(
                        c, m0->type, &el->kids[1], ndesig - 1, &sub_off);
                    if (!tgt) {
                        lower_errf(c, el, "designated initializer (struct shape)");
                        return CM_ERR_UNSUPPORTED;
                    }
                    cm_status st = lower_init_at(c, base, base_off + sub_off,
                                                 tgt, al, val);
                    if (st != CM_OK) return st;
                    pos++;
                    if (d->kind == CM_TYPE_UNION) break;
                    continue;
                }
                el = val;
            }
            // Skip unnamed (padding) bit-fields: they consume no initializer.
            while (pos < nm && d->u.record.members[pos].bit_width > 0 &&
                   d->u.record.members[pos].name == CM_STRID_NONE)
                pos++;
            if (pos >= nm) break;
            cm_member *m = &d->u.record.members[pos];
            uint32_t off = (m->offset != CM_SIZE_UNKNOWN) ? m->offset : 0u;
            // Bit-field member: read-modify-write the field's bits into the
            // already-zero-filled storage unit (so packed neighbors are kept).
            if (m->bit_width > 0) {
                const cm_type *uoty = map_type(c, m->type, init);
                if (!uoty || uoty->kind != CM_TY_INT) return CM_ERR_UNSUPPORTED;
                uint32_t mal = fe_align_of(c, m->type);
                cm_ast_node *ve = el;
                if (ve->kind == CM_AST_INIT_LIST && ve->kid_count == 1)
                    ve = ve->kids[0];
                const cm_value *rv = lower_rvalue(c, ve);
                if (!rv) return CM_ERR_UNSUPPORTED;
                if (cm_value_type(rv) != uoty)
                    rv = lower_conv_cmir(c, ve, rv, uoty, expr_is_signed(c, ve));
                if (!rv) return CM_ERR_UNSUPPORTED;
                const cm_type *i8 = cm_ty_int(c->module, 8);
                const cm_type *i64idx = cm_ty_int(c->module, 64);
                const cm_value *idx = cm_const_int_u64(c->module, i64idx, off);
                const cm_value *p = cm_build_gep(c->b, i8, base, &idx, 1, 0);
                if (!p) return CM_ERR_UNSUPPORTED;
                const cm_value *unit = cm_build_load(c->b, uoty, p, mal, 0);
                const cm_value *nu = bitfield_insert(c, unit, rv, m->bit_offset,
                                                     m->bit_width);
                if (!unit || !nu) return CM_ERR_UNSUPPORTED;
                cm_build_store(c->b, nu, p, mal, 0);
                pos++;
                if (d->kind == CM_TYPE_UNION) break;
                continue;
            }
            const cm_type *moty = map_type(c, m->type, init);
            if (!moty) return CM_ERR_UNSUPPORTED;
            uint32_t mal = fe_align_of(c, m->type);
            cm_fe_type *md = cm_type_canonical(c->types, m->type);
            bool m_agg = md && (md->kind == CM_TYPE_STRUCT ||
                                md->kind == CM_TYPE_UNION ||
                                md->kind == CM_TYPE_ARRAY);
            // Brace elision applies only when the element is a SCALAR-typed
            // expression filling an aggregate member; a same-type aggregate
            // expression (`.m = otherStruct`) is a copy-init handled below.
            bool el_is_scalar = el->type &&
                cm_type_is_scalar(cm_type_canonical(c->types, el->type));
            if (m_agg && el->kind != CM_AST_INIT_LIST && el_is_scalar) {
                // Brace elision: a scalar initializing an aggregate member fills
                // the member's leftmost scalar subobject (the rest stays the
                // already-applied zero-fill). C23 6.7.10p20.
                uint32_t leaf_off = off;
                cm_fe_type *leaf = leftmost_scalar_leaf(c, m->type, &leaf_off);
                if (leaf) {
                    const cm_type *loty = map_type(c, leaf, init);
                    if (!loty) return CM_ERR_UNSUPPORTED;
                    cm_status st = store_scalar_at(c, base, leaf_off, leaf, loty,
                                                   mal, el);
                    if (st != CM_OK) return st;
                }
            } else if (m_agg) {
                const cm_type *i8 = cm_ty_int(c->module, 8);
                const cm_type *i64idx = cm_ty_int(c->module, 64);
                const cm_value *idx = cm_const_int_u64(c->module, i64idx, off);
                const cm_value *p = cm_build_gep(c->b, i8, base, &idx, 1, 0);
                if (!p) return CM_ERR_UNSUPPORTED;
                cm_status st = lower_aggregate_init(c, p, m->type, moty, mal, el);
                if (st != CM_OK) return st;
            } else {
                cm_ast_node *ve = el;
                if (ve->kind == CM_AST_INIT_LIST && ve->kid_count == 1)
                    ve = ve->kids[0];
                cm_status st = store_scalar_at(c, base, off, m->type, moty, mal, ve);
                if (st != CM_OK) return st;
            }
            pos++;
            if (d->kind == CM_TYPE_UNION) break;   // union: only one member
        }
        return CM_OK;
    }

    lower_errf(c, init, "aggregate initializer");
    return CM_ERR_UNSUPPORTED;
}

// Store the value `val` at byte offset `off` from `base`, targeting frontend
// type `ft`. Scalars store directly; aggregate targets recurse into
// lower_aggregate_init at the computed sub-address. Used by nested designator
// chains (e.g. `.u.vreg = x`, `.a[2].f = y`).
static cm_status lower_init_at(cm_lower_ctx *c, const cm_value *base,
                               uint32_t off, cm_fe_type *ft,
                               uint32_t outer_al, cm_ast_node *val) {
    const cm_type *oty = map_type(c, ft, val);
    if (!oty) return CM_ERR_UNSUPPORTED;
    uint32_t fal = fe_align_of(c, ft);
    if (fal == 0) fal = outer_al ? outer_al : 1u;
    cm_fe_type *fd = cm_type_canonical(c->types, ft);
    bool agg = fd && (fd->kind == CM_TYPE_STRUCT ||
                      fd->kind == CM_TYPE_UNION ||
                      fd->kind == CM_TYPE_ARRAY);
    if (agg) {
        const cm_type *i8 = cm_ty_int(c->module, 8);
        const cm_type *i64idx = cm_ty_int(c->module, 64);
        const cm_value *idx = cm_const_int_u64(c->module, i64idx, off);
        const cm_value *p = cm_build_gep(c->b, i8, base, &idx, 1, 0);
        if (!p) return CM_ERR_UNSUPPORTED;
        return lower_aggregate_init(c, p, ft, oty, fal, val);
    }
    cm_ast_node *ve = val;
    if (ve->kind == CM_AST_INIT_LIST && ve->kid_count == 1)
        ve = ve->kids[0];
    return store_scalar_at(c, base, off, ft, oty, fal, ve);
}

// Add an alloca of CMIR type `obj` (alignment `al`) to the function entry block,
// keeping entry well-formed even when the current declaration appears after the
// entry block has already been terminated (e.g. a local declared past control
// flow). Returns the slot pointer, or nullptr on failure.
static const cm_value *alloca_in_entry(cm_lower_ctx *c, const cm_type *obj,
                                       uint32_t al) {
    cm_block *cur = cm_builder_block(c->b);
    cm_inst *entry_term = cm_block_terminator(c->entry);
    cm_builder_set_insert(c->b, c->entry);
    const cm_value *slot = cm_build_alloca(c->b, obj, nullptr, al);
    cm_builder_set_insert(c->b, cur);
    if (!slot) return nullptr;
    if (entry_term && slot->u.inst && slot->u.inst != entry_term) {
        // The alloca was appended as entry's new last inst (after the terminator).
        // Unlink it and splice it in just before the terminator.
        cm_inst *al_i = slot->u.inst;
        if (al_i->prev) al_i->prev->next = al_i->next; else c->entry->first = al_i->next;
        if (al_i->next) al_i->next->prev = al_i->prev; else c->entry->last = al_i->prev;
        al_i->prev = entry_term->prev;
        al_i->next = entry_term;
        if (entry_term->prev) entry_term->prev->next = al_i; else c->entry->first = al_i;
        entry_term->prev = al_i;
    }
    return slot;
}

// Materialize a compound literal `(T){ init }` into a fresh anonymous entry-block
// slot, initialize it, and return the slot's ADDRESS (the literal is an lvalue).
// `out_obj_ty`/`out_align` describe the object held at the returned address.
static const cm_value *lower_compound_lit(cm_lower_ctx *c, cm_ast_node *e,
                                          const cm_type **out_obj_ty,
                                          uint32_t *out_align) {
    cm_fe_type *fe = e->type;
    if (!fe) { lower_errf(c, e, "compound literal (untyped)"); return nullptr; }
    const cm_type *obj = map_type(c, fe, e);
    if (!obj) return nullptr;
    uint32_t al = fe_align_of(c, fe);
    cm_ast_node *init = e->kid_count > 1 ? e->kids[1] : nullptr;

    const cm_value *slot = alloca_in_entry(c, obj, al);
    if (!slot) { lower_errf(c, e, "alloca"); return nullptr; }

    if (init) {
        if (obj->kind == CM_TY_ARRAY || obj->kind == CM_TY_STRUCT) {
            if (lower_aggregate_init(c, slot, fe, obj, al, init) != CM_OK)
                return nullptr;
        } else {
            // Scalar compound literal: `(int){ x }`. Unwrap a single-element brace.
            cm_ast_node *iv = init;
            if (iv->kind == CM_AST_INIT_LIST) {
                if (iv->kid_count == 0) {
                    cm_build_store(c->b, const_zero(c, obj), slot, al, 0);
                    iv = nullptr;
                } else if (iv->kid_count == 1) {
                    iv = iv->kids[0];
                } else {
                    lower_errf(c, init, "scalar compound literal"); return nullptr;
                }
            }
            if (iv) {
                cm_fe_type *ife = iv->type ? iv->type : fe;
                if (!iv->type) iv->type = fe;
                const cm_value *v = lower_rvalue(c, iv);
                if (!v) return nullptr;
                if (cm_value_type(v) != obj) {
                    v = lower_conv(c, iv, v, ife, fe);
                    if (!v) return nullptr;
                }
                cm_build_store(c->b, v, slot, al, 0);
            }
        }
    }

    if (out_obj_ty) *out_obj_ty = obj;
    if (out_align)  *out_align  = al;
    return slot;
}

// Accumulator for the relocations of one aggregate global's byte blob (also used
// by static-local lowering below; the producers are defined further down).
typedef struct {
    cm_global_reloc *relocs;
    uint32_t         n, cap;
} reloc_acc;
static const cm_value *fold_global_scalar(cm_lower_ctx *c, cm_ast_node *e,
                                          const cm_type *obj);
static bool serialize_global_init(cm_lower_ctx *c, cm_ast_node *init,
                                  cm_fe_type *fe, uint8_t *buf, uint32_t off,
                                  reloc_acc *ra);

// Lower a block-scope `static` (or `extern`) variable as a module global.
// Such an object has STATIC storage duration: it lives once for the whole
// program, not on the stack, and its initializer must be a translation-time
// constant serialized into the data image (C23 6.7.1, 6.2.4). Lowering it as an
// alloca + runtime stores is wrong for two reasons: the storage would not
// persist across calls, and — fatally — a pointer-to-string-literal or
// pointer-to-object member cannot be materialized by a runtime store path that
// has no relocation, leaving NULL slots and a crash on first use. We route it
// through the same constant-serializer as file-scope globals, giving it an
// internal-linkage global with a unique name and binding the local identifier to
// that global's address so references resolve to it.
static cm_status lower_static_local(cm_lower_ctx *c, cm_ast_node *vd,
                                    cm_fe_type *fe, const cm_type *obj,
                                    uint32_t al, bool is_extern) {
    size_t nl = 0;
    const char *nm = cm_lower_strid(c, vd->u.decl.name, &nl);
    if (!nm) { lower_errf(c, vd, "static local (unnamed)"); return CM_ERR_UNSUPPORTED; }
    cm_ast_node *init = decl_init_kid(vd);

    // `extern T x;` inside a block with no initializer references a global with
    // external linkage defined elsewhere; bind the name to an external global.
    cm_linkage link = is_extern ? CM_LINK_EXTERNAL : CM_LINK_INTERNAL;

    // Unique mangled name. External-linkage names must stay un-mangled so they
    // resolve across TUs; internal statics get a per-function suffix to avoid
    // collisions between same-named statics in different functions.
    const char *gname = nm;
    if (!is_extern) {
        const char *fn = (c->func && c->func->name) ? c->func->name : "fn";
        // Build "<fn>.<name>.<seq>" without stdio (this TU is freestanding).
        char buf[512];
        size_t bl = 0;
        for (const char *p = fn; *p && bl < sizeof buf - 40; p++) buf[bl++] = *p;
        buf[bl++] = '.';
        for (const char *p = nm; *p && bl < sizeof buf - 16; p++) buf[bl++] = *p;
        buf[bl++] = '.';
        uint32_t seq = c->block_seq++;
        char tmp[12]; size_t tn = 0;
        if (seq == 0) tmp[tn++] = '0';
        while (seq) { tmp[tn++] = (char)('0' + seq % 10u); seq /= 10u; }
        while (tn) buf[bl++] = tmp[--tn];
        buf[bl] = '\0';
        gname = cm_arena_strdup(c->arena, buf);
    }

    // Reuse an existing global of this name (a prior reference/decl), else make
    // one. For external statics the name is shared, so look it up.
    cm_global *g = nullptr;
    if (is_extern) {
        for (cm_global *it = c->module->globals; it; it = it->next)
            if (it->name && strcmp(it->name, gname) == 0) { g = it; break; }
    }
    if (!g) {
        g = cm_global_create(c->module, gname, obj, link, false);
        if (!g) { lower_errf(c, vd, "static local (global)"); return CM_ERR_UNSUPPORTED; }
    } else {
        g->type = obj; g->linkage = link;
    }
    g->align = al;

    if (is_extern && !init) {
        g->is_declaration = true;
    } else {
        g->is_declaration = false;
        bool is_agg = obj->kind == CM_TY_STRUCT || obj->kind == CM_TY_ARRAY;
        if (init && is_agg) {
            uint32_t sz = fe_size_of(c, fe);
            if (sz == 0) { lower_errf(c, vd, "static local (unsized)"); return CM_ERR_UNSUPPORTED; }
            uint8_t *bbuf = cm_arena_alloc(c->arena, sz, 16);
            memset(bbuf, 0, sz);
            reloc_acc ra = { 0 };
            if (init->kind == CM_AST_INIT_LIST && init->kid_count == 0) {
                // empty braces -> all zero -> BSS (leave init null)
            } else if (serialize_global_init(c, init, fe, bbuf, 0, &ra)) {
                g->init_bytes    = bbuf;
                g->init_len      = sz;
                g->init_relocs   = ra.relocs;
                g->n_init_relocs = ra.n;
            } else {
                lower_errf(c, vd, "static local aggregate initializer");
                return CM_ERR_UNSUPPORTED;
            }
        } else if (init && !is_agg) {
            const cm_value *cv = fold_global_scalar(c, init, obj);
            if (cv) g->init = cv;
            else { lower_errf(c, vd, "static local (non-constant initializer)");
                   return CM_ERR_UNSUPPORTED; }
        }
        // No initializer: zero/BSS storage (leave init null), which is correct.
    }

    // Bind the local name to the global's address so declrefs resolve to it.
    binds_push(c, vd->u.decl.name, cm_global_ref(c->module, g), obj, al);
    return CM_OK;
}

// Lower a local variable declaration: alloca + optional initializer store.
static cm_status lower_var_decl(cm_lower_ctx *c, cm_ast_node *vd) {
    cm_fe_type *fe = vd->u.decl.decl_type ? vd->u.decl.decl_type : vd->type;
    if (!fe) { lower_errf(c, vd, "local (untyped)"); return CM_ERR_UNSUPPORTED; }
    const cm_type *obj = map_type(c, fe, vd);
    if (!obj) return CM_ERR_UNSUPPORTED;
    uint32_t al = fe_align_of(c, fe);

    // Block-scope statics/externs have static storage duration: lower them as
    // module globals with constant-serialized initializers, not stack allocas.
    if (vd->u.decl.flags & (CM_DECLF_STATIC | CM_DECLF_EXTERN))
        return lower_static_local(c, vd, fe, obj, al,
                                  (vd->u.decl.flags & CM_DECLF_EXTERN) != 0);

    // ASan stack redzone: for array locals (the realistic stack-overflow target)
    // allocate the object slot inside a larger byte buffer with a trailing
    // redzone, poison [end,end+RZ) on entry, and unpoison the whole buffer at
    // every return. The slot itself is the buffer's base (opaque pointer), so
    // typed access through `obj` is unchanged; only the extra tail is poisoned.
    bool asan_stack = (c->sanitize & CM_SAN_ADDRESS) && obj->kind == CM_TY_ARRAY;
    const cm_value *slot;
    uint32_t asan_objsz = 0;
    if (asan_stack) {
        asan_objsz = fe_size_of(c, fe);
        const uint32_t RZ = 32u;
        uint32_t total = ((asan_objsz + 7u) & ~7u) + RZ;
        const cm_type *i8 = cm_ty_int(c->module, 8);
        const cm_type *bufT = cm_ty_array(c->module, i8, total);
        slot = alloca_in_entry(c, bufT, al < 8u ? 8u : al);
        if (!slot) { lower_errf(c, vd, "alloca"); return CM_ERR_UNSUPPORTED; }
    } else {
        slot = alloca_in_entry(c, obj, al);
        if (!slot) { lower_errf(c, vd, "alloca"); return CM_ERR_UNSUPPORTED; }
    }

    binds_push(c, vd->u.decl.name, slot, obj, al);
    dbg_local_push(c, vd->u.decl.name, slot, false);

    if (asan_stack) asan_poison_stack_slot(c, slot, asan_objsz, 32u);

    // Initializer: the var-decl's first kid is the initializer expression.
    // NOTE: sema (Area D) checks scalar initializers but does NOT type the value
    // node nor insert the declared-type conversion (it only folds constant ones).
    // So an untyped scalar initializer is typed here against the declared type,
    // and we convert the lowered value to the object type if they differ.
    cm_ast_node *init = decl_init_kid(vd);
    if (init) {
        // Aggregate object: handle copy-init (`= other`) and brace init-lists by
        // byte-copy / member-wise stores, never a scalar load+store of the blob.
        if (obj->kind == CM_TY_ARRAY || obj->kind == CM_TY_STRUCT) {
            cm_status as = lower_aggregate_init(c, slot, fe, obj, al, init);
            return as;
        }
        // Unwrap a single-element brace around a scalar: { expr } -> expr.
        if (init->kind == CM_AST_INIT_LIST) {
            if (init->kid_count == 0) {
                // Empty braces: zero-initialize the scalar slot.
                if (obj->kind == CM_TY_INT) {
                    cm_build_store(c->b, const_zero(c, obj), slot, al, 0);
                    return CM_OK;
                }
                lower_errf(c, init, "aggregate zero-initializer");
                return CM_ERR_UNSUPPORTED;
            }
            if (init->kid_count == 1) init = init->kids[0];
            else { lower_errf(c, init, "aggregate initializer"); return CM_ERR_UNSUPPORTED; }
        }
        cm_fe_type *init_fe = init->type ? init->type : fe;  // fall back to decl
        if (!init->type) init->type = fe;                    // type bare literals
        const cm_value *v = lower_rvalue(c, init);
        if (!v) return CM_ERR_UNSUPPORTED;
        // Convert the initializer value to the object type if it differs.
        if (cm_value_type(v) != obj) {
            const cm_value *cv = lower_conv(c, init, v, init_fe, fe);
            if (!cv) return CM_ERR_UNSUPPORTED;
            v = cv;
        }
        cm_build_store(c->b, v, slot, al, 0);
    }
    return CM_OK;
}

// True if the current insertion block already has a terminator (so we must not
// append more instructions / can skip an implicit fallthrough branch).
static bool cur_terminated(cm_lower_ctx *c) {
    cm_block *bb = cm_builder_block(c->b);
    return bb && cm_block_terminator(bb) != nullptr;
}

// True if `s` is (or begins with) a labeled statement — a possible branch
// target that must still be lowered even when the current block is already
// terminated (otherwise its label block, created by a forward goto/switch, is
// left empty and the verifier rejects it).
static bool stmt_is_label(const cm_ast_node *s) {
    while (s && (s->kind == CM_AST_LABEL || s->kind == CM_AST_CASE ||
                 s->kind == CM_AST_DEFAULT))
        return true;
    return false;
}

static cm_status lower_compound(cm_lower_ctx *c, cm_ast_node *cs) {
    uint32_t mark = c->nbinds;          // scope enter
    for (uint32_t i = 0; i < cs->kid_count; i++) {
        // Skip an unreachable tail (e.g. statements after a return/goto) — BUT
        // never skip a labeled statement, which a goto/switch may branch into.
        if (cur_terminated(c) && !stmt_is_label(cs->kids[i])) continue;
        CM_TRY(lower_stmt(c, cs->kids[i]));
    }
    c->nbinds = mark;                   // scope leave (truncate bindings)
    return CM_OK;
}

static cm_status lower_if(cm_lower_ctx *c, cm_ast_node *s) {
    cm_ast_node *cond = kid(s, 0), *then_s = kid(s, 1), *else_s = kid(s, 2);
    const cm_value *cv = lower_rvalue(c, cond);
    if (!cv) return CM_ERR_UNSUPPORTED;
    // Reduce the condition to i1 if it is wider.
    const cm_value *c1 = to_i1(c, cv);

    cm_block *then_b = mk_block(c, "if.then");
    cm_block *else_b = else_s ? mk_block(c, "if.else") : nullptr;
    cm_block *cont_b = mk_block(c, "if.end");
    cm_build_condbr(c->b, c1, then_b, else_b ? else_b : cont_b);

    cm_builder_set_insert(c->b, then_b);
    if (then_s) CM_TRY(lower_stmt(c, then_s));
    if (!cur_terminated(c)) cm_build_br(c->b, cont_b);

    if (else_b) {
        cm_builder_set_insert(c->b, else_b);
        CM_TRY(lower_stmt(c, else_s));
        if (!cur_terminated(c)) cm_build_br(c->b, cont_b);
    }
    cm_builder_set_insert(c->b, cont_b);
    return CM_OK;
}

static cm_status lower_while(cm_lower_ctx *c, cm_ast_node *s) {
    cm_ast_node *cond = kid(s, 0), *body = kid(s, 1);
    cm_block *head = mk_block(c, "while.cond");
    cm_block *bodyb = mk_block(c, "while.body");
    cm_block *cont = mk_block(c, "while.end");
    cm_build_br(c->b, head);

    cm_builder_set_insert(c->b, head);
    const cm_value *cv = lower_rvalue(c, cond);
    if (!cv) return CM_ERR_UNSUPPORTED;
    const cm_value *c1 = to_i1(c, cv);
    cm_build_condbr(c->b, c1, bodyb, cont);

    cm_block *sb = c->break_target, *sc = c->continue_target;
    c->break_target = cont; c->continue_target = head;
    cm_builder_set_insert(c->b, bodyb);
    if (body) CM_TRY(lower_stmt(c, body));
    if (!cur_terminated(c)) cm_build_br(c->b, head);
    c->break_target = sb; c->continue_target = sc;

    cm_builder_set_insert(c->b, cont);
    return CM_OK;
}

static cm_status lower_do(cm_lower_ctx *c, cm_ast_node *s) {
    cm_ast_node *body = kid(s, 0), *cond = kid(s, 1);
    cm_block *bodyb = mk_block(c, "do.body");
    cm_block *condb = mk_block(c, "do.cond");
    cm_block *cont = mk_block(c, "do.end");
    cm_build_br(c->b, bodyb);

    cm_block *sb = c->break_target, *sc = c->continue_target;
    c->break_target = cont; c->continue_target = condb;
    cm_builder_set_insert(c->b, bodyb);
    if (body) CM_TRY(lower_stmt(c, body));
    if (!cur_terminated(c)) cm_build_br(c->b, condb);
    c->break_target = sb; c->continue_target = sc;

    cm_builder_set_insert(c->b, condb);
    const cm_value *cv = lower_rvalue(c, cond);
    if (!cv) return CM_ERR_UNSUPPORTED;
    const cm_value *c1 = to_i1(c, cv);
    cm_build_condbr(c->b, c1, bodyb, cont);

    cm_builder_set_insert(c->b, cont);
    return CM_OK;
}

static cm_status lower_for(cm_lower_ctx *c, cm_ast_node *s) {
    // for (init; cond; inc) body  — kids: [init?, cond?, inc?, body].
    cm_ast_node *init = kid(s, 0), *cond = kid(s, 1), *inc = kid(s, 2),
                *body = kid(s, 3);
    // Empty for-clauses are represented as NULL_STMT placeholders (stable 4-slot
    // layout), not nullptr — treat them as absent.
    if (init && init->kind == CM_AST_NULL_STMT) init = nullptr;
    if (cond && cond->kind == CM_AST_NULL_STMT) cond = nullptr;
    if (inc  && inc->kind  == CM_AST_NULL_STMT) inc  = nullptr;
    uint32_t mark = c->nbinds;   // for-init declarations are scoped to the loop

    if (init) {
        if (init->kind == CM_AST_VAR_DECL) {
            CM_TRY(lower_var_decl(c, init));
        } else if (init->kind == CM_AST_DECL_STMT ||
                   init->kind == CM_AST_EXPR_STMT) {
            // The parser wraps an expression for-init (e.g. `for (i = 0; ...)`)
            // in an EXPR_STMT, not a bare expression; lower it as a statement so
            // its inner expression is evaluated (value discarded). Declarations
            // (`for (int i = 0; ...)`) arrive as VAR_DECL/DECL_STMT.
            CM_TRY(lower_stmt(c, init));
        } else {
            (void)lower_rvalue(c, init);   // bare expression init (defensive)
        }
    }
    cm_block *head = mk_block(c, "for.cond");
    cm_block *bodyb = mk_block(c, "for.body");
    cm_block *incb = mk_block(c, "for.inc");
    cm_block *cont = mk_block(c, "for.end");
    cm_build_br(c->b, head);

    cm_builder_set_insert(c->b, head);
    if (cond) {
        const cm_value *cv = lower_rvalue(c, cond);
        if (!cv) return CM_ERR_UNSUPPORTED;
        const cm_value *c1 = to_i1(c, cv);
        cm_build_condbr(c->b, c1, bodyb, cont);
    } else {
        cm_build_br(c->b, bodyb);          // infinite (no condition)
    }

    cm_block *sb = c->break_target, *sc = c->continue_target;
    c->break_target = cont; c->continue_target = incb;
    cm_builder_set_insert(c->b, bodyb);
    if (body) CM_TRY(lower_stmt(c, body));
    if (!cur_terminated(c)) cm_build_br(c->b, incb);
    c->break_target = sb; c->continue_target = sc;

    cm_builder_set_insert(c->b, incb);
    if (inc) (void)lower_rvalue(c, inc);
    if (!cur_terminated(c)) cm_build_br(c->b, head);

    cm_builder_set_insert(c->b, cont);
    c->nbinds = mark;
    return CM_OK;
}

// ---------------------------------------------------------------------------
// switch lowering.
//
// C's switch body is a statement (usually a compound) in which `case`/`default`
// are statement-prefix labels: each CM_AST_CASE/CM_AST_DEFAULT node carries the
// statement it labels as its LAST kid (which may itself be another label node,
// chaining). We lower in two passes over the same body tree:
//   collect: assign a fresh block to every label and build the CM_OP_SWITCH;
//   emit:    re-walk in source order, starting each label's block (with implicit
//            fall-through) and lowering the intervening statements.
// `break` inside the body targets the switch's end block (c->break_target);
// `continue` is unchanged (a switch is not a loop).
// ---------------------------------------------------------------------------

typedef struct {
    const cm_ast_node *node;   // the CM_AST_CASE / CM_AST_DEFAULT node
    cm_block          *block;  // the label body block (fall-through target)
} sw_label;

typedef struct {
    sw_label *labels;
    uint32_t  n, cap;
    cm_block *default_block;   // null until a `default:` is seen
} sw_ctx;

static cm_block *sw_block_for(sw_ctx *sw, const cm_ast_node *node) {
    for (uint32_t i = 0; i < sw->n; i++)
        if (sw->labels[i].node == node) return sw->labels[i].block;
    return nullptr;
}

// Collect pass: assign a block to each label and record case constants.
static cm_status sw_collect(cm_lower_ctx *c, sw_ctx *sw, cm_ast_node *s) {
    if (!s) return CM_OK;
    switch (s->kind) {
        case CM_AST_CASE: case CM_AST_DEFAULT: {
            cm_block *blk = mk_block(c, s->kind == CM_AST_DEFAULT ? "sw.default"
                                                                  : "sw.case");
            if (sw->n == sw->cap) {
                uint32_t nc = sw->cap ? sw->cap * 2u : 8u;
                sw_label *na = cm_arena_alloc(c->arena, (size_t)nc * sizeof *na,
                                              alignof(sw_label));
                if (sw->n) memcpy(na, sw->labels, (size_t)sw->n * sizeof *na);
                sw->labels = na; sw->cap = nc;
            }
            sw->labels[sw->n].node = s;
            sw->labels[sw->n].block = blk;
            sw->n++;
            if (s->kind == CM_AST_DEFAULT) sw->default_block = blk;
            // The labeled statement (last kid) may itself be a label or compound.
            return sw_collect(c, sw, kid(s, s->kind == CM_AST_DEFAULT
                                          ? 0 : (s->u.case_.is_range ? 2 : 1)));
        }
        case CM_AST_COMPOUND:
            for (uint32_t i = 0; i < s->kid_count; i++)
                CM_TRY(sw_collect(c, sw, s->kids[i]));
            return CM_OK;
        // case/default may appear nested inside other statements (Duff's device);
        // we do not lower those forms — sw_emit will reject anything unhandled.
        default:
            return CM_OK;
    }
}

static cm_status sw_emit(cm_lower_ctx *c, sw_ctx *sw, cm_ast_node *s);

// Emit a single labeled statement: fall through into its block, then lower the
// statement it labels.
static cm_status sw_emit_label(cm_lower_ctx *c, sw_ctx *sw, cm_ast_node *s) {
    cm_block *blk = sw_block_for(sw, s);
    if (!blk) { lower_errf(c, s, "switch label"); return CM_ERR_UNSUPPORTED; }
    if (!cur_terminated(c)) cm_build_br(c->b, blk);  // implicit fall-through
    cm_builder_set_insert(c->b, blk);
    cm_ast_node *labeled = kid(s, s->kind == CM_AST_DEFAULT
                                 ? 0 : (s->u.case_.is_range ? 2 : 1));
    return sw_emit(c, sw, labeled);
}

static cm_status sw_emit(cm_lower_ctx *c, sw_ctx *sw, cm_ast_node *s) {
    if (!s) return CM_OK;
    if (s->kind == CM_AST_CASE || s->kind == CM_AST_DEFAULT)
        return sw_emit_label(c, sw, s);
    if (s->kind == CM_AST_COMPOUND) {
        uint32_t mark = c->nbinds;
        for (uint32_t i = 0; i < s->kid_count; i++) {
            cm_ast_node *k = s->kids[i];
            if (k && (k->kind == CM_AST_CASE || k->kind == CM_AST_DEFAULT))
                CM_TRY(sw_emit_label(c, sw, k));
            else
                CM_TRY(lower_stmt(c, k));
        }
        c->nbinds = mark;
        return CM_OK;
    }
    return lower_stmt(c, s);
}

static cm_status lower_switch(cm_lower_ctx *c, cm_ast_node *s) {
    cm_ast_node *cond = kid(s, 0), *body = kid(s, 1);
    const cm_value *cv = lower_rvalue(c, cond);
    if (!cv) return CM_ERR_UNSUPPORTED;
    const cm_type *cty = cm_value_type(cv);
    if (!cty || cty->kind != CM_TY_INT) {
        lower_errf(c, s, "switch (non-integer control)");
        return CM_ERR_UNSUPPORTED;
    }

    sw_ctx sw = { 0 };
    CM_TRY(sw_collect(c, &sw, body));

    cm_block *end_b = mk_block(c, "sw.end");

    // Edge-splitting trampolines. The switch terminator targets a fresh
    // single-successor block per label; that block unconditionally branches to
    // the label body. This keeps every switch out-edge NON-critical: when
    // mem2reg later inserts phis in a fall-through label body, each predecessor
    // (a trampoline) has exactly the branch-to-label as its terminator, so the
    // backend's phi-elimination (which places edge copies before the
    // predecessor's terminator) is correct. Without this, a label reached BOTH
    // by the switch and by fall-through would lose its switch-edge phi copy
    // (the switch's compare/branch chain has no single terminating edge).
    cm_block **tramp = sw.n
        ? cm_arena_alloc(c->arena, (size_t)sw.n * sizeof *tramp,
                         alignof(cm_block *))
        : nullptr;
    cm_block *cur = cm_builder_block(c->b);
    for (uint32_t i = 0; i < sw.n; i++) {
        tramp[i] = mk_block(c, "sw.edge");
        cm_builder_set_insert(c->b, tramp[i]);
        cm_build_br(c->b, sw.labels[i].block);
    }
    cm_block *def_tramp = nullptr;
    if (sw.default_block) {
        def_tramp = mk_block(c, "sw.edge.def");
        cm_builder_set_insert(c->b, def_tramp);
        cm_build_br(c->b, sw.default_block);
    }
    cm_builder_set_insert(c->b, cur);
    cm_block *def_b = def_tramp ? def_tramp : end_b;

    // Build the case table (one entry per non-default label; GNU ranges expand
    // to one entry per value in [lo,hi]). Targets are the trampolines.
    uint32_t maxcases = 0;
    for (uint32_t i = 0; i < sw.n; i++)
        if (sw.labels[i].node->kind == CM_AST_CASE) {
            const cm_ast_node *ln = sw.labels[i].node;
            if (ln->u.case_.resolved && ln->u.case_.hi_val >= ln->u.case_.lo_val)
                maxcases += (uint32_t)(ln->u.case_.hi_val - ln->u.case_.lo_val + 1);
            else maxcases += 1;
        }
    cm_switch_case *cases = maxcases
        ? cm_arena_alloc(c->arena, (size_t)maxcases * sizeof *cases,
                         alignof(cm_switch_case))
        : nullptr;
    uint32_t ncases = 0;
    for (uint32_t i = 0; i < sw.n; i++) {
        cm_ast_node *ln = (cm_ast_node *)sw.labels[i].node;
        if (ln->kind != CM_AST_CASE) continue;
        int64_t lo, hi;
        // Prefer sema's folded label value; fall back to a local re-evaluation
        // (covers labels sema could not fold while the eval area was a stub).
        if (ln->u.case_.resolved) {
            lo = ln->u.case_.lo_val; hi = ln->u.case_.hi_val;
        } else {
            if (!lower_eval_iconst(c, kid(ln, 0), &lo)) {
                lower_errf(c, ln, "switch case value"); return CM_ERR_UNSUPPORTED;
            }
            hi = lo;
            if (ln->u.case_.is_range && !lower_eval_iconst(c, kid(ln, 1), &hi)) {
                lower_errf(c, ln, "switch case range"); return CM_ERR_UNSUPPORTED;
            }
        }
        for (int64_t v = lo; v <= hi && ncases < maxcases; v++) {
            cases[ncases].cval = cm_const_int_u64(c->module, cty, (uint64_t)v);
            cases[ncases].dest = tramp[i];
            ncases++;
        }
    }

    cm_build_switch(c->b, cv, def_b, cases, ncases);

    // Emit the body. break targets end_b; continue is unchanged.
    cm_block *sb = c->break_target;
    c->break_target = end_b;
    CM_TRY(sw_emit(c, &sw, body));
    if (!cur_terminated(c)) cm_build_br(c->b, end_b);  // fall off the end
    c->break_target = sb;

    cm_builder_set_insert(c->b, end_b);
    return CM_OK;
}

static cm_status lower_return(cm_lower_ctx *c, cm_ast_node *s) {
    cm_ast_node *val = kid(s, 0);
    if (!val) { asan_unpoison_stack_all(c); cm_build_ret(c->b, nullptr); return CM_OK; }
    const cm_value *v = lower_rvalue(c, val);
    if (!v) return CM_ERR_UNSUPPORTED;
    asan_unpoison_stack_all(c);   // ASan: clean the frame's redzones before ret
    cm_build_ret(c->b, v);
    return CM_OK;
}

// ---------------------------------------------------------------------------
// GNU extended inline asm. Lower each output operand to its destination pointer
// (an lvalue address) and each input to a value; emit a CM_OP_INLINE_ASM block
// carrying the template + per-operand constraints + clobbers + asm-goto labels.
// The backend allocates registers for the constrained operands, substitutes the
// %N/%[name] placeholders, emits the opaque asm text, and (for register outputs)
// stores the result register back through the destination pointer.
// ---------------------------------------------------------------------------
static cm_status lower_asm(cm_lower_ctx *c, cm_ast_node *s) {
    cm_asm_data *d = s->u.asm_.data;
    if (!d) return CM_OK;
    uint32_t no = d->noutputs, ni = d->ninputs;
    uint32_t ncon = no + ni;
    cm_ir_asm *ia = cm_arena_alloc(c->arena, sizeof *ia, alignof(cm_ir_asm));
    *ia = (cm_ir_asm){ .templ = d->templ ? d->templ : "",
                       .is_volatile = s->u.asm_.is_volatile };
    cm_asm_constraint *cons = ncon
        ? cm_arena_alloc(c->arena, (size_t)ncon * sizeof *cons, alignof(cm_asm_constraint))
        : nullptr;
    const cm_value **ops = ncon
        ? cm_arena_alloc(c->arena, (size_t)ncon * sizeof(const cm_value *),
                         alignof(const cm_value *))
        : nullptr;
    uint32_t nops = 0;

    // Outputs: operand[k] = destination pointer; constraint records type/name.
    for (uint32_t i = 0; i < no; i++) {
        cm_asm_operand *o = &d->outputs[i];
        const cm_type *obj = nullptr; uint32_t al = 0;
        const cm_value *addr = o->expr ? lower_lvalue(c, o->expr, &obj, &al) : nullptr;
        if (!addr) { lower_errf(c, s, "asm output operand (not an lvalue)"); return CM_ERR_UNSUPPORTED; }
        cons[i] = (cm_asm_constraint){
            .str = o->constraint ? o->constraint : "",
            .symname = (o->symname != CM_STRID_NONE)
                ? cm_lower_strid(c, o->symname, nullptr) : nullptr,
            .type = (o->expr && o->expr->type) ? map_type(c, o->expr->type, o->expr) : nullptr,
            .is_output = true, .tied_to = -1,
        };
        const char *cs = cons[i].str;
        for (const char *q = cs; *q; q++) if (*q == '&') cons[i].early_clobber = true;
        ops[nops++] = addr;
    }
    // Inputs: operand[no+k] = value. A numeric constraint ("0".."9") ties to the
    // matching output operand and shares its register.
    for (uint32_t i = 0; i < ni; i++) {
        cm_asm_operand *in = &d->inputs[i];
        const cm_value *v = in->expr ? lower_rvalue(c, in->expr) : nullptr;
        if (!v) { lower_errf(c, s, "asm input operand"); return CM_ERR_UNSUPPORTED; }
        const char *cs = in->constraint ? in->constraint : "";
        int tied = -1;
        if (cs[0] >= '0' && cs[0] <= '9') tied = cs[0] - '0';
        cons[no + i] = (cm_asm_constraint){
            .str = cs,
            .symname = (in->symname != CM_STRID_NONE)
                ? cm_lower_strid(c, in->symname, nullptr) : nullptr,
            .type = (in->expr && in->expr->type) ? map_type(c, in->expr->type, in->expr) : nullptr,
            .is_output = false, .tied_to = tied,
        };
        ops[nops++] = v;
    }
    ia->constraints = cons; ia->nconstraints = ncon; ia->noutputs = no;

    // Clobbers (already lowercased by the parser).
    if (d->nclobbers) {
        const char **cl = cm_arena_alloc(c->arena,
            (size_t)d->nclobbers * sizeof(const char *), alignof(const char *));
        for (uint32_t i = 0; i < d->nclobbers; i++) cl[i] = d->clobbers[i];
        ia->clobbers = cl; ia->nclobbers = d->nclobbers;
    }
    // asm-goto labels -> target blocks.
    if (d->nlabels) {
        cm_block **lb = cm_arena_alloc(c->arena,
            (size_t)d->nlabels * sizeof(cm_block *), alignof(cm_block *));
        const char **ln = cm_arena_alloc(c->arena,
            (size_t)d->nlabels * sizeof(const char *), alignof(const char *));
        for (uint32_t i = 0; i < d->nlabels; i++) {
            lb[i] = label_block(c, d->labels[i]);
            ln[i] = cm_lower_strid(c, d->labels[i], nullptr);
        }
        ia->labels = lb; ia->labelnames = ln; ia->nlabels = d->nlabels;
    }

    cm_build_inline_asm(c->b, ia, ops, nops);
    return CM_OK;
}

static cm_status lower_stmt(cm_lower_ctx *c, cm_ast_node *s) {
    if (!s) return CM_OK;
    // -g: stamp every instruction this statement lowers to with the statement's
    // start location, so the backend line table maps .text -> source line.
    cm_builder_set_loc(c->b, s->range.begin);
    // Dead code after a terminator is skipped — EXCEPT a labeled statement,
    // which is a branch target (a forward goto/switch may reach it) and must
    // start its own (live) block.
    if (cur_terminated(c) && s->kind != CM_AST_LABEL) return CM_OK;
    switch (s->kind) {
        case CM_AST_COMPOUND:   return lower_compound(c, s);
        case CM_AST_IF:         return lower_if(c, s);
        case CM_AST_WHILE:      return lower_while(c, s);
        case CM_AST_DO:         return lower_do(c, s);
        case CM_AST_FOR:        return lower_for(c, s);
        case CM_AST_RETURN:     return lower_return(c, s);
        case CM_AST_SWITCH:     return lower_switch(c, s);
        case CM_AST_NULL_STMT:  return CM_OK;
        case CM_AST_EXPR_STMT:  {
            cm_ast_node *e = kid(s, 0);
            if (e) (void)lower_rvalue(c, e);
            return c->had_error ? CM_ERR_UNSUPPORTED : CM_OK;
        }
        case CM_AST_DECL_STMT: {
            for (uint32_t i = 0; i < s->kid_count; i++) {
                cm_ast_node *d = s->kids[i];
                if (d && d->kind == CM_AST_VAR_DECL)
                    CM_TRY(lower_var_decl(c, d));
                else if (d && d->kind == CM_AST_DECL_STMT)
                    // Multi-declarator declarations (e.g. `int a=6, b=7;`) nest a
                    // declaration group inside the statement; recurse.
                    CM_TRY(lower_stmt(c, d));
                else if (d && (d->kind == CM_AST_TYPEDEF_DECL ||
                               d->kind == CM_AST_RECORD_DECL ||
                               d->kind == CM_AST_ENUM_DECL ||
                               d->kind == CM_AST_STATIC_ASSERT ||
                               d->kind == CM_AST_EMPTY_DECL)) {
                    // No runtime effect at -O0; skip.
                } else {
                    lower_errf(c, d, "local declaration");
                    return CM_ERR_UNSUPPORTED;
                }
            }
            return CM_OK;
        }
        case CM_AST_BREAK:
            if (!c->break_target) { lower_errf(c, s, "break outside loop"); return CM_ERR_UNSUPPORTED; }
            cm_build_br(c->b, c->break_target);
            return CM_OK;
        case CM_AST_CONTINUE:
            if (!c->continue_target) { lower_errf(c, s, "continue outside loop"); return CM_ERR_UNSUPPORTED; }
            cm_build_br(c->b, c->continue_target);
            return CM_OK;
        case CM_AST_GOTO: {
            // Unconditional branch to the (possibly forward) named label's block.
            // Statements after a goto are unreachable until the next label; emit
            // them into a fresh dead block so the builder stays well-formed.
            cm_block *tgt = label_block(c, s->u.declref.name);
            if (!cur_terminated(c)) cm_build_br(c->b, tgt);
            cm_builder_set_insert(c->b, mk_block(c, "goto.unreachable"));
            return CM_OK;
        }
        case CM_AST_LABEL: {
            // A labeled statement starts (falls through into) the label's block,
            // then lowers the statement it labels (the last kid).
            cm_block *lb = label_block(c, s->u.declref.name);
            if (!cur_terminated(c)) cm_build_br(c->b, lb);
            cm_builder_set_insert(c->b, lb);
            cm_ast_node *body = s->kid_count ? s->kids[s->kid_count - 1] : nullptr;
            if (body) return lower_stmt(c, body);
            return CM_OK;
        }
        case CM_AST_INDIRECT_GOTO: {
            // GNU computed goto `goto *e;` — e is a label address (void*) encoded
            // as a label index. Switch on the index over every address-taken
            // label's block; an out-of-range value is undefined (-> unreachable).
            cm_ast_node *e = kid(s, 0);
            const cm_value *pv = e ? lower_rvalue(c, e) : nullptr;
            if (!pv) { lower_errf(c, s, "computed goto (operand)"); return CM_ERR_UNSUPPORTED; }
            const cm_type *iN = cm_ty_int(c->module, 64);
            const cm_value *idx = pv;
            if (cm_value_type(pv) != iN) {
                // void*/pointer -> integer index.
                const cm_type *pt = cm_value_type(pv);
                if (pt && pt->kind == CM_TY_PTR)
                    idx = cm_build_cast(c->b, CM_OP_PTRTOINT, pv, iN);
                else
                    idx = lower_conv(c, e, pv, e->type, e->type);
            }
            cm_block *unreach = mk_block(c, "indgoto.unreach");
            cm_switch_case *cases = c->n_addr_labels
                ? cm_arena_alloc(c->arena,
                    (size_t)c->n_addr_labels * sizeof *cases,
                    alignof(cm_switch_case))
                : nullptr;
            for (uint32_t i = 0; i < c->n_addr_labels; i++) {
                cases[i].cval = cm_const_int_u64(c->module, iN, i);
                cases[i].dest = label_block(c, c->addr_labels[i]);
            }
            cm_build_switch(c->b, idx, unreach, cases, c->n_addr_labels);
            cm_builder_set_insert(c->b, unreach);
            cm_build_unreachable(c->b);
            cm_builder_set_insert(c->b, mk_block(c, "indgoto.after"));
            return CM_OK;
        }
        case CM_AST_ASM_STMT:
            return lower_asm(c, s);
        case CM_AST_VAR_DECL:
            return lower_var_decl(c, s);
        case CM_AST_ERROR:
            lower_errf(c, s, "error node");
            return CM_ERR_UNSUPPORTED;
        default:
            lower_errf(c, s, cm_ast_kind_name(s->kind));
            return CM_ERR_UNSUPPORTED;
    }
}

// ===========================================================================
// Function lowering.
// ===========================================================================
static cm_status lower_function(cm_lower_ctx *c, cm_ast_node *fd) {
    cm_fe_type *fe = fd->u.decl.decl_type ? fd->u.decl.decl_type : fd->type;
    if (!fe) { lower_errf(c, fd, "function (untyped)"); return CM_ERR_UNSUPPORTED; }
    cm_fe_type *fc = cm_type_canonical(c->types, fe);
    if (!fc || fc->kind != CM_TYPE_FUNCTION) {
        lower_errf(c, fd, "function (not a function type)");
        return CM_ERR_UNSUPPORTED;
    }
    const cm_type *fnty = map_type(c, fc, fd);
    if (!fnty) return CM_ERR_UNSUPPORTED;

    size_t nl = 0;
    const char *name = cm_lower_strid(c, fd->u.decl.name, &nl);

    // The body is the (single) compound-statement kid, if present.
    cm_ast_node *body = nullptr;
    for (uint32_t i = 0; i < fd->kid_count; i++) {
        if (fd->kids[i] && fd->kids[i]->kind == CM_AST_COMPOUND) {
            body = fd->kids[i]; break;
        }
    }

    cm_applied_attrs aa = lower_collect_attrs(c, fd);
    bool noreturn = aa.noreturn || (fd->u.decl.flags & CM_DECLF_NORETURN) != 0;

    cm_linkage link = (fd->u.decl.flags & CM_DECLF_STATIC) ? CM_LINK_INTERNAL
                                                           : CM_LINK_EXTERNAL;
    if (aa.weak) link = CM_LINK_WEAK;

    // Reuse a forward declaration if one already exists for this name.
    cm_func *f = nullptr;
    for (cm_func *it = c->module->funcs; it; it = it->next)
        if (it->name && strcmp(it->name, name) == 0) { f = it; break; }
    if (f) {
        f->type = fnty;
        f->linkage = link;
        f->is_definition = (body != nullptr);
    } else {
        f = cm_func_create(c->module, name, fnty, link, body != nullptr);
        if (!f) { lower_errf(c, fd, "function create"); return CM_ERR_UNSUPPORTED; }
    }
    // Apply attributes (a later definition's attrs win; declarations merge).
    if (aa.section)  f->section = aa.section;
    if (aa.used)     f->used = true;
    if (noreturn)    f->noreturn = true;
    if (aa.always_inline) f->always_inline = true;
    if (aa.noinline) f->noinline = true;
    if (aa.cold)     f->cold = true;
    if (aa.hot)      f->hot = true;
    if (aa.have_vis) f->visibility = aa.vis;
    if (!body) return CM_OK;   // declaration only

    // Build the body.
    cm_builder *b = cm_builder_new(f);
    if (!b) { lower_errf(c, fd, "builder"); return CM_ERR_UNSUPPORTED; }
    cm_block *entry = cm_block_create(f, "entry");

    c->func = f; c->b = b; c->entry = entry;
    c->break_target = nullptr; c->continue_target = nullptr;
    c->nlabels = 0;   // C labels are function-scoped; reset per function.
    c->n_addr_labels = 0;   // address-taken-label set is per-function.
    c->n_asan_stack = 0;   // ASan stack-redzone records are per-function.
    scan_addr_labels(c, body);   // enumerate all &&label before lowering.
    uint32_t mark = c->nbinds;

    cm_builder_set_insert(b, entry);

    // Materialize parameters: each CM_VAL_ARG is stored into an alloca slot so the
    // body's loads/stores are uniform (-O0). Param names come from the func type.
    uint32_t np = fc->u.func.param_count;
    for (uint32_t i = 0; i < np && i < f->nparams; i++) {
        cm_fe_type *pfe = fc->u.func.params[i].type;
        const cm_type *pty = map_type(c, pfe, fd);
        if (!pty) return CM_ERR_UNSUPPORTED;
        uint32_t al = fe_align_of(c, pfe);
        const cm_value *slot = cm_build_alloca(c->b, pty, nullptr, al);
        if (!slot) { lower_errf(c, fd, "param alloca"); return CM_ERR_UNSUPPORTED; }
        cm_build_store(c->b, f->params[i], slot, al, 0);
        cm_strid pn = fc->u.func.params[i].name;
        binds_push(c, pn, slot, pty, al);
        dbg_local_push(c, pn, slot, true);
    }

    // ASan: register data globals at the top of main (no .init_array support, so
    // main is the registration site). Builds the asan_global[] descriptor blob
    // (each entry { u64 beg; u64 size; u64 size_rz; ptr name } with a reloc on
    // `beg` to the global's symbol) and calls __asan_register_globals(arr, n).
    if ((c->sanitize & CM_SAN_ADDRESS) && f->name &&
        strcmp(f->name, "main") == 0) {
        asan_emit_init(c);                  // map the shadow before anything else
        if (c->n_asan_globals > 0) asan_emit_register_globals(c);
    }

    if (body) CM_TRY(lower_compound(c, body));

    // Implicit return for a falling-off-the-end function (C: main returns 0; any
    // void function returns void; other functions are UB but we must terminate
    // the block to satisfy the verifier — emit a defined ret of zero/undef).
    if (!cur_terminated(c)) {
        const cm_type *rt = fnty->u.fn.ret;
        asan_unpoison_stack_all(c);   // ASan: clean redzones before implicit ret
        if (rt->kind == CM_TY_VOID) {
            cm_build_ret(c->b, nullptr);
        } else if (rt->kind == CM_TY_INT) {
            cm_build_ret(c->b, cm_const_int_u64(c->module, rt, 0));
        } else if (rt->kind == CM_TY_FLOAT) {
            cm_apfloat z = cm_apfloat_zero(CM_APFLOAT_BINARY64, false);
            cm_build_ret(c->b, cm_const_fp(c->module, rt, z));
        } else {
            cm_build_ret(c->b, cm_undef(c->module, rt));
        }
    }

    // Canonicalize block order to RPO before handing the function downstream
    // (verifier / optimizer / backend all expect the documented RPO invariant).
    reorder_blocks_rpo(c, f);

    c->nbinds = mark;
    c->func = nullptr; c->b = nullptr; c->entry = nullptr;
    return CM_OK;
}

// Build a constant cm_value for a file-scope scalar initializer expression `e`
// of declared CMIR type `obj`. Returns nullptr if not foldable to a supported
// constant form (caller then leaves the global zero-initialized). Never emits a
// diagnostic — an unsupported initializer simply degrades to zero storage rather
// than miscompiling.
// Recursively evaluate an integer constant initializer to a host u64. Returns
// true on success (the value is masked by the object width at the call site).
static bool fold_int_const(cm_ast_node *e, uint64_t *out) {
    if (!e) return false;
    while (e) {
        if (e->kind == CM_AST_INIT_LIST && e->kid_count == 1) { e = e->kids[0]; continue; }
        if (e->kind == CM_AST_IMPLICIT_CONV || e->kind == CM_AST_CAST) {
            e = e->kids[e->kid_count - 1]; continue;
        }
        break;
    }
    if (!e) return false;
    switch (e->kind) {
        case CM_AST_INT_LIT: case CM_AST_CHAR_LIT: *out = e->u.lit.v.u64; return true;
        case CM_AST_BOOL_LIT: *out = e->u.bool_value ? 1u : 0u; return true;
        case CM_AST_UNARY: {
            uint64_t v;
            if (!fold_int_const(kid(e, 0), &v)) return false;
            switch (e->u.unary.op) {
                case CM_TOK_MINUS: *out = (uint64_t)(-(int64_t)v); return true;
                case CM_TOK_PLUS:  *out = v; return true;
                case CM_TOK_TILDE: *out = ~v; return true;
                case CM_TOK_BANG:  *out = v ? 0u : 1u; return true;
                default: return false;
            }
        }
        default: return false;
    }
}

static const cm_value *fold_global_scalar(cm_lower_ctx *c, cm_ast_node *e,
                                          const cm_type *obj) {
    if (!e) return nullptr;
    // Integer/bool/enum scalar object: evaluate the (possibly negated) constant.
    // lower_eval_iconst handles enum constants and folded arithmetic; fall back
    // to the lighter literal folder.
    if (obj->kind == CM_TY_INT) {
        int64_t sv; uint64_t v;
        if (lower_eval_iconst(c, e, &sv)) return cm_const_int_u64(c->module, obj, (uint64_t)sv);
        if (fold_int_const(e, &v)) return cm_const_int_u64(c->module, obj, v);
        return nullptr;
    }
    // Peel a single-element brace { expr } and conversion wrappers.
    while (e) {
        if (e->kind == CM_AST_INIT_LIST && e->kid_count == 1) { e = e->kids[0]; continue; }
        if (e->kind == CM_AST_IMPLICIT_CONV || e->kind == CM_AST_CAST) {
            e = e->kids[e->kid_count - 1]; continue;
        }
        break;
    }
    if (!e) return nullptr;
    switch (e->kind) {
        case CM_AST_NULLPTR:
            if (obj->kind == CM_TY_PTR) return cm_const_null(c->module, obj);
            return nullptr;
        case CM_AST_INT_LIT: case CM_AST_CHAR_LIT:
            if (obj->kind == CM_TY_PTR && e->u.lit.v.u64 == 0)
                return cm_const_null(c->module, obj);
            return nullptr;
        case CM_AST_FLOAT_LIT: {
            if (obj->kind != CM_TY_FLOAT) return nullptr;
            cm_apfloat_format fmt =
                obj->u.f.fp == CM_FP_F32 ? CM_APFLOAT_BINARY32 :
                obj->u.f.fp == CM_FP_F80 ? CM_APFLOAT_X87_F80  :
                obj->u.f.fp == CM_FP_F128 ? CM_APFLOAT_BINARY128 :
                                            CM_APFLOAT_BINARY64;
            // The scanner leaves lit.v.f64 == 0 (value pending decode); decode the
            // raw spelling here, as the runtime float-literal path does. Reading
            // v.f64 directly produced a 0.0-initialized scalar global.
            const cm_literal *lit = &e->u.lit;
            size_t rlen = 0;
            const char *raw = lit->raw ? cm_intern_str(c->in, lit->raw, &rlen)
                                       : nullptr;
            if (raw && rlen) {
                size_t scan = rlen;
                while (scan > 0) {
                    char ch = raw[scan - 1];
                    if (ch == 'f' || ch == 'F' || ch == 'l' || ch == 'L' ||
                        ch == 'd' || ch == 'D') scan--;
                    else break;
                }
                cm_apfloat f; cm_status st;
                if (lit->flags & CM_LITF_HEX)
                    st = cm_apfloat_from_hex(raw, scan, fmt, CM_RM_NEAREST_EVEN, &f);
                else
                    st = cm_apfloat_from_decimal(raw, scan, fmt, CM_RM_NEAREST_EVEN, &f);
                if (st == CM_OK) return cm_const_fp(c->module, obj, f);
            }
            return cm_const_fp(c->module, obj,
                               cm_apfloat_from_double(c, e->u.lit.v.f64, fmt));
        }
        default:
            return nullptr;
    }
}

// Write the little-endian bytes of a folded scalar constant initializer `e`
// (frontend type `fe`, byte size `esz`) into buf[off..off+esz). Returns false if
// the initializer is not a pure-data constant we can serialize here — notably a
// pointer to another object/string (which would need a relocation, not bytes).

static void reloc_acc_add(cm_lower_ctx *c, reloc_acc *ra, uint64_t off,
                          const char *target, int64_t addend) {
    if (ra->n == ra->cap) {
        uint32_t nc = ra->cap ? ra->cap * 2u : 4u;
        cm_global_reloc *nr = cm_arena_alloc(c->arena, (size_t)nc * sizeof *nr,
                                             alignof(cm_global_reloc));
        if (ra->n) memcpy(nr, ra->relocs, (size_t)ra->n * sizeof *nr);
        ra->relocs = nr; ra->cap = nc;
    }
    ra->relocs[ra->n++] = (cm_global_reloc){ .offset = off, .target_name = target,
                                             .addend = addend };
}

static bool serialize_scalar(cm_lower_ctx *c, cm_ast_node *e, cm_fe_type *fe,
                             uint8_t *buf, uint32_t off, uint32_t esz,
                             reloc_acc *ra) {
    cm_fe_type *d = cm_type_canonical(c->types, fe);
    if (!d) return false;
    // Integers / enums / bool / char. Use the full integer-constant evaluator
    // (handles enum constants, sizeof, nested arithmetic), falling back to the
    // lighter literal folder.
    if (cm_type_is_integer(d) || d->kind == CM_TYPE_ENUM ||
        d->kind == CM_TYPE_BOOL) {
        int64_t sv; uint64_t v;
        // An enum-constant element of a static initializer may be an untyped
        // DECLREF (sema folds aggregate inits without typing each leaf); resolve
        // it against the target's enum type directly.
        cm_ast_node *p = e;
        while (p && (p->kind == CM_AST_IMPLICIT_CONV || p->kind == CM_AST_CAST ||
                     (p->kind == CM_AST_INIT_LIST && p->kid_count == 1)))
            p = p->kids[p->kid_count - 1];
        if (d->kind == CM_TYPE_ENUM && p && p->kind == CM_AST_DECLREF &&
            lower_eval_enum_const(c, d, p->u.declref.name, &sv))
            v = (uint64_t)sv;
        else if (lower_eval_iconst(c, e, &sv)) v = (uint64_t)sv;
        else if (!fold_int_const(e, &v)) return false;
        for (uint32_t i = 0; i < esz && i < 8; i++)
            buf[off + i] = (uint8_t)(v >> (i * 8));
        return true;
    }
    // Floating point.
    if (d->kind == CM_TYPE_FLOAT || d->kind == CM_TYPE_DOUBLE) {
        cm_ast_node *p = e;
        while (p && (p->kind == CM_AST_IMPLICIT_CONV || p->kind == CM_AST_CAST ||
                     (p->kind == CM_AST_INIT_LIST && p->kid_count == 1)))
            p = p->kids[p->kid_count - 1];
        if (!p || p->kind != CM_AST_FLOAT_LIT) return false;
        // The scanner leaves lit.v.f64 == 0 (value pending decode), so we must
        // decode the raw spelling here exactly as the runtime float-literal path
        // (case CM_AST_FLOAT_LIT in lower_expr) does. Reading v.f64 directly
        // serialized every FP initializer as 0.0 — which silently zeroed every
        // static const double table (e.g. pow10_pos's), a fatal self-host bug.
        const cm_literal *lit = &p->u.lit;
        cm_apfloat_format fmt = (esz == 4) ? CM_APFLOAT_BINARY32
                                           : CM_APFLOAT_BINARY64;
        double dv;
        size_t rlen = 0;
        const char *raw = lit->raw ? cm_intern_str(c->in, lit->raw, &rlen)
                                   : nullptr;
        if (raw && rlen) {
            size_t scan = rlen;
            while (scan > 0) {
                char ch = raw[scan - 1];
                if (ch == 'f' || ch == 'F' || ch == 'l' || ch == 'L' ||
                    ch == 'd' || ch == 'D') scan--;
                else break;
            }
            cm_apfloat f; cm_status st;
            if (lit->flags & CM_LITF_HEX)
                st = cm_apfloat_from_hex(raw, scan, fmt, CM_RM_NEAREST_EVEN, &f);
            else
                st = cm_apfloat_from_decimal(raw, scan, fmt, CM_RM_NEAREST_EVEN, &f);
            if (st != CM_OK) return false;
            // Re-interpret the apfloat datum as a host double for byte emission.
            uint64_t fbits = f.bits64;
            memcpy(&dv, &fbits, 8);
        } else {
            dv = lit->v.f64;
        }
        if (esz == 4) {
            float f = (float)dv; uint32_t fb; memcpy(&fb, &f, 4);
            for (int i = 0; i < 4; i++) buf[off + i] = (uint8_t)(fb >> (i * 8));
        } else {
            uint64_t b; memcpy(&b, &dv, 8);
            for (uint32_t i = 0; i < esz && i < 8; i++)
                buf[off + i] = (uint8_t)(b >> (i * 8));
        }
        return true;
    }
    // Pointers. A null constant is zero bytes. A pointer to a string literal
    // becomes a data relocation against an interned string global (the slot
    // holds its address). Other pointer initializers are not yet supported.
    if (d->kind == CM_TYPE_POINTER || d->kind == CM_TYPE_NULLPTR_T) {
        uint64_t v;
        if (fold_int_const(e, &v) && v == 0) return true;   // null -> zero
        cm_ast_node *p = e;
        while (p && (p->kind == CM_AST_IMPLICIT_CONV || p->kind == CM_AST_CAST ||
                     (p->kind == CM_AST_INIT_LIST && p->kid_count == 1)))
            p = p->kids[p->kid_count - 1];
        if (p && p->kind == CM_AST_STRING_LIT && ra) {
            const uint8_t *bytes = (const uint8_t *)p->u.lit.units;
            uint64_t len = (uint64_t)p->u.lit.unit_count *
                           (p->u.lit.unit_size ? p->u.lit.unit_size : 1u);
            if (!bytes || len == 0) return false;
            const cm_value *sg = lower_string_global(c, bytes, len);
            if (!sg || sg->kind != CM_VAL_GLOBAL) return false;
            reloc_acc_add(c, ra, off, sg->u.global->name, 0);
            return true;   // the pointer slot's bytes stay zero; reloc fills it
        }
        // A pointer initialized with the address of a named function or object:
        // `&f`, `f` (function decays), or `&global`. Emit a reloc to that symbol.
        if (p && ra) {
            cm_ast_node *r = p;
            int64_t addend = 0;
            if (r->kind == CM_AST_UNARY && r->u.unary.op == CM_TOK_AMP &&
                r->kid_count >= 1)
                r = r->kids[0];
            while (r && r->kind == CM_AST_IMPLICIT_CONV) r = r->kids[r->kid_count-1];
            if (r && r->kind == CM_AST_DECLREF) {
                size_t nl = 0;
                const char *nm = cm_lower_strid(c, r->u.declref.name, &nl);
                if (nm) {
                    reloc_acc_add(c, ra, off, cm_arena_strdup(c->arena, nm), addend);
                    return true;
                }
            }
        }
        return false;
    }
    return false;
}

// Recursively serialize a constant aggregate (or scalar) initializer `init` for
// frontend type `fe` into buf[off..). Returns false for any component that is
// not pure serializable data (e.g. a pointer-to-string member needing a
// relocation), so the caller can fall back to a clean diagnostic. The whole
// buffer is pre-zeroed, so omitted/short initializers stay zero.
static bool serialize_global_init(cm_lower_ctx *c, cm_ast_node *init,
                                  cm_fe_type *fe, uint8_t *buf, uint32_t off,
                                  reloc_acc *ra) {
    cm_fe_type *d = cm_type_canonical(c->types, fe);
    if (!d) return false;
    bool agg = d->kind == CM_TYPE_STRUCT || d->kind == CM_TYPE_UNION ||
               d->kind == CM_TYPE_ARRAY;
    if (!agg) {
        uint32_t esz = fe_size_of(c, d);
        if (esz == 0) return false;
        return serialize_scalar(c, init, d, buf, off, esz, ra);
    }
    // A string literal initializing a char array: copy its code units directly.
    if (d->kind == CM_TYPE_ARRAY && init && init->kind == CM_AST_STRING_LIT) {
        const uint8_t *bytes = (const uint8_t *)init->u.lit.units;
        uint64_t len = (uint64_t)init->u.lit.unit_count *
                       (init->u.lit.unit_size ? init->u.lit.unit_size : 1u);
        uint32_t cap = fe_size_of(c, d);
        for (uint64_t i = 0; i < len && i < cap; i++) buf[off + i] = bytes[i];
        return true;
    }
    // Aggregate target must have a brace initializer here.
    if (!init || init->kind != CM_AST_INIT_LIST) return false;

    if (d->kind == CM_TYPE_ARRAY) {
        cm_fe_type *et = d->u.array.elem;
        uint32_t esz = fe_size_of(c, et);
        if (esz == 0) return false;
        uint32_t pos = 0;
        for (uint32_t i = 0; i < init->kid_count; i++) {
            cm_ast_node *el = init->kids[i];
            if (!el) return false;
            if (el->kind == CM_AST_DESIGNATED_INIT) {
                // [idx] = val : single index designator only.
                if (el->kid_count < 2) return false;
                cm_ast_node *dz = el->kids[0];
                if (dz->kind != CM_AST_DESIGNATOR_INDEX || el->kid_count != 2)
                    return false;
                int64_t ix;
                if (!lower_eval_iconst(c, dz->kid_count ? dz->kids[0] : nullptr, &ix)
                    || ix < 0) return false;
                pos = (uint32_t)ix;
                el = el->kids[el->kid_count - 1];
            }
            if (!serialize_global_init(c, el, et, buf, off + pos * esz, ra))
                return false;
            pos++;
        }
        return true;
    }
    // STRUCT/UNION: positional members plus single-level `.field =` designators.
    uint32_t pos = 0;
    for (uint32_t i = 0; i < init->kid_count; i++) {
        cm_ast_node *el = init->kids[i];
        if (!el) return false;
        if (el->kind == CM_AST_DESIGNATED_INIT) {
            if (el->kid_count < 2) return false;
            cm_ast_node *dz = el->kids[0];
            if (dz->kind != CM_AST_DESIGNATOR_FIELD || el->kid_count != 2)
                return false;   // nested designators not yet handled
            uint32_t found = d->u.record.member_count;
            for (uint32_t k = 0; k < d->u.record.member_count; k++)
                if (d->u.record.members[k].name == dz->u.declref.name) { found = k; break; }
            if (found == d->u.record.member_count) return false;
            pos = found;
            el = el->kids[el->kid_count - 1];
        }
        // Skip unnamed (padding) bit-fields: they consume no initializer.
        while (pos < d->u.record.member_count &&
               d->u.record.members[pos].bit_width > 0 &&
               d->u.record.members[pos].name == CM_STRID_NONE)
            pos++;
        if (pos >= d->u.record.member_count) break;
        cm_member *m = &d->u.record.members[pos];
        uint32_t moff = (m->offset != CM_SIZE_UNKNOWN) ? m->offset : 0u;
        // Bit-field member: fold the value to an integer constant and OR its low
        // bit_width bits into the storage unit at the right bit position. The
        // unit bytes are already zeroed; ORing packs neighbors correctly.
        if (m->bit_width > 0) {
            cm_ast_node *ve = el;
            if (ve->kind == CM_AST_INIT_LIST && ve->kid_count == 1)
                ve = ve->kids[0];
            int64_t fv;
            if (!lower_eval_iconst(c, ve, &fv)) return false;
            uint64_t maskv = (m->bit_width >= 64) ? ~0ull
                                : ((1ull << m->bit_width) - 1ull);
            uint64_t field = ((uint64_t)fv & maskv) << m->bit_offset;
            uint32_t usz = fe_size_of(c, m->type); if (usz == 0) usz = 4;
            for (uint32_t b = 0; b < usz; b++)
                buf[off + moff + b] |= (uint8_t)((field >> (8u * b)) & 0xffu);
            pos++;
            if (d->kind == CM_TYPE_UNION) break;
            continue;
        }
        if (!serialize_global_init(c, el, m->type, buf, off + moff, ra))
            return false;
        pos++;
        if (d->kind == CM_TYPE_UNION) break;
    }
    return true;
}

// Emit a file-scope variable declaration as a module global. EXTERN declarations
// (no definition in this TU) become external symbols with no storage; tentative
// and explicit definitions become defined globals with a (possibly zero) init.
static void lower_global_var(cm_lower_ctx *c, cm_ast_node *vd) {
    size_t nl = 0;
    const char *nm = cm_lower_strid(c, vd->u.decl.name, &nl);
    if (!nm) return;
    cm_fe_type *fe = vd->u.decl.decl_type ? vd->u.decl.decl_type : vd->type;
    if (!fe) return;
    const cm_type *obj = map_type(c, fe, vd);
    if (!obj) return;   // unsupported type (e.g. aggregate) — skip cleanly
    uint32_t al = fe_align_of(c, fe);

    bool is_static = (vd->u.decl.flags & CM_DECLF_STATIC) != 0;
    bool is_extern = (vd->u.decl.flags & CM_DECLF_EXTERN) != 0;
    cm_ast_node *init = decl_init_kid(vd);

    // Reuse a global already created by a forward reference, else create one.
    cm_global *g = nullptr;
    for (cm_global *it = c->module->globals; it; it = it->next)
        if (it->name && strcmp(it->name, nm) == 0) { g = it; break; }
    cm_applied_attrs aa = lower_collect_attrs(c, vd);
    cm_linkage link = is_static ? CM_LINK_INTERNAL : CM_LINK_EXTERNAL;
    if (aa.weak) link = CM_LINK_WEAK;
    if (!g) {
        g = cm_global_create(c->module, nm, obj, link, false);
        if (!g) return;
    } else {
        g->type = obj; g->linkage = link;
    }
    g->align = al;
    if (aa.section)  g->section = aa.section;
    if (aa.used)     g->used = true;
    if (aa.have_vis) g->visibility = aa.vis;

    // `extern T x;` with no initializer is a pure declaration (no storage here);
    // anything else (tentative, static, or initialized) is a definition.
    if (is_extern && !init) {
        g->is_declaration = true;
        return;
    }
    g->is_declaration = false;
    if (init) {
        bool is_agg = obj->kind == CM_TY_STRUCT || obj->kind == CM_TY_ARRAY;
        if (is_agg) {
            // Aggregate global: serialize the constant initializer into a raw
            // byte blob. A zero-only init (`= {0}` / `= {}`) is left as BSS.
            uint32_t sz = fe_size_of(c, fe);
            if (sz == 0) { lower_errf(c, vd, "aggregate global (unsized)"); return; }
            uint8_t *buf = cm_arena_alloc(c->arena, sz, 16);
            memset(buf, 0, sz);
            reloc_acc ra = { 0 };
            if (init->kind == CM_AST_INIT_LIST && init->kid_count == 0) {
                // empty braces -> all zero -> BSS (leave g->init null)
            } else if (serialize_global_init(c, init, fe, buf, 0, &ra)) {
                g->init_bytes   = buf;
                g->init_len     = sz;
                g->init_relocs  = ra.relocs;
                g->n_init_relocs = ra.n;
            } else {
                // Contains a relocation-needing or unsupported component (e.g. a
                // pointer-to-string member): refuse rather than silently zero.
                lower_errf(c, vd, "aggregate (struct/union) type");
                return;
            }
        } else {
            const cm_value *cv = fold_global_scalar(c, init, obj);
            if (cv) {
                g->init = cv;
            } else {
                // A scalar initializer that is not a plain foldable constant —
                // notably a pointer to a named object/function or string literal
                // (`int *gp = &gb;`, `const char *gs = "...";`). These need a
                // RELOCATION, not data bytes: route through the byte-serializer,
                // which lays a zero slot plus a data reloc the object emitter
                // turns into an ABS64 against the target symbol. Falling through
                // to BSS here (the old bug) left the pointer NULL at runtime.
                uint32_t sz = fe_size_of(c, fe);
                if (sz != 0) {
                    uint8_t *buf = cm_arena_alloc(c->arena, sz, 16);
                    memset(buf, 0, sz);
                    reloc_acc ra = { 0 };
                    if (serialize_global_init(c, init, fe, buf, 0, &ra)) {
                        g->init_bytes   = buf;
                        g->init_len     = sz;
                        g->init_relocs  = ra.relocs;
                        g->n_init_relocs = ra.n;
                    } else {
                        lower_errf(c, vd, "scalar global (non-constant initializer)");
                    }
                }
            }
        }
    }

    // ASan: give every defined data global a trailing redzone and register it so
    // the runtime poisons [end, end+redzone). Skip section-attributed globals
    // (custom layout) and the tiny scalar locals are covered separately.
    if ((c->sanitize & CM_SAN_ADDRESS) && !g->is_declaration && !g->section &&
        obj->kind != CM_TY_FUNC) {
        uint32_t lsz = fe_size_of(c, fe);
        if (lsz > 0) {
            g->redzone = 32u;
            if (c->n_asan_globals == c->cap_asan_globals) {
                uint32_t nc = c->cap_asan_globals ? c->cap_asan_globals * 2u : 8u;
                void *nb = cm_arena_alloc(c->arena, nc * sizeof *c->asan_globals,
                                          alignof(typeof(*c->asan_globals)));
                if (c->asan_globals)
                    memcpy(nb, c->asan_globals,
                           c->n_asan_globals * sizeof *c->asan_globals);
                c->asan_globals = nb; c->cap_asan_globals = nc;
            }
            c->asan_globals[c->n_asan_globals].name = g->name;
            c->asan_globals[c->n_asan_globals].size = lsz;
            c->n_asan_globals++;
        }
    }
}

// ===========================================================================
// Public entry.
// ===========================================================================
cm_lower_opts cm_lower_opts_default(void) {
    return (cm_lower_opts){ .triple = nullptr, .datalayout = nullptr,
                            .assumptions = (cm_ub_set){ 0 } };
}

cm_status cm_lower_tu(cm_arena *arena, cm_type_ctx *types, cm_interner *in,
                      const cm_target_layout *target, cm_diag_engine *diag,
                      cm_ast_node *tu, const cm_lower_opts *opts,
                      cm_module **out_module) {
    if (!arena || !types || !in || !target || !tu || !out_module)
        return CM_ERR_INVALID_ARG;
    *out_module = nullptr;

    cm_lower_opts o = opts ? *opts : cm_lower_opts_default();
    const char *triple = o.triple
        ? o.triple
        : (target->id == CM_TARGET_X86_64_LINUX
               ? "x86_64-unknown-linux-gnu"
               : "aarch64-unknown-linux-gnu");
    const char *dl = o.datalayout ? o.datalayout : "e-m:e-p:64:64-i64:64-n8:16:32:64-S128";

    cm_module *m = cm_module_new(arena, triple, dl, o.assumptions);
    if (!m) return CM_ERR_INVALID_ARG;
    *out_module = m;

    cm_lower_ctx c = {
        .arena = arena, .types = types, .in = in, .target = target,
        .diag = diag, .module = m, .sanitize = o.sanitize,
    };

    // -fsanitize-trap / -fno-sanitize-recover: emit a strong definition of the
    // runtime's (weak) `int __ubsan_abort_on_error = 1;` so handlers abort on the
    // first report. Recover mode (the default) leaves the weak zero in place.
    if (o.sanitize & CM_SAN_TRAP) {
        const cm_type *i32 = cm_ty_int(m, 32);
        cm_global *g = cm_global_create(m, "__ubsan_abort_on_error", i32,
                                        CM_LINK_EXTERNAL, false);
        if (g) {
            uint8_t *bb = cm_arena_alloc(arena, 4, 4);
            bb[0] = 1; bb[1] = 0; bb[2] = 0; bb[3] = 0;
            g->init_bytes = bb; g->init_len = 4; g->align = 4u;
            g->is_declaration = false;
        }
    }

    // -fsanitize=address: emit a strong `int __asan_active = 1;` overriding the
    // runtime's WEAK 0, so the cmlibc malloc/free/realloc hooks switch on the
    // redzoned+quarantined allocator and the shadow gets mapped. A non-ASan
    // program leaves the weak zero in place => hooks are passthroughs.
    if (o.sanitize & CM_SAN_ADDRESS) {
        const cm_type *i32 = cm_ty_int(m, 32);
        cm_global *g = cm_global_create(m, "__asan_active", i32,
                                        CM_LINK_EXTERNAL, false);
        if (g) {
            uint8_t *bb = cm_arena_alloc(arena, 4, 4);
            bb[0] = 1; bb[1] = 0; bb[2] = 0; bb[3] = 0;
            g->init_bytes = bb; g->init_len = 4; g->align = 4u;
            g->is_declaration = false;
        }
    }

    if (tu->kind != CM_AST_TU) {
        lower_errf(&c, tu, "translation unit (root)");
        return CM_ERR_UNSUPPORTED;
    }

    // Pass 1a: emit file-scope variable definitions/declarations as globals so a
    // function body referencing them resolves to a real symbol (and so tentative
    // definitions get storage). Typedefs/records carry no runtime object.
    for (uint32_t i = 0; i < tu->kid_count; i++) {
        cm_ast_node *d = tu->kids[i];
        if (d && d->kind == CM_AST_VAR_DECL &&
            !(d->u.decl.flags & (CM_DECLF_TYPEDEF | CM_DECLF_AUTO)))
            lower_global_var(&c, d);
    }

    // Pass 1b: declare/define all functions so calls can resolve before defs.
    for (uint32_t i = 0; i < tu->kid_count; i++) {
        cm_ast_node *d = tu->kids[i];
        if (d && d->kind == CM_AST_FUNC_DECL) {
            (void)lower_function(&c, d);   // best-effort; errors flagged via diag
        }
    }

    if (c.had_error) return CM_ERR_UNSUPPORTED;
    return CM_OK;
}
