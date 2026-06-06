// build.c — the cm toolchain's self-bootstrapping build tool.
//
// Implements docs/11-build-and-test.md §2 (B1..B7):
//   B1 zero external build deps (only a C compiler + POSIX libc);
//   B2 self-bootstrapping: `cc build.c -o build` yields a working builder;
//   B3 self-hosting target: uses only C23 + minimal POSIX (cmlibc will provide);
//   B4 self-describing graph: steps + edges declared in C data, in this file;
//   B5 deterministic: stable topological order by node name, never dir-walk /
//      hash-map order; mirrors docs/02 determinism contract;
//   B6 introspectable: --graph, --help (more flags land in phase 3);
//   B7 stale-tolerant self-rebuild: re-exec a freshly built ./build if build.c
//      is newer than the binary ("go rebuild yourself"), bounded to one re-exec.
//
// Single translation unit, C23. Build with:
//   clang -std=c23 -pedantic-errors -Wall -Wextra build.c -o build
//
// NOTE (phase 1 scaffold): the graph below declares the *intended* node set for
// the libcm_support + diag pillars and the smoke test binary. The source files
// are produced in phase 2; until a declared source exists, its compile step is
// reported as "(source pending)" rather than failing, while --graph / --help
// always work. Phase 3 only fills bodies — these filenames/targets are fixed.

// POSIX surface (fork/exec/wait/mkdir/setenv). We compile with -std=c23
// -pedantic-errors, which hides these unless a feature-test macro is set.
// _DARWIN_C_SOURCE covers macOS/arm64 (the dev box); _POSIX_C_SOURCE covers
// Linux/musl (the CI target, docs/11 §10). B3 keeps this to a minimal surface.
#if defined(__APPLE__)
#  define _DARWIN_C_SOURCE 1
#else
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// Compiler invocation knobs (the dogfooded strict mode, docs/DECISIONS.md).
// ---------------------------------------------------------------------------
#define CM_CC          "clang"
#define CM_CSTD        "-std=c23"
#define CM_CWARN_0     "-pedantic-errors"
#define CM_CWARN_1     "-Wall"
#define CM_CWARN_2     "-Wextra"

// Re-exec guard env var (docs/11 §2.2): bounds the self-rebuild loop to once.
#define CM_BUILD_REEXEC_ENV "CM_BUILD_REEXEC"

// Output / DB locations (docs/11 §2.4).
//
// NOTE: the canonical bootstrap line is `cc build.c -o build`, so the compiled
// builder is the *file* `build`. A POSIX filesystem cannot hold a file and a
// directory of the same name, so build artifacts live in `out/` (the db is
// `out/.cmbuild-db`) rather than a `build/` directory. The gitignore covers both
// the `build` binary and the `out/` tree. This is the single deliberate naming
// deviation from the docs' literal `build/.cmbuild-db` and is forced by B2.
#define CM_BUILD_DIR   "out"
#define CM_HASH_DB     "out/.cmbuild-db"
#define CM_SELF_SRC    "build.c"
#define CM_SELF_BIN    "./build"
#define CM_SELF_TMP    "build.new"

// ---------------------------------------------------------------------------
// Step flags (docs/11 §2.3).
// ---------------------------------------------------------------------------
enum {
    CM_STEP_PHONY  = 1u << 0,  // no real outputs (e.g. "all", "test")
    CM_STEP_ALWAYS = 1u << 1,  // never considered up-to-date
};

// A build step: a pure description of "to make `outputs`, run `argv`, given
// `inputs`" (docs/11 §2.3). All array fields are nullptr-terminated.
typedef struct {
    const char        *name;     // stable, unique; THE sort key (docs/11 §2.5)
    const char *const *inputs;   // input paths (nullptr-terminated)
    const char *const *outputs;  // output paths (nullptr-terminated)
    const char *const *argv;     // command; argv[0] = tool (nullptr-terminated)
    uint64_t           flags;    // CM_STEP_* bitset
} cm_step;

// ---------------------------------------------------------------------------
// Vendored FNV-1a 64-bit hash (docs/11 §2.4: content hash, not mtimes, for the
// up-to-date decision). A fast non-cryptographic hash; stable across checkouts.
// mtime is used only as the coarse self-rebuild prefilter (B7), never here.
// ---------------------------------------------------------------------------
static constexpr uint64_t CM_FNV_OFFSET = 1469598103934665603u;
static constexpr uint64_t CM_FNV_PRIME  = 1099511628211u;

static uint64_t cm_fnv1a(const void *data, size_t len, uint64_t h) {
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= CM_FNV_PRIME;
    }
    return h;
}

static uint64_t cm_fnv1a_str(const char *s, uint64_t h) {
    return cm_fnv1a(s, strlen(s), h);
}

// Content hash of a file's bytes. Returns true and sets *out on success; on a
// missing/unreadable file returns false (the caller treats that as "rebuild").
static bool cm_hash_file(const char *path, uint64_t *out) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint64_t h = CM_FNV_OFFSET;
    unsigned char buf[1u << 16];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        h = cm_fnv1a(buf, n, h);
    }
    bool ok = (ferror(f) == 0);
    fclose(f);
    if (ok) *out = h;
    return ok;
}

// Hash of a step's command line (argv) so an argv change forces a rebuild
// (docs/11 §2.4). Mixes a separator so {"a","b"} != {"ab"}.
static uint64_t cm_hash_argv(const char *const *argv) {
    uint64_t h = CM_FNV_OFFSET;
    for (size_t i = 0; argv && argv[i]; i++) {
        h = cm_fnv1a_str(argv[i], h);
        h = cm_fnv1a("\0", 1, h);
    }
    return h;
}

// ---------------------------------------------------------------------------
// Small utilities.
// ---------------------------------------------------------------------------

// File mtime in whole seconds, or 0 if the file is absent. Coarse — used only by
// the B7 self-rebuild trigger, never by the content-hash up-to-date check.
static long cm_mtime(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return (long)st.st_mtime;
}

static bool cm_file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

// ---------------------------------------------------------------------------
// The declarative graph (docs/11 §2.4 / §2.5).
//
// PLANNED NODE SET for phases 2/3. Sources/objects under src/, the test binary
// under build/. Pillar agents must create exactly these source filenames; this
// table is the contract. Object outputs all land in build/ so the tree stays
// clean and `clean` is a single rmdir.
// ---------------------------------------------------------------------------

// libcm_support sources -> objects (docs/01 §2.3, docs/02).
static const char *const SUP_arena_in[]    = { "src/support/cm_arena.c", nullptr };
static const char *const SUP_arena_out[]   = { "out/cm_arena.o", nullptr };
static const char *const SUP_vector_in[]   = { "src/support/cm_vector.c", nullptr };
static const char *const SUP_vector_out[]  = { "out/cm_vector.o", nullptr };
static const char *const SUP_hashmap_in[]  = { "src/support/cm_hashmap.c", nullptr };
static const char *const SUP_hashmap_out[] = { "out/cm_hashmap.o", nullptr };
static const char *const SUP_interner_in[] = { "src/support/cm_interner.c", nullptr };
static const char *const SUP_interner_out[]= { "out/cm_interner.o", nullptr };
static const char *const SUP_sort_in[]     = { "src/support/cm_sort.c", nullptr };
static const char *const SUP_sort_out[]    = { "out/cm_sort.o", nullptr };
static const char *const SUP_bytesink_in[] = { "src/support/cm_bytesink.c", nullptr };
static const char *const SUP_bytesink_out[]= { "out/cm_bytesink.o", nullptr };
static const char *const SUP_textout_in[]  = { "src/support/cm_textout.c", nullptr };
static const char *const SUP_textout_out[] = { "out/cm_textout.o", nullptr };
static const char *const SUP_io_in[]       = { "src/support/cm_io.c", nullptr };
static const char *const SUP_io_out[]      = { "out/cm_io.o", nullptr };
static const char *const SUP_status_in[]   = { "src/support/cm_status.c", nullptr };
static const char *const SUP_status_out[]  = { "out/cm_status.o", nullptr };
static const char *const SUP_plat_in[]     = { "src/support/cm_platform_posix.c", nullptr };
static const char *const SUP_plat_out[]    = { "out/cm_platform_posix.o", nullptr };
// M3 arbitrary-precision arithmetic (docs/04 §8.5) — part of libcm_support.
static const char *const SUP_apint_in[]    = { "src/support/cm_apint.c", nullptr };
static const char *const SUP_apint_out[]   = { "out/cm_apint.o", nullptr };
static const char *const SUP_apfloat_in[]  = { "src/support/cm_apfloat.c", nullptr };
static const char *const SUP_apfloat_out[] = { "out/cm_apfloat.o", nullptr };

// diag sub-area of libcm_support (docs/03).
static const char *const DIAG_loc_in[]     = { "src/diag/cm_loc.c", nullptr };
static const char *const DIAG_loc_out[]    = { "out/cm_loc.o", nullptr };
// NOTE: the source-manager TU is named cm_source.c (its public header is
// cm_source.h); the node keeps the planned "cm_srcmgr" name but its file is
// cm_source.c -> out/cm_source.o.
static const char *const DIAG_srcmgr_in[]  = { "src/diag/cm_source.c", nullptr };
static const char *const DIAG_srcmgr_out[] = { "out/cm_source.o", nullptr };
static const char *const DIAG_diag_in[]    = { "src/diag/cm_diag.c", nullptr };
static const char *const DIAG_diag_out[]   = { "out/cm_diag.o", nullptr };
static const char *const DIAG_engine_in[]  = { "src/diag/cm_diag_engine.c", nullptr };
static const char *const DIAG_engine_out[] = { "out/cm_diag_engine.o", nullptr };
static const char *const DIAG_render_in[]  = { "src/diag/cm_diag_render.c", nullptr };
static const char *const DIAG_render_out[] = { "out/cm_diag_render.o", nullptr };

// cpp / preprocessor sources (docs/04 §4-5) -> objects. These link against
// libcm_support.a into the cmcpp binary; they are not part of the archive.
static const char *const CPP_lex_in[]       = { "src/cpp/cm_lex.c", nullptr };
static const char *const CPP_lex_out[]      = { "out/cm_lex.o", nullptr };
static const char *const CPP_macro_in[]     = { "src/cpp/cm_macro.c", nullptr };
static const char *const CPP_macro_out[]    = { "out/cm_macro.o", nullptr };
static const char *const CPP_ppexpr_in[]    = { "src/cpp/cm_ppexpr.c", nullptr };
static const char *const CPP_ppexpr_out[]   = { "out/cm_ppexpr.o", nullptr };
static const char *const CPP_directive_in[] = { "src/cpp/cm_directive.c", nullptr };
static const char *const CPP_directive_out[]= { "out/cm_directive.o", nullptr };
static const char *const CPP_include_in[]   = { "src/cpp/cm_include.c", nullptr };
static const char *const CPP_include_out[]  = { "out/cm_include.o", nullptr };
static const char *const CPP_ppout_in[]     = { "src/cpp/cm_ppout.c", nullptr };
static const char *const CPP_ppout_out[]    = { "out/cm_ppout.o", nullptr };
static const char *const CPP_cppdrv_in[]    = { "src/cpp/cm_cppdrv.c", nullptr };
static const char *const CPP_cppdrv_out[]   = { "out/cm_cppdrv.o", nullptr };
static const char *const CPP_main_in[]      = { "src/cpp/cmcpp_main.c", nullptr };
static const char *const CPP_main_out[]     = { "out/cmcpp_main.o", nullptr };

// --- parse (M2 frontend) compile inputs/outputs ---
static const char *const PARSE_token_in[]   = { "src/parse/cm_token.c", nullptr };
static const char *const PARSE_token_out[]  = { "out/cm_token.o", nullptr };
static const char *const PARSE_type_in[]    = { "src/parse/cm_type.c", nullptr };
static const char *const PARSE_type_out[]   = { "out/cm_type.o", nullptr };
static const char *const PARSE_ast_in[]     = { "src/parse/cm_ast.c", nullptr };
static const char *const PARSE_ast_out[]    = { "out/cm_ast.o", nullptr };
static const char *const PARSE_scope_in[]   = { "src/parse/cm_scope.c", nullptr };
static const char *const PARSE_scope_out[]  = { "out/cm_scope.o", nullptr };
static const char *const PARSE_parser_in[]  = { "src/parse/cm_parser.c", nullptr };
static const char *const PARSE_parser_out[] = { "out/cm_parser.o", nullptr };
static const char *const PARSE_stmt_in[]    = { "src/parse/cm_parse_stmt.c", nullptr };
static const char *const PARSE_stmt_out[]   = { "out/cm_parse_stmt.o", nullptr };
static const char *const PARSE_expr_in[]    = { "src/parse/cm_parse_expr.c", nullptr };
static const char *const PARSE_expr_out[]   = { "out/cm_parse_expr.o", nullptr };
static const char *const PARSE_init_in[]    = { "src/parse/cm_parse_init.c", nullptr };
static const char *const PARSE_init_out[]   = { "out/cm_parse_init.o", nullptr };
static const char *const PARSE_generic_in[] = { "src/parse/cm_parse_generic.c", nullptr };
static const char *const PARSE_generic_out[]= { "out/cm_parse_generic.o", nullptr };
static const char *const PARSE_attr_in[]    = { "src/parse/cm_parse_attr.c", nullptr };
static const char *const PARSE_attr_out[]   = { "out/cm_parse_attr.o", nullptr };
static const char *const PARSE_decl_in[]    = { "src/parse/cm_parse_decl.c", nullptr };
static const char *const PARSE_decl_out[]   = { "out/cm_parse_decl.o", nullptr };
static const char *const PARSE_dump_in[]    = { "src/parse/cm_ast_dump.c", nullptr };
static const char *const PARSE_dump_out[]   = { "out/cm_ast_dump.o", nullptr };
static const char *const PARSE_main_in[]    = { "src/parse/cmparse_main.c", nullptr };
static const char *const PARSE_main_out[]   = { "out/cmparse_main.o", nullptr };

// --- sema (M3 frontend) compile inputs/outputs ---
static const char *const SEMA_layout_in[]  = { "src/sema/cm_target_layout.c", nullptr };
static const char *const SEMA_layout_out[] = { "out/cm_target_layout.o", nullptr };
static const char *const SEMA_rules_in[]   = { "src/sema/cm_type_rules.c", nullptr };
static const char *const SEMA_rules_out[]  = { "out/cm_type_rules.o", nullptr };
static const char *const SEMA_sema_in[]    = { "src/sema/cm_sema.c", nullptr };
static const char *const SEMA_sema_out[]   = { "out/cm_sema.o", nullptr };
static const char *const SEMA_decl_in[]    = { "src/sema/cm_sema_decl.c", nullptr };
static const char *const SEMA_decl_out[]   = { "out/cm_sema_decl.o", nullptr };
static const char *const SEMA_expr_in[]    = { "src/sema/cm_sema_expr.c", nullptr };
static const char *const SEMA_expr_out[]   = { "out/cm_sema_expr.o", nullptr };
static const char *const SEMA_stmt_in[]    = { "src/sema/cm_sema_stmt.c", nullptr };
static const char *const SEMA_stmt_out[]   = { "out/cm_sema_stmt.o", nullptr };
static const char *const SEMA_const_in[]   = { "src/sema/cm_sema_const.c", nullptr };
static const char *const SEMA_const_out[]  = { "out/cm_sema_const.o", nullptr };
static const char *const SEMA_init_in[]    = { "src/sema/cm_sema_init.c", nullptr };
static const char *const SEMA_init_out[]   = { "out/cm_sema_init.o", nullptr };
static const char *const SEMA_main_in[]    = { "src/sema/cmcc_main.c", nullptr };
static const char *const SEMA_main_out[]   = { "out/cmcc_main.o", nullptr };

