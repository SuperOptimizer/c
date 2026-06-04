// cm_ir.h — CMIR core data model (docs/05 §3,§4,§5,§6,§7,§12,§13).
//
// CMIR is cm's own SSA IR: the contract between the frontend (lowering) and the
// backends. This header owns the core data model — the module, function, block,
// value, instruction, type system, opcode enum, and the UB-assumption set — plus
// the type/constant constructors. The builder (cm_irbuilder.h), printer/parser
// (cm_irprint.h), and verifier (cm_irverify.h) build on these.
//
// Everything is arena-allocated; CMIR objects own no heap individually and are
// released by arena reset. Iteration orders are explicit and stable (docs/02 §7).
#ifndef CM_IR_CM_IR_H
#define CM_IR_CM_IR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_apfloat.h"
#include "cm_apint.h"
#include "cm_arena.h"
#include "cm_loc.h"

typedef struct cm_module cm_module;
typedef struct cm_type   cm_type;    // interned; pointer identity == type identity
typedef struct cm_value  cm_value;   // typed SSA value
typedef struct cm_inst   cm_inst;
typedef struct cm_block  cm_block;
typedef struct cm_func   cm_func;
typedef struct cm_global cm_global;

// ===========================================================================
// §12 — flag-gated UB-assumption set (docs/05 §12.1). Stable numbering forever.
// ===========================================================================
typedef enum cm_ub_assumption : uint32_t {
    CM_UB_STRICT_OVERFLOW      = 1u << 0,
    CM_UB_STRICT_ALIASING      = 1u << 1,
    CM_UB_FINITE_MATH          = 1u << 2,
    CM_UB_ASSOC_MATH           = 1u << 3,
    CM_UB_RECIP_MATH           = 1u << 4,
    CM_UB_NO_SIGNED_ZEROS      = 1u << 5,
    CM_UB_NO_TRAPPING_MATH     = 1u << 6,
    CM_UB_STRICT_RESTRICT      = 1u << 7,
    CM_UB_STRICT_ENUMS         = 1u << 8,
    CM_UB_STRICT_BOOL          = 1u << 9,
    CM_UB_NULL_UB              = 1u << 10,
    CM_UB_PTR_OVERFLOW         = 1u << 11,
    CM_UB_FLOAT_CAST_OVF       = 1u << 12,
    CM_UB_INFINITE_LOOPS_UB    = 1u << 13,
    CM_UB_DELETE_NULL_DEREF    = 1u << 14,
    CM_UB_NO_STRICT_ALIGN_VIOL = 1u << 15,
    CM_UB_DEFINED_OOB_NONE     = 1u << 16,
    CM_UB_INT_DIV_NONNEG_OK    = 1u << 17,
    CM_UB_NO_SIGNALING_NAN     = 1u << 18,
    CM_UB_NO_OBJECT_LIFETIME_UB = 1u << 19,
    // Narrow C11 §6.8.5p6 forward-progress assumption for
    // controlling-expression-free loops (docs/13 §05-OQ6); default ON at -O2,
    // distinct from the aggressive CM_UB_INFINITE_LOOPS_UB (-Ofast only).
    CM_UB_C11_FORWARD_PROGRESS  = 1u << 20,
} cm_ub_assumption;

typedef struct cm_ub_set { uint32_t bits; } cm_ub_set;

[[nodiscard]] static inline bool cm_ub_has(cm_ub_set s, cm_ub_assumption a) {
    return (s.bits & (uint32_t)a) != 0u;
}

// Mutating/combining helpers for the assumption bitset (docs/05 §12.1). All are
// pure value transforms; the set is a plain uint32 bitmask.
[[nodiscard]] static inline cm_ub_set cm_ub_set_empty(void) {
    return (cm_ub_set){ .bits = 0u };
}
[[nodiscard]] static inline cm_ub_set cm_ub_add(cm_ub_set s, cm_ub_assumption a) {
    return (cm_ub_set){ .bits = s.bits | (uint32_t)a };
}
[[nodiscard]] static inline cm_ub_set cm_ub_remove(cm_ub_set s, cm_ub_assumption a) {
    return (cm_ub_set){ .bits = s.bits & ~(uint32_t)a };
}
[[nodiscard]] static inline cm_ub_set cm_ub_union(cm_ub_set a, cm_ub_set b) {
    return (cm_ub_set){ .bits = a.bits | b.bits };
}
[[nodiscard]] static inline cm_ub_set cm_ub_intersect(cm_ub_set a, cm_ub_set b) {
    return (cm_ub_set){ .bits = a.bits & b.bits };
}
[[nodiscard]] static inline bool cm_ub_set_eq(cm_ub_set a, cm_ub_set b) {
    return a.bits == b.bits;
}

