// cm_mc_encode.h — the shared MC instruction encoder seam (docs/07 §5.1, §5.2;
// docs/08 §8.2 / §13-OQ4).
//
// ONE encoder per target, the single source of truth for "what bytes does this
// instruction become". It is driven by BOTH:
//   - the integrated object emitter (cmcc -c default fast path, cm_compile.c):
//     post-regalloc/PEI MIR -> machine bytes + arch-neutral reloc requests ->
//     cm_obj sections, then the ELF/CMO writer; and
//   - cmas (src/as): assembly text -> the SAME cm_mir stream -> the SAME encoder
//     -> cm_obj. cmas owns the lexer/parser; it does NOT own a private assembler
//     (docs/09 §3.1).
//
// Because both paths flow through the identical encode tables, the asm-path
// equivalence invariant (docs/01 §4, §10.4) — cmcc -c foo.c == cmcc -S foo.c &&
// cmas foo.s, byte-for-byte — holds by construction.
//
// SEAM NOTE: the codegen MIR operand model (cm_mir.h `cm_mop`/`cm_mop_kind`) and
// the cm_object MC operand model (cm_mc.h `cm_mop`/`cm_mop_kind`) declare the
// same tags with different bodies and therefore cannot coexist in one TU. The
// encoder needs MIR (cm_mir.h); it must NOT pull cm_mc.h. So this header exposes
// a SMALL byte/reloc/label sink (cm_mc_sink) that the driver wires to the real
// cm_mc object streamer through an adapter living on the cm_object side of the
// seam. The encoder only ever emits raw bytes, relocations, and label bindings —
// never a cm_object `cm_mop` — so the reduced sink is sufficient and the clash
// is sidestepped entirely.
#ifndef CM_CODEGEN_CM_MC_ENCODE_H
#define CM_CODEGEN_CM_MC_ENCODE_H

#include <stddef.h>
#include <stdint.h>

#include "cm_reloc.h"     // cm_reloc_kind (arch-neutral; no cm_mop in this header)
#include "cm_status.h"
#include "cm_loc.h"       // cm_loc — -g line-table row callback

typedef struct cm_arena       cm_arena;
typedef struct cm_mir_func    cm_mir_func;
typedef struct cm_target_desc cm_target_desc;
typedef struct cm_diag_engine cm_diag_engine;

// Reduced byte/reloc sink: exactly the subset of the cm_mc streamer the encoder
// needs. `self` is the adapter state (the real object streamer + the section
// base). All offsets passed to emit_reloc are SECTION-relative.
typedef struct cm_mc_sink {
    void *self;
    void (*emit_bytes)(void *self, const void *p, size_t n);
    void (*emit_reloc)(void *self, uint64_t section_off, uint32_t sym,
                       cm_reloc_kind kind, int64_t addend);
} cm_mc_sink;

// Symbol/label resolution callbacks owned by the front end (integrated emitter
// or cmas). resolve_block maps an intra-function MIR block index to a local
// cm_obj symbol index; resolve_sym maps an external/global name to a (possibly
// freshly created UNDEF) cm_obj symbol index.
typedef uint32_t (*cm_mc_resolve_block_fn)(void *ctx, const cm_mir_func *f,
                                           uint32_t block_index);
typedef uint32_t (*cm_mc_resolve_sym_fn)(void *ctx, const char *name);

typedef struct cm_mc_encode_env {
    void                  *ctx;
    cm_mc_resolve_block_fn resolve_block;   // may be NULL (branches stay local)
    cm_mc_resolve_sym_fn   resolve_sym;     // required for symbol operands
    // Byte offset of the current section at which this function's bytes begin;
    // the encoder adds it to function-relative fixups before calling emit_reloc.
    uint64_t               sec_base;
    // -g (DWARF line table): optional per-instruction line-row hook. When set,
    // the encoder calls it once per MIR instruction, BEFORE encoding it, with the
    // section-relative byte offset of that instruction's first byte and its source
    // loc. NULL (the default) => no line info collected, zero overhead.
    void (*line_row)(void *line_ctx, uint64_t section_off, cm_loc loc);
    void  *line_ctx;
} cm_mc_encode_env;

// ---------------------------------------------------------------------------
// Per-target encoders. Each lowers ONE fully-finalized (post-regalloc, post-PEI)
// MIR function: appends its machine bytes via sink->emit_bytes and its symbol
// fixups via sink->emit_reloc. Intra-function branches are resolved to PC-
// relative displacements at encode time (no relocation emitted).
//
// Returns CM_OK, or a hard status on an unencodable instruction (verify-at-
// boundary: never a silent drop).
// ---------------------------------------------------------------------------
[[nodiscard]] cm_status cm_x86_encode_func(const cm_mir_func *f,
                                           const cm_mc_sink *sink,
                                           const cm_mc_encode_env *env);

[[nodiscard]] cm_status cm_arm64_encode_func(const cm_mir_func *f,
                                             const cm_mc_sink *sink,
                                             const cm_mc_encode_env *env);

#endif // CM_CODEGEN_CM_MC_ENCODE_H