// --- ir (M4 CMIR) + codegen lowering compile inputs/outputs ---
static const char *const IR_ir_in[]        = { "src/ir/cm_ir.c", nullptr };
static const char *const IR_ir_out[]       = { "out/cm_ir.o", nullptr };
static const char *const IR_builder_in[]   = { "src/ir/cm_irbuilder.c", nullptr };
static const char *const IR_builder_out[]  = { "out/cm_irbuilder.o", nullptr };
static const char *const IR_print_in[]     = { "src/ir/cm_irprint.c", nullptr };
static const char *const IR_print_out[]    = { "out/cm_irprint.o", nullptr };
static const char *const IR_verify_in[]    = { "src/ir/cm_irverify.c", nullptr };
static const char *const IR_verify_out[]   = { "out/cm_irverify.o", nullptr };
static const char *const IR_serial_in[]    = { "src/ir/cm_irserial.c", nullptr };
static const char *const IR_serial_out[]   = { "out/cm_irserial.o", nullptr };
static const char *const CG_lower_in[]      = { "src/codegen/cm_lower.c", nullptr };
static const char *const CG_lower_out[]     = { "out/cm_lower.o", nullptr };
// codegen: shared target-neutral MIR + generic regalloc + x86-64 backend (M4).
static const char *const CG_target_in[]    = { "src/codegen/cm_target.c", nullptr };
static const char *const CG_target_out[]   = { "out/cm_target.o", nullptr };
static const char *const CG_mir_in[]        = { "src/codegen/cm_mir.c", nullptr };
static const char *const CG_mir_out[]       = { "out/cm_mir.o", nullptr };
static const char *const CG_regalloc_in[]   = { "src/codegen/cm_regalloc.c", nullptr };
static const char *const CG_regalloc_out[]  = { "out/cm_regalloc.o", nullptr };
static const char *const CG_x86_isel_in[]   = { "src/codegen/cm_x86_isel.c", nullptr };
static const char *const CG_x86_isel_out[]  = { "out/cm_x86_isel.o", nullptr };
static const char *const CG_x86_emit_in[]   = { "src/codegen/cm_x86_emit.c", nullptr };
static const char *const CG_x86_emit_out[]  = { "out/cm_x86_emit.o", nullptr };
static const char *const CG_arm64_isel_in[]  = { "src/codegen/cm_arm64_isel.c", nullptr };
static const char *const CG_arm64_isel_out[] = { "out/cm_arm64_isel.o", nullptr };
static const char *const CG_arm64_emit_in[]  = { "src/codegen/cm_arm64_emit.c", nullptr };
static const char *const CG_arm64_emit_out[] = { "out/cm_arm64_emit.o", nullptr };
static const char *const CG_compile_in[]     = { "src/codegen/cm_compile.c", nullptr };
static const char *const CG_compile_out[]    = { "out/cm_compile.o", nullptr };

// M6: shared MC encoders + integrated object emitter (the default -c fast path).
static const char *const CG_x86_encode_in[]   = { "src/codegen/cm_x86_encode.c", nullptr };
static const char *const CG_x86_encode_out[]  = { "out/cm_x86_encode.o", nullptr };
static const char *const CG_arm64_encode_in[] = { "src/codegen/cm_arm64_encode.c", nullptr };
static const char *const CG_arm64_encode_out[]= { "out/cm_arm64_encode.o", nullptr };
static const char *const CG_objemit_in[]      = { "src/codegen/cm_objemit.c", nullptr };
static const char *const CG_objemit_out[]     = { "out/cm_objemit.o", nullptr };
static const char *const CG_dwarf_in[]         = { "src/codegen/cm_dwarf.c", nullptr };
static const char *const CG_dwarf_out[]        = { "out/cm_dwarf.o", nullptr };
static const char *const CG_ehframe_in[]       = { "src/codegen/cm_ehframe.c", nullptr };
static const char *const CG_ehframe_out[]      = { "out/cm_ehframe.o", nullptr };
static const char *const CG_objemit_build_in[] = { "src/codegen/cm_objemit_build.c", nullptr };
static const char *const CG_objemit_build_out[]= { "out/cm_objemit_build.o", nullptr };
static const char *const CG_sched_in[]         = { "src/codegen/cm_sched.c", nullptr };
static const char *const CG_sched_out[]        = { "out/cm_sched.o", nullptr };

// M6: libcm_object model + backends (seam).
static const char *const OBJ_object_in[]  = { "src/object/cm_object.c", nullptr };
static const char *const OBJ_object_out[] = { "out/cm_object.o", nullptr };
static const char *const OBJ_reloc_in[]   = { "src/object/cm_reloc.c", nullptr };
static const char *const OBJ_reloc_out[]  = { "out/cm_reloc.o", nullptr };
static const char *const OBJ_elf_in[]     = { "src/object/cm_elf.c", nullptr };
static const char *const OBJ_elf_out[]    = { "out/cm_elf.o", nullptr };
static const char *const OBJ_macho_in[]   = { "src/object/cm_macho.c", nullptr };
static const char *const OBJ_macho_out[]  = { "out/cm_macho.o", nullptr };
static const char *const OBJ_coff_in[]    = { "src/object/cm_coff.c", nullptr };
static const char *const OBJ_coff_out[]   = { "out/cm_coff.o", nullptr };
static const char *const OBJ_cmo_in[]     = { "src/object/cm_cmo.c", nullptr };
static const char *const OBJ_cmo_out[]    = { "out/cm_cmo.o", nullptr };
static const char *const OBJ_mc_in[]      = { "src/object/cm_mc.c", nullptr };
static const char *const OBJ_mc_out[]     = { "out/cm_mc.o", nullptr };

// M6: cmas standalone assembler.
static const char *const AS_parse_in[]  = { "src/as/cm_asm_parse.c", nullptr };
static const char *const AS_parse_out[] = { "out/cm_asm_parse.o", nullptr };
static const char *const AS_main_in[]   = { "src/as/cmas_main.c", nullptr };
static const char *const AS_main_out[]  = { "out/cmas_main.o", nullptr };

// M6: cmld static linker + cmar archiver (src/ld, src/ar).
static const char *const LD_archive_in[]  = { "src/ld/cm_archive.c", nullptr };
static const char *const LD_archive_out[] = { "out/cm_archive.o", nullptr };
static const char *const LD_link_in[]     = { "src/ld/cmld_link.c", nullptr };
static const char *const LD_link_out[]    = { "out/cmld_link.o", nullptr };
static const char *const LD_dynamic_in[]  = { "src/ld/cmld_dynamic.c", nullptr };
static const char *const LD_dynamic_out[] = { "out/cmld_dynamic.o", nullptr };
static const char *const LD_main_in[]     = { "src/ld/cmld_main.c", nullptr };
static const char *const LD_main_out[]    = { "out/cmld_main.o", nullptr };
static const char *const LD_lto_in[]      = { "src/ld/cmld_lto.c", nullptr };
static const char *const LD_lto_out[]     = { "out/cmld_lto.o", nullptr };
static const char *const AR_main_in[]     = { "src/ar/cmar_main.c", nullptr };
static const char *const AR_main_out[]    = { "out/cmar_main.o", nullptr };

// M6: binutils suite (src/binutils). Shared core + per-tool mains.
static const char *const BU_bintool_in[]  = { "src/binutils/cm_bintool.c", nullptr };
static const char *const BU_bintool_out[] = { "out/cm_bintool.o", nullptr };
static const char *const BU_objcopy_in[]  = { "src/binutils/cm_objcopy.c", nullptr };
static const char *const BU_objcopy_out[] = { "out/cm_objcopy.o", nullptr };
static const char *const BU_nm_in[]       = { "src/binutils/cmnm_main.c", nullptr };
static const char *const BU_nm_out[]      = { "out/cmnm_main.o", nullptr };
static const char *const BU_readelf_in[]  = { "src/binutils/cmreadelf_main.c", nullptr };
static const char *const BU_readelf_out[] = { "out/cmreadelf_main.o", nullptr };
static const char *const BU_objdump_in[]  = { "src/binutils/cmobjdump_main.c", nullptr };
static const char *const BU_objdump_out[] = { "out/cmobjdump_main.o", nullptr };
static const char *const BU_size_in[]     = { "src/binutils/cmsize_main.c", nullptr };
static const char *const BU_size_out[]    = { "out/cmsize_main.o", nullptr };
static const char *const BU_strings_in[]  = { "src/binutils/cmstrings_main.c", nullptr };
static const char *const BU_strings_out[] = { "out/cmstrings_main.o", nullptr };
static const char *const BU_strip_in[]    = { "src/binutils/cmstrip_main.c", nullptr };
static const char *const BU_strip_out[]   = { "out/cmstrip_main.o", nullptr };
static const char *const BU_objcopym_in[] = { "src/binutils/cmobjcopy_main.c", nullptr };
static const char *const BU_objcopym_out[]= { "out/cmobjcopy_main.o", nullptr };
static const char *const BU_a2l_in[]      = { "src/binutils/cmaddr2line_main.c", nullptr };
static const char *const BU_a2l_out[]     = { "out/cmaddr2line_main.o", nullptr };

// opt objects (M5 mid-level: pass manager + analyses + -O pipeline mapping).
// Consume CMIR only; include surface is support + diag + ir + codegen + opt.
static const char *const OPT_pass_in[]      = { "src/opt/cm_pass.c", nullptr };
static const char *const OPT_pass_out[]     = { "out/cm_pass.o", nullptr };
static const char *const OPT_analysis_in[]  = { "src/opt/cm_analysis.c", nullptr };
static const char *const OPT_analysis_out[] = { "out/cm_analysis.o", nullptr };
static const char *const OPT_pipeline_in[]  = { "src/opt/cm_pipeline.c", nullptr };
static const char *const OPT_pipeline_out[] = { "out/cm_pipeline.o", nullptr };
static const char *const OPT_util_in[]      = { "src/opt/cm_opt_util.c", nullptr };
static const char *const OPT_util_out[]     = { "out/cm_opt_util.o", nullptr };
static const char *const OPT_valuenum_in[]  = { "src/opt/cm_valuenum.c", nullptr };
static const char *const OPT_valuenum_out[] = { "out/cm_valuenum.o", nullptr };
static const char *const OPT_cse_in[]       = { "src/opt/cm_cse.c", nullptr };
static const char *const OPT_cse_out[]      = { "out/cm_cse.o", nullptr };
static const char *const OPT_gvn_in[]       = { "src/opt/cm_gvn.c", nullptr };
static const char *const OPT_gvn_out[]      = { "out/cm_gvn.o", nullptr };
// M5 Set-A scalar passes.
static const char *const OPT_mem2reg_in[]   = { "src/opt/cm_mem2reg.c", nullptr };
static const char *const OPT_mem2reg_out[]  = { "out/cm_mem2reg.o", nullptr };
static const char *const OPT_sccp_in[]      = { "src/opt/cm_sccp.c", nullptr };
static const char *const OPT_sccp_out[]     = { "out/cm_sccp.o", nullptr };
static const char *const OPT_instcombine_in[]  = { "src/opt/cm_instcombine.c", nullptr };
static const char *const OPT_instcombine_out[] = { "out/cm_instcombine.o", nullptr };
static const char *const OPT_dce_in[]       = { "src/opt/cm_dce.c", nullptr };
static const char *const OPT_dce_out[]      = { "out/cm_dce.o", nullptr };
static const char *const OPT_dse_in[]       = { "src/opt/cm_dse.c", nullptr };
static const char *const OPT_dse_out[]      = { "out/cm_dse.o", nullptr };
static const char *const OPT_simplifycfg_in[]  = { "src/opt/cm_simplifycfg.c", nullptr };
static const char *const OPT_simplifycfg_out[] = { "out/cm_simplifycfg.o", nullptr };
// M5 Set-C loop + module transforms + shared CFG edit helpers.
static const char *const OPT_cfg_in[]       = { "src/opt/cm_opt_cfg.c", nullptr };
static const char *const OPT_cfg_out[]      = { "out/cm_opt_cfg.o", nullptr };
static const char *const OPT_licm_in[]      = { "src/opt/cm_licm.c", nullptr };
static const char *const OPT_licm_out[]     = { "out/cm_licm.o", nullptr };
static const char *const OPT_unroll_in[]    = { "src/opt/cm_unroll.c", nullptr };
static const char *const OPT_unroll_out[]   = { "out/cm_unroll.o", nullptr };
static const char *const OPT_lsr_in[]        = { "src/opt/cm_lsr.c", nullptr };
static const char *const OPT_lsr_out[]       = { "out/cm_lsr.o", nullptr };
static const char *const OPT_inline_in[]    = { "src/opt/cm_inline.c", nullptr };
static const char *const OPT_inline_out[]   = { "out/cm_inline.o", nullptr };
static const char *const OPT_globaldce_in[] = { "src/opt/cm_globaldce.c", nullptr };
static const char *const OPT_globaldce_out[]= { "out/cm_globaldce.o", nullptr };
// m16 new opt passes.
static const char *const OPT_peephole_in[]  = { "src/opt/cm_peephole.c", nullptr };
static const char *const OPT_peephole_out[] = { "out/cm_peephole.o", nullptr };
static const char *const OPT_reassociate_in[]  = { "src/opt/cm_reassociate.c", nullptr };
static const char *const OPT_reassociate_out[] = { "out/cm_reassociate.o", nullptr };
static const char *const OPT_jumpthread_in[]   = { "src/opt/cm_jumpthread.c", nullptr };
static const char *const OPT_jumpthread_out[]  = { "out/cm_jumpthread.o", nullptr };
static const char *const OPT_tailcall_in[]  = { "src/opt/cm_tailcall.c", nullptr };
static const char *const OPT_tailcall_out[] = { "out/cm_tailcall.o", nullptr };
static const char *const OPT_memidiom_in[]  = { "src/opt/cm_memidiom.c", nullptr };
static const char *const OPT_memidiom_out[] = { "out/cm_memidiom.o", nullptr };
static const char *const OPT_ifconvert_in[] = { "src/opt/cm_ifconvert.c", nullptr };
static const char *const OPT_ifconvert_out[]= { "out/cm_ifconvert.o", nullptr };
static const char *const OPT_egraph_in[]    = { "src/opt/cm_egraph.c", nullptr };
static const char *const OPT_egraph_out[]   = { "out/cm_egraph.o", nullptr };
static const char *const OPT_superopt_in[]  = { "src/opt/cm_superopt.c", nullptr };
static const char *const OPT_superopt_out[] = { "out/cm_superopt.o", nullptr };
// PGO instrumentation + profile use (O7 / -Omax X7). Inert unless CM_PGO_*.
static const char *const OPT_pgo_in[]       = { "src/opt/cm_pgo.c", nullptr };
static const char *const OPT_pgo_out[]      = { "out/cm_pgo.o", nullptr };

