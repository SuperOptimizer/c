// cm_irserial.h — binary serialize/deserialize of a full CMIR module (M8f LTO).
//
// FULL (monolithic) LTO needs the frontend to ship a complete cm_module inside
// the object container and the linker to read it back, merge, optimize, and
// codegen. This is the on-disk CMIR representation: a deterministic, byte-stable
// binary encoding of every cm_ir node kind (module / type / global / func /
// block / inst / value / const, including vector ops and the -g debug-locals
// side table). It is NOT the textual printer (cm_irprint.c): text is for humans
// and round-trips through the parser; this is a compact, index-keyed binary
// blob whose bytes are a pure function of the module (docs/02 §7 determinism).
//
// ROUND-TRIP CONTRACT: deserialize(serialize(M)) is structurally identical to M
// (same types, value ids, block ids, ordering), and re-serializing the result
// yields byte-identical output. The deserialized module passes cm_ir_verify and
// codegens to the same image as the original (serialization is lossless).
//
// All output is little-endian, fixed-width (cm_bytesink), host-independent. The
// reader allocates everything from the destination module's arena.
#ifndef CM_IR_CM_IRSERIAL_H
#define CM_IR_CM_IRSERIAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_bytesink.h"
#include "cm_status.h"

typedef struct cm_module cm_module;
typedef struct cm_arena  cm_arena;

// Bumped on any incompatible change to the encoding below. Mirrors the
// ir_version carried in the CMO CMIR frame (cm_cmo.h).
#define CM_IRSERIAL_VERSION 1u

// Serialize `m` into `out` (appended). Deterministic + byte-stable. Returns
// CM_OK; the only failure mode is an internal invariant violation.
[[nodiscard]] cm_status cm_ir_serialize(const cm_module *m, cm_bytes *out);

// Deserialize a CMIR blob (`data`/`len`) into a fresh module allocated from
// `arena`. *out receives the module on success. Returns CM_ERR_PARSE on a
// malformed/truncated blob or a version mismatch.
[[nodiscard]] cm_status cm_ir_deserialize(cm_arena *arena, const uint8_t *data,
                                          size_t len, cm_module **out);

// FULL-LTO merge primitive: deserialize a CMIR blob, APPENDING its globals and
// functions to the existing module `into` (whose arena is `arena`). Types
// re-intern into `into`'s table (structural dedup); funcs/globals are appended
// to `into`'s lists in blob order. Cross-module references are by name and so
// resolve naturally once every defining module has been merged. The caller is
// responsible for symbol resolution (dropping duplicate declarations, ODR for
// strong defs, deterministic internal renaming) on the combined module.
//
// `into` MUST have been created with the same triple/datalayout as the blob
// (the merge driver enforces this). Returns CM_ERR_PARSE on a malformed blob.
//
// `local_tag` (when nonzero) makes file-local (internal/private) symbols of this
// blob unique in the combined module by renaming them "<name>.L<tag>" — pass a
// DISTINCT tag per blob (e.g. the 1-based input index) so per-TU statics with
// the same source name keep separate identities. References within the blob are
// rewritten to follow. Pass 0 to disable (single-module or already-unique).
[[nodiscard]] cm_status cm_ir_deserialize_into(cm_arena *arena, cm_module *into,
                                               const uint8_t *data, size_t len,
                                               uint32_t local_tag);

#endif // CM_IR_CM_IRSERIAL_H
