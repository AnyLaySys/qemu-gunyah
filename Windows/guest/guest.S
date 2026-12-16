	.section .text

	.global guest_image_start
guest_image_start:

	.global _start
_start:

	adrp	x0, stack_top
	add	x0, x0, :lo12:stack_top
	mov	sp, x0

	movz	x20, #0x8000, lsl #16
	movk	x20, #0x8, lsl #32
	ldr	x1, [x20, #0x00]
	ldr	x2, [x20, #0x20]
	add	x2, x2, #1
	str	x2, [x20, #0x20]
	mrs	x3, cntfrq_el0
	str	x3, [x20, #0x28]
	mrs	x3, cntvct_el0
	str	x3, [x20, #0x30]
	mrs	x3, CurrentEL
	lsr	x3, x3, #2
	str	w3, [x20, #0x38]
	mrs	x3, mpidr_el1
	str	w3, [x20, #0x3c]
	str	wzr, [x20, #0x40]
	movz	x3, #0x5053
	movk	x3, #0x4755, lsl #16
	movk	x3, #0x5748, lsl #32
	movk	x3, #0x3147, lsl #48
	str	x3, [x20, #0x48]

	adrp	x0, msg_alive
	add	x0, x0, :lo12:msg_alive
	bl	print_str

	adrp	x0, msg_el
	add	x0, x0, :lo12:msg_el
	bl	print_str
	mrs	x0, CurrentEL
	lsr	x0, x0, #2
	and	x0, x0, #3
	add	x0, x0, #'0'
	bl	uart_putc
	bl	print_crlf

	adrp	x0, msg_mpidr
	add	x0, x0, :lo12:msg_mpidr
	bl	print_str
	mrs	x0, mpidr_el1
	bl	print_hex64
	bl	print_crlf

	adrp	x0, msg_cntfrq
	add	x0, x0, :lo12:msg_cntfrq
	bl	print_str
	mrs	x0, cntfrq_el0
	bl	print_u64

	adrp	x0, msg_cntvct
	add	x0, x0, :lo12:msg_cntvct
	bl	print_str
	mrs	x0, cntvct_el0
	bl	print_u64
	bl	print_crlf

	adrp	x0, msg_done
	add	x0, x0, :lo12:msg_done
	bl	print_str

	mov	w0, #0x0008
	movk	w0, #0x8400, lsl #16
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	hvc	#0

1:	wfe
	b	1b

uart_putc:
	mov	x1, #0x09000000
	mov	x2, #0x20
1:	ldr	w3, [x1, #0x18]
	tst	w3, w2
	b.ne	1b
	str	w0, [x1, #0x00]

	movz	x4, #0x8000, lsl #16
	movk	x4, #0x8, lsl #32
	ldr	w5, [x4, #0x40]
	add	w5, w5, #1
	str	w5, [x4, #0x40]
	ret

print_str:
	str	x30, [sp, #-16]!
	mov	x9, x0
1:	ldrb	w0, [x9]
	cbz	w0, 2f
	bl	uart_putc
	add	x9, x9, #1
	b	1b
2:	ldr	x30, [sp], #16
	ret

print_crlf:
	adrp	x0, msg_crlf
	add	x0, x0, :lo12:msg_crlf
	b	print_str

print_hex64:
	str	x30, [sp, #-16]!
	mov	x10, x0
	mov	x11, #60
1:	lsr	x0, x10, x11
	and	x0, x0, #0xf
	cmp	x0, #9
	b.hi	2f
	add	x0, x0, #'0'
	b	3f
2:	add	x0, x0, #('a' - 10)
3:	bl	uart_putc
	subs	x11, x11, #4
	b.pl	1b
	ldr	x30, [sp], #16
	ret

print_u64:
	str	x30, [sp, #-16]!
	sub	sp, sp, #48
	mov	x9, sp
	add	x10, x9, #48
	add	x11, x9, #48
	mov	x1, #10
1:	udiv	x2, x0, x1
	msub	x3, x2, x1, x0
	add	x3, x3, #'0'
	sub	x10, x10, #1
	strb	w3, [x10]
	mov	x0, x2
	cbnz	x0, 1b
2:	ldrb	w0, [x10]
	bl	uart_putc
	add	x10, x10, #1
	cmp	x10, x11
	b.lo	2b
	add	sp, sp, #48
	ldr	x30, [sp], #16
	ret

msg_alive:
	.asciz	"gh guest: aarch64 alive\r\n"
msg_el:
	.asciz	"gh guest: current-el=EL"
msg_mpidr:
	.asciz	"gh guest: mpidr=0x"
msg_cntfrq:
	.asciz	"gh guest: cntfrq="
msg_cntvct:
	.asciz	" cntvct="
msg_done:
	.asciz	"gh guest: done\r\n"
msg_crlf:
	.asciz	"\r\n"

	.balign	16
stack_bottom:
	.skip	16384
stack_top:

	.global guest_image_end
guest_image_end:
