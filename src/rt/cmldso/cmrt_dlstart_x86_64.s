# cmrt_dlstart_x86_64.s — cmld.so entry + bootstrap (docs/09 §8).
#
# The kernel maps the dynamic exe and us (its PT_INTERP), then jumps here with
# the process-startup stack (argc/argv/envp/auxv) intact in %rsp, and our own
# load base in the AT_BASE auxv entry.
#
# We MUST self-relocate before calling any C that touches a global. We do the
# minimum in asm: find our load base (AT_BASE) and runtime &_DYNAMIC (RIP-
# relative), then call cm_dl_self_relocate(base, &_DYNAMIC) — a C routine that
# uses ONLY its arguments (no globals) to apply our R_X86_64_RELATIVE relocs.
# After that, globals are valid and we call cm_dl_start(initial_sp).
#
# AT&T syntax (cmas-compatible). No libc.

	.text
	.globl _start
	.type _start, @function
_start:
	movq	%rsp, %r15                    # save initial stack pointer

	# ---- find AT_BASE (our load bias) ------------------------------------
	movq	(%r15), %rax                  # argc
	leaq	16(%r15,%rax,8), %rcx         # rcx = envp = &argv[0] + (argc+1)*8
	                                      #   (&argv0 = r15+8; +argc*8 +8 NULL)
.Lskip_env:
	movq	(%rcx), %rax
	addq	$8, %rcx
	testq	%rax, %rax
	jnz	.Lskip_env                    # rcx -> auxv
	xorq	%r14, %r14                    # r14 = base
.Lauxv:
	movq	(%rcx), %rax                  # a_type
	testq	%rax, %rax
	jz	.Lauxv_done
	cmpq	$7, %rax                      # AT_BASE
	jne	.Lauxv_next
	movq	8(%rcx), %r14
.Lauxv_next:
	addq	$16, %rcx
	jmp	.Lauxv
.Lauxv_done:

	# ---- self-relocate ---------------------------------------------------
	movq	%r14, %rdi                    # arg0 = load base
	leaq	_DYNAMIC(%rip), %rsi          # arg1 = runtime &_DYNAMIC
	andq	$-16, %rsp
	call	cm_dl_self_relocate

	# ---- main loader entry ----------------------------------------------
	movq	%r15, %rdi                    # arg0 = initial stack pointer
	andq	$-16, %rsp
	call	cm_dl_start                   # -> rax = program entry

	# ---- transfer control to the program entry -------------------------
	movq	%r15, %rsp                    # restore process-startup stack
	xorq	%rdx, %rdx                    # rtld_fini = NULL
	jmp	*%rax

	.size _start, .-_start

# ---------------------------------------------------------------------------
# long __cm_dl_syscall6(long n, a1,a2,a3,a4,a5,a6) — SysV->Linux shuffle.
# ---------------------------------------------------------------------------
	.globl __cm_dl_syscall6
	.type __cm_dl_syscall6, @function
__cm_dl_syscall6:
	movq	%rdi, %rax
	movq	%rsi, %rdi
	movq	%rdx, %rsi
	movq	%rcx, %rdx
	movq	%r8,  %r10
	movq	%r9,  %r8
	movq	8(%rsp), %r9
	syscall
	ret
	.size __cm_dl_syscall6, .-__cm_dl_syscall6

# ---------------------------------------------------------------------------
# void cm_dl_set_fs(uint64_t tp) — arch_prctl(ARCH_SET_FS=0x1002, tp).
# ---------------------------------------------------------------------------
	.globl cm_dl_set_fs
	.type cm_dl_set_fs, @function
cm_dl_set_fs:
	movq	%rdi, %rsi
	movl	$0x1002, %edi                 # ARCH_SET_FS
	movl	$158, %eax                    # SYS_arch_prctl
	syscall
	ret
	.size cm_dl_set_fs, .-cm_dl_set_fs

# ---------------------------------------------------------------------------
# uint64_t cm_dl_get_dtv(void) — read the DTV pointer from TP+8 (%fs:8).
# ---------------------------------------------------------------------------
	.globl cm_dl_get_dtv
	.type cm_dl_get_dtv, @function
cm_dl_get_dtv:
	movq	%fs:8, %rax
	ret
	.size cm_dl_get_dtv, .-cm_dl_get_dtv

	.section .note.GNU-stack,"",@progbits