// Phony aggregate that builds the whole M2 parse seam (objects only for now).
static const char *const PARSE_ALL_in[] = {
    "out/cm_token.o", "out/cm_type.o", "out/cm_ast.o",
    "out/cm_scope.o", "out/cm_parser.o",
    "out/cm_parse_stmt.o", "out/cm_parse_expr.o",
    "out/cm_parse_init.o", "out/cm_parse_generic.o", "out/cm_parse_attr.o",
    "out/cm_parse_decl.o", "out/cm_ast_dump.o",
    "out/cmparse",
    // M3 sema seam objects (build alongside the parse seam).
    "out/cm_target_layout.o", "out/cm_type_rules.o", "out/cm_sema.o",
    "out/cm_sema_decl.o",
    "out/cm_sema_expr.o", "out/cm_sema_stmt.o",
    "out/cm_sema_const.o", "out/cm_sema_init.o",
    "out/cmcc",
    nullptr,
};

// The cmparse binary: parser + dumper + ast/type/token + the shared cpp driver
// (cm_cppdrv + cpp objects) + the support archive. This is the M2 front-end the
// conformance harness drives (cpp -> phase7a -> parse -> --dump-ast).
static const char *const CMPARSE_in[] = {
    "out/cmparse_main.o", "out/cm_ast_dump.o",
    "out/cm_token.o", "out/cm_type.o", "out/cm_ast.o", "out/cm_scope.o",
    "out/cm_parser.o", "out/cm_parse_decl.o", "out/cm_parse_expr.o",
    "out/cm_parse_stmt.o", "out/cm_parse_init.o", "out/cm_parse_generic.o",
    "out/cm_parse_attr.o",
    "out/cm_cppdrv.o", "out/cm_lex.o", "out/cm_macro.o", "out/cm_ppexpr.o",
    "out/cm_directive.o", "out/cm_include.o", "out/cm_ppout.o",
    "out/libcm_support.a", nullptr,
};
static const char *const CMPARSE_out[] = { "out/cmparse", nullptr };
static const char *const CMPARSE_argv[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "out/cmparse_main.o", "out/cm_ast_dump.o",
    "out/cm_token.o", "out/cm_type.o", "out/cm_ast.o", "out/cm_scope.o",
    "out/cm_parser.o", "out/cm_parse_decl.o", "out/cm_parse_expr.o",
    "out/cm_parse_stmt.o", "out/cm_parse_init.o", "out/cm_parse_generic.o",
    "out/cm_parse_attr.o",
    "out/cm_cppdrv.o", "out/cm_lex.o", "out/cm_macro.o", "out/cm_ppexpr.o",
    "out/cm_directive.o", "out/cm_include.o", "out/cm_ppout.o",
    "out/libcm_support.a", "-o", "out/cmparse", nullptr,
};

// The cmcc binary: the M3 frontend (cpp -> phase7a -> parse -> SEMA). Links the
// parse seam + all sema objects + the shared cpp driver + the support archive.
static const char *const CMCC_in[] = {
    "out/cmcc_main.o",
    "out/cm_ast_dump.o",
    "out/cm_token.o", "out/cm_type.o", "out/cm_ast.o", "out/cm_scope.o",
    "out/cm_parser.o", "out/cm_parse_decl.o", "out/cm_parse_expr.o",
    "out/cm_parse_stmt.o", "out/cm_parse_init.o", "out/cm_parse_generic.o",
    "out/cm_parse_attr.o",
    "out/cm_target_layout.o", "out/cm_type_rules.o", "out/cm_sema.o",
    "out/cm_sema_decl.o", "out/cm_sema_expr.o", "out/cm_sema_stmt.o",
    "out/cm_sema_const.o", "out/cm_sema_init.o",
    // M4: CMIR core + lowering + verifier/printer + both backends + integration.
    "out/cm_ir.o", "out/cm_irbuilder.o", "out/cm_irprint.o", "out/cm_irverify.o",
    "out/cm_irserial.o",
    "out/cm_lower.o", "out/cm_compile.o",
    "out/cm_target.o", "out/cm_mir.o", "out/cm_regalloc.o",
    "out/cm_x86_isel.o", "out/cm_x86_emit.o",
    "out/cm_arm64_isel.o", "out/cm_arm64_emit.o",
    // M6: shared MC encoders + integrated object emitter + libcm_object backends.
    "out/cm_x86_encode.o", "out/cm_arm64_encode.o",
    "out/cm_objemit.o", "out/cm_objemit_build.o", "out/cm_sched.o", "out/cm_dwarf.o", "out/cm_ehframe.o",
    "out/cm_object.o", "out/cm_reloc.o", "out/cm_elf.o", "out/cm_macho.o", "out/cm_coff.o", "out/cm_cmo.o", "out/cm_mc.o",
    // Integrated assembler: the -c object path assembles inline-asm fragments.
    "out/cm_asm_parse.o",
    // M5: optimizer pass manager + analyses + pipeline + the transform passes.
    "out/cm_pass.o", "out/cm_analysis.o", "out/cm_pipeline.o",
    "out/cm_opt_util.o", "out/cm_valuenum.o", "out/cm_opt_cfg.o",
    "out/cm_mem2reg.o", "out/cm_sccp.o", "out/cm_instcombine.o",
    "out/cm_simplifycfg.o", "out/cm_dce.o", "out/cm_dse.o", "out/cm_cse.o", "out/cm_gvn.o",
    "out/cm_licm.o", "out/cm_unroll.o", "out/cm_lsr.o", "out/cm_inline.o", "out/cm_globaldce.o",
    "out/cm_peephole.o", "out/cm_reassociate.o", "out/cm_jumpthread.o",
    "out/cm_tailcall.o", "out/cm_memidiom.o", "out/cm_ifconvert.o",
    "out/cm_egraph.o", "out/cm_superopt.o", "out/cm_pgo.o",
    "out/cm_cppdrv.o", "out/cm_lex.o", "out/cm_macro.o", "out/cm_ppexpr.o",
    "out/cm_directive.o", "out/cm_include.o", "out/cm_ppout.o",
    "out/libcm_support.a", nullptr,
};
static const char *const CMCC_out[] = { "out/cmcc", nullptr };
static const char *const CMCC_argv[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "out/cmcc_main.o",
    "out/cm_ast_dump.o",
    "out/cm_token.o", "out/cm_type.o", "out/cm_ast.o", "out/cm_scope.o",
    "out/cm_parser.o", "out/cm_parse_decl.o", "out/cm_parse_expr.o",
    "out/cm_parse_stmt.o", "out/cm_parse_init.o", "out/cm_parse_generic.o",
    "out/cm_parse_attr.o",
    "out/cm_target_layout.o", "out/cm_type_rules.o", "out/cm_sema.o",
    "out/cm_sema_decl.o", "out/cm_sema_expr.o", "out/cm_sema_stmt.o",
    "out/cm_sema_const.o", "out/cm_sema_init.o",
    "out/cm_ir.o", "out/cm_irbuilder.o", "out/cm_irprint.o", "out/cm_irverify.o",
    "out/cm_irserial.o",
    "out/cm_lower.o", "out/cm_compile.o",
    "out/cm_target.o", "out/cm_mir.o", "out/cm_regalloc.o",
    "out/cm_x86_isel.o", "out/cm_x86_emit.o",
    "out/cm_arm64_isel.o", "out/cm_arm64_emit.o",
    "out/cm_x86_encode.o", "out/cm_arm64_encode.o",
    "out/cm_objemit.o", "out/cm_objemit_build.o", "out/cm_sched.o", "out/cm_dwarf.o", "out/cm_ehframe.o",
    "out/cm_object.o", "out/cm_reloc.o", "out/cm_elf.o", "out/cm_macho.o", "out/cm_coff.o", "out/cm_cmo.o", "out/cm_mc.o",
    "out/cm_asm_parse.o",
    "out/cm_pass.o", "out/cm_analysis.o", "out/cm_pipeline.o",
    "out/cm_opt_util.o", "out/cm_valuenum.o", "out/cm_opt_cfg.o",
    "out/cm_mem2reg.o", "out/cm_sccp.o", "out/cm_instcombine.o",
    "out/cm_simplifycfg.o", "out/cm_dce.o", "out/cm_dse.o", "out/cm_cse.o", "out/cm_gvn.o",
    "out/cm_licm.o", "out/cm_unroll.o", "out/cm_lsr.o", "out/cm_inline.o", "out/cm_globaldce.o",
    "out/cm_peephole.o", "out/cm_reassociate.o", "out/cm_jumpthread.o",
    "out/cm_tailcall.o", "out/cm_memidiom.o", "out/cm_ifconvert.o",
    "out/cm_egraph.o", "out/cm_superopt.o", "out/cm_pgo.o",
    "out/cm_cppdrv.o", "out/cm_lex.o", "out/cm_macro.o", "out/cm_ppexpr.o",
    "out/cm_directive.o", "out/cm_include.o", "out/cm_ppout.o",
    "out/libcm_support.a", "-o", "out/cmcc", nullptr,
};

// The cmas binary (M6): standalone assembler. Links the asm parser + the shared
// MC encoders + integrated-emitter object side + libcm_object + support.
static const char *const CMAS_in[] = {
    "out/cmas_main.o", "out/cm_asm_parse.o",
    "out/cm_objemit_build.o",
    "out/cm_object.o", "out/cm_reloc.o", "out/cm_elf.o", "out/cm_macho.o", "out/cm_coff.o", "out/cm_cmo.o", "out/cm_mc.o",
    "out/libcm_support.a", nullptr,
};
static const char *const CMAS_out[] = { "out/cmas", nullptr };
static const char *const CMAS_argv[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "out/cmas_main.o", "out/cm_asm_parse.o",
    "out/cm_objemit_build.o",
    "out/cm_object.o", "out/cm_reloc.o", "out/cm_elf.o", "out/cm_macho.o", "out/cm_coff.o", "out/cm_cmo.o", "out/cm_mc.o",
    "out/libcm_support.a", "-o", "out/cmas", nullptr,
};

// The libcm_object backends every M6 tool links (model + ELF/CMO/MC + relocs).
#define M6_OBJ_LIB \
    "out/cm_object.o", "out/cm_reloc.o", "out/cm_elf.o", "out/cm_macho.o", "out/cm_coff.o", "out/cm_cmo.o", "out/cm_mc.o"

// M8f FULL LTO: cmld merges CMIR + whole-program-optimizes + codegens, so the
// linker links the entire compiler BACKEND (IR + serializer + optimizer + isel/
// regalloc/emit). NOT the frontend (cpp/parse/sema): LTO consumes serialized
// CMIR, never source. This is the codegen/opt subset of CMCC_in.
#define CMLD_LTO_OBJ \
    "out/cmld_lto.o", \
    "out/cm_ir.o", "out/cm_irbuilder.o", "out/cm_irprint.o", "out/cm_irverify.o", \
    "out/cm_irserial.o", \
    "out/cm_target.o", "out/cm_mir.o", "out/cm_regalloc.o", \
    "out/cm_x86_isel.o", "out/cm_x86_emit.o", \
    "out/cm_arm64_isel.o", "out/cm_arm64_emit.o", \
    "out/cm_x86_encode.o", "out/cm_arm64_encode.o", \
    "out/cm_asm_parse.o", \
    "out/cm_objemit.o", "out/cm_objemit_build.o", "out/cm_sched.o", "out/cm_dwarf.o", "out/cm_ehframe.o", \
    "out/cm_pass.o", "out/cm_analysis.o", "out/cm_pipeline.o", \
    "out/cm_opt_util.o", "out/cm_valuenum.o", "out/cm_opt_cfg.o", \
    "out/cm_mem2reg.o", "out/cm_sccp.o", "out/cm_instcombine.o", \
    "out/cm_simplifycfg.o", "out/cm_dce.o", "out/cm_dse.o", "out/cm_cse.o", "out/cm_gvn.o", \
    "out/cm_licm.o", "out/cm_unroll.o", "out/cm_lsr.o", "out/cm_inline.o", "out/cm_globaldce.o", \
    "out/cm_peephole.o", "out/cm_reassociate.o", "out/cm_jumpthread.o", \
    "out/cm_tailcall.o", "out/cm_memidiom.o", "out/cm_ifconvert.o", \
    "out/cm_egraph.o", "out/cm_superopt.o", "out/cm_pgo.o"

// cmld — the static linker (M6) + FULL LTO codegen (M8f). archive reader + linker
// core + driver + LTO merge/opt/codegen backend.
static const char *const CMLD_in[] = {
    "out/cmld_main.o", "out/cmld_link.o", "out/cmld_dynamic.o", "out/cm_archive.o",
    CMLD_LTO_OBJ,
    M6_OBJ_LIB, "out/libcm_support.a", nullptr,
};
static const char *const CMLD_out[] = { "out/cmld", nullptr };
static const char *const CMLD_argv[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "out/cmld_main.o", "out/cmld_link.o", "out/cmld_dynamic.o", "out/cm_archive.o",
    CMLD_LTO_OBJ,
    M6_OBJ_LIB, "out/libcm_support.a", "-o", "out/cmld", nullptr,
};

// cmar — the archiver/ranlib (M6).
static const char *const CMAR_in[] = {
    "out/cmar_main.o", "out/cm_archive.o",
    M6_OBJ_LIB, "out/libcm_support.a", nullptr,
};
static const char *const CMAR_out[] = { "out/cmar", nullptr };
static const char *const CMAR_argv[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "out/cmar_main.o", "out/cm_archive.o",
    M6_OBJ_LIB, "out/libcm_support.a", "-o", "out/cmar", nullptr,
};

// binutils tools. Each main links the shared cm_bintool core (+ cm_objcopy for
// the copy/strip pair) and libcm_object.
#define BU_LINK(NAME, MAINOBJ, ...)                                            \
    static const char *const NAME##_in[] = {                                   \
        MAINOBJ, "out/cm_bintool.o", __VA_ARGS__                               \
        M6_OBJ_LIB, "out/libcm_support.a", nullptr,                            \
    };                                                                         \
    static const char *const NAME##_out[] = { "out/" #NAME, nullptr };         \
    static const char *const NAME##_argv[] = {                                 \
        CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,                     \
        MAINOBJ, "out/cm_bintool.o", __VA_ARGS__                               \
        M6_OBJ_LIB, "out/libcm_support.a", "-o", "out/" #NAME, nullptr,        \
    }
BU_LINK(cmnm,        "out/cmnm_main.o");
BU_LINK(cmreadelf,   "out/cmreadelf_main.o");
BU_LINK(cmobjdump,   "out/cmobjdump_main.o");
BU_LINK(cmsize,      "out/cmsize_main.o");
BU_LINK(cmstrings,   "out/cmstrings_main.o");
BU_LINK(cmstrip,     "out/cmstrip_main.o",     "out/cm_objcopy.o",);
BU_LINK(cmobjcopy,   "out/cmobjcopy_main.o",   "out/cm_objcopy.o",);
BU_LINK(cmaddr2line, "out/cmaddr2line_main.o");

// sema-conformance: the M3 accept/reject/std-gating golden + determinism suite
// (docs/12 M3 gate). The harness shells the cmcc binary over tests/sema/*,
// asserts the accept corpus type-checks with zero errors, asserts each reject
// case emits the expected diagnostic substring, checks std-gating, and re-runs
// to assert byte-identical determinism.
static const char *const SCONF_in[]  = {
    "tests/sema/run_sema_conformance.c", "out/cmcc", nullptr,
};
static const char *const SCONF_out[] = { "out/sema_conformance", nullptr };
static const char *const SCONF_argv[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "tests/sema/run_sema_conformance.c", "-o", "out/sema_conformance", nullptr,
};
static const char *const SCONF_RUN_in[] = {
    "out/sema_conformance", "out/cmcc", nullptr,
};
static const char *const SCONF_RUN_argv[] = {
    "out/sema_conformance", "out/cmcc", "tests/sema", nullptr,
};

