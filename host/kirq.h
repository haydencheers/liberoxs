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
	volatile uint32_t *own_pending, *own_enabled;	/* LiberoxsOwnPending, LiberoxsOwnEnabled: lines 0-31 of each processor */
} kirq_targets;
struct kirq_stats { long timer, taken, deferred, woken_timer, woken_other; unsigned long long slept_ns; };
extern struct kirq_stats kirq_stats;
void kirq_start(const kirq_targets *t);
void kirq_raise(unsigned line);
void kirq_wake(int cpu);	/* a processor has an interrupt to take */
void kirq_level(unsigned line, int (*asserted)(void));	/* one level-triggered line: raised again while asserted() */	/* raise a device line (any thread) */
#define KIRQ_INPUT_LINE 48
#define KIRQ_SOUND_LINE 50	/* the end of a period of sound (ksound.c, overlay lxaudio.cpp) */
#define KIRQ_NET_LINE 49	/* the network adapter: frames waiting (knet.c, overlay lxnet.c) */	/* the window's keyboard and mouse (lxinput.c) */
