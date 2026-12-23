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
// its own stack (ktrap.c, ktrap_to_user). x19 = the frame, w1 = 1 for an IRQ's.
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
// IRQL as it restores it, then the host returns to the frames (brk #0x5ec6).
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
1:	brk	#0x5ec6
	.globl _kx_end
_kx_end:
	nop
