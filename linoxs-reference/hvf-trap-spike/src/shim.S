/*
 * EL1 shim for linoxs, M1 version.
 *
 * This is guest code. It is assembled into the host binary only so the host
 * can copy it into guest RAM; it never runs on the host. Everything here is
 * position independent (PC-relative branches and adr only), because the host
 * places it at whatever VA it likes (TTBR1, EL1-only).
 *
 * Layout of the blob (4 KiB pages, mapped by the host; see shim_abi.h):
 *   page 0  code, EL1 read+execute         plain vectors at offset 0
 *   page 1  code, EL1 read+execute         framed vectors at offset 0
 *   page 2  data, EL1 read+write, no exec  TLB request mailbox
 *   page 3  data, EL1 read+write, no exec  shim stack, register frame on top
 *
 * Two vector tables; the host picks one with VBAR_EL1:
 *   plain   EL0 sync is `hvc #2; eret`. EL0's registers stay live in the vCPU
 *           and the host uses hv_vcpu_get/set_reg. Smallest possible shim.
 *   framed  EL0 sync saves x0-x30, SP_EL0, ELR/SPSR/ESR/FAR, TPIDR_EL0 (and
 *           q0-q31, FPCR, FPSR if the frame's F_SAVE_FP word is set) into a
 *           frame in guest RAM, does `hvc #2`, applies pending TLB requests,
 *           restores everything from the frame and erets. The host reads and
 *           edits the frame as plain memory: no per-register API calls.
 *
 * Policy-free: the shim never decides anything. Every exception is forwarded
 * to the host with hvc; the host reads and writes the vCPU's registers
 * (x0-x30, ELR_EL1, SPSR_EL1, ESR_EL1, FAR_EL1, ...) directly, then resumes the
 * vCPU at the eret that follows the hvc. The shim therefore saves nothing on
 * the trap path: EL0's general registers are still live in the vCPU.
 *
 * hvc immediates:
 *   #2          exception from EL0 (AArch64), synchronous: svc, aborts, ...
 *   #0x10 + n   any other vector, n = vector index (offset / 0x80):
 *               0-3 current EL with SP_EL0, 4-7 current EL with SP_ELx
 *               (both mean the shim itself faulted), 9-11 EL0 irq/fiq/serror,
 *               12-15 EL0 AArch32 (unsupported)
 *   #0x20       benchmark floor loop (shim_floor)
 */
#include "shim_abi.h"

	.section __TEXT,__const
	.p2align 12
	.globl _shim_blob, _shim_blob_end, _shim_off_vectors_framed
	.globl _shim_off_eret, _shim_off_tlbi, _shim_off_floor, _shim_off_mailbox
_shim_blob:

.macro VEC imm, next
	.p2align 7
	hvc	#\imm
	\next
.endm

/* ---- page 0: code ---- */
vectors:
	VEC 0x10, "b ."		/* current EL, SP_EL0: sync   */
	VEC 0x11, "b ."		/*                     irq    */
	VEC 0x12, "b ."		/*                     fiq    */
	VEC 0x13, "b ."		/*                     serror */
	VEC 0x14, "b ."		/* current EL, SP_ELx: sync   */
	VEC 0x15, "b ."
	VEC 0x16, "b ."
	VEC 0x17, "b ."
	VEC 2,    "eret"	/* lower EL, AArch64: sync (the hot path) */
	VEC 0x19, "eret"	/*                    irq    */
	VEC 0x1a, "eret"	/*                    fiq    */
	VEC 0x1b, "eret"	/*                    serror */
	VEC 0x1c, "b ."		/* lower EL, AArch32 */
	VEC 0x1d, "b ."
	VEC 0x1e, "b ."
	VEC 0x1f, "b ."

	.p2align 7
/* Enter or return to EL0 with ELR_EL1/SPSR_EL1 as the host set them. */
shim_eret:
	eret

