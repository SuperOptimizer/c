// cm_mir.h — target-neutral Machine IR (docs/07 §3).
//
// MIR is the post-instruction-selection, pre-emission representation shared by
// BOTH co-equal backends (x86-64 SysV and arm64 AAPCS). It is deliberately
// target-NEUTRAL in structure: the operand model (virtual regs, physical regs,
// immediates, frame slots, memory operands, labels) and the per-function
// container are common, so the generic linear-scan register allocator
// (cm_regalloc.c) and the prologue/epilogue insertion driver operate on it
// without ever branching on target. Only the *opcode space* and the set of
// physical registers are target-specific; the opcode is an opaque uint16 that
// each backend's isel populates and its emitter consumes.
//
// Everything is arena-allocated; MIR owns no heap individually.
#ifndef CM_CODEGEN_CM_MIR_H
#define CM_CODEGEN_CM_MIR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_arena.h"
#include "cm_loc.h"   // cm_loc — per-instruction source location for -g (DWARF)

typedef struct cm_target_desc cm_target_desc;
typedef struct cm_type        cm_type;

// -g support: one resolved source variable (param/local), produced by isel from
// the CMIR function's debug side table. `slot` indexes cm_mir_func.slots; the
// concrete frame offset is read from slots[slot].offset AFTER PEI has run. `type`
// is the IR object type held in the slot (for the DWARF type DIE).
typedef struct cm_mir_dbg_local {
    const char    *name;
    const cm_type *type;
    int32_t        slot;        // index into cm_mir_func.slots (-1 if unresolved)
    bool           is_param;
} cm_mir_dbg_local;

// ===========================================================================
// §3.1 — virtual registers
// ===========================================================================
// A virtual register is an SSA-ish temporary produced by isel. Each vreg has a
// register *class index* (an index into cm_target_desc->regs->classes) so the
// allocator knows which physical pool to draw from. vreg ids are dense per
// function starting at 0.
typedef uint32_t cm_vreg;
#define CM_VREG_NONE ((cm_vreg)0xFFFFFFFFu)

// Reserved target-NEUTRAL pseudo-opcodes the regalloc spiller emits; each
// backend's emitter recognizes them and prints the appropriate load/store.
//   CM_MOP_RELOAD: operand[0]=preg(def), operand[1]=frame(use)  -> reg <- [slot]
//   CM_MOP_SPILL:  operand[0]=frame(def), operand[1]=preg(use)  -> [slot] <- reg
#define CM_MIR_OP_RELOAD ((uint16_t)0xFFFEu)
#define CM_MIR_OP_SPILL  ((uint16_t)0xFFFDu)

// ===========================================================================
// §3.2 — operand model
// ===========================================================================
typedef enum cm_mop_kind : uint8_t {
    CM_MOP_NONE = 0,
    CM_MOP_VREG,      // virtual register (pre-regalloc)
    CM_MOP_PREG,      // physical register id (target physreg enum)
    CM_MOP_IMM,       // signed immediate
    CM_MOP_FRAME,     // abstract frame slot (resolved by PEI to sp/fp + offset)
    CM_MOP_MEM,       // base-reg + displacement memory operand
    CM_MOP_LABEL,     // basic-block target (by block index within the func)
    CM_MOP_SYM,       // external/global symbol name
} cm_mop_kind;

// A memory operand: [base + index*scale + disp]. base/index are vregs or pregs
// depending on `base_is_preg`/`index_is_preg`. index unused when index == NONE.
typedef struct cm_mem {
    uint32_t base;          // vreg or preg id; CM_VREG_NONE if absent
    uint32_t index;         // vreg or preg id; CM_VREG_NONE if absent
    int32_t  disp;
    uint8_t  scale;         // 1/2/4/8
    bool     base_is_preg;
    bool     index_is_preg;
    bool     rip_relative;  // x86: disp(%rip) form for symbol addressing
} cm_mem;

typedef struct cm_mop {
    cm_mop_kind kind;
    bool        is_def;     // true => this operand is (also) written
    bool        is_use;     // true => this operand is read
    uint8_t     size;       // operand byte width hint (1/2/4/8/16), 0 = default
    union {
        cm_vreg     vreg;       // CM_MOP_VREG
        uint32_t    preg;       // CM_MOP_PREG
        int64_t     imm;        // CM_MOP_IMM
        uint32_t    frame_slot; // CM_MOP_FRAME (index into func->frame slots)
        cm_mem      mem;        // CM_MOP_MEM
        uint32_t    label;      // CM_MOP_LABEL (block index)
        const char *sym;        // CM_MOP_SYM (arena string)
    } u;
} cm_mop;

