// cm_target.c — x86-64 SysV and arm64 AAPCS target descriptors (docs/07 §7).
//
// Co-equal: neither target is the default. The CC lowering in isel consumes only
// cm_target_desc; the divergent and fiddly ABI rules (SysV eightbyte vs AAPCS
// HFA/HVA) are isolated to classify_* per target.
#include "cm_target.h"

#include <string.h>

#include "cm_ir.h"

// ===========================================================================
// x86-64 SysV
// ===========================================================================
// Physreg ids: GP 0..15 = rax,rcx,rdx,rbx,rsp,rbp,rsi,rdi,r8..r15 ; XMM 16..31.
enum {
    X64_RAX=0, X64_RCX, X64_RDX, X64_RBX, X64_RSP, X64_RBP, X64_RSI, X64_RDI,
    X64_R8, X64_R9, X64_R10, X64_R11, X64_R12, X64_R13, X64_R14, X64_R15,
    X64_XMM0=16,
};

static const char *const X64_NAMES[] = {
    "rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi",
    "r8","r9","r10","r11","r12","r13","r14","r15",
    "xmm0","xmm1","xmm2","xmm3","xmm4","xmm5","xmm6","xmm7",
    "xmm8","xmm9","xmm10","xmm11","xmm12","xmm13","xmm14","xmm15",
};
static const uint8_t X64_INT_ARGS[] = { X64_RDI, X64_RSI, X64_RDX, X64_RCX, X64_R8, X64_R9 };
static const uint8_t X64_SSE_ARGS[] = { 16,17,18,19,20,21,22,23 };  // xmm0..7
static const uint8_t X64_INT_RET[]  = { X64_RAX, X64_RDX };
static const uint8_t X64_GR64[]      = { X64_RAX,X64_RCX,X64_RDX,X64_RBX,X64_RSI,X64_RDI,
                                         X64_R8,X64_R9,X64_R10,X64_R11,X64_R12,X64_R13,X64_R14,X64_R15 };
static const uint8_t X64_XMM[]       = { 16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31 };

static const cm_reg_class X64_CLASSES[] = {
    { .name = "GR64", .members = X64_GR64, .n_members = sizeof X64_GR64, .width_bits = 64 },
    { .name = "XMM",  .members = X64_XMM,  .n_members = sizeof X64_XMM,  .width_bits = 128 },
};
static const cm_reginfo X64_REGS = {
    .classes = X64_CLASSES, .n_classes = 2,
    .reg_names = X64_NAMES, .n_regs = sizeof X64_NAMES / sizeof X64_NAMES[0],
    .sp_reg = X64_RSP, .fp_reg = X64_RBP, .lr_reg = 0xFF,
};

// ===========================================================================
// arm64 AAPCS
// ===========================================================================
// Physreg ids: GP 0..31 = x0..x30, sp(31) ; FP/SIMD 32..63 = v0..v31.
enum { A64_X0=0, A64_X8=8, A64_X19=19, A64_X29=29, A64_X30=30, A64_SP=31, A64_V0=32 };

static const char *const A64_NAMES[] = {
    "x0","x1","x2","x3","x4","x5","x6","x7","x8","x9","x10","x11","x12","x13","x14","x15",
    "x16","x17","x18","x19","x20","x21","x22","x23","x24","x25","x26","x27","x28","x29","x30","sp",
    "v0","v1","v2","v3","v4","v5","v6","v7","v8","v9","v10","v11","v12","v13","v14","v15",
    "v16","v17","v18","v19","v20","v21","v22","v23","v24","v25","v26","v27","v28","v29","v30","v31",
};
static const uint8_t A64_INT_ARGS[] = { 0,1,2,3,4,5,6,7 };          // x0..x7
static const uint8_t A64_FP_ARGS[]  = { A64_V0,33,34,35,36,37,38,39 };// v0..v7
static const uint8_t A64_INT_RET[]  = { 0, 1 };                      // x0:x1
static const uint8_t A64_GPR64[]    = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,
                                        19,20,21,22,23,24,25,26,27,28,29,30 };
static const uint8_t A64_FPR[]      = { 32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,
                                        48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63 };
static const cm_reg_class A64_CLASSES[] = {
    { .name = "GPR64", .members = A64_GPR64, .n_members = sizeof A64_GPR64, .width_bits = 64 },
    { .name = "FPR",   .members = A64_FPR,   .n_members = sizeof A64_FPR,   .width_bits = 128 },
};
static const cm_reginfo A64_REGS = {
    .classes = A64_CLASSES, .n_classes = 2,
    .reg_names = A64_NAMES, .n_regs = sizeof A64_NAMES / sizeof A64_NAMES[0],
    .sp_reg = A64_SP, .fp_reg = A64_X29, .lr_reg = A64_X30,
};

// ---------------------------------------------------------------------------
// shared scalar classification
// ---------------------------------------------------------------------------
static cm_arg_loc scalar_loc(const cm_type *ty) {
    if (ty->kind == CM_TY_FLOAT) return CM_ARG_SSE;
    return CM_ARG_INTEGER;   // int / ptr
}

static uint64_t type_size_bytes(const cm_target_desc *t, const cm_type *ty);

