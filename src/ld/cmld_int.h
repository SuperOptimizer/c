// cmld_int.h — internal shared structures between the cmld static link core
// (cmld_link.c) and the dynamic-output emitter (cmld_dynamic.c). M8a.
#ifndef CM_LD_CMLD_INT_H
#define CM_LD_CMLD_INT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cm_arena.h"
#include "cm_object.h"
#include "cm_reloc.h"
#include "cm_vector.h"

// An input object that survived loading, with a base for each of its sections
// assigned during layout (vaddr of section data in the final image).
typedef struct {
    cm_obj     *obj;
    const char *path;
    uint64_t   *sec_vaddr;   // [obj->nsec] final vaddr of each section, or 0
    bool       *sec_placed;  // [obj->nsec] section was placed into a segment
    bool        is_shared;   // input is a .so symbol provider (no sections pulled)
    const char *soname;      // for is_shared: DT_NEEDED name
} ld_input;

// Resolved global symbol: which input/symbol defines it.
typedef struct {
    const char *name;
    size_t      input;
    size_t      sym;
    cm_bind     bind;
    bool        is_common;
    uint64_t    common_size;
    uint64_t    common_align;
    uint64_t    common_addr;
    bool        defined;
    bool        from_shared;  // resolved to a symbol defined in a .so input
} ld_gsym;

// A GOT slot.
typedef struct {
    size_t   input;
    size_t   sym;
    uint64_t value;
    uint64_t vaddr;
    bool     is_dynamic;  // imported from a .so → GLOB_DAT, not a baked address
} ld_got_slot;

typedef struct {
    cm_arena *arena;
    cm_arch   arch;
    cm_vec    inputs;
    cm_vec    gsyms;
    cm_vec    undef;
    cm_vec    got;
    uint64_t  got_base;
    uint64_t  tls_size;
    uint64_t  tls_align;
    uint64_t  tls_vaddr;
    uint64_t  tls_filesz;
    uint64_t  dynamic_va;   // vaddr of .dynamic (resolves the _DYNAMIC symbol)
} ld_ctx;

typedef enum { LD_CLASS_TEXT = 0, LD_CLASS_RODATA, LD_CLASS_DATA,
               LD_CLASS_BSS, LD_CLASS_TLS, LD_CLASS_NONALLOC } ld_class;

typedef struct {
    size_t   input;
    size_t   sec;
    ld_class cls;
    uint64_t vaddr;
    uint64_t size;
    uint32_t align;
} placed_sec;

// Shared with cmld_link.c (defined there).
ld_gsym  *cm_ld_gsym_find(ld_ctx *c, const char *name);
ld_class  cm_ld_section_class(const cm_section *s);
size_t    cm_ld_got_intern(ld_ctx *c, size_t input, size_t sym);
size_t    cm_ld_got_find(ld_ctx *c, size_t input, size_t sym);
bool      cm_ld_resolve_symbol_value(ld_ctx *c, ld_input *inputs,
                                     size_t self_input, const cm_symbol *sy,
                                     uint64_t *out_val);
void      cm_ld_err(const char *fmt, const char *a);
void      cm_ld_put_bytes_le(uint8_t *p, uint64_t v, uint8_t width);
cm_status cm_ld_apply_reloc_dyn(ld_ctx *c, ld_input *inputs, size_t input_idx,
                                size_t sec_idx, uint8_t *secbuf,
                                const cm_reloc *r);

// The dynamic-output emitter (cmld_dynamic.c). Called from cm_ld_link after
// symbol resolution + shared-input ingestion. Performs its own layout, builds
// .dynsym/.dynstr/.gnu.hash/.rela.dyn/.rela.plt/.plt/.got/.dynamic/PT_*, applies
// static + dynamic relocs, and writes the ET_DYN image.
struct cm_ld_options;
cm_status cm_ld_emit_dynamic(ld_ctx *c, const struct cm_ld_options *opts,
                             const char *entry);

// Parse a shared object (.so) ELF buffer: build a synthetic cm_obj whose syms[]
// are the .so's exported (defined, global/weak, default-visibility) dynamic
// symbols, all marked as imports (section = CM_SHN_UNDEF is wrong — they ARE
// defined elsewhere; we mark via the gsym `from_shared` flag in the caller). The
// soname (DT_SONAME or the filename basename) is returned in *out_soname.
cm_status cm_ld_read_shared(const uint8_t *buf, size_t len, const char *path,
                            cm_arena *arena, cm_obj **out_obj,
                            const char **out_soname);

#endif // CM_LD_CMLD_INT_H
