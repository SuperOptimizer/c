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
	mov	x9, sp                 // align sp to 16 (GNU-as/clang-IAS portable:
	and	x9, x9, #-16           //   `and sp, sp, #imm` is rejected by GNU as,
	mov	sp, x9                 //   SP is not a valid AND dest there)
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

// ---------------------------------------------------------------------------
// setjmp / longjmp (ISO C <setjmp.h>) — REAL save/restore, musl-compatible
// jmp_buf layout (aarch64): unsigned long __jb[22] =
//   [0..9]   = x19..x28
//   [10]     = x29 (fp)
//   [11]     = x30 (lr / return addr)
//   [12]     = sp
//   [13..20] = d8..d15  (callee-saved FP, low 64 bits)
//   [21]     = reserved
	.globl setjmp
	.type setjmp, %function
	.globl __setjmp
	.globl _setjmp
__setjmp:
_setjmp:
setjmp:
	stp	x19, x20, [x0, #0]
	stp	x21, x22, [x0, #16]
	stp	x23, x24, [x0, #32]
	stp	x25, x26, [x0, #48]
	stp	x27, x28, [x0, #64]
	stp	x29, x30, [x0, #80]
	mov	x2, sp
	str	x2, [x0, #96]
	stp	d8,  d9,  [x0, #104]
	stp	d10, d11, [x0, #120]
	stp	d12, d13, [x0, #136]
	stp	d14, d15, [x0, #152]
	mov	x0, #0
	ret
	.size setjmp, .-setjmp

	.globl longjmp
	.type longjmp, %function
	.globl _longjmp
_longjmp:
longjmp:
	ldp	x19, x20, [x0, #0]
	ldp	x21, x22, [x0, #16]
	ldp	x23, x24, [x0, #32]
	ldp	x25, x26, [x0, #48]
	ldp	x27, x28, [x0, #64]
	ldp	x29, x30, [x0, #80]
	ldr	x2, [x0, #96]
	mov	sp, x2
	ldp	d8,  d9,  [x0, #104]
	ldp	d10, d11, [x0, #120]
	ldp	d12, d13, [x0, #136]
	ldp	d14, d15, [x0, #152]
	cmp	w1, #0
	csinc	w0, w1, wzr, ne        // w0 = (val!=0) ? val : 1
	ret                            // return to saved x30
	.size longjmp, .-longjmp

// int sigsetjmp(sigjmp_buf env, int savemask);  x0=env x1=savemask
// trailer: flag@176, saved sigset@184
	.globl sigsetjmp
	.type sigsetjmp, %function
	.globl __sigsetjmp
__sigsetjmp:
sigsetjmp:
	stp	x19, x20, [x0, #0]
	stp	x21, x22, [x0, #16]
	stp	x23, x24, [x0, #32]
	stp	x25, x26, [x0, #48]
	stp	x27, x28, [x0, #64]
	stp	x29, x30, [x0, #80]
	mov	x2, sp
	str	x2, [x0, #96]
	stp	d8,  d9,  [x0, #104]
	stp	d10, d11, [x0, #120]
	stp	d12, d13, [x0, #136]
	stp	d14, d15, [x0, #152]
	str	x1, [x0, #176]         // savemask flag
	cbz	x1, 2f
	stp	x29, x30, [sp, #-16]!  // preserve fp/lr across call
	str	x0, [sp, #-16]!
	add	x1, x0, #184          // &env->__ss
	mov	x0, #0
	bl	__cm_sigjmp_save
	ldr	x0, [sp], #16
	ldp	x29, x30, [sp], #16
2:
	mov	x0, #0
	ret
	.size sigsetjmp, .-sigsetjmp

// ---------------------------------------------------------------------------
// __cm_clone — thread creation trampoline (aarch64).
//   int __cm_clone(int(*fn)(void*), void *stack_top, int flags, void *arg,
//                  void *ptid, void *tls, void *ctid)
// AAPCS:  x0=fn x1=stack x2=flags x3=arg x4=ptid x5=tls x6=ctid
// Linux clone(flags, stack, ptid, tls, ctid): x8=220
//   x0=flags x1=stack x2=ptid x3=tls x4=ctid
	.globl __cm_clone
	.type __cm_clone, %function
__cm_clone:
	// Align child stack and stash fn/arg at the top so the child can load them.
	and	x1, x1, #-16
	sub	x1, x1, #16
	str	x0, [x1, #0]           // fn
	str	x3, [x1, #8]           // arg
	// Marshal clone args.
	mov	x0, x2                 // flags
	// x1 already = stack
	mov	x2, x4                 // ptid
	mov	x3, x5                 // tls
	mov	x4, x6                 // ctid
	mov	x8, #220               // SYS_clone
	svc	#0
	cbz	x0, 1f                 // child: x0 == 0
	ret                            // parent: x0 = child tid (or -errno)
1:
	mov	x29, #0
	ldr	x1, [sp, #0]           // fn
	ldr	x0, [sp, #8]           // arg
	blr	x1                     // fn(arg) -> w0
	mov	x8, #93                // SYS_exit (this thread)
	svc	#0
	brk	#0
	.size __cm_clone, .-__cm_clone

// void __cm_bt_capture(bt_regs *out) — snapshot pc/sp/fp of the CALLER.
// out: {u64 pc; u64 sp; u64 fp}, x0=out.  pc = x30 (our return addr = caller's
// call site); sp = caller's sp (== our sp, leaf, no frame); fp = x29 (caller fp).
	.globl __cm_bt_capture
	.type __cm_bt_capture, %function
__cm_bt_capture:
	str	x30, [x0, #0]          // out->pc = return address
	mov	x1, sp
	str	x1,  [x0, #8]          // out->sp
	str	x29, [x0, #16]         // out->fp = caller's frame pointer
	ret
	.size __cm_bt_capture, .-__cm_bt_capture

	.section .note.GNU-stack,"",%progbits
