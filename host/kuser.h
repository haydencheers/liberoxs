// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: user mode in a Hypervisor.framework VM (see kuser.c).
#pragma once
#include <stdint.h>

/* a thread's user-mode registers. The VM's own code loads and stores them (kuser.c, kuser_shim): keep the offsets */
typedef struct {
	uint64_t x[31], sp, pc, pstate;
	uint32_t fpcr, fpsr;	/* 272 */
	uint64_t tpidr;		/* 280: only on the way in and out; the kernel's is kcpu.tpidr */
	uint8_t v[32][16];	/* 288 */
} kuser_regs;

/* create the VM with the kernel's RAM (host address, physical address, bytes)
 * at its physical addresses; on the thread that runs the kernel */
int kuser_init(void *ram, uint64_t ram_phys, uint64_t ram_bytes);
void kuser_map(void *at, uint64_t phys, uint64_t bytes);	/* more memory, for data only; after kuser_init */
/* leave for user mode with r: the interrupted context continues in the VM
 * loop, on the host's own stack. kernel_sp is SP_EL1 for the next entry. */
void kuser_go(void *uc, const kuser_regs *r, uint64_t kernel_sp);

/* the way back into the kernel (ktrap.c): never return */
__attribute__((noreturn)) void ktrap_user_sync(const kuser_regs *r, uint64_t kernel_sp, uint32_t esr, uint64_t far);
__attribute__((noreturn)) void ktrap_user_irq(const kuser_regs *r, uint64_t kernel_sp);

/* interrupts (kirq.c): is one pending and enabled? (also latches the timer) */
int kirq_poll(void);
/* stop a processor that runs a program (kcpu.in_guest) */
void kuser_kick(int cpu);
void kuser_cpu(void);	/* this thread's virtual CPU */
/* with several processors: empty all virtual CPUs' TLBs (code: and instruction caches) */
void kuser_flush(int code);
/* what kuser_go set up, now, when already on the host's stack */
__attribute__((noreturn)) void kuser_run(void);

extern struct kuser_stats { long entries, svc, aborts, other, irqs, kicks, kicks_in_vector, host_calls, emptied_all, emptied_tlb, counter_set, broadcasts; } kuser_stats;

extern int kuser_verbose;
void kuser_report(void);
extern void (*kuser_on_program)(uint64_t root);
extern void (*kuser_on_wake)(void);