// codegen-conformance run: drives the M4 vertical-42 + exec-conformance gate on
// BOTH targets via the shell harness (compile+link static ELF -> run-elf.sh VM,
// or structural-only if the VM is absent), plus the CMIR round-trip + negative
// verifier. Depends on cmcc and the ir_roundtrip binary.
static const char *const CGCONF_RUN_in[] = {
    "out/cmcc", "out/ir_roundtrip", "out/ir_serial_roundtrip", nullptr,
};
static const char *const CGCONF_RUN_argv[] = {
    "/bin/sh", "tests/codegen/run_codegen_conformance.sh", nullptr,
};

// csmith_gen: the deterministic defined-behavior program generator for the M5
// csmith-diff differential gate (docs/12 M5, docs/13 §11-OQ3). Standalone tool,
// support-free (host stdio only); never in the cmcc build path.
static const char *const CSGEN_in[]  = { "tests/opt/csmith_gen.c", nullptr };
static const char *const CSGEN_out[] = { "out/csmith_gen", nullptr };
static const char *const CSGEN_argv[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "tests/opt/csmith_gen.c", "-o", "out/csmith_gen", nullptr,
};

// csmith-diff run: the M5 GATE, re-passing on the M6 pipeline. Generates N
// seeded defined-behavior programs and differentially compares a reference cc
// (native, foreign oracle) against cmcc -O2 on BOTH arches. cmcc now links via
// the integrated emitter -> cmas -> cmld (NO scaffolding). ZERO miscompiles.
static const char *const CSDIFF_RUN_in[] = {
    "out/cmcc", "out/csmith_gen", "out/cmas", "out/cmld", nullptr,
};
static const char *const CSDIFF_RUN_argv[] = {
    "/bin/sh", "tests/opt/csmith_diff.sh", nullptr,
};

// scaffold-check: the M6 ★ SCAFFOLDING-REMOVAL GATE ★. Greps the build graph +
// cm-path harnesses; FAILS if a system as/ld/ld.lld/clang-as appears on the cm
// object/link path. Always runs (it is a static-text audit, cheap).
static const char *const SCAFFOLD_RUN_in[] = {
    "build.c", "src/sema/cmcc_main.c", nullptr,
};
static const char *const SCAFFOLD_RUN_argv[] = {
    "/bin/sh", "tests/binutils/scaffold_check.sh", nullptr,
};

// binutils-conformance: the M6 EXIT GATE. External byte-compat (our .o links
// with clang .o via cmld AND lld consumes our .o; cmld consumes a system .a),
// reader-agreement (cmnm/cmreadelf vs llvm-nm/llvm-readelf), and determinism.
static const char *const BUCONF_RUN_in[] = {
    "out/cmcc", "out/cmld", "out/cmar", "out/cmnm", "out/cmreadelf", nullptr,
};
static const char *const BUCONF_RUN_argv[] = {
    "/bin/sh", "tests/binutils/binutils_conformance.sh", nullptr,
};

// format-matrix: the M8b EXIT GATE (docs/08 §6). {ELF,Mach-O,COFF} x {x86-64,
// arm64}: cmcc writes each .o, our reader parses it back dispatching on the
// container format, cmobjcopy read->reserialize is byte-identical, and each
// cell is cross-checked against the native oracle (otool/nm + native link+run
// for Mach-O, llvm-readobj for COFF/ELF). The script skips oracle/native
// portions gracefully on hosts lacking those tools.
static const char *const FMTMX_RUN_in[] = {
    "out/cmcc", "out/cmreadelf", "out/cmnm", "out/cmobjcopy", nullptr,
};
static const char *const FMTMX_RUN_argv[] = {
    "/bin/sh", "tests/formats/run_format_matrix.sh", nullptr,
};

// dwarf-gate: the M8e EXIT GATE (docs/07 debug-info). cmcc -g -c on both arches:
// llvm-dwarfdump --verify clean, cmaddr2line vs llvm-addr2line line-number
// agreement, -g determinism, and (when the VM has gdb+gcc) a REAL debugger
// breakpoint + parameter/local read + backtrace. Skips oracle/VM portions
// gracefully on hosts lacking llvm tools or the VM.
static const char *const DWARF_RUN_in[] = {
    "out/cmcc", "out/cmaddr2line", nullptr,
};
static const char *const DWARF_RUN_argv[] = {
    "/bin/sh", "tests/dwarf/run_dwarf_gate.sh", nullptr,
};

// lto-suite: the M8f FULL-LTO gate (docs/06 LTO entry; docs/08/09 CMO). A
// multi-TU program (main/math/state/util) with cross-module calls, a shared
// global, and two colliding file-local statics: built with `cmcc -flto` ->
// cmld (detect/merge/whole-program-opt/codegen), asserting RUN-CORRECT (==
// non-LTO, both arches), cross-module inline+internalize+dead-strip,
// byte-determinism, and a mixed LTO+native link. Needs the cm toolchain +
// (optionally) the VM; degrades to structural-only without run-elf.sh.
static const char *const LTO_RUN_in[] = {
    "out/cmcc", "out/cmas", "out/cmld", "out/cmnm", "out/cmsize", "out/cmreadelf", nullptr,
};
static const char *const LTO_RUN_argv[] = {
    "/bin/sh", "tests/lto/run_lto_suite.sh", nullptr,
};

// parse-conformance: the M2 accept/reject golden + determinism suite (docs/12 M2
// gate). The harness shells the cmparse binary over tests/parse/*, diffs accept
// goldens, asserts reject cases produce bounded diagnostics, and re-runs to
// assert byte-identical determinism.
static const char *const PCONF_in[]  = {
    "tests/parse/run_parse_conformance.c", "out/cmparse", nullptr,
};
static const char *const PCONF_out[] = { "out/parse_conformance", nullptr };
static const char *const PCONF_argv[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "tests/parse/run_parse_conformance.c", "-o", "out/parse_conformance", nullptr,
};
static const char *const PCONF_RUN_in[] = {
    "out/parse_conformance", "out/cmparse", nullptr,
};
static const char *const PCONF_RUN_argv[] = {
    "out/parse_conformance", "out/cmparse", "tests/parse", nullptr,
};

// The cmcpp binary: all cpp objects + the support archive.
static const char *const CMCPP_in[] = {
    "out/cmcpp_main.o", "out/cm_cppdrv.o", "out/cm_lex.o", "out/cm_macro.o",
    "out/cm_ppexpr.o", "out/cm_directive.o", "out/cm_include.o", "out/cm_ppout.o",
    "out/libcm_support.a", nullptr,
};
static const char *const CMCPP_out[] = { "out/cmcpp", nullptr };
static const char *const CMCPP_argv[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "out/cmcpp_main.o", "out/cm_cppdrv.o", "out/cm_lex.o", "out/cm_macro.o",
    "out/cm_ppexpr.o", "out/cm_directive.o", "out/cm_include.o", "out/cm_ppout.o",
    "out/libcm_support.a", "-o", "out/cmcpp", nullptr,
};

// cpp-torture: the preprocessor golden/determinism suite (docs/04 §4.12, docs/12
// M1 gate). The harness shells the cmcpp binary over tests/cpp/*, diffs against
// expected output, and re-runs to assert byte-identical determinism.
static const char *const CPPT_in[]  = {
    "tests/cpp/run_cpp_torture.c", "out/cmcpp", nullptr,
};
static const char *const CPPT_out[] = { "out/cpp_torture", nullptr };
static const char *const CPPT_argv[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "tests/cpp/run_cpp_torture.c", "-o", "out/cpp_torture", nullptr,
};

// The `cpp-torture` phony: always runs the harness against the built cmcpp. The
// harness takes argv = <cmcpp-binary> <tests-dir>. It diffs each case against its
// expected output AND re-runs to assert byte-identical determinism (docs/12 M1).
static const char *const CPPT_RUN_in[] = {
    "out/cpp_torture", "out/cmcpp", nullptr,
};
static const char *const CPPT_RUN_argv[] = {
    "out/cpp_torture", "out/cmcpp", "tests/cpp", nullptr,
};

// The libcm_support static archive (objects above -> build/libcm_support.a).
static const char *const SUP_ar_in[] = {
    "out/cm_arena.o", "out/cm_vector.o", "out/cm_hashmap.o",
    "out/cm_interner.o", "out/cm_sort.o", "out/cm_bytesink.o",
    "out/cm_textout.o", "out/cm_io.o", "out/cm_status.o",
    "out/cm_platform_posix.o", "out/cm_apint.o", "out/cm_apfloat.o",
    "out/cm_loc.o", "out/cm_source.o",
    "out/cm_diag.o", "out/cm_diag_engine.o", "out/cm_diag_render.o", nullptr,
};
static const char *const SUP_ar_out[] = { "out/libcm_support.a", nullptr };
static const char *const SUP_ar_argv[] = {
    "ar", "rcs", "out/libcm_support.a",
    "out/cm_arena.o", "out/cm_vector.o", "out/cm_hashmap.o",
    "out/cm_interner.o", "out/cm_sort.o", "out/cm_bytesink.o",
    "out/cm_textout.o", "out/cm_io.o", "out/cm_status.o",
    "out/cm_platform_posix.o", "out/cm_apint.o", "out/cm_apfloat.o",
    "out/cm_loc.o", "out/cm_source.o",
    "out/cm_diag.o", "out/cm_diag_engine.o", "out/cm_diag_render.o", nullptr,
};

// Smoke test binary (docs/11 §3): tests/unit/cm_support_smoke.c + the archive.
static const char *const TEST_smoke_in[]  = {
    "tests/unit/cm_support_smoke.c", "out/libcm_support.a", nullptr,
};
static const char *const TEST_smoke_out[] = { "out/test_support_smoke", nullptr };
static const char *const TEST_smoke_argv[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "-Isrc/support", "-Isrc/diag", "-Itests",
    "tests/unit/cm_support_smoke.c", "out/libcm_support.a",
    "-o", "out/test_support_smoke", nullptr,
};

// ir_roundtrip: CMIR text round-trip (print(parse(print(M)))==print(M)) +
// negative-verifier gate (docs/05 §10, §11; docs/12 M4). Links the IR objects.
static const char *const IRRT_in[] = {
    "tests/codegen/ir_roundtrip.c",
    "out/cm_ir.o", "out/cm_irbuilder.o", "out/cm_irprint.o", "out/cm_irverify.o",
    "out/cm_irserial.o",
    "out/libcm_support.a", nullptr,
};
static const char *const IRRT_out[] = { "out/ir_roundtrip", nullptr };
static const char *const IRRT_argv[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "-Isrc/support", "-Isrc/diag", "-Isrc/ir",
    "tests/codegen/ir_roundtrip.c",
    "out/cm_ir.o", "out/cm_irbuilder.o", "out/cm_irprint.o", "out/cm_irverify.o",
    "out/cm_irserial.o",
    "out/libcm_support.a", "-o", "out/ir_roundtrip", nullptr,
};

// ir_serial_roundtrip (M8f): CMIR BINARY serialize/deserialize gate. Builds a
// module covering many node kinds, serializes -> deserializes -> reserializes,
// asserting byte-stability + verifier acceptance + structural fidelity.
static const char *const IRSRT_in[] = {
    "tests/codegen/ir_serial_roundtrip.c",
    "out/cm_ir.o", "out/cm_irbuilder.o", "out/cm_irprint.o", "out/cm_irverify.o",
    "out/cm_irserial.o",
    "out/libcm_support.a", nullptr,
};
static const char *const IRSRT_out[] = { "out/ir_serial_roundtrip", nullptr };
static const char *const IRSRT_argv[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "-Isrc/support", "-Isrc/diag", "-Isrc/ir",
    "tests/codegen/ir_serial_roundtrip.c",
    "out/cm_ir.o", "out/cm_irbuilder.o", "out/cm_irprint.o", "out/cm_irverify.o",
    "out/cm_irserial.o",
    "out/libcm_support.a", "-o", "out/ir_serial_roundtrip", nullptr,
};

// Determinism harness (docs/02 §9, docs/11 §9): a standalone tool that runs a
// target binary twice and asserts byte-identical stdout. Depends on nothing in
// the lib (it spawns the target), so it is a single-TU compile.
static const char *const DET_in[]  = { "tests/cm_determinism_check.c", nullptr };
static const char *const DET_out[] = { "out/cm_determinism_check", nullptr };
static const char *const DET_argv[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "tests/cm_determinism_check.c", "-o", "out/cm_determinism_check", nullptr,
};

// Phony aggregate targets.
static const char *const PHONY_none[] = { nullptr };
static const char *const ALL_in[]  = {
    "out/libcm_support.a", "out/test_support_smoke",
    "out/cm_determinism_check", "out/cmcpp", "out/cpp_torture",
    "out/cmparse", "out/parse_conformance",
    "out/cmcc", "out/sema_conformance", "out/ir_roundtrip",
    "out/csmith_gen",
    // M6 toolchain: assembler, linker, archiver, binutils suite.
    "out/cmas", "out/cmld", "out/cmar",
    "out/cmnm", "out/cmreadelf", "out/cmobjdump", "out/cmsize",
    "out/cmstrings", "out/cmstrip", "out/cmobjcopy", "out/cmaddr2line",
    nullptr,
};
static const char *const TEST_in[] = {
    "out/test_support_smoke", "out/cm_determinism_check",
    "out/cpp_torture", "out/parse_conformance", "out/sema_conformance",
    "out/ir_roundtrip", "out/ir_serial_roundtrip", "out/csmith_gen", nullptr,
};

// One compile step's argv. Each compile node owns its own argv array so the
// table is plain C data (B4) and the argv hash is meaningful (docs/11 §2.4).
#define CM_COMPILE_ARGV(name, src, obj)                                       \
    static const char *const name[] = {                                       \
        CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,                    \
        "-Isrc/support", "-Isrc/diag", "-c", (src), "-o", (obj), nullptr,     \
    }

CM_COMPILE_ARGV(AV_arena,    "src/support/cm_arena.c",          "out/cm_arena.o");
CM_COMPILE_ARGV(AV_vector,   "src/support/cm_vector.c",         "out/cm_vector.o");
CM_COMPILE_ARGV(AV_hashmap,  "src/support/cm_hashmap.c",        "out/cm_hashmap.o");
CM_COMPILE_ARGV(AV_interner, "src/support/cm_interner.c",       "out/cm_interner.o");
CM_COMPILE_ARGV(AV_sort,     "src/support/cm_sort.c",           "out/cm_sort.o");
CM_COMPILE_ARGV(AV_bytesink, "src/support/cm_bytesink.c",       "out/cm_bytesink.o");
CM_COMPILE_ARGV(AV_textout,  "src/support/cm_textout.c",        "out/cm_textout.o");
CM_COMPILE_ARGV(AV_io,       "src/support/cm_io.c",             "out/cm_io.o");
CM_COMPILE_ARGV(AV_status,   "src/support/cm_status.c",         "out/cm_status.o");
CM_COMPILE_ARGV(AV_plat,     "src/support/cm_platform_posix.c", "out/cm_platform_posix.o");
CM_COMPILE_ARGV(AV_apint,    "src/support/cm_apint.c",          "out/cm_apint.o");
CM_COMPILE_ARGV(AV_apfloat,  "src/support/cm_apfloat.c",        "out/cm_apfloat.o");
CM_COMPILE_ARGV(AV_loc,      "src/diag/cm_loc.c",               "out/cm_loc.o");
CM_COMPILE_ARGV(AV_srcmgr,   "src/diag/cm_source.c",            "out/cm_source.o");
CM_COMPILE_ARGV(AV_diag,     "src/diag/cm_diag.c",              "out/cm_diag.o");
CM_COMPILE_ARGV(AV_engine,   "src/diag/cm_diag_engine.c",       "out/cm_diag_engine.o");
CM_COMPILE_ARGV(AV_render,   "src/diag/cm_diag_render.c",       "out/cm_diag_render.o");