// ===========================================================================
// §4.2 — IR type system
// ===========================================================================
typedef enum cm_typekind : uint8_t {
    CM_TY_VOID, CM_TY_INT, CM_TY_FLOAT, CM_TY_PTR,
    CM_TY_ARRAY, CM_TY_VECTOR, CM_TY_STRUCT, CM_TY_FUNC,
} cm_typekind;

// Floating kinds (docs/05 §4.2). f80 is x86-family only (§11.1, verifier-enforced).
typedef enum cm_fpkind : uint8_t {
    CM_FP_F16, CM_FP_BF16, CM_FP_F32, CM_FP_F64, CM_FP_F80, CM_FP_F128,
} cm_fpkind;

struct cm_type {
    cm_typekind kind;
    union {
        struct { uint32_t bits; } i;                 // CM_TY_INT  (iN, 1..max)
        struct { cm_fpkind fp; } f;                  // CM_TY_FLOAT
        struct { uint32_t addrspace; } ptr;          // CM_TY_PTR
        struct { const cm_type *elt; uint64_t n; } arr;   // CM_TY_ARRAY
        struct { const cm_type *elt; uint32_t n; } vec;   // CM_TY_VECTOR
        struct {                                     // CM_TY_STRUCT
            const cm_type *const *fields;
            uint32_t nfields;
            bool     packed;
            const char *name;                        // nullable (literal struct)
        } st;
        struct {                                     // CM_TY_FUNC
            const cm_type *ret;
            const cm_type *const *params;
            uint32_t nparams;
            bool     variadic;
        } fn;
    } u;
    // Interning chain bucket link (private; used by the per-module type table).
    const cm_type *intern_next;
};

[[nodiscard]] const cm_type *cm_ty_void  (cm_module *m);
[[nodiscard]] const cm_type *cm_ty_int   (cm_module *m, uint32_t bits);
[[nodiscard]] const cm_type *cm_ty_float (cm_module *m, cm_fpkind k);
[[nodiscard]] const cm_type *cm_ty_ptr   (cm_module *m, uint32_t addrspace);
[[nodiscard]] const cm_type *cm_ty_array (cm_module *m, const cm_type *elt, uint64_t n);
[[nodiscard]] const cm_type *cm_ty_vec   (cm_module *m, const cm_type *elt, uint32_t n);
[[nodiscard]] const cm_type *cm_ty_struct(cm_module *m, const cm_type *const *fields,
                                          uint32_t nfields, bool packed,
                                          const char *name /*nullable*/);
[[nodiscard]] const cm_type *cm_ty_func  (cm_module *m, const cm_type *ret,
                                          const cm_type *const *params,
                                          uint32_t nparams, bool variadic);

[[nodiscard]] bool cm_fpkind_is_f80(cm_fpkind k);
[[nodiscard]] const char *cm_fpkind_name(cm_fpkind k);   // "f16".."f128"

// ===========================================================================
// §4.1 — values
// ===========================================================================
typedef enum cm_valkind : uint8_t {
    CM_VAL_INST, CM_VAL_BLOCKPARAM, CM_VAL_ARG,
    CM_VAL_CONST_INT, CM_VAL_CONST_FP, CM_VAL_CONST_NULL,
    CM_VAL_CONST_UNDEF, CM_VAL_CONST_POISON,
    CM_VAL_CONST_AGG, CM_VAL_GLOBAL, CM_VAL_BLOCKADDR,
} cm_valkind;

struct cm_value {
    cm_valkind     kind;
    const cm_type *type;
    uint32_t       id;        // dense print id within its function (unnamed values)
    const char    *name;      // optional symbolic name (nullable)
    cm_loc         loc;        // source location for diagnostics (CM_LOC_NONE if none)
    union {
        cm_inst   *inst;                          // CM_VAL_INST  (back-pointer)
        struct { cm_block *block; uint32_t index; } bparam;  // CM_VAL_BLOCKPARAM
        struct { cm_func *func; uint32_t index; }  arg;      // CM_VAL_ARG
        cm_apint   cint;                          // CM_VAL_CONST_INT
        cm_apfloat cfp;                           // CM_VAL_CONST_FP
        cm_global *global;                        // CM_VAL_GLOBAL
        cm_block  *blockaddr;                     // CM_VAL_BLOCKADDR
        struct { const cm_value *const *elems; uint32_t n; } agg;  // CM_VAL_CONST_AGG
    } u;
};

[[nodiscard]] static inline const cm_type *cm_value_type(const cm_value *v) { return v->type; }
[[nodiscard]] static inline cm_valkind     cm_value_kind(const cm_value *v) { return v->kind; }
[[nodiscard]] bool cm_value_is_constant(const cm_value *v);

// §7 — constants. Integer values use cm_apint at the value's iN width.
[[nodiscard]] const cm_value *cm_const_int   (cm_module *m, const cm_type *iN, cm_apint v);
[[nodiscard]] const cm_value *cm_const_int_u64(cm_module *m, const cm_type *iN, uint64_t v);
[[nodiscard]] const cm_value *cm_const_fp    (cm_module *m, const cm_type *fT, cm_apfloat v);
[[nodiscard]] const cm_value *cm_const_null  (cm_module *m, const cm_type *ptr);
[[nodiscard]] const cm_value *cm_undef       (cm_module *m, const cm_type *t);
[[nodiscard]] const cm_value *cm_poison      (cm_module *m, const cm_type *t);
[[nodiscard]] const cm_value *cm_global_ref  (cm_module *m, cm_global *g);

// ===========================================================================
// §5 — opcodes
// ===========================================================================
typedef enum cm_opcode : uint16_t {
    CM_OP_INVALID = 0,
    // §5.1 integer / bitwise
    CM_OP_ADD, CM_OP_SUB, CM_OP_MUL,
    CM_OP_UDIV, CM_OP_SDIV, CM_OP_UREM, CM_OP_SREM,
    CM_OP_AND, CM_OP_OR, CM_OP_XOR,
    CM_OP_SHL, CM_OP_LSHR, CM_OP_ASHR,
    // §5.2 floating
    CM_OP_FADD, CM_OP_FSUB, CM_OP_FMUL, CM_OP_FDIV, CM_OP_FREM, CM_OP_FNEG,
    // §5.3 comparisons
    CM_OP_ICMP, CM_OP_FCMP,
    // §5.4 casts
    CM_OP_TRUNC, CM_OP_ZEXT, CM_OP_SEXT,
    CM_OP_FPTRUNC, CM_OP_FPEXT,
    CM_OP_FPTOUI, CM_OP_FPTOSI, CM_OP_UITOFP, CM_OP_SITOFP,
    CM_OP_PTRTOINT, CM_OP_INTTOPTR, CM_OP_BITCAST, CM_OP_ADDRSPACECAST,
    // §5.5 aggregate / vector
    CM_OP_EXTRACTVALUE, CM_OP_INSERTVALUE,
    CM_OP_EXTRACTELEMENT, CM_OP_INSERTELEMENT, CM_OP_SHUFFLEVECTOR,
    CM_OP_GEP,
    // §5.6 memory
    CM_OP_ALLOCA, CM_OP_LOAD, CM_OP_STORE,
    // select (§5)
    CM_OP_SELECT,
    // §5.8 calls
    CM_OP_CALL,
    // §6 phi / block parameters (classic phi spelling)
    CM_OP_PHI,
    // §5.9 terminators
    CM_OP_RET, CM_OP_BR, CM_OP_CONDBR, CM_OP_SWITCH, CM_OP_UNREACHABLE,
    // GNU extended inline asm (opaque target-asm block; payload in x.asm_).
    // Appended at the end so existing serialized opcode values are unchanged.
    CM_OP_INLINE_ASM,
    CM_OP__COUNT,
} cm_opcode;

[[nodiscard]] const char *cm_opcode_name(cm_opcode op);
[[nodiscard]] bool        cm_opcode_is_terminator(cm_opcode op);

