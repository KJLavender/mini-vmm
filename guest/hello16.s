# Real-mode test guest. Loaded at 0x1000, CS = DS = 0.
# Writes a string to COM1 (port 0x3f8) one byte at a time, then halts.
	.code16
	.globl _start
_start:
	mov	$msg, %si
	mov	$0x3f8, %dx
1:	lodsb
	test	%al, %al
	jz	2f
	out	%al, (%dx)
	jmp	1b
2:	hlt
	jmp	2b

msg:	.asciz	"Hello from guest\n"