// cpp objects need the cpp include dir too (cm_pptok.h / cm_lex.h / ...).
#define CM_COMPILE_CPP_ARGV(name, src, obj)                                   \
    static const char *const name[] = {                                       \
        CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,                    \
        "-Isrc/support", "-Isrc/diag", "-Isrc/cpp",                           \
        "-c", (src), "-o", (obj), nullptr,                                    \
    }
CM_COMPILE_CPP_ARGV(AV_cpp_lex,    "src/cpp/cm_lex.c",       "out/cm_lex.o");
CM_COMPILE_CPP_ARGV(AV_cpp_macro,  "src/cpp/cm_macro.c",     "out/cm_macro.o");
CM_COMPILE_CPP_ARGV(AV_cpp_ppexpr, "src/cpp/cm_ppexpr.c",    "out/cm_ppexpr.o");
CM_COMPILE_CPP_ARGV(AV_cpp_dir,    "src/cpp/cm_directive.c", "out/cm_directive.o");
CM_COMPILE_CPP_ARGV(AV_cpp_inc,    "src/cpp/cm_include.c",   "out/cm_include.o");
CM_COMPILE_CPP_ARGV(AV_cpp_ppout,  "src/cpp/cm_ppout.c",     "out/cm_ppout.o");
CM_COMPILE_CPP_ARGV(AV_cpp_main,   "src/cpp/cmcpp_main.c",   "out/cmcpp_main.o");

// parse objects need the cpp + parse include dirs (cm_pptok.h / cm_token.h / ...).
#define CM_COMPILE_PARSE_ARGV(name, src, obj)                                 \
    static const char *const name[] = {                                       \
        CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,                    \
        "-Isrc/support", "-Isrc/diag", "-Isrc/cpp", "-Isrc/parse",            \
        "-c", (src), "-o", (obj), nullptr,                                    \
    }
CM_COMPILE_PARSE_ARGV(AV_parse_token,  "src/parse/cm_token.c",  "out/cm_token.o");
CM_COMPILE_PARSE_ARGV(AV_parse_type,   "src/parse/cm_type.c",   "out/cm_type.o");
CM_COMPILE_PARSE_ARGV(AV_parse_ast,    "src/parse/cm_ast.c",    "out/cm_ast.o");
CM_COMPILE_PARSE_ARGV(AV_parse_scope,  "src/parse/cm_scope.c",  "out/cm_scope.o");
CM_COMPILE_PARSE_ARGV(AV_parse_parser, "src/parse/cm_parser.c", "out/cm_parser.o");
CM_COMPILE_PARSE_ARGV(AV_parse_stmt,    "src/parse/cm_parse_stmt.c",    "out/cm_parse_stmt.o");
CM_COMPILE_PARSE_ARGV(AV_parse_expr,    "src/parse/cm_parse_expr.c",    "out/cm_parse_expr.o");
CM_COMPILE_PARSE_ARGV(AV_parse_init,    "src/parse/cm_parse_init.c",    "out/cm_parse_init.o");
CM_COMPILE_PARSE_ARGV(AV_parse_generic, "src/parse/cm_parse_generic.c", "out/cm_parse_generic.o");
CM_COMPILE_PARSE_ARGV(AV_parse_attr,    "src/parse/cm_parse_attr.c",    "out/cm_parse_attr.o");
CM_COMPILE_PARSE_ARGV(AV_parse_decl,    "src/parse/cm_parse_decl.c",    "out/cm_parse_decl.o");
CM_COMPILE_PARSE_ARGV(AV_parse_dump,    "src/parse/cm_ast_dump.c",      "out/cm_ast_dump.o");
CM_COMPILE_PARSE_ARGV(AV_parse_main,    "src/parse/cmparse_main.c",     "out/cmparse_main.o");

// cm_cppdrv shares the cpp include surface.
CM_COMPILE_CPP_ARGV(AV_cpp_cppdrv, "src/cpp/cm_cppdrv.c", "out/cm_cppdrv.o");

// sema objects (M3) need the support + diag + cpp + parse + sema include dirs.
#define CM_COMPILE_SEMA_ARGV(name, src, obj)                                  \
    static const char *const name[] = {                                       \
        CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,                    \
        "-Isrc/support", "-Isrc/diag", "-Isrc/cpp", "-Isrc/parse",            \
        "-Isrc/sema", "-c", (src), "-o", (obj), nullptr,                      \
    }
CM_COMPILE_SEMA_ARGV(AV_sema_layout, "src/sema/cm_target_layout.c", "out/cm_target_layout.o");
CM_COMPILE_SEMA_ARGV(AV_sema_rules,  "src/sema/cm_type_rules.c",    "out/cm_type_rules.o");
CM_COMPILE_SEMA_ARGV(AV_sema_decl,   "src/sema/cm_sema_decl.c",     "out/cm_sema_decl.o");
CM_COMPILE_SEMA_ARGV(AV_sema_expr,   "src/sema/cm_sema_expr.c",     "out/cm_sema_expr.o");
CM_COMPILE_SEMA_ARGV(AV_sema_stmt,   "src/sema/cm_sema_stmt.c",     "out/cm_sema_stmt.o");
CM_COMPILE_SEMA_ARGV(AV_sema_const,  "src/sema/cm_sema_const.c",    "out/cm_sema_const.o");
CM_COMPILE_SEMA_ARGV(AV_sema_init,   "src/sema/cm_sema_init.c",     "out/cm_sema_init.o");
// cmcc_main bridges into the codegen seam (cm_compile.h), so it additionally
// needs the codegen include dir. cm_compile.h pulls NO cm_type (opaque-pointer
// boundary), so it coexists with cm_sema.h / cm_type.h in this TU.
static const char *const AV_sema_main[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "-Isrc/support", "-Isrc/diag", "-Isrc/cpp", "-Isrc/parse",
    "-Isrc/sema", "-Isrc/codegen",
    "-c", "src/sema/cmcc_main.c", "-o", "out/cmcc_main.o", nullptr,
};

// ir objects (M4 CMIR core/builder/printer/verifier): support + diag + ir.
#define CM_COMPILE_IR_ARGV(name, src, obj)                                    \
    static const char *const name[] = {                                       \
        CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,                    \
        "-Isrc/support", "-Isrc/diag", "-Isrc/ir",                            \
        "-c", (src), "-o", (obj), nullptr,                                    \
    }
CM_COMPILE_IR_ARGV(AV_ir_ir,      "src/ir/cm_ir.c",         "out/cm_ir.o");
CM_COMPILE_IR_ARGV(AV_ir_builder, "src/ir/cm_irbuilder.c",  "out/cm_irbuilder.o");
CM_COMPILE_IR_ARGV(AV_ir_print,   "src/ir/cm_irprint.c",    "out/cm_irprint.o");
CM_COMPILE_IR_ARGV(AV_ir_verify,  "src/ir/cm_irverify.c",   "out/cm_irverify.o");
CM_COMPILE_IR_ARGV(AV_ir_serial,  "src/ir/cm_irserial.c",   "out/cm_irserial.o");

// codegen backend objects (M4): target-neutral MIR + generic regalloc + the
// x86-64 SysV backend. Include surface is support + diag + ir + codegen; these
// TUs do NOT depend on the C frontend (they consume CMIR only).
#define CM_COMPILE_CG_ARGV(name, src, obj)                                    \
    static const char *const name[] = {                                       \
        CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,                    \
        "-Isrc/support", "-Isrc/diag", "-Isrc/ir", "-Isrc/codegen",           \
        "-c", (src), "-o", (obj), nullptr,                                    \
    }
CM_COMPILE_CG_ARGV(AV_cg_target,   "src/codegen/cm_target.c",   "out/cm_target.o");
CM_COMPILE_CG_ARGV(AV_cg_mir,      "src/codegen/cm_mir.c",      "out/cm_mir.o");
CM_COMPILE_CG_ARGV(AV_cg_regalloc, "src/codegen/cm_regalloc.c", "out/cm_regalloc.o");
CM_COMPILE_CG_ARGV(AV_cg_x86_isel, "src/codegen/cm_x86_isel.c", "out/cm_x86_isel.o");
CM_COMPILE_CG_ARGV(AV_cg_x86_emit, "src/codegen/cm_x86_emit.c", "out/cm_x86_emit.o");
CM_COMPILE_CG_ARGV(AV_cg_arm64_isel, "src/codegen/cm_arm64_isel.c", "out/cm_arm64_isel.o");
CM_COMPILE_CG_ARGV(AV_cg_arm64_emit, "src/codegen/cm_arm64_emit.c", "out/cm_arm64_emit.o");

// M6 codegen TUs that also touch the object model (-Isrc/object). The encoders
// drive the shared MC seam; the objemit pair is the integrated -c fast path.
#define CM_COMPILE_CGOBJ_ARGV(name, src, obj)                                 \
    static const char *const name[] = {                                       \
        CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,                    \
        "-Isrc/support", "-Isrc/diag", "-Isrc/ir", "-Isrc/codegen",           \
        "-Isrc/object",                                                       \
        "-c", (src), "-o", (obj), nullptr,                                    \
    }
CM_COMPILE_CGOBJ_ARGV(AV_cg_x86_encode,   "src/codegen/cm_x86_encode.c",   "out/cm_x86_encode.o");
CM_COMPILE_CGOBJ_ARGV(AV_cg_arm64_encode, "src/codegen/cm_arm64_encode.c", "out/cm_arm64_encode.o");
CM_COMPILE_CGOBJ_ARGV(AV_cg_objemit,      "src/codegen/cm_objemit.c",      "out/cm_objemit.o");
CM_COMPILE_CGOBJ_ARGV(AV_cg_dwarf,        "src/codegen/cm_dwarf.c",        "out/cm_dwarf.o");
CM_COMPILE_CGOBJ_ARGV(AV_cg_ehframe,      "src/codegen/cm_ehframe.c",      "out/cm_ehframe.o");
CM_COMPILE_CGOBJ_ARGV(AV_cg_objemit_build,"src/codegen/cm_objemit_build.c","out/cm_objemit_build.o");
CM_COMPILE_CGOBJ_ARGV(AV_cg_sched,        "src/codegen/cm_sched.c",        "out/cm_sched.o");

// The libcm_object model + backends (seam, src/object). Pure model/format code.
#define CM_COMPILE_OBJ_ARGV(name, src, obj)                                   \
    static const char *const name[] = {                                       \
        CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,                    \
        "-Isrc/support", "-Isrc/diag", "-Isrc/object",                        \
        "-c", (src), "-o", (obj), nullptr,                                    \
    }
CM_COMPILE_OBJ_ARGV(AV_obj_object, "src/object/cm_object.c", "out/cm_object.o");
CM_COMPILE_OBJ_ARGV(AV_obj_reloc,  "src/object/cm_reloc.c",  "out/cm_reloc.o");
CM_COMPILE_OBJ_ARGV(AV_obj_elf,    "src/object/cm_elf.c",    "out/cm_elf.o");
CM_COMPILE_OBJ_ARGV(AV_obj_macho,  "src/object/cm_macho.c",  "out/cm_macho.o");
CM_COMPILE_OBJ_ARGV(AV_obj_coff,   "src/object/cm_coff.c",   "out/cm_coff.o");
CM_COMPILE_OBJ_ARGV(AV_obj_cmo,    "src/object/cm_cmo.c",    "out/cm_cmo.o");
CM_COMPILE_OBJ_ARGV(AV_obj_mc,     "src/object/cm_mc.c",     "out/cm_mc.o");

// cmas — the standalone assembler (src/as). Parser -> shared MC seam -> writer.
static const char *const AV_as_parse[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "-Isrc/support", "-Isrc/diag", "-Isrc/codegen", "-Isrc/object",
    "-c", "src/as/cm_asm_parse.c", "-o", "out/cm_asm_parse.o", nullptr,
};
static const char *const AV_as_main[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "-Isrc/support", "-Isrc/diag", "-Isrc/codegen", "-Isrc/object",
    "-c", "src/as/cmas_main.c", "-o", "out/cmas_main.o", nullptr,
};

// cmld static linker + cmar archiver (src/ld, src/ar). Pure object-model code.
#define CM_COMPILE_LD_ARGV(name, src, obj)                                    \
    static const char *const name[] = {                                       \
        CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,                    \
        "-Isrc/support", "-Isrc/diag", "-Isrc/object", "-Isrc/ld",            \
        "-c", (src), "-o", (obj), nullptr,                                    \
    }
CM_COMPILE_LD_ARGV(AV_ld_archive, "src/ld/cm_archive.c", "out/cm_archive.o");
CM_COMPILE_LD_ARGV(AV_ld_link,    "src/ld/cmld_link.c",  "out/cmld_link.o");
CM_COMPILE_LD_ARGV(AV_ld_dynamic, "src/ld/cmld_dynamic.c", "out/cmld_dynamic.o");
CM_COMPILE_LD_ARGV(AV_ld_main,    "src/ld/cmld_main.c",  "out/cmld_main.o");
CM_COMPILE_LD_ARGV(AV_ar_main,    "src/ar/cmar_main.c",  "out/cmar_main.o");

// M8f: the cmld FULL-LTO TU. The CMIR side of the linker's LTO seam — it includes
// cm_ir.h + the optimizer + the integrated emitter's CMIR side, so its include
// surface is ir + opt + codegen (NOT object: cm_object.h would clash with cm_ir).
static const char *const AV_ld_lto[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "-Isrc/support", "-Isrc/diag", "-Isrc/ir", "-Isrc/opt", "-Isrc/codegen",
    "-Isrc/object", "-Isrc/ld",   // -Isrc/object only for the neutral cm_reloc.h
    "-c", "src/ld/cmld_lto.c", "-o", "out/cmld_lto.o", nullptr,
};

// binutils suite (src/binutils). Built on libcm_object; include support+object.
#define CM_COMPILE_BU_ARGV(name, src, obj)                                    \
    static const char *const name[] = {                                       \
        CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,                    \
        "-Isrc/support", "-Isrc/diag", "-Isrc/object", "-Isrc/binutils",      \
        "-c", (src), "-o", (obj), nullptr,                                    \
    }
