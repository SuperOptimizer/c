// cm_sched.c — local (within-basic-block) list instruction scheduler.
//
// O5/-Omax X5 milestone. This is the cm toolchain's FIRST instruction scheduler.
// It runs LATE on the post-instruction-selection, POST-REGISTER-ALLOCATION
// Machine IR (cm_mir_func), at the same emit seam as cm_peephole.c, immediately
// before the encoder/emitter consumes the stream. It reorders independent
// machine instructions *within a single basic block* to separate a producer from
// its consumer (so a high-latency op — a load, a multiply — has its result ready
// by the time a dependent op needs it), driven by a critical-path / latency
// priority over a conservative dependency DAG.
//
// ===========================================================================
// WHY POST-REGALLOC (not pre-regalloc)
// ===========================================================================
// A pre-regalloc scheduler reorders vregs and then lets the allocator run; it can
// shorten or lengthen live ranges and so perturb allocation (and spilling). A
// post-regalloc scheduler reorders the FINAL instruction stream: every operand
// already resolves to a concrete physical register, so the dependency model is
// exact (no register-class guessing, no "what will the allocator do" coupling),
// and the pass can NEVER introduce a spill or change which physreg holds what.
// It is purely a reordering of already-allocated instructions. This is the same
// late, target-neutral-ish seam cm_peephole uses, and it is the SOUND choice for
// a v1: a reorder that respects every dependency edge cannot change behavior, and
// if it changes nothing it cannot regress self-host.
//
// ===========================================================================
// SOUNDNESS — the dependency DAG is COMPLETE
// ===========================================================================
// Reordering two instructions is legal ONLY if no dependency edge orders them.
// We add an edge (forcing the original relative order) for EVERY one of:
//
//   (1) TRUE (read-after-write): inst B reads a register inst A wrote.
//   (2) ANTI (write-after-read): inst B writes a register inst A read.
//   (3) OUTPUT (write-after-write): inst B writes a register inst A wrote.
//       Registers here means EVERY def/use we can see: explicit vreg/preg
//       operands (resolved to physregs), MEM-operand base/index regs (reads),
//       and implicit_defs (the call/idiv/shift clobber bitsets) plus fixed-preg
//       defs. A spilled / unresolved vreg is treated as a HARD barrier (below).
//   (4) EFLAGS: x86 condition flags are NOT modeled in the operand model — CMP/
//       TEST/arithmetic SET them and JCC/SETCC/CMOVCC READ them, purely by
//       position. We carry a per-opcode flags table (writes-flags / reads-flags)
//       and add true/anti/output edges on the implicit EFLAGS "register" exactly
//       as for a real register. WITHOUT this a scheduler would happily move an
//       ADD between a CMP and its JCC and miscompile every branch.
//   (5) MEMORY: a load may not move past an aliasing store and vice versa; two
//       stores may not reorder. We are CONSERVATIVE: any store is ordered against
//       every other memory op (load or store), and loads are ordered against
//       stores, in both directions. (Load/load may reorder freely.) We do not
//       attempt disjointness analysis in v1 — every store is a memory barrier for
//       memory ops.
//   (6) HARD BARRIERS: calls, inline asm, instructions touching the stack
//       pointer / frame pointer, terminators, and anything with an unresolved
//       (spilled) register operand. A hard barrier has an edge to/from EVERY
//       other instruction in the block, so nothing crosses it. This pins
//       prologue/epilogue glue, argument-marshalling sequences, RSP/RBP-relative
//       frame traffic, and spill/reload code in place.
//
// When unsure whether two ops may reorder, we ADD the edge. The terminator
// always stays last (it is a hard barrier and additionally pinned).
//
// ===========================================================================
// GATING — DEFAULT OFF
// ===========================================================================
// The pass only runs when the environment variable CM_SCHED is set to a non-zero
// value. With it unset (the default), cm_sched_run() returns immediately having
// changed nothing, so codegen is byte-identical and self-host holds. When ON, the
// schedule is a deterministic function of the DAG (stable tie-breaking by
// original program order), so it is reproducible.
//
// Everything is arena-backed; we only relink the intrusive per-block list.

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>   // getenv
#include <string.h>

#include "cm_mir.h"
#include "cm_x86.h"   // opcode enum (this scheduler is x86-64 only for v1)

