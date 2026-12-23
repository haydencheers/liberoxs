// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: deliver a synchronous exception to LiberNT, as the CPU would (see ktrap.c).
#pragma once
#include <stdint.h>

/* the kernel functions the stand-in vector calls */
extern struct kx_targets {
	uint64_t handler, restore_irql, unused;
	uint64_t thread_startup_exit, irq_dispatch, irq_save_debug, irq_load_debug;
} kx_targets;
/* make the interrupted kernel context take an exception: esr and far as the
 * hardware would report them for the current EL; returns 0 if impossible */
int ktrap_deliver(void *uc, uint32_t esr, uint64_t far);
/* brk from the stand-in vector: 1 if it was one of ours */
int ktrap_brk(void *uc, uint32_t imm);
extern struct ktrap_stats { long delivered, resumed, from_user, irq_from_user, to_user; } ktrap_stats;
/* KiThreadStartup leaving for user mode with this trap frame */
void ktrap_thread_user(void *uc, uint64_t trap);
extern int ktrap_verbose;	/* print each exception delivered */

/* KiTrapReturn(TrapFrame, ExceptionFrame), called from the kernel's C code (NtContinue, an exception's
 * exit, a callback into a program): the host's version, which the host makes the kernel's jump to */
extern void kx_trap_return(void);
void ktrap_history(const char *(*name)(uint64_t va, uint64_t *off));	/* the last exceptions delivered */
uint64_t ktrap_last_far(void);	/* this processor's last one's address */
