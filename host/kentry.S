// SPDX-License-Identifier: GPL-3.0-or-later
// uint64_t kcall6(void *fn, void *pcr, a0, a1, a2, a3, a4, a5):
// call a Windows-arm64 kernel function with x18 = pcr and up to six arguments.
	.text
	.globl _kcall6
	.p2align 2
_kcall6:
	stp	x29, x30, [sp, #-16]!
	mov	x29, sp
	mov	x16, x0
	mov	x18, x1
	mov	x0, x2
	mov	x1, x3
	mov	x2, x4
	mov	x3, x5
	mov	x4, x6
	mov	x5, x7
	blr	x16
	ldp	x29, x30, [sp], #16
	ret
