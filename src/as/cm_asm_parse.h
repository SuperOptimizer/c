// cm_asm_parse.h — the cmas assembly parser (docs/09 §3.2).
//
// Translates one assembly translation unit (the text `cmcc -S` emits, plus hand-
// written .s) into a neutral cm_emit_unit (src/codegen/cm_objemit.h), which the
// object side serializes to ELF/CMO. The encoder is the SHARED MC encoder
// (cm_mc_encode.h): cmas owns the lexer/parser + the section/symbol state
// machine, and drives the same per-target instruction tables the integrated
// emitter uses — there is no private cmas assembler (docs/09 §3.1).
//
// Pipeline (docs/09 §3.2): lexer -> per-statement parser (directive | label |
// instruction) -> section/symbol/location-counter state machine -> encoder ->
// relocation lowering -> object builder. Stages 1-5 live here; the object build
// is cm_emit_build_obj / cm_emit_write_object.
#ifndef CM_AS_CM_ASM_PARSE_H
#define CM_AS_CM_ASM_PARSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_objemit.h"   // cm_emit_unit (neutral seam)
#include "cm_status.h"

typedef struct cm_arena       cm_arena;
typedef struct cm_diag_engine cm_diag_engine;

// Target ISA the assembler is locked to for this invocation (docs/09 §3.1:
// cmas is target-locked per file). 0 = x86-64 AT&T, 1 = aarch64.
typedef enum cm_asm_target : uint8_t {
    CM_ASM_X86_64 = 0,
    CM_ASM_AARCH64 = 1,
} cm_asm_target;

typedef struct cm_asm_options {
    cm_asm_target target;
    bool          intel_syntax;   // x86 .intel_syntax / -msyntax=intel (parsed, default AT&T)
} cm_asm_options;

// Parse `src` (len bytes, NUL-terminated per cm_read_file) into `*out`. On a
// syntax/semantic error, emits a located diagnostic via `diag` (nullable) and
// returns a hard status; `*out` is then unspecified. Deterministic and pure
// (all storage arena-owned). `filename` is used only for diagnostics.
[[nodiscard]] cm_status cm_asm_parse(cm_arena *arena, const cm_asm_options *opts,
                                     const char *filename, const uint8_t *src,
                                     size_t len, cm_emit_unit *out,
                                     cm_diag_engine *diag);

#endif // CM_AS_CM_ASM_PARSE_H