CM_COMPILE_BU_ARGV(AV_bu_bintool, "src/binutils/cm_bintool.c",       "out/cm_bintool.o");
CM_COMPILE_BU_ARGV(AV_bu_objcopy, "src/binutils/cm_objcopy.c",       "out/cm_objcopy.o");
CM_COMPILE_BU_ARGV(AV_bu_nm,      "src/binutils/cmnm_main.c",        "out/cmnm_main.o");
CM_COMPILE_BU_ARGV(AV_bu_readelf, "src/binutils/cmreadelf_main.c",   "out/cmreadelf_main.o");
CM_COMPILE_BU_ARGV(AV_bu_objdump, "src/binutils/cmobjdump_main.c",   "out/cmobjdump_main.o");
CM_COMPILE_BU_ARGV(AV_bu_size,    "src/binutils/cmsize_main.c",      "out/cmsize_main.o");
CM_COMPILE_BU_ARGV(AV_bu_strings, "src/binutils/cmstrings_main.c",   "out/cmstrings_main.o");
CM_COMPILE_BU_ARGV(AV_bu_strip,   "src/binutils/cmstrip_main.c",     "out/cmstrip_main.o");
CM_COMPILE_BU_ARGV(AV_bu_objcopym,"src/binutils/cmobjcopy_main.c",   "out/cmobjcopy_main.o");
CM_COMPILE_BU_ARGV(AV_bu_a2l,     "src/binutils/cmaddr2line_main.c", "out/cmaddr2line_main.o");

// opt objects (M5): the pass manager, analyses, and -O pipeline mapping. Like
// the codegen backend, these TUs consume CMIR only (no C frontend dependency).
#define CM_COMPILE_OPT_ARGV(name, src, obj)                                   \
    static const char *const name[] = {                                       \
        CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,                    \
        "-Isrc/support", "-Isrc/diag", "-Isrc/ir", "-Isrc/codegen",           \
        "-Isrc/opt",                                                          \
        "-c", (src), "-o", (obj), nullptr,                                    \
    }
CM_COMPILE_OPT_ARGV(AV_opt_pass,     "src/opt/cm_pass.c",     "out/cm_pass.o");
CM_COMPILE_OPT_ARGV(AV_opt_analysis, "src/opt/cm_analysis.c", "out/cm_analysis.o");
CM_COMPILE_OPT_ARGV(AV_opt_pipeline, "src/opt/cm_pipeline.c", "out/cm_pipeline.o");
CM_COMPILE_OPT_ARGV(AV_opt_util,     "src/opt/cm_opt_util.c", "out/cm_opt_util.o");
CM_COMPILE_OPT_ARGV(AV_opt_valuenum, "src/opt/cm_valuenum.c", "out/cm_valuenum.o");
CM_COMPILE_OPT_ARGV(AV_opt_cse,      "src/opt/cm_cse.c",      "out/cm_cse.o");
CM_COMPILE_OPT_ARGV(AV_opt_gvn,      "src/opt/cm_gvn.c",      "out/cm_gvn.o");
CM_COMPILE_OPT_ARGV(AV_opt_mem2reg,  "src/opt/cm_mem2reg.c",  "out/cm_mem2reg.o");
CM_COMPILE_OPT_ARGV(AV_opt_sccp,     "src/opt/cm_sccp.c",     "out/cm_sccp.o");
CM_COMPILE_OPT_ARGV(AV_opt_instcombine, "src/opt/cm_instcombine.c", "out/cm_instcombine.o");
CM_COMPILE_OPT_ARGV(AV_opt_dce,      "src/opt/cm_dce.c",      "out/cm_dce.o");
CM_COMPILE_OPT_ARGV(AV_opt_dse,      "src/opt/cm_dse.c",      "out/cm_dse.o");
CM_COMPILE_OPT_ARGV(AV_opt_simplifycfg, "src/opt/cm_simplifycfg.c", "out/cm_simplifycfg.o");
CM_COMPILE_OPT_ARGV(AV_opt_cfg,      "src/opt/cm_opt_cfg.c",  "out/cm_opt_cfg.o");
CM_COMPILE_OPT_ARGV(AV_opt_licm,     "src/opt/cm_licm.c",     "out/cm_licm.o");
CM_COMPILE_OPT_ARGV(AV_opt_unroll,   "src/opt/cm_unroll.c",   "out/cm_unroll.o");
CM_COMPILE_OPT_ARGV(AV_opt_lsr,      "src/opt/cm_lsr.c",      "out/cm_lsr.o");
CM_COMPILE_OPT_ARGV(AV_opt_inline,   "src/opt/cm_inline.c",   "out/cm_inline.o");
CM_COMPILE_OPT_ARGV(AV_opt_globaldce,"src/opt/cm_globaldce.c","out/cm_globaldce.o");
CM_COMPILE_OPT_ARGV(AV_opt_peephole, "src/opt/cm_peephole.c", "out/cm_peephole.o");
CM_COMPILE_OPT_ARGV(AV_opt_reassociate, "src/opt/cm_reassociate.c", "out/cm_reassociate.o");
CM_COMPILE_OPT_ARGV(AV_opt_jumpthread, "src/opt/cm_jumpthread.c", "out/cm_jumpthread.o");
CM_COMPILE_OPT_ARGV(AV_opt_tailcall, "src/opt/cm_tailcall.c", "out/cm_tailcall.o");
CM_COMPILE_OPT_ARGV(AV_opt_memidiom, "src/opt/cm_memidiom.c", "out/cm_memidiom.o");
CM_COMPILE_OPT_ARGV(AV_opt_ifconvert,"src/opt/cm_ifconvert.c","out/cm_ifconvert.o");
CM_COMPILE_OPT_ARGV(AV_opt_egraph,   "src/opt/cm_egraph.c",   "out/cm_egraph.o");
CM_COMPILE_OPT_ARGV(AV_opt_superopt, "src/opt/cm_superopt.c", "out/cm_superopt.o");
CM_COMPILE_OPT_ARGV(AV_opt_pgo,      "src/opt/cm_pgo.c",      "out/cm_pgo.o");

// codegen lowering (M4): needs the full frontend + ir + codegen include surface
// (it is the one TU that bridges the frontend type model and the CMIR model).
static const char *const AV_cg_lower[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "-Isrc/support", "-Isrc/diag", "-Isrc/cpp", "-Isrc/parse", "-Isrc/sema",
    "-Isrc/ir", "-Isrc/codegen",
    "-c", "src/codegen/cm_lower.c", "-o", "out/cm_lower.o", nullptr,
};

// cm_compile.c: the backend half of cmcc (lower -> verify -> -S / dump-cmir).
// Same bridge include surface as cm_lower (it includes cm_lower.h first).
static const char *const AV_cg_compile[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "-Isrc/support", "-Isrc/diag", "-Isrc/cpp", "-Isrc/parse", "-Isrc/sema",
    "-Isrc/ir", "-Isrc/codegen", "-Isrc/opt", "-Isrc/object",
    "-c", "src/codegen/cm_compile.c", "-o", "out/cm_compile.o", nullptr,
};

// cm_sema.c is compiled with the per-area "real hook present" gates so each
// matching stub is dropped (the real definitions live in the area objects):
//   - CM_SEMA_HAVE_CHECK_DECL -> cm_sema_decl.o   (Area A)
//   - CM_SEMA_HAVE_TYPE_EXPR  -> cm_sema_expr.o   (Area B)
//   - CM_SEMA_HAVE_CHECK_STMT -> cm_sema_stmt.o   (Area C)
//   - CM_SEMA_HAVE_EVAL       -> cm_sema_const.o  (Area D)
//   - CM_SEMA_HAVE_CHECK_INIT -> cm_sema_init.o   (Area D)
static const char *const AV_sema_sema[] = {
    CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
    "-Isrc/support", "-Isrc/diag", "-Isrc/cpp", "-Isrc/parse", "-Isrc/sema",
    "-DCM_SEMA_HAVE_CHECK_DECL=1",
    "-DCM_SEMA_HAVE_TYPE_EXPR=1", "-DCM_SEMA_HAVE_CHECK_STMT=1",
    "-DCM_SEMA_HAVE_EVAL=1", "-DCM_SEMA_HAVE_CHECK_INIT=1",
    "-c", "src/sema/cm_sema.c", "-o", "out/cm_sema.o", nullptr,
};