/*
 * Apply the host's TLB requests, then return to EL0. The host sets PC here
 * (instead of the eret after the hvc) when it changed or removed valid
 * stage-1 entries. Mailbox: u64 count, then count x { u64 op, u64 arg }.
 *   op 0  tlbi vmalle1is          (arg unused)
 *   op 1  tlbi vae1is, arg        (arg = ASID << 48 | VA >> 12)
 *   op 2  tlbi aside1is, arg      (arg = ASID << 48)
 * EL0's x0-x3 are live, so spill them to the shim stack first.
 */
shim_tlbi:
	stp	x0, x1, [sp, #-32]!
	stp	x2, x3, [sp, #16]
	adr	x0, mailbox
	ldr	x1, [x0], #8
	dsb	ishst			/* host's table writes before the tlbi */
1:	cbz	x1, 4f
	ldp	x2, x3, [x0], #16
	cmp	x2, #1
	b.eq	2f
	cmp	x2, #2
	b.eq	3f
	tlbi	vmalle1is
	b	5f
2:	tlbi	vae1is, x3
	b	5f
3:	tlbi	aside1is, x3
5:	sub	x1, x1, #1
	b	1b
4:	dsb	ish
	isb
	ldp	x2, x3, [sp, #16]
	ldp	x0, x1, [sp], #32
	eret

/* Benchmark floor: VM exit and re-entry with nothing else in the loop. */
shim_floor:
	hvc	#0x20
	b	shim_floor

/* ---- page 1: framed vectors ---- */
	.p2align 12
vectors_framed:
	VEC 0x10, "b ."
	VEC 0x11, "b ."
	VEC 0x12, "b ."
	VEC 0x13, "b ."
	VEC 0x14, "b ."
	VEC 0x15, "b ."
	VEC 0x16, "b ."
	VEC 0x17, "b ."
	.p2align 7
	b	el0_sync_framed		/* lower EL, AArch64: sync */
	VEC 0x19, "eret"
	VEC 0x1a, "eret"
	VEC 0x1b, "eret"
	VEC 0x1c, "b ."
	VEC 0x1d, "b ."
	VEC 0x1e, "b ."
	VEC 0x1f, "b ."

	.p2align 7
el0_sync_framed:			/* sp = frame base (SP_EL1) */
	stp	x0, x1, [sp, #F_X(0)]
	stp	x2, x3, [sp, #F_X(2)]
	stp	x4, x5, [sp, #F_X(4)]
	stp	x6, x7, [sp, #F_X(6)]
	stp	x8, x9, [sp, #F_X(8)]
	stp	x10, x11, [sp, #F_X(10)]
	stp	x12, x13, [sp, #F_X(12)]
	stp	x14, x15, [sp, #F_X(14)]
	stp	x16, x17, [sp, #F_X(16)]
	stp	x18, x19, [sp, #F_X(18)]
	stp	x20, x21, [sp, #F_X(20)]
	stp	x22, x23, [sp, #F_X(22)]
	stp	x24, x25, [sp, #F_X(24)]
	stp	x26, x27, [sp, #F_X(26)]
	stp	x28, x29, [sp, #F_X(28)]
	mrs	x0, sp_el0
	stp	x30, x0, [sp, #F_X(30)]
	mrs	x0, elr_el1
	mrs	x1, spsr_el1
	stp	x0, x1, [sp, #F_PC]
	mrs	x0, tpidr_el0
	mrs	x1, esr_el1
	stp	x0, x1, [sp, #F_TPIDR]
	mrs	x0, far_el1
	ldr	x1, [sp, #F_SAVE_FP]
	str	x0, [sp, #F_FAR]
	cbz	x1, 1f
	add	x0, sp, #F_Q(0)
	stp	q0, q1, [x0, #0x000]
	stp	q2, q3, [x0, #0x020]
	stp	q4, q5, [x0, #0x040]
	stp	q6, q7, [x0, #0x060]
	stp	q8, q9, [x0, #0x080]
	stp	q10, q11, [x0, #0x0a0]
	stp	q12, q13, [x0, #0x0c0]
	stp	q14, q15, [x0, #0x0e0]
	stp	q16, q17, [x0, #0x100]
	stp	q18, q19, [x0, #0x120]
	stp	q20, q21, [x0, #0x140]
	stp	q22, q23, [x0, #0x160]
	stp	q24, q25, [x0, #0x180]
	stp	q26, q27, [x0, #0x1a0]
	stp	q28, q29, [x0, #0x1c0]
	stp	q30, q31, [x0, #0x1e0]
	mrs	x1, fpcr
	mrs	x2, fpsr
	stp	x1, x2, [sp, #F_FPCR]
1:	hvc	#2
	/* TLB requests the host left in the mailbox (x0-x3 are free here) */
	adr	x0, mailbox
	ldr	x1, [x0]
	cbz	x1, 5f
	str	xzr, [x0], #8
	dsb	ishst
2:	ldp	x2, x3, [x0], #16
	cmp	x2, #1
	b.eq	3f
	cmp	x2, #2
	b.eq	4f
	tlbi	vmalle1is
	b	6f
3:	tlbi	vae1is, x3
	b	6f
4:	tlbi	aside1is, x3
6:	subs	x1, x1, #1
	b.ne	2b
	dsb	ish
	isb
5:	ldr	x1, [sp, #F_SAVE_FP]
	cbz	x1, 7f
	add	x0, sp, #F_Q(0)
	ldp	q0, q1, [x0, #0x000]
	ldp	q2, q3, [x0, #0x020]
	ldp	q4, q5, [x0, #0x040]
	ldp	q6, q7, [x0, #0x060]
	ldp	q8, q9, [x0, #0x080]
	ldp	q10, q11, [x0, #0x0a0]
	ldp	q12, q13, [x0, #0x0c0]
	ldp	q14, q15, [x0, #0x0e0]
	ldp	q16, q17, [x0, #0x100]
	ldp	q18, q19, [x0, #0x120]
	ldp	q20, q21, [x0, #0x140]
	ldp	q22, q23, [x0, #0x160]
	ldp	q24, q25, [x0, #0x180]
	ldp	q26, q27, [x0, #0x1a0]
	ldp	q28, q29, [x0, #0x1c0]
	ldp	q30, q31, [x0, #0x1e0]
	ldp	x1, x2, [sp, #F_FPCR]
	msr	fpcr, x1
	msr	fpsr, x2
7:	ldp	x0, x1, [sp, #F_PC]
	msr	elr_el1, x0
	msr	spsr_el1, x1
	ldr	x0, [sp, #F_TPIDR]
	msr	tpidr_el0, x0
	ldp	x30, x0, [sp, #F_X(30)]
	msr	sp_el0, x0
	ldp	x0, x1, [sp, #F_X(0)]
	ldp	x2, x3, [sp, #F_X(2)]
	ldp	x4, x5, [sp, #F_X(4)]
	ldp	x6, x7, [sp, #F_X(6)]
	ldp	x8, x9, [sp, #F_X(8)]
	ldp	x10, x11, [sp, #F_X(10)]
	ldp	x12, x13, [sp, #F_X(12)]
	ldp	x14, x15, [sp, #F_X(14)]
	ldp	x16, x17, [sp, #F_X(16)]
	ldp	x18, x19, [sp, #F_X(18)]
	ldp	x20, x21, [sp, #F_X(20)]
	ldp	x22, x23, [sp, #F_X(22)]
	ldp	x24, x25, [sp, #F_X(24)]
	ldp	x26, x27, [sp, #F_X(26)]
	ldp	x28, x29, [sp, #F_X(28)]
	eret

/* ---- page 2: mailbox ---- */
	.p2align 12
mailbox:
	.quad	0
	.space	TLBQ_MAX * 16
/* ---- page 3: stack, frame on top ---- */
	.p2align 12
	.space	4096
_shim_blob_end:

	.section __TEXT,__const
	.p2align 3
_shim_off_eret:		.quad shim_eret - _shim_blob
_shim_off_tlbi:		.quad shim_tlbi - _shim_blob
_shim_off_floor:	.quad shim_floor - _shim_blob
_shim_off_mailbox:	.quad mailbox - _shim_blob
_shim_off_vectors_framed: .quad vectors_framed - _shim_blob