// ---------------------------------------------------------------------------
// Inline-asm MIR side payload (pointed to by cm_mir_inst.aux when op is the
// backend's INLINEASM opcode). One entry per template operand (outputs first,
// then inputs), giving the physical register the isel pinned it to and its byte
// width; the emitter substitutes %N / %[name] in `templ` with reg_name(preg,sz).
// `is_label`/`label` carry asm-goto label substitution (%lN -> .Lfunc_idx).
// ---------------------------------------------------------------------------
typedef struct cm_asm_mop {
    uint32_t    vreg;       // operand virtual register (resolved post-regalloc);
                            // CM_VREG_NONE if a fixed physical register is pinned
    uint32_t    preg;       // pinned physreg (used iff vreg == CM_VREG_NONE)
    uint8_t     size;       // operand byte width (1/2/4/8)
    bool        is_imm;     // immediate ("i") operand: print $imm, not a register
    int64_t     imm;        // value when is_imm
    bool        is_mem;     // memory ("m") operand: print frame/mem reference
    uint32_t    frame_slot; // when is_mem (frame-based)
    const char *symname;    // [name], or null
} cm_asm_mop;

typedef struct cm_mir_asm {
    const char  *templ;
    cm_asm_mop  *ops; uint32_t nops;       // outputs then inputs, template order
    uint32_t    *labels; uint32_t nlabels; // target block indices (asm goto)
    const char **labelnames; // names of those labels for %l[name] (parallel)
    bool         has_labels;               // asm goto (object encoder limitation)
} cm_mir_asm;

// ===========================================================================
// §3.3 — machine instruction
// ===========================================================================
// `op` is a TARGET-SPECIFIC opcode (each backend defines its own enum). The
// allocator treats it opaquely; only the operand flags (is_def/is_use) and any
// implicit clobber set matter to it.
typedef struct cm_mir_inst {
    uint16_t  op;                 // target opcode (backend-defined)
    uint16_t  noperands;
    cm_mop   *operands;           // arena array, length noperands
    uint64_t  implicit_defs;      // bitset of clobbered pregs (e.g. call clobbers)
    bool      is_call;            // hint for allocator (caller-saved across)
    bool      is_terminator;      // ends a block
    bool      is_move;            // reg<-reg copy (coalescing/spill hint)
    const char *comment;          // optional trailing asm comment (nullable)
    const void *aux;              // opcode-specific side payload (e.g. inline-asm
                                  // template + operand binding); nullable

    cm_loc    loc;                // originating source location (-g DWARF lines)
    struct cm_mir_inst *prev, *next;
} cm_mir_inst;

// ===========================================================================
// §3.4 — machine basic block
// ===========================================================================
typedef struct cm_mir_block {
    uint32_t     index;           // dense position within the function
    const char  *label;           // emitted label (arena string, may be null)
    cm_mir_inst *first, *last;    // intrusive list
    uint32_t    *succs; uint32_t  nsuccs;   // successor block indices (CFG)
    uint32_t     cap_succs;                 // capacity of succs[] (geometric growth)
} cm_mir_block;

// ===========================================================================
// §3.5 — frame slot (abstract local storage; PEI assigns concrete offsets)
// ===========================================================================
typedef struct cm_frame_slot {
    uint32_t size;
    uint32_t align;
    int32_t  offset;     // assigned by PEI (relative to frame base); 0 until then
    bool     assigned;
} cm_frame_slot;

// ===========================================================================
// §3.6 — per-function MIR container
// ===========================================================================
typedef struct cm_mir_func {
    cm_arena            *arena;
    const cm_target_desc*target;
    const char          *name;          // symbol name (arena string)
    bool                 is_global;     // external linkage => .globl

    // -g support: the "current" source location, set by isel before lowering each
    // CMIR instruction; cm_mir_emit() stamps it onto every machine inst it
    // creates so no per-callsite change is needed. CM_LOC_NONE when not building
    // debug info (the default), in which case it costs nothing.
    cm_loc               cur_loc;

    cm_mir_block       **blocks; uint32_t nblocks; uint32_t cap_blocks;

    uint32_t             next_vreg;     // dense vreg id allocator
    uint8_t             *vreg_class;    // [next_vreg] register-class index per vreg
    uint32_t             vreg_cap;

    cm_frame_slot       *slots; uint32_t nslots; uint32_t cap_slots;

    // Filled by regalloc / PEI:
    int32_t             *vreg_assign;   // [next_vreg] assigned preg, or -1 if spilled
    int32_t             *vreg_spill;    // [next_vreg] spill frame-slot index, or -1
    uint64_t             used_callee_saved;  // callee-saved pregs touched (for PEI)
    uint32_t             frame_size;    // total local frame bytes (set by PEI)
    bool                 made_call;     // function performs any call (frame realign)
    // x86 SysV: bytes reserved at the BOTTOM of the frame (lowest addresses, i.e.
    // [%rsp + 0 .. outgoing_args)) for MEMORY-class (byval) outgoing call args.
    // PEI lays these below all locals so they sit exactly at the call-time rsp.
    uint32_t             outgoing_args;

    // -g: resolved source params/locals (name, IR type, frame slot index). Filled
    // by isel from the CMIR function's debug side table; empty when not building
    // debug info. The concrete frame offset is slots[dbg_locals[i].slot].offset.
    cm_mir_dbg_local    *dbg_locals; uint32_t n_dbg_locals;
} cm_mir_func;