// THE graph. Node names are the stable sort key (docs/11 §2.5). Names are chosen
// so the lexicographic order respects dependencies (compiles < archive < link <
// phony), but the scheduler also enforces real edges below.
static const cm_step cm_graph[] = {
    // --- libcm_support compiles ---
    { "support/cm_apfloat",  SUP_apfloat_in,  SUP_apfloat_out,  AV_apfloat,  0 },
    { "support/cm_apint",    SUP_apint_in,    SUP_apint_out,    AV_apint,    0 },
    { "support/cm_arena",    SUP_arena_in,    SUP_arena_out,    AV_arena,    0 },
    { "support/cm_bytesink", SUP_bytesink_in, SUP_bytesink_out, AV_bytesink, 0 },
    { "support/cm_hashmap",  SUP_hashmap_in,  SUP_hashmap_out,  AV_hashmap,  0 },
    { "support/cm_interner", SUP_interner_in, SUP_interner_out, AV_interner, 0 },
    { "support/cm_io",       SUP_io_in,       SUP_io_out,       AV_io,       0 },
    { "support/cm_platform", SUP_plat_in,     SUP_plat_out,     AV_plat,     0 },
    { "support/cm_sort",     SUP_sort_in,     SUP_sort_out,     AV_sort,     0 },
    { "support/cm_status",   SUP_status_in,   SUP_status_out,   AV_status,   0 },
    { "support/cm_textout",  SUP_textout_in,  SUP_textout_out,  AV_textout,  0 },
    { "support/cm_vector",   SUP_vector_in,   SUP_vector_out,   AV_vector,   0 },
    // --- diag compiles (sub-area of libcm_support) ---
    { "diag/cm_diag",        DIAG_diag_in,    DIAG_diag_out,    AV_diag,     0 },
    { "diag/cm_diag_engine", DIAG_engine_in,  DIAG_engine_out,  AV_engine,   0 },
    { "diag/cm_diag_render", DIAG_render_in,  DIAG_render_out,  AV_render,   0 },
    { "diag/cm_loc",         DIAG_loc_in,     DIAG_loc_out,     AV_loc,      0 },
    { "diag/cm_srcmgr",      DIAG_srcmgr_in,  DIAG_srcmgr_out,  AV_srcmgr,   0 },
    // --- archive ---
    { "lib/libcm_support",   SUP_ar_in,       SUP_ar_out,       SUP_ar_argv, 0 },
    // --- cpp (preprocessor) compiles ---
    { "cpp/cm_directive",    CPP_directive_in, CPP_directive_out, AV_cpp_dir,    0 },
    { "cpp/cm_include",      CPP_include_in,  CPP_include_out,  AV_cpp_inc,    0 },
    { "cpp/cm_lex",          CPP_lex_in,      CPP_lex_out,      AV_cpp_lex,    0 },
    { "cpp/cm_macro",        CPP_macro_in,    CPP_macro_out,    AV_cpp_macro,  0 },
    { "cpp/cm_ppexpr",       CPP_ppexpr_in,   CPP_ppexpr_out,   AV_cpp_ppexpr, 0 },
    { "cpp/cm_ppout",        CPP_ppout_in,    CPP_ppout_out,    AV_cpp_ppout,  0 },
    { "cpp/cm_cppdrv",       CPP_cppdrv_in,   CPP_cppdrv_out,   AV_cpp_cppdrv, 0 },
    { "cpp/cmcpp_main",      CPP_main_in,     CPP_main_out,     AV_cpp_main,   0 },
    // --- parse (M2 frontend) compiles ---
    { "parse/cm_ast",        PARSE_ast_in,    PARSE_ast_out,    AV_parse_ast,    0 },
    { "parse/cm_parser",     PARSE_parser_in, PARSE_parser_out, AV_parse_parser, 0 },
    { "parse/cm_parse_expr",    PARSE_expr_in,    PARSE_expr_out,    AV_parse_expr,    0 },
    { "parse/cm_parse_stmt",    PARSE_stmt_in,    PARSE_stmt_out,    AV_parse_stmt,    0 },
    { "parse/cm_scope",      PARSE_scope_in,  PARSE_scope_out,  AV_parse_scope,  0 },
    { "parse/cm_token",      PARSE_token_in,  PARSE_token_out,  AV_parse_token,  0 },
    { "parse/cm_type",       PARSE_type_in,   PARSE_type_out,   AV_parse_type,   0 },
    { "parse/cm_parse_init",    PARSE_init_in,    PARSE_init_out,    AV_parse_init,    0 },
    { "parse/cm_parse_generic", PARSE_generic_in, PARSE_generic_out, AV_parse_generic, 0 },
    { "parse/cm_parse_attr",    PARSE_attr_in,    PARSE_attr_out,    AV_parse_attr,    0 },
    { "parse/cm_parse_decl",    PARSE_decl_in,    PARSE_decl_out,    AV_parse_decl,    0 },
    { "parse/cm_ast_dump",      PARSE_dump_in,    PARSE_dump_out,    AV_parse_dump,    0 },
    { "parse/cmparse_main",     PARSE_main_in,    PARSE_main_out,    AV_parse_main,    0 },
    // --- sema (M3 frontend) compiles ---
    { "sema/cm_target_layout", SEMA_layout_in, SEMA_layout_out, AV_sema_layout, 0 },
    { "sema/cm_type_rules",    SEMA_rules_in,  SEMA_rules_out,  AV_sema_rules,  0 },
    { "sema/cm_sema",          SEMA_sema_in,   SEMA_sema_out,   AV_sema_sema,   0 },
    { "sema/cm_sema_decl",     SEMA_decl_in,   SEMA_decl_out,   AV_sema_decl,   0 },
    { "sema/cm_sema_expr",     SEMA_expr_in,   SEMA_expr_out,   AV_sema_expr,   0 },
    { "sema/cm_sema_stmt",     SEMA_stmt_in,   SEMA_stmt_out,   AV_sema_stmt,   0 },
    { "sema/cm_sema_const",    SEMA_const_in,  SEMA_const_out,  AV_sema_const,  0 },
    { "sema/cm_sema_init",     SEMA_init_in,   SEMA_init_out,   AV_sema_init,   0 },
    { "sema/cmcc_main",        SEMA_main_in,   SEMA_main_out,   AV_sema_main,   0 },
    // --- ir (M4 CMIR) compiles ---
    { "ir/cm_ir",          IR_ir_in,       IR_ir_out,       AV_ir_ir,      0 },
    { "ir/cm_irbuilder",   IR_builder_in,  IR_builder_out,  AV_ir_builder, 0 },
    { "ir/cm_irprint",     IR_print_in,    IR_print_out,    AV_ir_print,   0 },
    { "ir/cm_irverify",    IR_verify_in,   IR_verify_out,   AV_ir_verify,  0 },
    { "ir/cm_irserial",    IR_serial_in,   IR_serial_out,   AV_ir_serial,  0 },
    // --- codegen lowering (M4) compile ---
    { "codegen/cm_lower",  CG_lower_in,    CG_lower_out,    AV_cg_lower,   0 },
    // --- codegen backend (M4): shared MIR/regalloc + x86-64 SysV ---
    { "codegen/cm_target",   CG_target_in,   CG_target_out,   AV_cg_target,   0 },
    { "codegen/cm_mir",      CG_mir_in,      CG_mir_out,      AV_cg_mir,      0 },
    { "codegen/cm_regalloc", CG_regalloc_in, CG_regalloc_out, AV_cg_regalloc, 0 },
    { "codegen/cm_x86_isel", CG_x86_isel_in, CG_x86_isel_out, AV_cg_x86_isel, 0 },
    { "codegen/cm_x86_emit", CG_x86_emit_in, CG_x86_emit_out, AV_cg_x86_emit, 0 },
    // --- codegen backend (M4): arm64 AAPCS ---
    { "codegen/cm_arm64_isel", CG_arm64_isel_in, CG_arm64_isel_out, AV_cg_arm64_isel, 0 },
    { "codegen/cm_arm64_emit", CG_arm64_emit_in, CG_arm64_emit_out, AV_cg_arm64_emit, 0 },
    // --- codegen integration (M4): lower+verify+backend driver glue ---
    { "codegen/cm_compile",  CG_compile_in,  CG_compile_out,  AV_cg_compile,  0 },
    // --- M6: shared MC encoders + integrated object emitter ---
    { "codegen/cm_x86_encode",   CG_x86_encode_in,   CG_x86_encode_out,   AV_cg_x86_encode,   0 },
    { "codegen/cm_arm64_encode", CG_arm64_encode_in, CG_arm64_encode_out, AV_cg_arm64_encode, 0 },
    { "codegen/cm_objemit",      CG_objemit_in,      CG_objemit_out,      AV_cg_objemit,      0 },
    { "codegen/cm_dwarf",        CG_dwarf_in,        CG_dwarf_out,        AV_cg_dwarf,        0 },
    { "codegen/cm_ehframe",      CG_ehframe_in,      CG_ehframe_out,      AV_cg_ehframe,      0 },
    { "codegen/cm_objemit_build",CG_objemit_build_in,CG_objemit_build_out,AV_cg_objemit_build,0 },
    { "codegen/cm_sched",        CG_sched_in,        CG_sched_out,        AV_cg_sched,        0 },
    // --- M6: libcm_object model + backends (seam) ---
    { "object/cm_object",    OBJ_object_in,   OBJ_object_out,   AV_obj_object, 0 },
    { "object/cm_reloc",     OBJ_reloc_in,    OBJ_reloc_out,    AV_obj_reloc,  0 },
    { "object/cm_elf",       OBJ_elf_in,      OBJ_elf_out,      AV_obj_elf,    0 },
    { "object/cm_macho",     OBJ_macho_in,    OBJ_macho_out,    AV_obj_macho,  0 },
    { "object/cm_coff",      OBJ_coff_in,     OBJ_coff_out,     AV_obj_coff,   0 },
    { "object/cm_cmo",       OBJ_cmo_in,      OBJ_cmo_out,      AV_obj_cmo,    0 },
    { "object/cm_mc",        OBJ_mc_in,       OBJ_mc_out,       AV_obj_mc,     0 },
    // --- M6: cmas standalone assembler ---
    { "as/cm_asm_parse",     AS_parse_in,     AS_parse_out,     AV_as_parse,   0 },
    { "as/cmas_main",        AS_main_in,      AS_main_out,      AV_as_main,    0 },
    // --- M6: cmld linker + cmar archiver ---
    { "ld/cm_archive",       LD_archive_in,   LD_archive_out,   AV_ld_archive, 0 },
    { "ld/cmld_link",        LD_link_in,      LD_link_out,      AV_ld_link,    0 },
    { "ld/cmld_dynamic",     LD_dynamic_in,   LD_dynamic_out,   AV_ld_dynamic, 0 },
    { "ld/cmld_main",        LD_main_in,      LD_main_out,      AV_ld_main,    0 },
    { "ld/cmld_lto",         LD_lto_in,       LD_lto_out,       AV_ld_lto,     0 },
    { "ar/cmar_main",        AR_main_in,      AR_main_out,      AV_ar_main,    0 },
    // --- M6: binutils suite ---
    { "binutils/cm_bintool", BU_bintool_in,   BU_bintool_out,   AV_bu_bintool, 0 },
    { "binutils/cm_objcopy", BU_objcopy_in,   BU_objcopy_out,   AV_bu_objcopy, 0 },
    { "binutils/cmnm_main",  BU_nm_in,        BU_nm_out,        AV_bu_nm,      0 },
    { "binutils/cmreadelf_main", BU_readelf_in, BU_readelf_out, AV_bu_readelf, 0 },
    { "binutils/cmobjdump_main", BU_objdump_in, BU_objdump_out, AV_bu_objdump, 0 },
    { "binutils/cmsize_main", BU_size_in,     BU_size_out,      AV_bu_size,    0 },
    { "binutils/cmstrings_main", BU_strings_in, BU_strings_out, AV_bu_strings, 0 },
    { "binutils/cmstrip_main", BU_strip_in,   BU_strip_out,     AV_bu_strip,   0 },
    { "binutils/cmobjcopy_main", BU_objcopym_in, BU_objcopym_out, AV_bu_objcopym, 0 },
    { "binutils/cmaddr2line_main", BU_a2l_in, BU_a2l_out,       AV_bu_a2l,     0 },
    // --- opt (M5): pass manager + analyses + -O pipeline mapping ---
    { "opt/cm_analysis",   OPT_analysis_in, OPT_analysis_out, AV_opt_analysis, 0 },
    { "opt/cm_pass",       OPT_pass_in,     OPT_pass_out,     AV_opt_pass,     0 },
    { "opt/cm_pipeline",   OPT_pipeline_in, OPT_pipeline_out, AV_opt_pipeline, 0 },
    { "opt/cm_opt_util",   OPT_util_in,     OPT_util_out,     AV_opt_util,     0 },
    { "opt/cm_valuenum",   OPT_valuenum_in, OPT_valuenum_out, AV_opt_valuenum, 0 },
    { "opt/cm_cse",        OPT_cse_in,      OPT_cse_out,      AV_opt_cse,      0 },
    { "opt/cm_gvn",        OPT_gvn_in,      OPT_gvn_out,      AV_opt_gvn,      0 },
    { "opt/cm_mem2reg",    OPT_mem2reg_in,  OPT_mem2reg_out,  AV_opt_mem2reg,  0 },
    { "opt/cm_sccp",       OPT_sccp_in,     OPT_sccp_out,     AV_opt_sccp,     0 },
    { "opt/cm_instcombine", OPT_instcombine_in, OPT_instcombine_out, AV_opt_instcombine, 0 },
    { "opt/cm_dce",        OPT_dce_in,      OPT_dce_out,      AV_opt_dce,      0 },
    { "opt/cm_dse",        OPT_dse_in,      OPT_dse_out,      AV_opt_dse,      0 },
    { "opt/cm_simplifycfg", OPT_simplifycfg_in, OPT_simplifycfg_out, AV_opt_simplifycfg, 0 },
    { "opt/cm_opt_cfg",    OPT_cfg_in,      OPT_cfg_out,      AV_opt_cfg,      0 },
    { "opt/cm_licm",       OPT_licm_in,     OPT_licm_out,     AV_opt_licm,     0 },
    { "opt/cm_unroll",     OPT_unroll_in,   OPT_unroll_out,   AV_opt_unroll,   0 },
    { "opt/cm_lsr",        OPT_lsr_in,      OPT_lsr_out,      AV_opt_lsr,      0 },
    { "opt/cm_inline",     OPT_inline_in,   OPT_inline_out,   AV_opt_inline,   0 },
    { "opt/cm_globaldce",  OPT_globaldce_in, OPT_globaldce_out, AV_opt_globaldce, 0 },
    { "opt/cm_peephole",   OPT_peephole_in, OPT_peephole_out, AV_opt_peephole, 0 },
    { "opt/cm_reassociate", OPT_reassociate_in, OPT_reassociate_out, AV_opt_reassociate, 0 },
    { "opt/cm_jumpthread", OPT_jumpthread_in, OPT_jumpthread_out, AV_opt_jumpthread, 0 },
    { "opt/cm_tailcall",   OPT_tailcall_in,  OPT_tailcall_out,  AV_opt_tailcall,  0 },
    { "opt/cm_memidiom",   OPT_memidiom_in, OPT_memidiom_out, AV_opt_memidiom, 0 },
    { "opt/cm_ifconvert",  OPT_ifconvert_in, OPT_ifconvert_out, AV_opt_ifconvert, 0 },
    { "opt/cm_egraph",     OPT_egraph_in,   OPT_egraph_out,   AV_opt_egraph,   0 },
    { "opt/cm_superopt",   OPT_superopt_in, OPT_superopt_out, AV_opt_superopt, 0 },
    { "opt/cm_pgo",        OPT_pgo_in,      OPT_pgo_out,      AV_opt_pgo,      0 },
    // --- cmcpp binary ---
    { "bin/cmcpp",           CMCPP_in,        CMCPP_out,        CMCPP_argv,  0 },
    // --- cmparse binary (M2 front-end) ---
    { "bin/cmparse",         CMPARSE_in,      CMPARSE_out,      CMPARSE_argv, 0 },
    // --- cmcc binary (M3 front-end) ---
    { "bin/cmcc",            CMCC_in,         CMCC_out,         CMCC_argv,   0 },
    // --- cmas binary (M6 assembler) ---
    { "bin/cmas",            CMAS_in,         CMAS_out,         CMAS_argv,   0 },
    // --- cmld / cmar binaries (M6 linker + archiver) ---
    { "bin/cmld",            CMLD_in,         CMLD_out,         CMLD_argv,   0 },
    { "bin/cmar",            CMAR_in,         CMAR_out,         CMAR_argv,   0 },
    // --- binutils binaries (M6) ---
    { "bin/cmnm",            cmnm_in,         cmnm_out,         cmnm_argv,        0 },
    { "bin/cmreadelf",       cmreadelf_in,    cmreadelf_out,    cmreadelf_argv,   0 },
    { "bin/cmobjdump",       cmobjdump_in,    cmobjdump_out,    cmobjdump_argv,   0 },
    { "bin/cmsize",          cmsize_in,       cmsize_out,       cmsize_argv,      0 },
    { "bin/cmstrings",       cmstrings_in,    cmstrings_out,    cmstrings_argv,   0 },
    { "bin/cmstrip",         cmstrip_in,      cmstrip_out,      cmstrip_argv,     0 },
    { "bin/cmobjcopy",       cmobjcopy_in,    cmobjcopy_out,    cmobjcopy_argv,   0 },
    { "bin/cmaddr2line",     cmaddr2line_in,  cmaddr2line_out,  cmaddr2line_argv, 0 },
    // --- test binaries ---
    { "test/support_smoke",  TEST_smoke_in,   TEST_smoke_out,   TEST_smoke_argv, 0 },
    { "test/determinism",    DET_in,          DET_out,          DET_argv,    0 },
    { "test/cpp_torture",    CPPT_in,         CPPT_out,         CPPT_argv,   0 },
    { "test/parse_conformance", PCONF_in,     PCONF_out,        PCONF_argv,  0 },
    { "test/sema_conformance", SCONF_in,      SCONF_out,        SCONF_argv,  0 },
    { "test/ir_roundtrip",   IRRT_in,         IRRT_out,         IRRT_argv,   0 },
    { "test/ir_serial_roundtrip", IRSRT_in,   IRSRT_out,        IRSRT_argv,  0 },
    { "test/csmith_gen",     CSGEN_in,        CSGEN_out,        CSGEN_argv,  0 },
    // --- phony aggregates ---
    { "parse",               PARSE_ALL_in,    PHONY_none,       PHONY_none,  CM_STEP_PHONY },
    { "test",                TEST_in,         PHONY_none,       PHONY_none,  CM_STEP_PHONY },
    { "all",                 ALL_in,          PHONY_none,       PHONY_none,  CM_STEP_PHONY },
    { "cpp-torture",         CPPT_RUN_in,     PHONY_none,       CPPT_RUN_argv, CM_STEP_ALWAYS },
    { "parse-conformance",   PCONF_RUN_in,    PHONY_none,       PCONF_RUN_argv, CM_STEP_ALWAYS },
    { "sema-conformance",    SCONF_RUN_in,    PHONY_none,       SCONF_RUN_argv, CM_STEP_ALWAYS },
    { "codegen-conformance", CGCONF_RUN_in,   PHONY_none,       CGCONF_RUN_argv, CM_STEP_ALWAYS },
    { "csmith-diff",         CSDIFF_RUN_in,   PHONY_none,       CSDIFF_RUN_argv, CM_STEP_ALWAYS },
    { "scaffold-check",      SCAFFOLD_RUN_in, PHONY_none,       SCAFFOLD_RUN_argv, CM_STEP_ALWAYS },
    { "binutils-conformance", BUCONF_RUN_in,  PHONY_none,       BUCONF_RUN_argv, CM_STEP_ALWAYS },
    { "format-matrix",       FMTMX_RUN_in,    PHONY_none,       FMTMX_RUN_argv,  CM_STEP_ALWAYS },
    { "dwarf-gate",          DWARF_RUN_in,    PHONY_none,       DWARF_RUN_argv,  CM_STEP_ALWAYS },
    { "lto-suite",           LTO_RUN_in,      PHONY_none,       LTO_RUN_argv,    CM_STEP_ALWAYS },
};
static constexpr size_t CM_GRAPH_N = sizeof cm_graph / sizeof cm_graph[0];

// ---------------------------------------------------------------------------
// Graph integrity checks performed before any run (docs/11 §2.6): unique names,
// unique outputs (no ambiguous producer). Returns 0 on success.
// ---------------------------------------------------------------------------
static int cm_graph_validate(void) {
    for (size_t i = 0; i < CM_GRAPH_N; i++) {
        for (size_t j = i + 1; j < CM_GRAPH_N; j++) {
            if (strcmp(cm_graph[i].name, cm_graph[j].name) == 0) {
                fprintf(stderr, "build: duplicate node name '%s'\n", cm_graph[i].name);
                return 1;
            }
        }
        // unique outputs across all nodes
        for (size_t a = 0; cm_graph[i].outputs[a]; a++) {
            for (size_t j = i + 1; j < CM_GRAPH_N; j++) {
                for (size_t b = 0; cm_graph[j].outputs[b]; b++) {
                    if (strcmp(cm_graph[i].outputs[a], cm_graph[j].outputs[b]) == 0) {
                        fprintf(stderr, "build: output '%s' produced by both '%s' and '%s'\n",
                                cm_graph[i].outputs[a], cm_graph[i].name, cm_graph[j].name);
                        return 1;
                    }
                }
            }
        }
    }
    return 0;
}

// Find the node index that produces `path` as an output, or -1 (implicit edge
// discovery, docs/11 §2.5 file->producer map).
static long cm_producer_of(const char *path) {
    for (size_t i = 0; i < CM_GRAPH_N; i++) {
        for (size_t a = 0; cm_graph[i].outputs[a]; a++) {
            if (strcmp(cm_graph[i].outputs[a], path) == 0) return (long)i;
        }
    }
    return -1;
}

// ---------------------------------------------------------------------------
// --graph: deterministic, stable-order dump (docs/11 §2.5 §B5). Nodes are
// emitted in ascending name order regardless of table layout.
// ---------------------------------------------------------------------------
static int cm_cmp_idx_by_name(const void *pa, const void *pb) {
    size_t a = *(const size_t *)pa, b = *(const size_t *)pb;
    return strcmp(cm_graph[a].name, cm_graph[b].name);
}

// A small owned insertion sort so we never depend on host qsort ordering for
// equal keys (docs/02 §3.5 stable-sort requirement). Names are unique here, but
// using a stable sort keeps the determinism posture honest and self-hosting.
static void cm_stable_sort_idx(size_t *idx, size_t n) {
    for (size_t i = 1; i < n; i++) {
        size_t key = idx[i];
        size_t j = i;
        while (j > 0 && cm_cmp_idx_by_name(&idx[j - 1], &key) > 0) {
            idx[j] = idx[j - 1];
            j--;
        }
        idx[j] = key;
    }
}

static void cm_emit_array(FILE *out, const char *label, const char *const *a) {
    if (!a || !a[0]) return;
    fprintf(out, "    %s:", label);
    for (size_t i = 0; a[i]; i++) fprintf(out, " %s", a[i]);
    fputc('\n', out);
}

static void cm_emit_graph(FILE *out) {
    size_t idx[CM_GRAPH_N];
    for (size_t i = 0; i < CM_GRAPH_N; i++) idx[i] = i;
    cm_stable_sort_idx(idx, CM_GRAPH_N);

    fprintf(out, "# cm build graph (%zu nodes, stable name order)\n", CM_GRAPH_N);
    for (size_t k = 0; k < CM_GRAPH_N; k++) {
        const cm_step *s = &cm_graph[idx[k]];
        fprintf(out, "node %s%s\n", s->name,
                (s->flags & CM_STEP_PHONY) ? "  [phony]" :
                (s->flags & CM_STEP_ALWAYS) ? "  [always]" : "");
        cm_emit_array(out, "in ", s->inputs);
        cm_emit_array(out, "out", s->outputs);
        cm_emit_array(out, "cmd", s->argv);
    }
}

// ---------------------------------------------------------------------------
// Hash DB (docs/11 §2.4): flat, sorted text "name<TAB>argvhex<TAB>inputshex".
// One record per node. Sorted by name on write so the file is deterministic and
// diff-friendly. Phase-3 wires this into the up-to-date decision; phase 1 only
// proves it round-trips so the format is locked.
// ---------------------------------------------------------------------------
typedef struct {
    uint64_t argv_hash;
    uint64_t inputs_hash;
} cm_node_hashes;

// Combined content hash of all existing inputs of a node (missing inputs are
// folded in as a sentinel so "input appeared/disappeared" forces a rebuild).
static uint64_t cm_inputs_hash(const cm_step *s) {
    uint64_t h = CM_FNV_OFFSET;
    for (size_t i = 0; s->inputs && s->inputs[i]; i++) {
        h = cm_fnv1a_str(s->inputs[i], h);
        uint64_t fh;
        if (cm_hash_file(s->inputs[i], &fh)) {
            h = cm_fnv1a(&fh, sizeof fh, h);
        } else {
            h = cm_fnv1a_str("<absent>", h);
        }
    }
    return h;
}

static int cm_db_write(void) {
    if (mkdir(CM_BUILD_DIR, 0777) != 0 && errno != EEXIST) {
        fprintf(stderr, "build: cannot create %s: %s\n", CM_BUILD_DIR, strerror(errno));
        return 1;
    }
    size_t idx[CM_GRAPH_N];
    for (size_t i = 0; i < CM_GRAPH_N; i++) idx[i] = i;
    cm_stable_sort_idx(idx, CM_GRAPH_N);

    FILE *f = fopen(CM_HASH_DB, "wb");
    if (!f) {
        fprintf(stderr, "build: cannot write %s: %s\n", CM_HASH_DB, strerror(errno));
        return 1;
    }
    fprintf(f, "# cm build hash db v1 (sorted by node name)\n");
    for (size_t k = 0; k < CM_GRAPH_N; k++) {
        const cm_step *s = &cm_graph[idx[k]];
        if (s->flags & CM_STEP_PHONY) continue;
        cm_node_hashes h = {
            .argv_hash   = cm_hash_argv(s->argv),
            .inputs_hash = cm_inputs_hash(s),
        };
        fprintf(f, "%s\t%016llx\t%016llx\n", s->name,
                (unsigned long long)h.argv_hash,
                (unsigned long long)h.inputs_hash);
    }
    fclose(f);
    return 0;
}

// ---------------------------------------------------------------------------
// Hash DB read-back (docs/11 §2.4). Loads the prior per-node (argv,inputs)
// hashes so the up-to-date decision can compare against the last successful
// build. Unknown/missing records read as "no prior record" -> node is stale.
// The on-disk format is the v1 text written by cm_db_write: one record per
// non-phony node, "name<TAB>argvhex<TAB>inputshex", '#' comment lines ignored.
// ---------------------------------------------------------------------------
// Forward decl: the fork/exec helper is defined with the self-rebuild logic.
static int cm_run_argv(const char *const *argv);

typedef struct {
    char            name[128];
    cm_node_hashes  h;
    bool            present;
} cm_db_rec;

typedef struct {
    cm_db_rec recs[CM_GRAPH_N];
    size_t    n;
} cm_db;

static void cm_db_load(cm_db *db) {
    db->n = 0;
    FILE *f = fopen(CM_HASH_DB, "rb");
    if (!f) return;  // no prior db -> everything stale
    char line[512];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        if (db->n >= CM_GRAPH_N) break;
        char *t1 = strchr(line, '\t');
        if (!t1) continue;
        *t1 = '\0';
        char *t2 = strchr(t1 + 1, '\t');
        if (!t2) continue;
        *t2 = '\0';
        unsigned long long ah = 0, ih = 0;
        ah = strtoull(t1 + 1, nullptr, 16);
        ih = strtoull(t2 + 1, nullptr, 16);
        cm_db_rec *r = &db->recs[db->n++];
        snprintf(r->name, sizeof r->name, "%s", line);
        r->h.argv_hash = (uint64_t)ah;
        r->h.inputs_hash = (uint64_t)ih;
        r->present = true;
    }
    fclose(f);
}

static const cm_db_rec *cm_db_find(const cm_db *db, const char *name) {
    for (size_t i = 0; i < db->n; i++) {
        if (strcmp(db->recs[i].name, name) == 0) return &db->recs[i];
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Up-to-date decision (docs/11 §2.4: content hash, not mtimes). A node is fresh
// iff: it is not flagged ALWAYS, every declared output file exists, and the
// freshly computed (argv_hash, inputs_hash) match the prior DB record. Any
// produced input is a real file by the time we evaluate this node (the
// scheduler runs producers first), so cm_inputs_hash already folds object
// content in — an upstream recompile changes our inputs_hash and forces us.
// ---------------------------------------------------------------------------
static bool cm_node_fresh(const cm_step *s, const cm_db *db) {
    if (s->flags & (CM_STEP_PHONY | CM_STEP_ALWAYS)) return false;
    for (size_t i = 0; s->outputs && s->outputs[i]; i++) {
        if (!cm_file_exists(s->outputs[i])) return false;
    }
    const cm_db_rec *r = cm_db_find(db, s->name);
    if (!r) return false;
    if (r->h.argv_hash != cm_hash_argv(s->argv)) return false;
    if (r->h.inputs_hash != cm_inputs_hash(s)) return false;
    return true;
}

// ---------------------------------------------------------------------------
// Scheduler (docs/11 §2.5). Resolve the requested target to a node, then
// recursively schedule the producers of all its inputs before it. Visitation
// is deterministic: inputs are followed in declared order, and a node runs
// exactly once (tracked by a visited set). Cycles are reported, not looped.
// ---------------------------------------------------------------------------
typedef struct {
    bool visited[CM_GRAPH_N];   // fully processed
    bool on_stack[CM_GRAPH_N];  // in the current DFS path (cycle detection)
    int  rc;                    // first nonzero exit code seen
    const cm_db *db;
} cm_sched;

static long cm_node_index(const char *name) {
    for (size_t i = 0; i < CM_GRAPH_N; i++) {
        if (strcmp(cm_graph[i].name, name) == 0) return (long)i;
    }
    return -1;
}

// Run one node's command (skipping phony). Returns the child exit code.
static int cm_run_node(const cm_step *s) {
    if (s->flags & CM_STEP_PHONY) return 0;
    // Ensure the output directory exists (all outputs live under out/).
    if (mkdir(CM_BUILD_DIR, 0777) != 0 && errno != EEXIST) {
        fprintf(stderr, "build: cannot create %s: %s\n", CM_BUILD_DIR, strerror(errno));
        return 1;
    }
    fprintf(stderr, "  [run] %s\n", s->name);
    int rc = cm_run_argv(s->argv);
    if (rc != 0) {
        fprintf(stderr, "build: node '%s' failed (exit %d)\n", s->name, rc);
    }
    return rc;
}

// Depth-first schedule + execute. Returns 0 on success.
static int cm_visit(size_t i, cm_sched *sc) {
    if (sc->visited[i]) return 0;
    if (sc->on_stack[i]) {
        fprintf(stderr, "build: dependency cycle through '%s'\n", cm_graph[i].name);
        return 2;
    }
    sc->on_stack[i] = true;

    const cm_step *s = &cm_graph[i];
    // First, build every input that is itself produced by another node.
    for (size_t k = 0; s->inputs && s->inputs[k]; k++) {
        long p = cm_producer_of(s->inputs[k]);
        if (p < 0) continue;  // plain source file, not a produced artifact
        int rc = cm_visit((size_t)p, sc);
        if (rc != 0) { sc->on_stack[i] = false; return rc; }
    }

    sc->on_stack[i] = false;
    sc->visited[i] = true;

    if (cm_node_fresh(s, sc->db)) {
        if (!(s->flags & CM_STEP_PHONY)) {
            fprintf(stderr, "  [ok]  %s (up to date)\n", s->name);
        }
        return 0;
    }
    return cm_run_node(s);
}

// Build `target` (or "all" when null). Runs the graph, then refreshes the DB so
// the next invocation sees the post-build file state.
static int cm_build(const char *target) {
    if (!target) target = "all";
    long ti = cm_node_index(target);
    if (ti < 0) {
        fprintf(stderr, "build: unknown target '%s' (see './build --graph')\n", target);
        return 2;
    }

    cm_db db;
    cm_db_load(&db);

    cm_sched sc = { .db = &db };
    int rc = cm_visit((size_t)ti, &sc);

    // Persist the post-build hashes regardless of partial failure: nodes that
    // did run leave fresh outputs whose content we want recorded; on failure the
    // failed node's outputs are stale/absent so its inputs_hash check still trips
    // next time. cm_db_write recomputes from current on-disk state.
    int dbrc = cm_db_write();
    if (rc == 0 && dbrc != 0) rc = dbrc;
    return rc;
}

// ---------------------------------------------------------------------------
// B7: "rebuild myself" trick (docs/11 §2.2). If build.c is newer than ./build
// and we have not already re-exec'd this invocation, recompile and re-exec once.
// ---------------------------------------------------------------------------
static int cm_run_argv(const char *const *argv) {
    pid_t pid = fork();
    if (pid < 0) { perror("build: fork"); return -1; }
    if (pid == 0) {
        execvp(argv[0], (char *const *)argv);
        perror("build: execvp");
        _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) { perror("build: waitpid"); return -1; }
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    return -1;
}

static void cm_self_rebuild(char **argv) {
    if (getenv(CM_BUILD_REEXEC_ENV)) return;            // bounded to one re-exec
    long src = cm_mtime(CM_SELF_SRC);
    long bin = cm_mtime("build");
    if (src == 0 || bin == 0 || src <= bin) return;     // up to date / no info

    fprintf(stderr, "build: %s newer than binary; rebuilding self\n", CM_SELF_SRC);
    const char *const cc[] = {
        CM_CC, CM_CSTD, CM_CWARN_0, CM_CWARN_1, CM_CWARN_2,
        CM_SELF_SRC, "-o", CM_SELF_TMP, nullptr,
    };
    if (cm_run_argv(cc) != 0) {
        fprintf(stderr, "build: self-rebuild failed; continuing with current binary\n");
        return;
    }
    if (rename(CM_SELF_TMP, "build") != 0) {
        perror("build: rename build.new -> build");
        return;
    }
    setenv(CM_BUILD_REEXEC_ENV, "1", 1);
    execv(CM_SELF_BIN, argv);
    perror("build: execv self");                        // fall through if it fails
}

// ---------------------------------------------------------------------------
// CLI.
// ---------------------------------------------------------------------------
static void cm_usage(FILE *out) {
    fputs(
        "cm build tool (docs/11 §2)\n"
        "usage: ./build [target] [flags]\n"
        "\n"
        "targets (phony nodes in the graph):\n"
        "  all            every component + libs (default)\n"
        "  test           build the test harness\n"
        "  <node-name>    any node listed by --graph\n"
        "\n"
        "flags:\n"
        "  --graph        print the dependency graph (stable order) and exit\n"
        "  --dry-run      validate + plan; do not run commands\n"
        "  --help, -h     show this help and exit\n"
        "\n"
        "notes:\n"
        "  * single TU; rebuild with: " CM_CC " " CM_CSTD " " CM_CWARN_0 " "
        CM_CWARN_1 " " CM_CWARN_2 " build.c -o build\n"
        "  * self-rebuilds when build.c is newer than ./build (bounded, "
        CM_BUILD_REEXEC_ENV ")\n"
        "  * content-hash incremental; db at " CM_HASH_DB "\n",
        out);
}

// Report the planned set, flagging sources that do not exist yet (phase-1
// scaffold tolerance, docs/11 §2.6 "graph lie" defended once sources land).
static int cm_dry_run(void) {
    size_t idx[CM_GRAPH_N];
    for (size_t i = 0; i < CM_GRAPH_N; i++) idx[i] = i;
    cm_stable_sort_idx(idx, CM_GRAPH_N);

    size_t pending = 0, ready = 0;
    for (size_t k = 0; k < CM_GRAPH_N; k++) {
        const cm_step *s = &cm_graph[idx[k]];
        if (s->flags & CM_STEP_PHONY) continue;
        bool sources_ready = true;
        for (size_t i = 0; s->inputs && s->inputs[i]; i++) {
            // an input that is itself a declared output is produced, not a source
            if (cm_producer_of(s->inputs[i]) >= 0) continue;
            if (!cm_file_exists(s->inputs[i])) {
                sources_ready = false;
                printf("  %-22s (source pending: %s)\n", s->name, s->inputs[i]);
            }
        }
        if (sources_ready) { printf("  %-22s ready\n", s->name); ready++; }
        else pending++;
    }
    printf("plan: %zu ready, %zu pending sources (phase 2 will create them)\n",
           ready, pending);
    return 0;
}

int main(int argc, char **argv) {
    cm_self_rebuild(argv);

    bool want_graph = false, want_help = false, want_dry = false;
    const char *target = nullptr;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if      (strcmp(a, "--graph")   == 0) want_graph = true;
        else if (strcmp(a, "--help")    == 0 || strcmp(a, "-h") == 0) want_help = true;
        else if (strcmp(a, "--dry-run") == 0) want_dry = true;
        else if (a[0] == '-') {
            fprintf(stderr, "build: unknown flag '%s'\n", a);
            cm_usage(stderr);
            return 2;
        } else {
            target = a;
        }
    }

    if (want_help) { cm_usage(stdout); return 0; }

    if (cm_graph_validate() != 0) return 2;

    if (want_graph) { cm_emit_graph(stdout); return 0; }

    if (want_dry) return cm_dry_run();

    // Phase 3: execute. Schedule producers before consumers, skip up-to-date
    // nodes via the content-hash DB, run the rest, then refresh the DB.
    return cm_build(target);
}