// Instruction flag bits (docs/05 §5.1, §5.4, §5.7). Shared with the builder.
typedef enum cm_inst_flag : uint32_t {
    CM_FLAG_NSW      = 1u << 0,
    CM_FLAG_NUW      = 1u << 1,
    CM_FLAG_EXACT    = 1u << 2,
    CM_FLAG_INBOUNDS = 1u << 3,
    CM_FLAG_VOLATILE = 1u << 4,
    // fast-math (§5.2)
    CM_FLAG_NNAN     = 1u << 5,
    CM_FLAG_NINF     = 1u << 6,
    CM_FLAG_NSZ      = 1u << 7,
    CM_FLAG_ARCP     = 1u << 8,
    CM_FLAG_CONTRACT = 1u << 9,
    CM_FLAG_AFN      = 1u << 10,
    CM_FLAG_REASSOC  = 1u << 11,
} cm_inst_flag;

// §5.3 icmp / fcmp predicates.
typedef enum cm_icmp_pred : uint8_t {
    CM_ICMP_EQ, CM_ICMP_NE,
    CM_ICMP_UGT, CM_ICMP_UGE, CM_ICMP_ULT, CM_ICMP_ULE,
    CM_ICMP_SGT, CM_ICMP_SGE, CM_ICMP_SLT, CM_ICMP_SLE,
} cm_icmp_pred;

typedef enum cm_fcmp_pred : uint8_t {
    CM_FCMP_FALSE, CM_FCMP_OEQ, CM_FCMP_OGT, CM_FCMP_OGE, CM_FCMP_OLT,
    CM_FCMP_OLE, CM_FCMP_ONE, CM_FCMP_ORD,
    CM_FCMP_UEQ, CM_FCMP_UGT, CM_FCMP_UGE, CM_FCMP_ULT, CM_FCMP_ULE,
    CM_FCMP_UNE, CM_FCMP_UNO, CM_FCMP_TRUE,
} cm_fcmp_pred;

[[nodiscard]] const char *cm_icmp_pred_name(cm_icmp_pred p);
[[nodiscard]] const char *cm_fcmp_pred_name(cm_fcmp_pred p);

// One incoming phi edge (classic phi spelling): value from a predecessor block.
typedef struct cm_phi_edge {
    const cm_value *value;
    cm_block       *pred;
} cm_phi_edge;

// ---------------------------------------------------------------------------
// GNU extended inline asm (CM_OP_INLINE_ASM). The instruction is an opaque
// machine-asm block. Its `operands` array is, in order: every output operand's
// destination POINTER (lvalue address) followed by every input operand's VALUE.
// `asm_constraints[k]` describes operand k in template-numbering order: outputs
// first (indices 0..noutputs-1), then inputs. Backend substitutes %N / %[name]
// with the chosen register/immediate and writes each register output back to
// its destination pointer after the block. `clobbers` are lowercased clobber
// names ("memory","cc",reg). `labels` are asm-goto target blocks.
// ---------------------------------------------------------------------------
typedef struct cm_asm_constraint {
    const char    *str;        // the constraint text ("=r","r","m","i","0",...)
    const char    *symname;    // [name] symbolic name or null
    const cm_type *type;       // operand value type (for size selection)
    bool           is_output;
    bool           early_clobber;   // '&'
    int            tied_to;    // matching-constraint: input tied to output #, else -1
} cm_asm_constraint;

typedef struct cm_ir_asm {
    const char        *templ;
    cm_asm_constraint *constraints; uint32_t nconstraints;  // outputs then inputs
    uint32_t           noutputs;    // first noutputs operands are dest pointers
    const char       **clobbers;    uint32_t nclobbers;
    cm_block         **labels;      uint32_t nlabels;
    const char       **labelnames;  // source label names (parallel to labels)
    bool               is_volatile;
} cm_ir_asm;

// One switch case: constant -> target block.
typedef struct cm_switch_case {
    const cm_value *cval;     // CM_VAL_CONST_INT, typed like the condition
    cm_block       *dest;
} cm_switch_case;

// ===========================================================================
// §5 — instruction
// ===========================================================================
struct cm_inst {
    cm_opcode   op;
    uint32_t    flags;        // cm_inst_flag bitset
    cm_block   *parent;       // owning block
    cm_inst    *prev, *next;  // intrusive list within the block
    cm_loc      loc;

    // Result is itself a value when non-void (kind CM_VAL_INST). `result` is
    // null for void-result instructions (store, br, ret void, ...).
    cm_value   *result;

    // Ordered operand list.
    const cm_value **operands;
    uint32_t         num_operands;

