// crt_aarch64.s — cmlibc startup + raw syscall trampoline for static aarch64 Linux.
//
//   _start         : kernel entry; reads argc/argv/envp from initial stack and
//                    calls __cmlibc_start_main(argc, argv, envp).
//   __cm_syscall6  : long __cm_syscall6(long n, a1..a6) via svc #0.
//
// UAL / gas syntax (clang -target aarch64-linux-gnu, cmas-compatible).
	.text

	.globl _start
	.type _start, %function
_start:
	mov	x29, #0
	mov	x30, #0
	ldr	x0, [sp]               // argc = [sp]
	add	x1, sp, #8             // argv = sp+8
	add	x2, x1, x0, lsl #3     // envp = argv + argc*8 ...
	add	x2, x2, #8             //        ... + 8 (skip NULL terminator)
	and	sp, sp, #-16           // align
	bl	__cmlibc_start_main    // (argc, argv, envp) -> w0 = exit code
	mov	x8, #94                // SYS_exit_group
	svc	#0
	brk	#0
	.size _start, .-_start

// long __cm_syscall6(long n, long a1..a6)
// AAPCS args: x0=n x1=a1 x2=a2 x3=a3 x4=a4 x5=a5 x6=a6
// Linux aarch64 syscall: x8=n x0=a1 .. x5=a6, result in x0.
	.globl __cm_syscall6
	.type __cm_syscall6, %function
__cm_syscall6:
	mov	x8, x0                 // n
	mov	x0, x1                 // a1
	mov	x1, x2                 // a2
	mov	x2, x3                 // a3
	mov	x3, x4                 // a4
	mov	x4, x5                 // a5
	mov	x5, x6                 // a6
	svc	#0
	ret
	.size __cm_syscall6, .-__cm_syscall6

	.section .note.GNU-stack,"",%progbits