// x86-64 physical register ids we must treat specially (from cm_target.c).
#define SCHED_X64_RSP 4u
#define SCHED_X64_RBP 5u

// Upper bound on basic-block size we will schedule. DAG construction is O(n^2)
// in the block length and the list-scheduling ready-scan is O(n^2) more, so a
// pathologically large straight-line block (e.g. csmith's thousand-instruction
// blocks) would blow compile time up super-linearly for negligible benefit.
// Local scheduling pays off in small/medium latency-bound blocks; above this we
// leave the block in its original (already-correct) order. Tunable; conservative.
#define SCHED_MAX_BLOCK 256u

// ---------------------------------------------------------------------------
// Per-node scheduling state. One per instruction in the block.
// ---------------------------------------------------------------------------
typedef struct sched_node {
    cm_mir_inst *in;
    uint32_t     order;        // original program-order index (stable tiebreak)
    uint32_t     npred;        // unscheduled predecessors remaining
    uint32_t    *succs;        // indices of successor nodes (deps that follow us)
    uint32_t     nsuccs, cap_succs;
    uint32_t     latency;      // this instruction's result latency (cycles)
    uint32_t     prio;         // critical-path length to block end (height)
    bool         scheduled;
    bool         is_barrier;   // hard barrier (call/asm/sp-rbp/terminator/spilled)
    bool         reads_flags;
    bool         writes_flags;
    bool         is_mem;       // touches memory (load or store)
    bool         is_store;     // memory op that writes memory
} sched_node;

// ---------------------------------------------------------------------------
// Latency model (small, x86-64). Simple ALU = 1; loads ~4; mul ~3; div ~20-30.
// These numbers only drive the priority heuristic; they never affect soundness.
// ---------------------------------------------------------------------------
static uint32_t sched_latency(const cm_mir_inst *in) {
    switch ((cm_x86_op)in->op) {
        case X86_IMUL:                          return 3;
        case X86_IDIV: case X86_DIV:            return 25;
        case X86_FMUL:                          return 5;
        case X86_FDIV:                          return 15;
        case X86_FADD: case X86_FSUB:           return 4;
        case X86_MOVSD_LOAD: case X86_MOVF_LOAD:return 4;
        case X86_CVTSI2F: case X86_CVTTF2SI:
        case X86_CVTF2F:                        return 4;
        case X86_LEA:                           return 1;
        default:                                return 1;
    }
}

// True iff this opcode WRITES the x86 EFLAGS register (condition flags).
static bool sched_writes_flags(const cm_mir_inst *in) {
    switch ((cm_x86_op)in->op) {
        case X86_ADD: case X86_SUB: case X86_IMUL:
        case X86_AND: case X86_OR:  case X86_XOR:
        case X86_SAL: case X86_SAR: case X86_SHR:
        case X86_NEG: case X86_NOT:
        case X86_IDIV: case X86_DIV:
        case X86_CMP: case X86_TEST:
        case X86_XOR_RDX:                            // xor %edx,%edx sets flags
        case X86_UCOMI:
            return true;
        default:
            return false;
    }
}

// True iff this opcode READS the x86 EFLAGS register.
static bool sched_reads_flags(const cm_mir_inst *in) {
    switch ((cm_x86_op)in->op) {
        case X86_JCC: case X86_SETCC: case X86_CMOVCC:
            return true;
        default:
            return false;
    }
}

