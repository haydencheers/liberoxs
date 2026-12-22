// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: user mode in a Hypervisor.framework VM (see kuser.c).
#pragma once
#include <stdint.h>

/* a thread's user-mode registers */
typedef struct {
	uint64_t x[31], sp, pc, pstate;
	uint32_t fpcr, fpsr;
	uint8_t v[32][16];
} kuser_regs;

/* create the VM with the kernel's RAM (host address, physical address, bytes)
 * at its physical addresses; on the thread that runs the kernel */
int kuser_init(void *ram, uint64_t ram_phys, uint64_t ram_bytes);
/* leave for user mode with r: the interrupted context continues in the VM
 * loop, on the host's own stack. kernel_sp is SP_EL1 for the next entry. */
void kuser_go(void *uc, const kuser_regs *r, uint64_t kernel_sp);

/* the way back into the kernel (ktrap.c): never return */
__attribute__((noreturn)) void ktrap_user_sync(const kuser_regs *r, uint64_t kernel_sp, uint32_t esr, uint64_t far);
__attribute__((noreturn)) void ktrap_user_irq(const kuser_regs *r, uint64_t kernel_sp);

/* interrupts (kirq.c): is one pending and enabled? (also latches the timer) */
int kirq_poll(void);
/* set while the thread is inside the VM; kirq stops the VM with kuser_kick */
extern volatile int kuser_in_guest;
void kuser_kick(void);
/* what kuser_go set up, now, when already on the host's stack */
__attribute__((noreturn)) void kuser_run(void);

extern struct kuser_stats { long entries, svc, aborts, other, irqs, kicks, kicks_in_vector, host_calls, emptied_all, emptied_tlb, counter_set; } kuser_stats;

extern int kuser_verbose;
void kuser_report(void);
void kuser_use_tpidr(volatile uint64_t *where);	/* the kernel's KiLiberoxsTpidr */

