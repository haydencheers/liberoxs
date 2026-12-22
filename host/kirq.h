// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: the timer and IRQ entry for the kernel (see kirq.c).
#pragma once
#include <stdint.h>

#define KIRQ_LINES 1024
typedef struct {
	volatile uint32_t *pending;	/* LiberoxsPending in the kernel */
	volatile uint32_t *enabled;	/* LiberoxsEnabled */
	uint64_t vector;		/* KiArm64PermVectorIrqSpx_Handler */
	uint64_t code_lo, code_hi;	/* where the kernel's code is: an IRQ goes in only there */
	volatile int32_t *waiting;	/* KiLiberoxsIrqWaiting: an IRQ waits for the kernel to unmask */
} kirq_targets;
struct kirq_stats { long timer, taken, deferred; };
extern struct kirq_stats kirq_stats;
void kirq_start(const kirq_targets *t);