// True iff this instruction accesses memory (a load or a store) through a
// MEM/FRAME operand, OR is one of the explicit memory opcodes, OR is a spill/
// reload pseudo. *out_store is set when it WRITES memory.
static bool sched_is_mem(const cm_mir_inst *in, bool *out_store) {
    *out_store = false;
    switch (in->op) {
        case X86_MOVSD_STORE: case X86_MOVF_STORE:
        case CM_MIR_OP_SPILL:
            *out_store = true; return true;
        case X86_MOVSD_LOAD: case X86_MOVF_LOAD:
        case CM_MIR_OP_RELOAD:
            return true;
        case X86_PUSH:                  // writes [rsp]
            *out_store = true; return true;
        case X86_POP:                   // reads [rsp]
            return true;
        default: break;
    }
    // Any explicit MEM/FRAME operand: if it is a def operand the access stores,
    // otherwise it loads. (operand[0] of a store form is the memory destination.)
    for (uint16_t o = 0; o < in->noperands; o++) {
        const cm_mop *m = &in->operands[o];
        if (m->kind == CM_MOP_MEM || m->kind == CM_MOP_FRAME) {
            if (m->is_def) *out_store = true;
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Register def/use enumeration. We resolve every register reference to a final
// PHYSICAL register id (0..63) and report it through fixed-size buffers. A vreg
// with no/spilled assignment yields "unresolved" (caller turns the whole
// instruction into a hard barrier).
// ---------------------------------------------------------------------------
#define SCHED_MAX_REGS 8   // explicit reg operands per inst is small

typedef struct sched_regs {
    uint8_t  defs[SCHED_MAX_REGS]; uint32_t ndefs;
    uint8_t  uses[SCHED_MAX_REGS]; uint32_t nuses;
    bool     unresolved;   // a vreg without a physical assignment was seen
} sched_regs;

static void sched_add_def(sched_regs *r, uint32_t preg) {
    if (preg >= 64) return;
    if (r->ndefs < SCHED_MAX_REGS) r->defs[r->ndefs++] = (uint8_t)preg;
}
static void sched_add_use(sched_regs *r, uint32_t preg) {
    if (preg >= 64) return;
    if (r->nuses < SCHED_MAX_REGS) r->uses[r->nuses++] = (uint8_t)preg;
}

// Resolve a vreg/preg register reference to a physical id. Returns false (and
// marks unresolved) for a spilled / unallocated vreg.
static bool sched_resolve(const cm_mir_func *f, bool is_preg, uint32_t id,
                          uint32_t *out) {
    if (is_preg) { *out = id; return true; }
    if (id == CM_VREG_NONE) return false;
    if (!f->vreg_assign || id >= f->next_vreg) return false;
    int32_t pr = f->vreg_assign[id];
    if (pr < 0) return false;
    *out = (uint32_t)pr;
    return true;
}

// Fill `r` with the physical def/use sets of `in`. Sets r->unresolved if any
// register operand could not be resolved to a physreg.
static void sched_collect_regs(const cm_mir_func *f, const cm_mir_inst *in,
                               sched_regs *r) {
    *r = (sched_regs){ 0 };

    // implicit_defs: a bitset of clobbered pregs (call/idiv/shift...).
    uint64_t imp = in->implicit_defs;
    for (uint32_t p = 0; p < 64 && imp; p++) {
        if (imp & (1ull << p)) sched_add_def(r, p);
        imp &= ~(1ull << p);
    }

    for (uint16_t o = 0; o < in->noperands; o++) {
        const cm_mop *m = &in->operands[o];
        switch (m->kind) {
            case CM_MOP_VREG: {
                uint32_t p;
                if (!sched_resolve(f, false, m->u.vreg, &p)) { r->unresolved = true; break; }
                if (m->is_use) sched_add_use(r, p);
                if (m->is_def) sched_add_def(r, p);
                break;
            }
            case CM_MOP_PREG:
                if (m->is_use) sched_add_use(r, m->u.preg);
                if (m->is_def) sched_add_def(r, m->u.preg);
                break;
            case CM_MOP_MEM: {
                // base/index are READS of address registers (the access itself is
                // handled by the memory-dep logic, not here).
                uint32_t p;
                if (m->u.mem.base != CM_VREG_NONE) {
                    if (!sched_resolve(f, m->u.mem.base_is_preg, m->u.mem.base, &p)) r->unresolved = true;
                    else sched_add_use(r, p);
                }
                if (m->u.mem.index != CM_VREG_NONE) {
                    if (!sched_resolve(f, m->u.mem.index_is_preg, m->u.mem.index, &p)) r->unresolved = true;
                    else sched_add_use(r, p);
                }
                break;
            }
            default: break;   // IMM/FRAME/LABEL/SYM: no register dep here
        }
    }
}

// True iff physreg `p` appears in array `a[0..n)`.
static bool sched_reg_in(const uint8_t *a, uint32_t n, uint8_t p) {
    for (uint32_t i = 0; i < n; i++) if (a[i] == p) return true;
    return false;
}

// ---------------------------------------------------------------------------
// DAG construction. Edge from A to B (A before B) means B depends on A.
// ---------------------------------------------------------------------------
static void sched_add_edge(cm_arena *a, sched_node *nodes, uint32_t from, uint32_t to) {
    if (from == to) return;
    sched_node *fn = &nodes[from];
    for (uint32_t i = 0; i < fn->nsuccs; i++)
        if (fn->succs[i] == to) return;       // dedup (avoid npred over-count)
    if (fn->nsuccs == fn->cap_succs) {
        uint32_t nc = fn->cap_succs ? fn->cap_succs * 2u : 4u;
        uint32_t *ns = CM_ARENA_NEW_N(a, uint32_t, nc);
        if (fn->nsuccs) memcpy(ns, fn->succs, fn->nsuccs * sizeof(uint32_t));
        fn->succs = ns; fn->cap_succs = nc;
    }
    fn->succs[fn->nsuccs++] = to;
    nodes[to].npred++;
}

// ---------------------------------------------------------------------------
// Schedule one block. Returns true if any reorder happened.
// ---------------------------------------------------------------------------
static bool sched_block(cm_mir_func *f, cm_mir_block *b) {
    cm_arena *a = f->arena;

    // Count instructions.
    uint32_t n = 0;
    for (cm_mir_inst *in = b->first; in; in = in->next) n++;
    if (n < 3) return false;             // nothing to gain reordering 0/1/2 insts
    if (n > SCHED_MAX_BLOCK) return false; // too large: keep O(n^2/n^3) cost bounded

    sched_node *nodes = CM_ARENA_NEW_N(a, sched_node, n);
    memset(nodes, 0, n * sizeof(sched_node));

    // Cache each node's collected register sets (avoid recompute in O(n^2) loop).
    sched_regs *regs = CM_ARENA_NEW_N(a, sched_regs, n);

    uint32_t i = 0;
    for (cm_mir_inst *in = b->first; in; in = in->next, i++) {
        sched_node *nd = &nodes[i];
        nd->in = in;
        nd->order = i;
        nd->latency = sched_latency(in);
        nd->reads_flags = sched_reads_flags(in);
        nd->writes_flags = sched_writes_flags(in);
        bool store = false;
        nd->is_mem = sched_is_mem(in, &store);
        nd->is_store = store;

        sched_collect_regs(f, in, &regs[i]);

        // Hard barrier classification.
        nd->is_barrier = false;
        if (in->is_call || in->is_terminator) nd->is_barrier = true;
        if (in->op == X86_INLINEASM) nd->is_barrier = true;
        if (in->op == X86_PUSH || in->op == X86_POP) nd->is_barrier = true;
        if (regs[i].unresolved) nd->is_barrier = true;
        // Anything that reads or writes RSP/RBP is frame/stack traffic — pin it.
        if (sched_reg_in(regs[i].defs, regs[i].ndefs, SCHED_X64_RSP) ||
            sched_reg_in(regs[i].uses, regs[i].nuses, SCHED_X64_RSP) ||
            sched_reg_in(regs[i].defs, regs[i].ndefs, SCHED_X64_RBP) ||
            sched_reg_in(regs[i].uses, regs[i].nuses, SCHED_X64_RBP))
            nd->is_barrier = true;
    }

    // ---- Build edges: O(n^2) over ordered pairs (j before k). ----
    for (uint32_t j = 0; j < n; j++) {
        for (uint32_t k = j + 1; k < n; k++) {
            sched_node *nj = &nodes[j], *nk = &nodes[k];

            // (6) Hard barrier: edge to/from everything -> nothing crosses it.
            if (nj->is_barrier || nk->is_barrier) { sched_add_edge(a, nodes, j, k); continue; }

            bool dep = false;

            // (1)(2)(3) register deps (true / anti / output) via physreg sets.
            sched_regs *rj = &regs[j], *rk = &regs[k];
            // RAW: k uses what j defs.
            for (uint32_t x = 0; !dep && x < rj->ndefs; x++)
                if (sched_reg_in(rk->uses, rk->nuses, rj->defs[x])) dep = true;
            // WAR: k defs what j uses.
            for (uint32_t x = 0; !dep && x < rj->nuses; x++)
                if (sched_reg_in(rk->defs, rk->ndefs, rj->uses[x])) dep = true;
            // WAW: k defs what j defs.
            for (uint32_t x = 0; !dep && x < rj->ndefs; x++)
                if (sched_reg_in(rk->defs, rk->ndefs, rj->defs[x])) dep = true;

            // (4) EFLAGS dep (treat as one extra register).
            if (!dep) {
                bool jw = nj->writes_flags, jr = nj->reads_flags;
                bool kw = nk->writes_flags, kr = nk->reads_flags;
                if ((jw && kr) ||   // RAW on flags
                    (jr && kw) ||   // WAR on flags
                    (jw && kw))     // WAW on flags
                    dep = true;
            }

            // (5) Memory dep: conservative. Order any pair where at least one is a
            //     store and both touch memory. (load/load may reorder freely.)
            if (!dep && nj->is_mem && nk->is_mem) {
                if (nj->is_store || nk->is_store) dep = true;
            }

            if (dep) sched_add_edge(a, nodes, j, k);
        }
    }

    // ---- Compute priority = critical-path height (longest latency-weighted
    // path to a sink). Edges only go low->high index, so reverse index order is a
    // valid reverse-topological order. ----
    for (uint32_t r = n; r-- > 0; ) {
        sched_node *nd = &nodes[r];
        uint32_t best = 0;
        for (uint32_t s = 0; s < nd->nsuccs; s++) {
            uint32_t h = nodes[nd->succs[s]].prio;
            if (h > best) best = h;
        }
        nd->prio = nd->latency + best;
    }

    // ---- List schedule. Ready = npred==0 and not yet scheduled. Pick highest
    // prio; tie-break by original order (deterministic & stable). ----
    cm_mir_inst **out = CM_ARENA_NEW_N(a, cm_mir_inst *, n);
    uint32_t emitted = 0;
    bool changed = false;

    while (emitted < n) {
        uint32_t pick = UINT32_MAX;
        for (uint32_t c = 0; c < n; c++) {
            sched_node *nc = &nodes[c];
            if (nc->scheduled || nc->npred != 0) continue;
            if (pick == UINT32_MAX) { pick = c; continue; }
            sched_node *bp = &nodes[pick];
            if (nc->prio > bp->prio ||
                (nc->prio == bp->prio && nc->order < bp->order))
                pick = c;
        }
        // A well-formed DAG always has a ready node; defensively bail if not
        // (cycle => would corrupt) by falling back to original order.
        if (pick == UINT32_MAX) return false;

        sched_node *np = &nodes[pick];
        np->scheduled = true;
        out[emitted] = np->in;
        if (np->order != emitted) changed = true;
        emitted++;
        for (uint32_t s = 0; s < np->nsuccs; s++) {
            uint32_t to = np->succs[s];
            if (nodes[to].npred) nodes[to].npred--;
        }
    }

    if (!changed) return false;

    // ---- Relink the block's intrusive list in the new order. ----
    b->first = out[0];
    out[0]->prev = nullptr;
    for (uint32_t x = 1; x < n; x++) {
        out[x - 1]->next = out[x];
        out[x]->prev = out[x - 1];
    }
    out[n - 1]->next = nullptr;
    b->last = out[n - 1];
    return true;
}

// Run the local list scheduler over one MIR function. DEFAULT OFF: only runs when
// the environment variable CM_SCHED is set to a non-zero value. Returns the
// number of blocks whose instruction order changed (for measurement); callers may
// ignore it. x86-64 only (arm64 isel emits no vregs/regalloc, so this seam does
// not apply there; the caller already gates on arch).
uint32_t cm_sched_run(cm_mir_func *f) {
    if (!f) return 0;
    const char *e = getenv("CM_SCHED");
    if (!e || e[0] == '\0' || (e[0] == '0' && e[1] == '\0')) return 0;
    // Post-regalloc requirement: a precise physreg dependency model needs the
    // allocation. Without it (e.g. arm64 path), do nothing.
    if (!f->vreg_assign) return 0;

    uint32_t changed = 0;
    for (uint32_t bi = 0; bi < f->nblocks; bi++)
        if (sched_block(f, f->blocks[bi])) changed++;
    return changed;
}
