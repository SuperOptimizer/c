// cm_target.h — the cm_target_desc abstraction (docs/07 §7).
//
// THE seam that keeps the two co-equal backends from forking: both x86-64 SysV
// and arm64 AAPCS backends consume cm_target_desc; neither is "the default".
// Selected by triple. Consistent with src/sema/cm_target_layout (LP64 both).
//
// `cm_arch` is owned by docs/08 (libcm_object) which does not exist yet; we
// provide a guarded local definition that 08 will later own (compatible layout).
#ifndef CM_CODEGEN_CM_TARGET_H
#define CM_CODEGEN_CM_TARGET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct cm_type cm_type;   // CMIR type (src/ir/cm_ir.h)

// docs/08 §2.2 owns cm_arch; guarded stand-in until 08 lands.
#ifndef CM_ARCH_DEFINED
#define CM_ARCH_DEFINED
typedef enum cm_arch : uint8_t {
    CM_ARCH_X86_64 = 0,
    CM_ARCH_AARCH64,
} cm_arch;
#endif

typedef enum cm_os : uint8_t {
    CM_OS_LINUX = 0, CM_OS_MACOS, CM_OS_FREESTANDING,
} cm_os;

typedef enum cm_objfmt : uint8_t {
    CM_OBJ_ELF = 0, CM_OBJ_MACHO, CM_OBJ_COFF, CM_OBJ_CMO,
} cm_objfmt;

// LP64 data model for both Linux targets (docs/07 §7.1).
typedef struct cm_data_model {
    uint8_t size_short, size_int, size_long, size_longlong, size_ptr;
    uint8_t align_max;
    bool    char_is_signed;     // x86-64: yes; aarch64 Linux: per docs/13 signed
    uint8_t size_long_double;   // both 16 (x87-80 stored / binary128)
    bool    wchar_is_signed;
    uint8_t size_wchar;
} cm_data_model;

// Calling-convention descriptor (docs/07 §7.1). Register ids are the target's own
// physreg enum values; the register-file naming is in cm_target.c.
typedef struct cm_cc_desc {
    const uint8_t *int_arg_regs; size_t n_int_arg;   // x86-64: rdi..r9 ; arm64: x0..x7
    const uint8_t *sse_arg_regs; size_t n_sse_arg;   // x86-64: xmm0..7 (== fp on x86)
    const uint8_t *fp_arg_regs;  size_t n_fp_arg;    // arm64: v0..7
    const uint8_t *int_ret_regs; size_t n_int_ret;   // rax(:rdx) | x0(:x1)
    uint64_t       callee_saved;
    uint64_t       caller_saved;
    bool           stack_args_right_to_left;
    uint8_t        stack_align;   // 16 both
    bool           sret_in_reg;   // hidden sret ptr: x86-64 rdi / arm64 x8
    uint8_t        sret_reg;
} cm_cc_desc;

// ABI argument classification result (docs/07 §7.4).
typedef enum cm_arg_loc : uint8_t {
    CM_ARG_INTEGER = 0, CM_ARG_SSE, CM_ARG_MEMORY, CM_ARG_INDIRECT,
} cm_arg_loc;

typedef struct cm_arg_class {
    cm_arg_loc loc[4];     // per eightbyte / per HFA member
    uint8_t    n_parts;
    bool       by_ref;     // caller copies to stack, passes a pointer
} cm_arg_class;

// A register class (docs/07 §4.1). Membership is a bitset over physreg ids.
typedef struct cm_reg_class {
    const char *name;          // "GR64","XMM","GPR64","FPR", ...
    const uint8_t *members; size_t n_members;
    uint8_t     width_bits;    // nominal width
} cm_reg_class;

typedef struct cm_reginfo {
    const cm_reg_class *classes; size_t n_classes;
    const char *const  *reg_names;  size_t n_regs;  // physreg id -> asm name
    uint8_t  sp_reg;   // stack pointer physreg id
    uint8_t  fp_reg;   // frame pointer physreg id
    uint8_t  lr_reg;   // link register (arm64); 0xFF if none (x86-64)
} cm_reginfo;

typedef struct cm_target_desc cm_target_desc;

// ABI hooks both backends implement/consume (docs/07 §7.4). Function-pointer
// table so the otherwise target-independent CC lowering (§3.3) never branches on
// target. The EXACT names below are depended on by lowering + both backends.
struct cm_target_desc {
    cm_arch       arch;
    cm_os         os;
    cm_objfmt     objfmt;
    cm_data_model dm;
    cm_cc_desc    cc;
    const cm_reginfo *regs;
    const char   *triple;          // canonical triple string

    // §7.4 aggregate classification (call ABI; distinct from frontend layout).
    void (*classify_aggregate)(const cm_target_desc *t, const cm_type *agg,
                               cm_arg_class *out);
    // Classify one scalar/aggregate argument for the CC; fills `out`. Scalars
    // resolve to a single INTEGER/SSE part.
    void (*classify_arg)(const cm_target_desc *t, const cm_type *ty,
                         cm_arg_class *out);
    // Classify the function return type (INTEGER/SSE/INDIRECT).
    void (*classify_return)(const cm_target_desc *t, const cm_type *ret,
                            cm_arg_class *out);
    // Stack alignment at a call site (16 both).
    uint8_t (*stack_alignment)(const cm_target_desc *t);
};

// Select a target descriptor by triple. Returns nullptr for an unknown triple.
// Both supported triples are co-equal: "x86_64-...-linux..." and
// "aarch64-...-linux..." / "arm64-...-linux...".
[[nodiscard]] const cm_target_desc *cm_target_for_triple(const char *triple);

// Direct accessors for the two built-in co-equal targets (no default).
[[nodiscard]] const cm_target_desc *cm_target_x86_64_linux(void);
[[nodiscard]] const cm_target_desc *cm_target_arm64_linux(void);

// Compute the in-memory size and alignment of a CMIR type using standard C
// layout (members in order, each at the next offset rounded up to its own
// alignment; the aggregate's size is rounded up to its alignment). This is the
// padded, allocation-correct size used for sizing alloca frame slots and
// struct-copy lengths, distinct from the unpadded eightbyte-classification
// approximation used inside the ABI classifiers. Arrays/vectors recurse on the
// element; scalars/ptr/func use the target data model. Matches the frontend
// record layout for the same shape.
void cm_target_type_size_align(const cm_target_desc *t, const cm_type *ty,
                               uint64_t *out_size, uint32_t *out_align);

#endif // CM_CODEGEN_CM_TARGET_H