static uint64_t type_size_bytes(const cm_target_desc *t, const cm_type *ty) {
    switch (ty->kind) {
        case CM_TY_VOID:  return 0;
        case CM_TY_INT:   return (ty->u.i.bits + 7u) / 8u;
        case CM_TY_PTR:   return t->dm.size_ptr;
        case CM_TY_FLOAT:
            switch (ty->u.f.fp) {
                case CM_FP_F16: case CM_FP_BF16: return 2;
                case CM_FP_F32: return 4; case CM_FP_F64: return 8;
                case CM_FP_F80: return 16; case CM_FP_F128: return 16;
            }
            return 0;
        case CM_TY_ARRAY: return ty->u.arr.n * type_size_bytes(t, ty->u.arr.elt);
        case CM_TY_VECTOR:return ty->u.vec.n * type_size_bytes(t, ty->u.vec.elt);
        case CM_TY_STRUCT: {
            uint64_t sz = 0;
            for (uint32_t i = 0; i < ty->u.st.nfields; i++)
                sz += type_size_bytes(t, ty->u.st.fields[i]);
            return sz;   // unpadded approximation; record-layout owns exact offsets
        }
        case CM_TY_FUNC:  return t->dm.size_ptr;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// x86-64 SysV classification (docs/07 §7.2, §7.4): eightbyte INTEGER/SSE/MEMORY,
// up to 16 bytes in registers; larger aggregates -> indirect (sret/byval).
// ---------------------------------------------------------------------------
static void x64_classify_arg(const cm_target_desc *t, const cm_type *ty, cm_arg_class *out) {
    *out = (cm_arg_class){ 0 };
    if (ty->kind != CM_TY_STRUCT && ty->kind != CM_TY_ARRAY) {
        out->n_parts = 1; out->loc[0] = scalar_loc(ty); return;
    }
    uint64_t sz = type_size_bytes(t, ty);
    if (sz > 16) { out->by_ref = true; out->n_parts = 1; out->loc[0] = CM_ARG_MEMORY; return; }
    uint8_t n = (uint8_t)((sz + 7) / 8); if (n == 0) n = 1;
    out->n_parts = n;
    for (uint8_t i = 0; i < n; i++) out->loc[i] = CM_ARG_INTEGER;  // conservative
}
static void x64_classify_return(const cm_target_desc *t, const cm_type *ret, cm_arg_class *out) {
    *out = (cm_arg_class){ 0 };
    if (ret->kind == CM_TY_VOID) { out->n_parts = 0; return; }
    if (ret->kind != CM_TY_STRUCT && ret->kind != CM_TY_ARRAY) {
        out->n_parts = 1; out->loc[0] = scalar_loc(ret); return;
    }
    if (type_size_bytes(t, ret) > 16) { out->by_ref = true; out->n_parts = 1; out->loc[0] = CM_ARG_INDIRECT; return; }
    x64_classify_arg(t, ret, out);
}
static void x64_classify_aggregate(const cm_target_desc *t, const cm_type *agg, cm_arg_class *out) {
    x64_classify_arg(t, agg, out);
}

// ---------------------------------------------------------------------------
// arm64 AAPCS classification (docs/07 §7.3, §7.4): HFA/HVA (<=4 homogeneous fp)
// in v-regs; other aggregates <=16 bytes in x-regs, else by reference via x8/copy.
// ---------------------------------------------------------------------------
static bool a64_is_hfa(const cm_type *ty, cm_arg_loc *member_loc, uint8_t *count) {
    if (ty->kind != CM_TY_STRUCT) return false;
    if (ty->u.st.nfields == 0 || ty->u.st.nfields > 4) return false;
    const cm_type *first = ty->u.st.fields[0];
    if (first->kind != CM_TY_FLOAT) return false;
    for (uint32_t i = 1; i < ty->u.st.nfields; i++)
        if (ty->u.st.fields[i] != first) return false;
    *member_loc = CM_ARG_SSE;
    *count = (uint8_t)ty->u.st.nfields;
    return true;
}
static void a64_classify_arg(const cm_target_desc *t, const cm_type *ty, cm_arg_class *out) {
    *out = (cm_arg_class){ 0 };
    if (ty->kind != CM_TY_STRUCT && ty->kind != CM_TY_ARRAY) {
        out->n_parts = 1; out->loc[0] = scalar_loc(ty); return;
    }
    cm_arg_loc mloc; uint8_t cnt;
    if (a64_is_hfa(ty, &mloc, &cnt)) {
        out->n_parts = cnt; for (uint8_t i = 0; i < cnt; i++) out->loc[i] = mloc; return;
    }
    uint64_t sz = type_size_bytes(t, ty);
    if (sz > 16) { out->by_ref = true; out->n_parts = 1; out->loc[0] = CM_ARG_INDIRECT; return; }
    uint8_t n = (uint8_t)((sz + 7) / 8); if (n == 0) n = 1;
    out->n_parts = n; for (uint8_t i = 0; i < n; i++) out->loc[i] = CM_ARG_INTEGER;
}
static void a64_classify_return(const cm_target_desc *t, const cm_type *ret, cm_arg_class *out) {
    *out = (cm_arg_class){ 0 };
    if (ret->kind == CM_TY_VOID) { out->n_parts = 0; return; }
    if (ret->kind != CM_TY_STRUCT && ret->kind != CM_TY_ARRAY) {
        out->n_parts = 1; out->loc[0] = scalar_loc(ret); return;
    }
    cm_arg_loc mloc; uint8_t cnt;
    if (a64_is_hfa(ret, &mloc, &cnt)) { out->n_parts = cnt; for (uint8_t i=0;i<cnt;i++) out->loc[i]=mloc; return; }
    if (type_size_bytes(t, ret) > 16) { out->by_ref = true; out->n_parts = 1; out->loc[0] = CM_ARG_INDIRECT; return; }
    a64_classify_arg(t, ret, out);
}
static void a64_classify_aggregate(const cm_target_desc *t, const cm_type *agg, cm_arg_class *out) {
    a64_classify_arg(t, agg, out);
}

static uint8_t stack_align16(const cm_target_desc *t) { (void)t; return 16; }

// ---------------------------------------------------------------------------
// the two co-equal descriptors
// ---------------------------------------------------------------------------
static const cm_target_desc X64_DESC = {
    .arch = CM_ARCH_X86_64, .os = CM_OS_LINUX, .objfmt = CM_OBJ_ELF,
    .dm = { .size_short = 2, .size_int = 4, .size_long = 8, .size_longlong = 8,
            .size_ptr = 8, .align_max = 16, .char_is_signed = true,
            .size_long_double = 16, .wchar_is_signed = true, .size_wchar = 4 },
    .cc = { .int_arg_regs = X64_INT_ARGS, .n_int_arg = sizeof X64_INT_ARGS,
            .sse_arg_regs = X64_SSE_ARGS, .n_sse_arg = sizeof X64_SSE_ARGS,
            .fp_arg_regs = X64_SSE_ARGS, .n_fp_arg = sizeof X64_SSE_ARGS,
            .int_ret_regs = X64_INT_RET, .n_int_ret = sizeof X64_INT_RET,
            .callee_saved = (1ull<<X64_RBX)|(1ull<<X64_RBP)|(1ull<<X64_R12)|
                            (1ull<<X64_R13)|(1ull<<X64_R14)|(1ull<<X64_R15),
            .caller_saved = (1ull<<X64_RAX)|(1ull<<X64_RCX)|(1ull<<X64_RDX)|
                            (1ull<<X64_RSI)|(1ull<<X64_RDI)|(1ull<<X64_R8)|
                            (1ull<<X64_R9)|(1ull<<X64_R10)|(1ull<<X64_R11),
            .stack_args_right_to_left = true, .stack_align = 16,
            .sret_in_reg = true, .sret_reg = X64_RDI },
    .regs = &X64_REGS, .triple = "x86_64-unknown-linux-gnu",
    .classify_aggregate = x64_classify_aggregate,
    .classify_arg = x64_classify_arg,
    .classify_return = x64_classify_return,
    .stack_alignment = stack_align16,
};

static const cm_target_desc A64_DESC = {
    .arch = CM_ARCH_AARCH64, .os = CM_OS_LINUX, .objfmt = CM_OBJ_ELF,
    .dm = { .size_short = 2, .size_int = 4, .size_long = 8, .size_longlong = 8,
            .size_ptr = 8, .align_max = 16, .char_is_signed = true,
            .size_long_double = 16, .wchar_is_signed = true, .size_wchar = 4 },
    .cc = { .int_arg_regs = A64_INT_ARGS, .n_int_arg = sizeof A64_INT_ARGS,
            .sse_arg_regs = A64_FP_ARGS, .n_sse_arg = sizeof A64_FP_ARGS,
            .fp_arg_regs = A64_FP_ARGS, .n_fp_arg = sizeof A64_FP_ARGS,
            .int_ret_regs = A64_INT_RET, .n_int_ret = sizeof A64_INT_RET,
            .callee_saved = 0x1FF80000ull /* x19..x28 */ | (1ull<<A64_X29) | (1ull<<A64_X30),
            .caller_saved = 0x0007FFFFull /* x0..x18 */,
            .stack_args_right_to_left = false, .stack_align = 16,
            .sret_in_reg = true, .sret_reg = A64_X8 },
    .regs = &A64_REGS, .triple = "aarch64-unknown-linux-gnu",
    .classify_aggregate = a64_classify_aggregate,
    .classify_arg = a64_classify_arg,
    .classify_return = a64_classify_return,
    .stack_alignment = stack_align16,
};

const cm_target_desc *cm_target_x86_64_linux(void) { return &X64_DESC; }
const cm_target_desc *cm_target_arm64_linux(void)  { return &A64_DESC; }

const cm_target_desc *cm_target_for_triple(const char *triple) {
    if (!triple) return nullptr;
    if (strncmp(triple, "x86_64", 6) == 0) return &X64_DESC;
    if (strncmp(triple, "aarch64", 7) == 0 || strncmp(triple, "arm64", 5) == 0)
        return &A64_DESC;
    return nullptr;
}
