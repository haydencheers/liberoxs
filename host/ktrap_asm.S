// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: the host's stand-in for LiberNT's synchronous exception vector.
// ktrap.c points the interrupted context here with x0 = the early sync context
// it built on the kernel's stack. Call KiArm64HandleSynchronousException as the
// vector would, restore the IRQL like KiTrapReturn, then trap back to the host,
// which reloads every register from the frames (macOS keeps x18 to itself, so
// LiberNT's own return path cannot run here).
	.text
// this processor's PCR and block (kcpu.h). No interrupt is taken in this file's code
.macro PCR reg
	mrs	\reg, tpidrro_el0
	and	\reg, \reg, #-8
	ldr	\reg, [\reg, #401 * 8]
.endm
	.p2align 2
	.globl _kx_sync_trampoline
_kx_sync_trampoline:
	ldr	x16, [x0, #0x120]		// the interrupted SP and PC, as a machine frame
	ldr	x17, [x0, #0x128]		// for the kernel's unwinder (KiLiberoxsSyncEntry)
	stp	x16, x17, [sp, #-16]!
	adrp	x16, _kx_targets@PAGE
	add	x16, x16, _kx_targets@PAGEOFF
	ldr	x16, [x16]			// KiLiberoxsSyncEntry
	blr	x16
	add	sp, sp, #16
	mov	x19, sp				// the context, where it is now: a first win32k call moves the stack
	cbz	x0, 2f
	ldr	x20, [x19, #0x138]		// TrapFramePointer
	ldrb	w0, [x20, #4]			// TfSavedIrql
	adrp	x16, _kx_targets@PAGE
	add	x16, x16, _kx_targets@PAGEOFF
	PCR	x17
	ldrb	w1, [x17, #0x38]		// PcCurrentIrql
	cmp	w0, w1
	b.eq	1f
	ldr	x16, [x16, #8]			// KiRestoreTrapFrameIrql
	blr	x16
1:	ldr	w0, [x20, #0x90]		// TfSpsr
	tst	w0, #0xF
	b.ne	3f
	mov	w1, #0
	b	_to_user
3:	mov	x0, x19
	brk	#0x5ec1				// resume the kernel's code from the frames
2:	mov	x0, x19
	brk	#0x5ec2				// the kernel could not handle it

// A thread's first way to user mode (KiThreadStartup after its system routine):
// x0 = trap frame, x1 = exception frame. KiArm64ThreadStartupExit, the IRQL as
// KiTrapReturn restores it, then the host takes the frames to the VM.
	.p2align 2
	.globl _kx_thread_user
_kx_thread_user:
	mov	x19, x0
	mov	x20, x1
	adrp	x16, _kx_targets@PAGE
	add	x16, x16, _kx_targets@PAGEOFF
	ldr	x16, [x16, #24]			// KiArm64ThreadStartupExit
	blr	x16
	ldrb	w0, [x19, #4]			// TfSavedIrql
	adrp	x16, _kx_targets@PAGE
	add	x16, x16, _kx_targets@PAGEOFF
	PCR	x17
	ldrb	w1, [x17, #0x38]		// PcCurrentIrql
	cmp	w0, w1
	b.eq	1f
	ldr	x16, [x16, #8]			// KiRestoreTrapFrameIrql
	blr	x16
1:	brk	#0x5ec3

// An IRQ taken in user mode, as KiArm64PermVectorIrqLowerA64_Handler does it
// after saving the frame: x0 = the IRQ frame on the kernel stack.
	.p2align 2
	.globl _kx_irq_trampoline
_kx_irq_trampoline:
	mov	x19, x0
	adrp	x16, _kx_targets@PAGE
	add	x16, x16, _kx_targets@PAGEOFF
	ldr	x16, [x16, #40]			// KiArm64SaveIrqUserDebugState
	blr	x16
	mov	w0, #9
	mov	x1, x19
	adrp	x16, _kx_targets@PAGE
	add	x16, x16, _kx_targets@PAGEOFF
	ldr	x16, [x16, #32]			// KiArm64InterruptDispatchOnIsrStack
	blr	x16
	mov	x19, sp				// the frame, where it is now (as for the sync context)
	mov	x0, x19
	adrp	x16, _kx_targets@PAGE
	add	x16, x16, _kx_targets@PAGEOFF
	ldr	x16, [x16, #48]			// KiArm64LoadIrqUserDebugState
	blr	x16
	mov	w1, #1
	b	_to_user

// Back to the program: no signal needed, the host's C code takes over here on
// its own stack (ktrap.c, ktrap_to_user). x19 = the frame, w1 = 1 for an IRQ's,
// 2 for a trap frame with its exception frame in x20.
// q8-q15, FPCR and FPSR are the thread's; the rest is in the frames.
	.p2align 2
_to_user:
	mrs	x16, tpidrro_el0
	and	x16, x16, #-8
	ldr	x16, [x16, #400 * 8]
	add	x17, x16, #4, lsl #12
	add	x16, x17, #0x30			// kcpu.fp
	stp	q8, q9, [x16]
	stp	q10, q11, [x16, #32]
	stp	q12, q13, [x16, #64]
	stp	q14, q15, [x16, #96]
	mrs	x2, fpcr
	mrs	x3, fpsr
	stp	x2, x3, [x16, #128]
	ldr	x16, [x17, #0x28]		// kcpu.stack_top
	mov	x0, x19
	mov	x2, x20
	mov	sp, x16
	mov	x29, #0
	mov	x30, #0
	b	_ktrap_to_user

// kx_enter(at, fn): continue at fn with sp = x0 = at (the frame on the kernel stack)
	.p2align 2
	.globl _kx_enter
_kx_enter:
	mov	sp, x0
	mov	x29, #0
	mov	x30, #0
	br	x1

// KiTrapReturn(TrapFrame, ExceptionFrame), called from the kernel's C code: the
// IRQL as it restores it, then to a program as above; to the kernel's own code (brk #0x5ec6)
// with a signal. Two of each window's callbacks' microseconds were signals here.
	.p2align 2
	.globl _kx_trap_return
_kx_trap_return:
	mov	x19, x0
	mov	x20, x1
	ldrb	w0, [x19, #4]			// TfSavedIrql
	adrp	x16, _kx_targets@PAGE
	add	x16, x16, _kx_targets@PAGEOFF
	PCR	x17
	ldrb	w1, [x17, #0x38]		// PcCurrentIrql
	cmp	w0, w1
	b.eq	1f
	ldr	x16, [x16, #8]			// KiRestoreTrapFrameIrql
	blr	x16
1:	cbz	x20, 2f
	ldr	w0, [x19, #0x90]		// TfSpsr
	tst	w0, #0xF
	b.ne	2f
	mov	w1, #2
	b	_to_user
2:	brk	#0x5ec6

// MSR TTBR0_EL1 / TTBR1_EL1 from a stub (kpatch.c), without a signal: the return address
// and the value are at [sp], [sp, #8]. The host's C code runs on the host's own stack, which nothing
// uses while the kernel runs; every register the kernel's code may count on comes back. The same for
// a TLBI and a DSB: these may run a virtual CPU, so q8-q15 too, which are the program's (C keeps half of each).
	.p2align 2
	.globl _kx_msr_ttbr0, _kx_msr_ttbr1, _kx_tlbi, _kx_dsb
_kx_tlbi:
	stp	x0, x1, [sp, #-16]!
	mov	w1, #2
	b	1f
_kx_dsb:
	stp	x0, x1, [sp, #-16]!
	mov	w1, #3
	b	1f
_kx_msr_ttbr0:
	stp	x0, x1, [sp, #-16]!
	mov	w1, #0
	b	1f
_kx_msr_ttbr1:
	stp	x0, x1, [sp, #-16]!
	mov	w1, #1
1:	ldr	x0, [sp, #24]			// the value
	stp	x16, x17, [sp, #-16]!
	mrs	x16, tpidrro_el0
	and	x16, x16, #-8
	ldr	x16, [x16, #400 * 8]
	add	x16, x16, #4, lsl #12
	ldr	x16, [x16, #0x28]		// kcpu.stack_top
	sub	x16, x16, #560
	mov	x17, sp
	mov	sp, x16
	stp	x17, x30, [sp]
	mrs	x17, nzcv
	mrs	x16, fpsr
	stp	x16, x17, [sp, #16]
	stp	x2, x3, [sp, #32]
	stp	x4, x5, [sp, #48]
	stp	x6, x7, [sp, #64]
	stp	x8, x9, [sp, #80]
	stp	x10, x11, [sp, #96]
	stp	x12, x13, [sp, #112]
	stp	x14, x15, [sp, #128]
	str	x29, [sp, #144]
	stp	q0, q1, [sp, #160]
	stp	q2, q3, [sp, #192]
	stp	q4, q5, [sp, #224]
	stp	q6, q7, [sp, #256]
	stp	q16, q17, [sp, #288]
	stp	q18, q19, [sp, #320]
	stp	q20, q21, [sp, #352]
	stp	q22, q23, [sp, #384]
	stp	q24, q25, [sp, #416]
	stp	q26, q27, [sp, #448]
	stp	q28, q29, [sp, #480]
	stp	q30, q31, [sp, #512]
	mov	x29, #0
	tbnz	w1, #1, 2f
	bl	_km_msr_root
	b	3f
2:	stp	q8, q9, [sp, #-144]!
	stp	q10, q11, [sp, #32]
	stp	q12, q13, [sp, #64]
	stp	q14, q15, [sp, #96]
	mrs	x2, fpcr
	str	x2, [sp, #128]
	bl	_km_direct
	ldr	x2, [sp, #128]
	msr	fpcr, x2
	ldp	q14, q15, [sp, #96]
	ldp	q12, q13, [sp, #64]
	ldp	q10, q11, [sp, #32]
	ldp	q8, q9, [sp], #144
3:
	ldp	q0, q1, [sp, #160]
	ldp	q2, q3, [sp, #192]
	ldp	q4, q5, [sp, #224]
	ldp	q6, q7, [sp, #256]
	ldp	q16, q17, [sp, #288]
	ldp	q18, q19, [sp, #320]
	ldp	q20, q21, [sp, #352]
	ldp	q22, q23, [sp, #384]
	ldp	q24, q25, [sp, #416]
	ldp	q26, q27, [sp, #448]
	ldp	q28, q29, [sp, #480]
	ldp	q30, q31, [sp, #512]
	ldr	x29, [sp, #144]
	ldp	x14, x15, [sp, #128]
	ldp	x12, x13, [sp, #112]
	ldp	x10, x11, [sp, #96]
	ldp	x8, x9, [sp, #80]
	ldp	x6, x7, [sp, #64]
	ldp	x4, x5, [sp, #48]
	ldp	x2, x3, [sp, #32]
	ldp	x16, x17, [sp, #16]
	msr	fpsr, x16
	msr	nzcv, x17
	ldp	x17, x30, [sp]
	mov	sp, x17
	ldp	x16, x17, [sp], #16
	ldp	x0, x1, [sp], #16
	ret
	.globl _kx_end
_kx_end:
	nop
