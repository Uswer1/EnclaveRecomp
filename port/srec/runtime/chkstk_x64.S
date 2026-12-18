/* MSVC stack-probe helper (windows-x64 ABI) for the freestanding host link.
 *
 * Clang emits `call __chkstk` for functions whose frame exceeds one page; that
 * helper normally lives in the MSVC CRT, which this link does not use.  The
 * routine receives the frame size in RAX and must touch one byte per page so the
 * OS grows the stack, preserving every register.  Mirrors compiler-rt.
 *
 * Assembled with -x assembler-with-cpp so no C string escaping is involved.
 */

	.text
	.globl	__chkstk
	.def	__chkstk;	.scl	2;	.type	32;	.endef
__chkstk:
	pushq	%rcx
	pushq	%rax
	cmpq	$0x1000, %rax
	leaq	0x18(%rsp), %rcx
	jb	2f
1:
	subq	$0x1000, %rcx
	orq	$0, (%rcx)
	subq	$0x1000, %rax
	cmpq	$0x1000, %rax
	jae	1b
2:
	subq	%rax, %rcx
	orq	$0, (%rcx)
	popq	%rax
	popq	%rcx
	retq
