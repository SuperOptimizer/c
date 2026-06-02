// cm_mc.h — the shared MC (machine-code) streamer vtable (docs/07 §5.1, docs/08
// §8.2 / §13-OQ4).
//
// ONE encoder/decoder per target, driven by BOTH the integrated emitter (07) and
// cmas (09) to produce cm_obj sections+relocs; cmobjdump consumes the decoder
// side. The vtable is the unit-of-emission abstraction: emit_label / emit_inst /
// emit_bytes / emit_reloc / emit_cfi + directives. Two implementations share it:
//   - the OBJECT streamer  -> builds a cm_obj (this is the M6 default fast path)
//   - the ASM-TEXT streamer -> prints -S, which cmas re-parses to byte-identical
//
// This header owns the vtable *shape* only. The per-target instruction encode
// tables live in src/codegen (cm_x86_emit / cm_arm64_emit); the object streamer
// in src/object lowers cm_mc_inst -> bytes+fixups via those tables and records
// relocation requests as arch-neutral cm_reloc_kind on the cm_obj. There is thus
// a single source of truth: codegen owns "what an instruction is", cm_object owns
// "how its bytes/relocs land on disk".
#ifndef CM_OBJECT_CM_MC_H
#define CM_OBJECT_CM_MC_H

#include <stddef.h>
#include <stdint.h>

#include "cm_object.h"     // cm_obj, cm_section, cm_reloc, cm_reloc_kind, cm_arch

// A machine operand as seen by the MC layer (physreg/imm/symbol+addend). The
// concrete encoding of `kind`/`reg` is the target's physreg space (codegen).
typedef enum cm_mop_kind : uint8_t {
    CM_MOP_NONE = 0,
    CM_MOP_REG,        // physical register id (target space)
    CM_MOP_IMM,        // immediate integer
    CM_MOP_MEM,        // base+index*scale+disp memory operand
    CM_MOP_SYM,        // symbol reference (+addend, +reloc kind) -> emit_reloc
    CM_MOP_LABEL,      // intra-function label (local symbol)
} cm_mop_kind;

typedef struct cm_mop {
    cm_mop_kind kind;
    uint8_t     reg;        // physreg id (REG / MEM base)
    uint8_t     index;      // physreg id (MEM index); 0xFF if none
    uint8_t     scale;      // MEM scale: 1/2/4/8
    int64_t     imm;        // IMM value / MEM disp
    uint32_t    sym;        // SYM/LABEL: cm_obj symbol index
    int64_t     addend;     // SYM addend
    cm_reloc_kind reloc;    // SYM: requested arch-neutral reloc kind
} cm_mop;

// A single instruction handed to the encoder. `opcode` shares the MIR opcode
// space (codegen). `loc` is the DWARF line (docs/07 §11), 0 if none.
typedef struct cm_mc_inst {
    uint16_t      opcode;
    const cm_mop *ops;
    uint16_t      n_ops;
    uint32_t      loc;
} cm_mc_inst;

// CFI op (docs/07 §11) — opaque to the model layer; the object streamer frames it
// into .eh_frame/.cfi. Defined by codegen; forward-declared here.
typedef struct cm_cfi_op cm_cfi_op;

// The streamer vtable (docs/07 §5.1). `self` is the streamer's own state.
typedef struct cm_mc_streamer_vtbl {
    void (*emit_label)    (void *self, uint32_t sym);
    void (*switch_section)(void *self, uint32_t sect);    // cm_obj section index
    void (*emit_inst)     (void *self, const cm_mc_inst *i);
    void (*emit_bytes)    (void *self, const void *p, size_t n);
    // Direct relocation request to libcm_object: patch `off` in the current
    // section against `sym`+`addend` with arch-neutral `kind`.
    void (*emit_reloc)    (void *self, uint32_t off, uint32_t sym,
                           cm_reloc_kind kind, int64_t addend);
    void (*emit_cfi)      (void *self, const cm_cfi_op *op);
    // directives:
    void (*emit_align)    (void *self, uint32_t align, uint8_t fill);
    void (*emit_zero)     (void *self, uint64_t n);
    void (*emit_sym_attr) (void *self, uint32_t sym, cm_bind bind,
                           cm_sym_type type, cm_vis vis);
} cm_mc_streamer_vtbl;

// A streamer handle: the vtable plus its private state pointer.
typedef struct cm_mc_streamer {
    const cm_mc_streamer_vtbl *vt;
    void                      *self;
} cm_mc_streamer;

// --- The OBJECT streamer (builds a cm_obj). Implemented in cm_mc.c. -----------
// Create an object streamer that appends to `obj` (arena-owned by obj->arena).
// `arch` selects the encode table. Returns a streamer whose ->vt/->self drive
// the cm_obj. Sections are created lazily via switch_section by index; callers
// add sections to `obj` first (cm_obj_add_section) and stream into them.
typedef struct cm_mc_obj_streamer cm_mc_obj_streamer;

[[nodiscard]] cm_mc_obj_streamer *cm_mc_obj_streamer_create(cm_obj *obj,
                                                            cm_arena *arena);
[[nodiscard]] cm_mc_streamer cm_mc_obj_streamer_iface(cm_mc_obj_streamer *s);

// Finalize: flush pending fixups, attach relocs/symbols, leave `obj` ready for
// cm_obj_canonicalize + cm_obj_write. Returns a hard status on encode failure.
[[nodiscard]] cm_status cm_mc_obj_streamer_finish(cm_mc_obj_streamer *s);

// Current write offset within the section the streamer is positioned on (the
// number of bytes accumulated so far). Encoders use this to re-base function-
// relative fixups to section-relative reloc offsets before emit_reloc.
[[nodiscard]] uint64_t cm_mc_obj_streamer_cur_offset(const cm_mc_obj_streamer *s);

// The streamer's sticky first error (CM_OK if none).
[[nodiscard]] cm_status cm_mc_obj_streamer_status(const cm_mc_obj_streamer *s);

#endif // CM_OBJECT_CM_MC_H
