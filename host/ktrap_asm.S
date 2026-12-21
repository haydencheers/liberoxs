// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: the host's stand-in for LiberNT's synchronous exception vector.
// ktrap.c points the interrupted context here with x0 = the early sync context
// it built on the kernel's stack. Call KiArm64HandleSynchronousException as the
// vector would, restore the IRQL like KiTrapReturn, then trap back to the host,
// which reloads every register from the frames (macOS keeps x18 to itself, so
// LiberNT's own return path cannot run here).
	.text
	.p2align 2
	.globl _kx_sync_trampoline
_kx_sync_trampoline:
	mov	x19, x0
	adrp	x16, _kx_targets@PAGE
	add	x16, x16, _kx_targets@PAGEOFF
	ldr	x16, [x16]			// KiArm64HandleSynchronousException
	blr	x16
	cbz	x0, 2f
	ldr	x20, [x19, #0x138]		// TrapFramePointer
	ldrb	w0, [x20, #4]			// TfSavedIrql
	adrp	x16, _kx_targets@PAGE
	add	x16, x16, _kx_targets@PAGEOFF
	ldr	x17, [x16, #16]			// &KeArm64CurrentPcr
	ldr	x17, [x17]
	ldrb	w1, [x17, #0x38]		// PcCurrentIrql
	cmp	w0, w1
	b.eq	1f
	ldr	x16, [x16, #8]			// KiRestoreTrapFrameIrql
	blr	x16
1:	mov	x0, x19
	brk	#0x5ec1				// resume from the frames
2:	mov	x0, x19
	brk	#0x5ec2				// the kernel could not handle it
