/*
 * Shared between the shim (shim.S) and the host: blob layout and the layout
 * of the register frame the "framed" vectors save into guest memory.
 */
#ifndef SHIM_ABI_H
#define SHIM_ABI_H

#define SHIM_PAGES	4	/* code, code, mailbox, stack + frame */
#define SHIM_CODE_PAGES	2

/* Frame: at the top of the stack page; SP_EL1 points at its base when the
 * framed vectors are in use (the stack for spills grows down from there). */
#define FRAME_SIZE	0x400
#define F_X(n)		((n) * 8)	/* x0..x30 */
#define F_SP		0xf8		/* SP_EL0 */
#define F_PC		0x100		/* ELR_EL1 */
#define F_PSTATE	0x108		/* SPSR_EL1 */
#define F_TPIDR		0x110		/* TPIDR_EL0 */
#define F_ESR		0x118		/* ESR_EL1 */
#define F_FAR		0x120		/* FAR_EL1 */
#define F_SAVE_FP	0x128		/* host sets non-zero: also save q0-q31 */
#define F_FPCR		0x130
#define F_FPSR		0x138
#define F_Q(n)		(0x140 + (n) * 16)	/* q0..q31, up to 0x340 */

#define TLBQ_MAX	64
#endif
