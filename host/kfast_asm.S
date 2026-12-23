// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: the kernel's memcpy, memmove and memset (lxcopy.S), looking each page up
// once in kfast.c's table. The kernel's LxCopyForward, LxCopyBackward and LxFill
// go here (kstart.c). The same registers and rules: x3 to, x1 from, x2 bytes left
// (x4: the byte eight times), cursors move only after the stores, no SIMD, no stack.
// Here x1 and x3 have been moved to where the page is: x13 and x14 say how far. A page
// that is not in the table stays at its own address (it may well be mapped there); if
// that faults, the host takes x13 and x14 off again and goes on as if in the kernel.
	.text
	.align 4
	.globl _kfast_copy_forward, _kfast_copy_backward, _kfast_fill_bytes, _kfast_copy_end

// \delta: for the page of \va, in the half of the table at x15 + \half
.macro lookup va, delta, half
	ubfx	x9, \va, #12, #9
	.if \half
	add	x10, x15, #\half
	add	x9, x10, x9, lsl #4
	.else
	add	x9, x15, x9, lsl #4
	.endif
	ldp	x10, x11, [x9]
	and	x9, \va, #~4095
	cmp	x10, x9
	csel	\delta, x11, xzr, eq
.endm
.macro table
	adrp	x15, _kfast_cur@PAGE
	ldr	x15, [x15, _kfast_cur@PAGEOFF]
.endm

// memmove (and memcpy) and memset from the start, for drivers that have their own
	.globl _kfast_memmove, _kfast_memset
_kfast_memmove:
	mov	x3, x0
	sub	x4, x0, x1
	cmp	x4, x2
	b.hs	_kfast_copy_forward
	add	x1, x1, x2
	add	x3, x3, x2
	b	_kfast_copy_backward
_kfast_memset:
	mov	x3, x0
	and	x4, x1, #0xff
	orr	x4, x4, x4, lsl #8
	orr	x4, x4, x4, lsl #16
	orr	x4, x4, x4, lsl #32
	b	_kfast_fill_bytes

_kfast_copy_forward:
	mov	x13, #0
	mov	x14, #0
	cbz	x2, 9f
	table
0:	// this piece: x12 bytes, within one page of each
	orr	x9, x1, #~4095
	neg	x12, x9
	orr	x9, x3, #~4095
	neg	x9, x9
	cmp	x12, x9
	csel	x12, x12, x9, lo
	cmp	x12, x2
	csel	x12, x12, x2, lo
	lookup	x1, x13, 0
	lookup	x3, x14, 8192
	add	x1, x1, x13
	add	x3, x3, x14
1:	cmp	x12, #64
	b.lo	2f
	ldp	x4, x5, [x1]
	ldp	x6, x7, [x1, #16]
	ldp	x8, x9, [x1, #32]
	ldp	x10, x11, [x1, #48]
	stp	x4, x5, [x3]
	stp	x6, x7, [x3, #16]
	stp	x8, x9, [x3, #32]
	stp	x10, x11, [x3, #48]
	add	x1, x1, #64
	add	x3, x3, #64
	sub	x2, x2, #64
	sub	x12, x12, #64
	b	1b
2:	cmp	x12, #8
	b.lo	3f
	ldr	x4, [x1]
	str	x4, [x3]
	add	x1, x1, #8
	add	x3, x3, #8
	sub	x2, x2, #8
	sub	x12, x12, #8
	b	2b
3:	cbz	x12, 4f
	ldrb	w4, [x1]
	strb	w4, [x3]
	add	x1, x1, #1
	add	x3, x3, #1
	sub	x2, x2, #1
	sub	x12, x12, #1
	b	3b
4:	sub	x1, x1, x13
	sub	x3, x3, x14
	mov	x13, #0
	mov	x14, #0
	cbnz	x2, 0b
9:	ret

_kfast_copy_backward:
	mov	x13, #0
	mov	x14, #0
	cbz	x2, 9f
	table
0:	sub	x7, x1, #1
	sub	x8, x3, #1
	and	x12, x7, #4095
	and	x9, x8, #4095
	cmp	x12, x9
	csel	x12, x12, x9, lo
	add	x12, x12, #1
	cmp	x12, x2
	csel	x12, x12, x2, lo
	lookup	x7, x13, 0
	lookup	x8, x14, 8192
	add	x1, x1, x13
	add	x3, x3, x14
1:	cmp	x12, #64
	b.lo	2f
	ldp	x4, x5, [x1, #-16]
	ldp	x6, x7, [x1, #-32]
	ldp	x8, x9, [x1, #-48]
	ldp	x10, x11, [x1, #-64]
	stp	x4, x5, [x3, #-16]
	stp	x6, x7, [x3, #-32]
	stp	x8, x9, [x3, #-48]
	stp	x10, x11, [x3, #-64]
	sub	x1, x1, #64
	sub	x3, x3, #64
	sub	x2, x2, #64
	sub	x12, x12, #64
	b	1b
2:	cmp	x12, #8
	b.lo	3f
	ldr	x4, [x1, #-8]
	str	x4, [x3, #-8]
	sub	x1, x1, #8
	sub	x3, x3, #8
	sub	x2, x2, #8
	sub	x12, x12, #8
	b	2b
3:	cbz	x12, 4f
	ldrb	w4, [x1, #-1]
	strb	w4, [x3, #-1]
	sub	x1, x1, #1
	sub	x3, x3, #1
	sub	x2, x2, #1
	sub	x12, x12, #1
	b	3b
4:	sub	x1, x1, x13
	sub	x3, x3, x14
	mov	x13, #0
	mov	x14, #0
	cbnz	x2, 0b
9:	ret

_kfast_fill_bytes:
	mov	x13, #0
	mov	x14, #0
	cbz	x2, 9f
	table
0:	orr	x9, x3, #~4095
	neg	x12, x9
	cmp	x12, x2
	csel	x12, x12, x2, lo
	lookup	x3, x14, 8192
	add	x3, x3, x14
1:	cmp	x12, #64
	b.lo	2f
	stp	x4, x4, [x3]
	stp	x4, x4, [x3, #16]
	stp	x4, x4, [x3, #32]
	stp	x4, x4, [x3, #48]
	add	x3, x3, #64
	sub	x2, x2, #64
	sub	x12, x12, #64
	b	1b
2:	cmp	x12, #8
	b.lo	3f
	str	x4, [x3]
	add	x3, x3, #8
	sub	x2, x2, #8
	sub	x12, x12, #8
	b	2b
3:	cbz	x12, 4f
	strb	w4, [x3]
	add	x3, x3, #1
	sub	x2, x2, #1
	sub	x12, x12, #1
	b	3b
4:	sub	x3, x3, x14
	mov	x14, #0
	cbnz	x2, 0b
9:	ret
_kfast_copy_end:
	nop
