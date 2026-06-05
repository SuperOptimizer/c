// cm_peephole.c — target-level (post-isel) machine-IR peephole pass.
//
// This pass runs LATE, on the post-instruction-selection Machine IR
// (cm_mir_func), AFTER register allocation has assigned every virtual register a
// physical register (cm_mir_func.vreg_assign[]). It is the single place where
// target-neutral, provably sound local rewrites are applied to the machine
// instruction stream before the encoder/emitter consumes it. It is shared by
// BOTH co-equal backends (x86-64 SysV and arm64 AAPCS): the rewrites are
// expressed purely in terms of the target-neutral MIR operand model plus the
// per-instruction `is_move` hint each backend's isel sets on reg<-reg copies, so
// the pass never branches on the opcode space of either ISA.
//
// IMPORTANT — the register model post-regalloc: cm_regalloc does NOT rewrite
// non-spilled operands' kind to CM_MOP_PREG; they stay CM_MOP_VREG and the
// emitter resolves them to a physreg through f->vreg_assign[vreg] at print/encode
// time (exactly like cm_x86_emit.c's resolve_reg). So this pass resolves BOTH a
// PREG operand (already physical) and a VREG operand (via vreg_assign) to its
// final physical register before deciding anything. A spilled vreg
// (vreg_assign == -1) is treated as UNRESOLVED and never matched — deleting a
// move that touches memory would be a miscompile.
//
// CORRECTNESS POLICY (Optimization & Correctness milestone): every rewrite here
// must be individually sound for ANY register-allocation state. The current set:
//
//   (P1) Redundant self-move elimination.
//        A reg<-reg copy whose destination and source resolve to the SAME
//        physical register is a no-op (`r = r`). Such copies arise routinely
//        after allocation maps a copy's two ends onto one physreg (e.g. a value
//        returned in rax that the allocator already placed in rax). Deleting is
//        safe iff the instruction:
//          * is flagged `is_move` (a pure reg<-reg copy — no flag/side effects),
//          * has exactly two operands: operand[0] a def-only register, operand[1]
//            a use-only register, both resolving to the SAME physreg,
//          * has identical operand sizes AND that size is the FULL register
//            width (8 bytes). A SUB-register self-move is NOT a no-op on either
//            ISA — `movl %eax,%eax` / `mov w0,w0` zero-extend into the 64-bit
//            register — so those are never deleted,
//          * clobbers nothing implicitly (implicit_defs == 0),
//          * is not a terminator.
//
// Everything is arena-backed; we only unlink instructions from the intrusive
// per-block list (no frees). The pass is deterministic: it walks blocks and
// instructions in list order with a purely local per-instruction decision, with
// no dependence on pointer or hash ordering.

#include <stddef.h>
#include <stdint.h>

#include "cm_mir.h"

// Resolve a register operand to its final physical register id.
// Returns true and sets *preg on success; returns false if the operand is not a
// register, or is a vreg that has no physical assignment (spilled / regalloc not
// run, e.g. the arm64 object path) — in which case the operand must be treated
// as opaque and never matched.
static bool peep_resolve_reg(const cm_mir_func *f, const cm_mop *m, uint32_t *preg) {
    if (m->kind == CM_MOP_PREG) { *preg = m->u.preg; return true; }
    if (m->kind == CM_MOP_VREG) {
        if (!f->vreg_assign) return false;            // regalloc not run
        if (m->u.vreg >= f->next_vreg) return false;
        int32_t pr = f->vreg_assign[m->u.vreg];
        if (pr < 0) return false;                     // spilled — not a register
        *preg = (uint32_t)pr;
        return true;
    }
    return false;
}

// (P1) — true iff `in` is a reg<-reg copy whose dst and src resolve to the same
// physreg and which has no other architectural effect (safe to delete).
static bool peep_is_redundant_self_move(const cm_mir_func *f, const cm_mir_inst *in) {
    if (!in->is_move) return false;            // only pure reg<-reg copies
    if (in->is_terminator) return false;
    if (in->implicit_defs != 0) return false;  // must not clobber flags/regs
    if (in->noperands != 2) return false;

    const cm_mop *dst = &in->operands[0];
    const cm_mop *src = &in->operands[1];

    // operand[0] must be the (sole) definition, operand[1] the source use.
    if (!dst->is_def) return false;
    if (!src->is_use) return false;
    // A genuine copy's dest is write-only; a read-modify dst (is_use) is not a
    // plain copy and must not be dropped.
    if (dst->is_use) return false;

    // Same byte width, and that width must be the FULL register (8 bytes): a
    // sub-register self-move zero-extends and is NOT a no-op on x86-64 or arm64.
    if (dst->size != src->size) return false;
    if (dst->size != 8) return false;

    uint32_t pd, ps;
    if (!peep_resolve_reg(f, dst, &pd)) return false;
    if (!peep_resolve_reg(f, src, &ps)) return false;
    if (pd != ps) return false;

    return true;
}

// Unlink `in` from block `b`'s intrusive instruction list.
static void peep_unlink(cm_mir_block *b, cm_mir_inst *in) {
    if (in->prev) in->prev->next = in->next; else b->first = in->next;
    if (in->next) in->next->prev = in->prev; else b->last = in->prev;
    in->prev = in->next = nullptr;
}

// Run the peephole over one MIR function. Returns the number of instructions
// removed (for measurement / debugging); callers may ignore it.
uint32_t cm_peephole_run(cm_mir_func *f) {
    if (!f) return 0;
    uint32_t removed = 0;
    for (uint32_t bi = 0; bi < f->nblocks; bi++) {
        cm_mir_block *b = f->blocks[bi];
        cm_mir_inst *in = b->first;
        while (in) {
            cm_mir_inst *next = in->next;   // captured before any unlink
            if (peep_is_redundant_self_move(f, in)) {
                peep_unlink(b, in);
                removed++;
            }
            in = next;
        }
    }
    return removed;
}
