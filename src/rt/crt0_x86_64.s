# crt0_x86_64.s — minimal freestanding _start for static x86-64 Linux ELF.
# docs/10: no libc, no __libc_start_main. Just call main() and exit_group with
# its return value via the raw syscall. AT&T syntax (GNU-as / clang IAS).
	.text
	.globl _start
	.type _start, @function
_start:
	xorl	%ebp, %ebp          # mark outermost frame
	andq	$-16, %rsp          # 16-byte align the stack (SysV)
	xorl	%edi, %edi          # argc=0 (slice: main(void))
	xorl	%esi, %esi          # argv=NULL
	call	main
	movl	%eax, %edi          # exit code = main()'s return (low 32 bits)
	movl	$231, %eax          # SYS_exit_group
	syscall
	hlt
	.size _start, .-_start
	.section .note.GNU-stack,"",@progbits
