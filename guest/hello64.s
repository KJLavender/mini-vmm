# 64-bit test guest. The VMM sets up GDT, page tables, CR0/CR3/CR4/EFER
# and jumps straight here in long mode.
	.code64
	.globl _start
_start:
	# Use something only long mode has: a 64-bit immediate and r8..r15.
	movabs	$0x1122334455667788, %r8
	shr	$32, %r8
	cmp	$0x11223344, %r8d
	jne	fail

	lea	msg(%rip), %rsi
	call	puts
	hlt

fail:
	lea	failmsg(%rip), %rsi
	call	puts
	hlt

# rsi = NUL-terminated string
puts:
	mov	$0x3f8, %dx
1:	lodsb
	test	%al, %al
	jz	2f
	out	%al, (%dx)
	jmp	1b
2:	ret

msg:	.asciz	"Hello from 64-bit long mode\n"
failmsg:.asciz	"64-bit check failed\n"
