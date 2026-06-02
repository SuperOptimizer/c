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

	.section .note.GNU-stack,"",@progbits