// --- construction helpers (arena-backed) -----------------------------------
[[nodiscard]] cm_mir_func  *cm_mir_func_new(cm_arena *a, const cm_target_desc *t,
                                            const char *name, bool is_global);
[[nodiscard]] cm_mir_block *cm_mir_block_new(cm_mir_func *f, const char *label);
[[nodiscard]] cm_vreg       cm_mir_new_vreg(cm_mir_func *f, uint8_t reg_class);
[[nodiscard]] uint32_t      cm_mir_new_slot(cm_mir_func *f, uint32_t size, uint32_t align);

// Append a fresh instruction (noperands operands, zeroed) to the end of `b`.
[[nodiscard]] cm_mir_inst  *cm_mir_emit(cm_mir_func *f, cm_mir_block *b,
                                        uint16_t op, uint16_t noperands);
// Insert `ni` immediately before `at` in its block (used by spilling).
void cm_mir_insert_before(cm_mir_block *b, cm_mir_inst *at, cm_mir_inst *ni);
void cm_mir_insert_after (cm_mir_block *b, cm_mir_inst *at, cm_mir_inst *ni);
// Allocate a detached instruction (not yet linked) for later insertion.
[[nodiscard]] cm_mir_inst  *cm_mir_inst_alloc(cm_mir_func *f, uint16_t op,
                                              uint16_t noperands);
void cm_mir_add_succ(cm_mir_func *f, cm_mir_block *b, uint32_t succ_index);

// --- target-level peephole (src/opt/cm_peephole.c) -------------------------
// Post-isel, post-regalloc machine-IR peephole. Applies only provably sound,
// target-neutral local rewrites (currently: redundant self-move elimination).
// Returns the number of instructions removed. Safe on both x86-64 and arm64.
uint32_t cm_peephole_run(cm_mir_func *f);

// --- target-level local instruction scheduler (src/codegen/cm_sched.c) ------
// Post-isel, POST-REGALLOC within-basic-block list scheduler (x86-64). DEFAULT
// OFF: only reorders when the environment variable CM_SCHED is set to a non-zero
// value; otherwise a no-op (codegen byte-identical => self-host holds). Reorders
// independent machine instructions to hide latency, gated by a conservative
// dependency DAG (true/anti/output register deps incl. EFLAGS, memory deps, and
// hard barriers for calls/asm/frame traffic/spills). Returns the number of blocks
// whose order changed (for measurement); callers may ignore it.
uint32_t cm_sched_run(cm_mir_func *f);

// --- operand builders (value semantics) ------------------------------------
[[nodiscard]] static inline cm_mop cm_mop_vreg(cm_vreg v, bool def, bool use, uint8_t size) {
    return (cm_mop){ .kind = CM_MOP_VREG, .is_def = def, .is_use = use, .size = size, .u.vreg = v };
}
[[nodiscard]] static inline cm_mop cm_mop_preg(uint32_t p, bool def, bool use, uint8_t size) {
    return (cm_mop){ .kind = CM_MOP_PREG, .is_def = def, .is_use = use, .size = size, .u.preg = p };
}
[[nodiscard]] static inline cm_mop cm_mop_imm(int64_t v) {
    return (cm_mop){ .kind = CM_MOP_IMM, .is_use = true, .u.imm = v };
}
[[nodiscard]] static inline cm_mop cm_mop_frame(uint32_t slot) {
    return (cm_mop){ .kind = CM_MOP_FRAME, .is_use = true, .u.frame_slot = slot };
}
[[nodiscard]] static inline cm_mop cm_mop_label(uint32_t blk) {
    return (cm_mop){ .kind = CM_MOP_LABEL, .is_use = true, .u.label = blk };
}
[[nodiscard]] static inline cm_mop cm_mop_sym(const char *s) {
    return (cm_mop){ .kind = CM_MOP_SYM, .is_use = true, .u.sym = s };
}

#endif // CM_CODEGEN_CM_MIR_H
