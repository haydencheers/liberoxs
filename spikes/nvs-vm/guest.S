// SPDX-License-Identifier: GPL-3.0-or-later
// Code copied into the VM. Position-independent; assembled into the host program as data.

	.text
	.p2align 12
	.globl _shim_start, _shim_end
// EL1: the vector table. Every exception: ask the host (hvc), flush the TLB
// (the host may have changed page tables), return to where it came from.
_shim_start:
	// offset 0: the entry the vCPU starts at, in EL1: drop to EL0 (ELR/SPSR set by host)
	tlbi	vmalle1
	dsb	ish
	isb
	eret
	.p2align 11
_vectors:
	.rept 16
	hvc	#0
	tlbi	vmalle1
	dsb	ish
	isb
	eret
	.p2align 7
	.endr
_shim_end:

	.p2align 2
	.globl _user_start, _user_end
// EL0: x0 = words, x1 = count, x2 = a committed page not touched yet,
// x5 = system calls to make before the sum (speed test).
_user_start:
1:	cbz	x5, 2f
	mov	x8, #1			// "null" system call
	svc	#0
	sub	x5, x5, #1
	b	1b
2:	mov	x3, #0
3:	ldr	x4, [x0], #8
	add	x3, x3, x4
	subs	x1, x1, #1
	b.ne	3b
	str	x3, [x2]		// demand-zero page: a fault NVS must resolve
	ldr	x6, [x2]
	mov	x0, x6
	mov	x8, #0			// "exit" system call
	svc	#0
	b	.
_user_end:
