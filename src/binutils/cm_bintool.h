// cm_bintool.h — shared scaffolding for the cm binutils suite (docs/08 §8).
//
// Every tool is bimodal: it auto-detects CMO vs. ELF via cm_obj_sniff() and
// works through the one libcm_object model. This header factors the common
// boilerplate: read a file into an arena, sniff + parse it into a cm_obj, and a
// small set of model->letter/name helpers shared by cmnm/cmobjdump/cmreadelf.
//
// All textual output routes through cm_bytesink/cm_textout (no host printf on the
// emit path) so tool output is byte-deterministic for the differential harness.
#ifndef CM_BINUTILS_CM_BINTOOL_H
#define CM_BINUTILS_CM_BINTOOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_arena.h"
#include "cm_bytesink.h"
#include "cm_status.h"
#include "cm_object.h"

// Global format override shared by all tools (--format=cmo|elf|auto).
typedef enum cm_bin_fmt_pref : uint8_t {
    CM_BIN_FMT_AUTO = 0,
    CM_BIN_FMT_ELF,
    CM_BIN_FMT_CMO,
} cm_bin_fmt_pref;

// Read `path` into `arena`, sniff/parse into a model object. On failure prints a
// one-line "<tool>: <path>: <reason>" to stderr and returns non-OK. `pref`
// AUTO uses the sniffer; ELF/CMO force the backend (mismatch => CM_ERR_VERIFY).
[[nodiscard]] cm_status cm_bin_load(const char *tool, const char *path,
                                    cm_bin_fmt_pref pref, cm_arena *arena,
                                    cm_obj **out);

// Flush a byte buffer to stdout (fwrite). Returns CM_ERR_IO on short write.
[[nodiscard]] cm_status cm_bin_emit_stdout(const cm_bytes *b);

// GNU `nm` one-letter symbol class for a model symbol within `o`. Uppercase for
// GLOBAL, lowercase for LOCAL; 'W'/'w'/'V'/'v' for weak, 'U' undefined, etc.
[[nodiscard]] char cm_bin_nm_letter(const cm_obj *o, const cm_symbol *s);

// Lowercase canonical section name without leading '.', used by size accounting.
// (helper inline-friendly classification.)
[[nodiscard]] bool cm_bin_sec_is_text(const cm_section *s);
[[nodiscard]] bool cm_bin_sec_is_data(const cm_section *s);
[[nodiscard]] bool cm_bin_sec_is_bss (const cm_section *s);

#endif // CM_BINUTILS_CM_BINTOOL_H
