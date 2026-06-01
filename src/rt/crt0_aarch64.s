// crt0_aarch64.s — minimal freestanding _start for static aarch64 Linux ELF.
// docs/10: no libc. Call main() and exit_group with its return via svc #0.
// Standard UAL / gas syntax (clang -target aarch64-linux-gnu -c).
	.text
	.globl _start
	.type _start, %function
_start:
	mov	x29, #0            // outermost frame
	mov	x30, #0
	mov	w0, #0             // argc=0 (slice: main(void))
	mov	x1, #0             // argv=NULL
	bl	main
	// w0 = main()'s return; pass as exit_group arg0
	mov	x8, #94            // SYS_exit_group (aarch64)
	svc	#0
	brk	#0
	.size _start, .-_start
	.section .note.GNU-stack,"",%progbits
