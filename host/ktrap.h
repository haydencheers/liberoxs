// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: deliver a synchronous exception to LiberNT, as the CPU would (see ktrap.c).
#pragma once
#include <stdint.h>

/* the kernel functions the stand-in vector calls */
extern struct kx_targets { uint64_t handler, restore_irql, pcr_ptr; } kx_targets;
/* make the interrupted kernel context take an exception: esr and far as the
 * hardware would report them for the current EL; returns 0 if impossible */
int ktrap_deliver(void *uc, uint32_t esr, uint64_t far);
/* brk from the stand-in vector: 1 if it was one of ours */
int ktrap_brk(void *uc, uint32_t imm);
extern struct ktrap_stats { long delivered, resumed; } ktrap_stats;
extern int ktrap_verbose;	/* print each exception delivered */
