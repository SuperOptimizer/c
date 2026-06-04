# crt_x86_64.s — cmlibc startup + raw syscall trampoline for static x86-64 Linux.
#
# Provides:
#   _start            : kernel entry. Reads argc/argv/envp off the initial stack
#                       (SysV process-startup ABI), calls __cmlibc_start_main,
#                       which sets up environ and calls main(argc, argv).
#   __cm_syscall6     : long __cm_syscall6(long n, a1,a2,a3,a4,a5,a6)
#                       SysV->Linux syscall ABI shuffle. Used by cmlibc.c.
#
# AT&T syntax (clang IAS / cmas-compatible). No libc, no GOT/PLT.
	.text

	.globl _start
	.type _start, @function
_start:
	xorl	%ebp, %ebp              # outermost frame
	movq	(%rsp), %rdi            # argc  = [rsp]
	leaq	8(%rsp), %rsi           # argv  = rsp+8
	leaq	8(%rsi,%rdi,8), %rdx    # envp  = argv + (argc+1)*8
	andq	$-16, %rsp              # 16-byte align before call
	call	__cmlibc_start_main     # (argc, argv, envp) -> exit code in eax
	movl	%eax, %edi              # exit status
	movl	$231, %eax              # SYS_exit_group
	syscall
	hlt
	.size _start, .-_start

# long __cm_syscall6(long n, long a1, long a2, long a3, long a4, long a5, long a6)
# SysV args:  rdi=n rsi=a1 rdx=a2 rcx=a3 r8=a4 r9=a5 [rsp+8]=a6
# Linux wants: rax=n rdi=a1 rsi=a2 rdx=a3 r10=a4 r8=a5 r9=a6
	.globl __cm_syscall6
	.type __cm_syscall6, @function
__cm_syscall6:
	movq	%rdi, %rax              # n
	movq	%rsi, %rdi              # a1
	movq	%rdx, %rsi              # a2
	movq	%rcx, %rdx              # a3
	movq	%r8,  %r10              # a4
	movq	%r9,  %r8               # a5
	movq	8(%rsp), %r9            # a6 (return addr is at [rsp], a6 at [rsp+8])
	syscall
	ret
	.size __cm_syscall6, .-__cm_syscall6

# ---------------------------------------------------------------------------
# setjmp / longjmp  (ISO C <setjmp.h>) — REAL register save/restore.
#
# musl-compatible jmp_buf layout (x86_64): unsigned long __jb[8] =
#   [0]=rbx [1]=rbp [2]=r12 [3]=r13 [4]=r14 [5]=r15 [6]=rsp [7]=rip
# (saved rsp is the caller's stack after the setjmp call returns; rip is the
# return address, so longjmp resumes as if setjmp returned a second time.)
#
# int setjmp(jmp_buf env);          rdi = env
	.globl setjmp
	.type setjmp, @function
	.globl __setjmp
	.globl _setjmp
__setjmp:
_setjmp:
setjmp:
	movq	%rbx,   0(%rdi)
	movq	%rbp,   8(%rdi)
	movq	%r12,  16(%rdi)
	movq	%r13,  24(%rdi)
	movq	%r14,  32(%rdi)
	movq	%r15,  40(%rdi)
	leaq	8(%rsp), %rdx           # rsp as seen by the caller after ret
	movq	%rdx,  48(%rdi)
	movq	(%rsp), %rdx            # return address
	movq	%rdx,  56(%rdi)
	xorl	%eax, %eax              # setjmp returns 0
	ret
	.size setjmp, .-setjmp

# void longjmp(jmp_buf env, int val);   rdi = env, rsi = val
	.globl longjmp
	.type longjmp, @function
	.globl _longjmp
_longjmp:
longjmp:
	movl	%esi, %eax              # return value
	testl	%eax, %eax
	jnz	1f
	incl	%eax                    # longjmp(.,0) must appear as 1
1:
	movq	 0(%rdi), %rbx
	movq	 8(%rdi), %rbp
	movq	16(%rdi), %r12
	movq	24(%rdi), %r13
	movq	32(%rdi), %r14
	movq	40(%rdi), %r15
	movq	48(%rdi), %rsp
	movq	56(%rdi), %rdx          # saved rip
	jmp	*%rdx
	.size longjmp, .-longjmp