    // Opcode-specific payload.
    union {
        struct { const cm_type *elt; } gep;          // GEP source element type
        struct { const cm_type *elt; uint32_t align;
                 const cm_value *count; } alloca_;    // ALLOCA  (count nullable)
        struct { const cm_type *ty; uint32_t align; } mem;   // LOAD/STORE access type
        struct { cm_icmp_pred pred; } icmp;
        struct { cm_fcmp_pred pred; } fcmp;
        struct { const cm_type *to; } cast;          // cast destination type
        struct { const cm_type *fnty; cm_block *unwind_to;
                 // By-value aggregate return: the caller-allocated destination
                 // object (a pointer value). When non-null the backend deposits
                 // the returned aggregate here (small: from return regs; large:
                 // the callee writes it via the sret/x8 register). nullptr for
                 // scalar/void returns. Set by the lowerer, not cm_build_call.
                 const cm_value *sret; } call;
        struct { cm_block *dest; } br;               // BR
        struct { cm_block *t, *f; } condbr;          // CONDBR (cond is operand[0])
        struct { cm_block *default_dest;
                 const cm_switch_case *cases; uint32_t ncases; } sw;   // SWITCH
        struct { const cm_phi_edge *edges; uint32_t nedges; } phi;
        struct { const uint32_t *indices; uint32_t n; } agg;  // extract/insertvalue
        const cm_ir_asm *asm_;                       // CM_OP_INLINE_ASM payload
    } x;
};

[[nodiscard]] static inline cm_opcode cm_inst_op(const cm_inst *i) { return i->op; }
[[nodiscard]] static inline uint32_t  cm_inst_num_operands(const cm_inst *i) { return i->num_operands; }
[[nodiscard]] static inline const cm_value *cm_inst_operand(const cm_inst *i, uint32_t n) {
    return i->operands[n];
}
[[nodiscard]] static inline const cm_value *cm_inst_as_value(const cm_inst *i) { return i->result; }

// ===========================================================================
// §3 — blocks
// ===========================================================================
struct cm_block {
    cm_func   *parent;
    uint32_t   id;            // dense; print/layout order key
    const char *name;         // optional label name (nullable)
    cm_inst   *first, *last;  // intrusive instruction list

    // §6 block parameters (canonical SSA-merge model). Function entry uses these
    // for arguments. The printer prints phis by default; both forms parse.
    const cm_value **params;
    uint32_t         nparams;

    // CFG predecessor cache (deterministic, block-id sorted), filled lazily.
    cm_block **preds;
    uint32_t   npreds;
};

[[nodiscard]] cm_inst *cm_block_terminator(const cm_block *b);   // null if none

// ===========================================================================
// §3 — functions
// ===========================================================================
typedef enum cm_linkage : uint8_t {
    CM_LINK_EXTERNAL, CM_LINK_INTERNAL, CM_LINK_WEAK,
    CM_LINK_COMMON, CM_LINK_LINKONCE, CM_LINK_PRIVATE, CM_LINK_APPENDING,
} cm_linkage;

typedef enum cm_visibility : uint8_t {
    CM_VIS_DEFAULT, CM_VIS_HIDDEN, CM_VIS_PROTECTED,
} cm_visibility;

struct cm_func {
    cm_module     *module;
    const char    *name;
    const cm_type *type;       // CM_TY_FUNC signature
    cm_linkage     linkage;
    cm_visibility  visibility;
    uint32_t       align;
    bool           is_definition;   // false => external declaration (no body)
    // Attribute-driven placement/keep flags (slice 3b):
    const char    *section;         // __attribute__((section("name"))), or null (.text)
    bool           used;            // __attribute__((used)): keep even if unreferenced
    bool           noreturn;        // _Noreturn / __attribute__((noreturn))
    bool           always_inline;   // __attribute__((always_inline)) (hint)
    bool           noinline;        // __attribute__((noinline)) (hint)
    bool           cold, hot;       // placement hints (accepted; no miscompile)

    cm_ub_set      assumptions;     // effective set (overrides module; §12.2)
    bool           has_assumptions; // whether the override is present

    // Parameters as SSA values (kind CM_VAL_ARG).
    cm_value     **params;
    uint32_t       nparams;

    // Basic blocks in deterministic (RPO-from-entry canonical) order.
    cm_block     **blocks;
    uint32_t       nblocks;
    uint32_t       cap_blocks;