# int sigsetjmp(sigjmp_buf env, int savemask);   rdi=env rsi=savemask
# jmp_buf trailer (musl): offset 64 = savemask flag (unsigned long),
#                         offset 72 = saved sigset (128 bytes).
	.globl sigsetjmp
	.type sigsetjmp, @function
	.globl __sigsetjmp
__sigsetjmp:
sigsetjmp:
	# Save callee regs / rsp / rip exactly as setjmp would, in this frame.
	movq	%rbx,   0(%rdi)
	movq	%rbp,   8(%rdi)
	movq	%r12,  16(%rdi)
	movq	%r13,  24(%rdi)
	movq	%r14,  32(%rdi)
	movq	%r15,  40(%rdi)
	leaq	8(%rsp), %rdx
	movq	%rdx,  48(%rdi)
	movq	(%rsp), %rdx
	movq	%rdx,  56(%rdi)
	movq	%rsi,  64(%rdi)         # store savemask flag
	testq	%rsi, %rsi
	jz	2f
	# savemask: capture current blocked set into env+72 via C helper.
	pushq	%rdi
	leaq	72(%rdi), %rsi         # &env->__ss
	xorl	%edi, %edi             # how = SIG_BLOCK (ignored, oldset only)
	call	__cm_sigjmp_save
	popq	%rdi
2:
	xorl	%eax, %eax
	ret
	.size sigsetjmp, .-sigsetjmp

# ---------------------------------------------------------------------------
# __cm_clone — thread creation trampoline (x86_64).
#   int __cm_clone(int(*fn)(void*), void *stack_top, int flags, void *arg,
#                  void *ptid, void *tls, void *ctid)
# SysV args: rdi=fn rsi=stack rdx=flags rcx=arg r8=ptid r9=tls [rsp+8]=ctid
# Linux clone(flags, stack, ptid, ctid, tls): rax=56 rdi=flags rsi=stack
#                                             rdx=ptid r10=ctid r8=tls
	.globl __cm_clone
	.type __cm_clone, @function
__cm_clone:
	# Push fn and arg onto the CHILD stack so the child can retrieve them.
	andq	$-16, %rsi              # align child stack
	subq	$16, %rsi
	movq	%rdi, 0(%rsi)           # [child_sp+0] = fn
	movq	%rcx, 8(%rsi)           # [child_sp+8] = arg
	# Marshal clone args.
	movq	%rdx, %rdi              # flags
	# rsi already = stack
	movq	%r8,  %rdx              # ptid
	movq	8(%rsp), %r10           # ctid  (7th arg, at [rsp+8])
	movq	%r9,  %r8               # tls
	movl	$56, %eax               # SYS_clone
	syscall
	testq	%rax, %rax
	jz	1f                      # child: rax==0
	ret                             # parent: rax = child tid (or -errno)
1:
	# Child: clear frame pointer, pop fn/arg, call fn(arg), then exit.
	xorl	%ebp, %ebp
	popq	%rax                    # fn
	popq	%rdi                    # arg
	call	*%rax                   # fn(arg) -> eax = return code (ignored)
	movl	%eax, %edi              # exit code
	movl	$60, %eax               # SYS_exit (this thread only)
	syscall
	hlt
	.size __cm_clone, .-__cm_clone

# Signal trampoline for SA_RESTORER (x86_64): rt_sigreturn = 15.
	.globl __cm_restore_rt
	.type __cm_restore_rt, @function
__cm_restore_rt:
	movq	$15, %rax
	syscall
	.size __cm_restore_rt, .-__cm_restore_rt

# void __cm_bt_capture(bt_regs *out) — snapshot pc/sp/fp of the CALLER so the
# unwinder can step from the call site. out: {u64 pc; u64 sp; u64 fp}, rdi=out.
# pc  = return address (the instruction after the call to __cm_bt_capture);
# sp  = caller's rsp after our ret; fp  = caller's rbp.
	.globl __cm_bt_capture
	.type __cm_bt_capture, @function
__cm_bt_capture:
	movq	(%rsp), %rax            # return address = caller pc
	movq	%rax, 0(%rdi)           # out->pc
	leaq	8(%rsp), %rax           # caller's rsp (after our ret)
	movq	%rax, 8(%rdi)           # out->sp
	movq	%rbp, 16(%rdi)          # out->fp = caller's rbp
	ret
	.size __cm_bt_capture, .-__cm_bt_capture

	.section .note.GNU-stack,"",@progbits