    uint32_t       next_value_id;   // dense unnamed-value numbering
    uint32_t       next_block_id;

    // -g debug info (M8e): source-level params/locals, recorded by the lowerer as
    // it pushes name bindings. Each entry names the source variable and the
    // entry-block ALLOCA value that holds it; the backend maps the alloca to its
    // frame slot, the IR object type comes from the alloca's element type. Empty
    // (null) unless lowering was asked to retain debug info — costs nothing
    // otherwise and never affects emitted text (it is a side table).
    struct cm_dbg_local {
        const char     *name;       // source variable name (arena string)
        const cm_value *alloca;     // the CM_OP_ALLOCA result holding the object
        bool            is_param;   // formal parameter vs ordinary local
        cm_loc          loc;        // declaration location
    }             *dbg_locals;
    uint32_t       n_dbg_locals;
    uint32_t       cap_dbg_locals;

    cm_func       *next;            // module function list link
};
typedef struct cm_dbg_local cm_dbg_local;

[[nodiscard]] static inline cm_block *cm_func_entry(const cm_func *f) {
    return f->nblocks ? f->blocks[0] : nullptr;
}

// ===========================================================================
// §7 — globals
// ===========================================================================
struct cm_global {
    cm_module     *module;
    const char    *name;
    const cm_type *type;
    cm_linkage     linkage;
    cm_visibility  visibility;
    bool           is_constant;     // `constant` vs `global`
    uint32_t       align;
    // Attribute-driven placement/keep flags (slice 3b):
    const char    *section;         // __attribute__((section("name"))), or null
    bool           used;            // __attribute__((used)): keep even if unreferenced
    const cm_value *init;           // nullable constant initializer
    const uint8_t  *init_bytes;     // nullable raw initializer bytes (string lit data)
    uint64_t        init_len;       // length of init_bytes (when non-null)
    bool           is_declaration;  // true: external decl only (no storage here)
    // ASan global redzone: extra trailing zero bytes reserved after the object's
    // logical size (the symbol size stays the logical size). 0 in the default
    // (non-ASan) path => emitted storage is byte-identical. The runtime poisons
    // [beg+size, beg+size+redzone) so a global-buffer-overflow is caught.
    uint32_t        redzone;
    // Data relocations for an aggregate `init_bytes` blob: at byte `offset` the
    // (pointer-sized) slot holds the address of global `target_name` + `addend`.
    // Used for pointer-to-string-literal members of a static aggregate.
    struct cm_global_reloc {
        uint64_t    offset;
        const char *target_name;
        int64_t     addend;
    }              *init_relocs;
    uint32_t        n_init_relocs;
    cm_global     *next;
};
typedef struct cm_global_reloc cm_global_reloc;

// ===========================================================================
// §3 / §13 — module
// ===========================================================================
struct cm_module {
    cm_arena   *arena;
    const char *triple;
    const char *datalayout;
    cm_ub_set   assumptions;        // module-level baseline (§12.2)

    cm_func    *funcs, *funcs_last;     // declarations + definitions, in order
    cm_global  *globals, *globals_last; // in order

    // Interned type table (chained hash buckets; pointer identity == type id).
    const cm_type **type_buckets;
    uint32_t        type_nbuckets;
    uint32_t        type_count;
};

[[nodiscard]] cm_module *cm_module_new(cm_arena *a, const char *triple,
                                       const char *datalayout, cm_ub_set assumptions);

[[nodiscard]] static inline cm_ub_set cm_module_assumptions(const cm_module *m) {
    return m->assumptions;
}
[[nodiscard]] cm_ub_set cm_func_assumptions(const cm_func *f);  // effective

// Function / global / block creation (arena-allocated; appended in order).
[[nodiscard]] cm_func   *cm_func_create(cm_module *m, const char *name,
                                        const cm_type *fnty, cm_linkage link,
                                        bool is_definition);
[[nodiscard]] cm_global *cm_global_create(cm_module *m, const char *name,
                                          const cm_type *ty, cm_linkage link,
                                          bool is_constant);
// Append a fresh block to `f`; `name` nullable. Entry is the first appended.
[[nodiscard]] cm_block  *cm_block_create(cm_func *f, const char *name);

// True if the module triple targets an x86-family CPU (for §11.1 f80 rule).
[[nodiscard]] bool cm_module_triple_is_x86(const cm_module *m);

#endif // CM_IR_CM_IR_H
