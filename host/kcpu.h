// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: what each Windows processor has of its own (kcpu.c).
//
// A Windows processor is a thread of this process, with one virtual CPU of the VM.
// The kernel's code finds the processor it runs on by its thread: TPIDRRO_EL0 points
// to the thread's pthread_getspecific values, and two keys with fixed numbers hold
// the kernel's PCR and this block. The kernel's side is
// sdk/include/libernt/arm64/lxdaif.h (overlay): keep the offsets in step.
#pragma once
#include <stdint.h>
#include <mach/mach.h>
#include <pthread.h>

#define KCPUS 8			/* at most (LIBEROXS_CPUS in liberoxs.c) */
#define KCPU_KEY 400
#define KPCR_KEY 401
#define KCPU_SLOT (KCPU_KEY * 8)
#define KPCR_SLOT (KPCR_KEY * 8)

typedef struct kcpu {
	uint64_t el1[2048];	/* 0x0000: system registers with op0 = 3, op1 = 0, by CRn:CRm:op2 */
	uint64_t daif;		/* 0x4000: PSTATE.DAIF */
	uint64_t waiting;	/* 0x4008: an interrupt waits for the kernel to unmask */
	uint64_t tpidr;		/* 0x4010: the user thread's TPIDR_EL0 */
	uint64_t mask;		/* 0x4018: the interrupt controller's mask (the kernel's alone) */
	void *fast;		/* 0x4020: the look-up table in use (kfast.c) */
	uint8_t *stack_top;	/* 0x4028: the host's stack, for the way to user mode (ktrap_asm.S) */
	uint8_t fp[144];	/* 0x4030: q8-q15, FPCR, FPSR on that way */
	uint64_t tlbi;		/* 0x40C0: it did a TLBI that programs' processors have not seen yet (kpatch.c) */
	/* the host's alone: */
	int no;
	int on;			/* it runs */
	pthread_t thread;
	mach_port_t port;
	void *slots;		/* its pthread_getspecific values: TPIDRRO_EL0 */
	void *volatile uc;	/* in a signal handler: what it interrupted */
	volatile int clean;	/* ... and that is at an instruction of the kernel's, holding nothing from the look-up table */
	volatile int in_host;	/* it runs the host's loop for programs (kuser.c), or on the way there */
	volatile int in_guest;	/* it runs a program */
	volatile int sleeping;	/* WFI (kirq.c) */
	int woke;		/* since the last WFI no program has run (LIBEROXS_WAKES) */
	semaphore_t wake;
} __attribute__((aligned(16384))) kcpu;

#define KCPU_DAIF 0x4000
#define KCPU_WAITING 0x4008
#define KCPU_TPIDR 0x4010
#define KCPU_FAST 0x4020
#define KCPU_TLBI 0x40C0
_Static_assert(__builtin_offsetof(kcpu, daif) == KCPU_DAIF && __builtin_offsetof(kcpu, waiting) == KCPU_WAITING &&
	       __builtin_offsetof(kcpu, tpidr) == KCPU_TPIDR && __builtin_offsetof(kcpu, fast) == KCPU_FAST &&
	       __builtin_offsetof(kcpu, stack_top) == 0x4028 && __builtin_offsetof(kcpu, fp) == 0x4030 && __builtin_offsetof(kcpu, tlbi) == KCPU_TLBI, "ktrap_asm.S, kfast_asm.S and the kernel know these");

extern kcpu kcpus[KCPUS];
extern int kcpu_count;		/* processors Windows may start (LIBEROXS_CPUS) */

static inline void *kcpu_slot(unsigned slot)
{
	uint64_t t;
	__asm__("mrs %0, tpidrro_el0" : "=r"(t));
	return *(void **)((t & ~7ULL) + slot);
}
/* this thread's processor; the first one's for the host's other threads */
static inline kcpu *kcpu_me(void)
{
	kcpu *c = kcpu_slot(KCPU_SLOT);
	return c ? c : &kcpus[0];
}
static inline uint64_t kcpu_pcr(void) { return (uint64_t)kcpu_slot(KPCR_SLOT); }

void kcpu_init(void);		/* the two keys, before anything else; this thread is processor 0 */
void kcpu_be(int no);		/* this thread is that processor */
/* start the next one, at pc with that stack and first argument; 0: there are no more */
int kcpu_start(uint64_t pc, uint64_t sp, uint64_t arg);

/* One lock for the host's own tables (mirrors, look-up tables, stubs), and for changing
 * them under the kernel's feet. A thread may take it again. */
extern struct kcpu_stats { long locks, slept, settled, stopped; } kcpu_stats;
void kcpu_lock_(void);
void kcpu_unlock_(void);
static inline void kcpu_lock(void) { if (kcpu_count > 1) kcpu_lock_(); }
static inline void kcpu_unlock(void) { if (kcpu_count > 1) kcpu_unlock_(); }

/* the host's side of the devices and the console: one processor at a time (taken before the lock above) */
void kcpu_devices(int take);

/* The processors in `mask` may be in the middle of an access whose page they looked up
 * before it was taken out of their table: return when none is any more (host: the page) */
void kcpu_settle(unsigned mask);

/* a signal handler begins and ends: whatever it interrupted is first
 * brought back to an instruction of the kernel's (kfast_undo) */
#define KCPU_HANDLER(uc_, sync) \
	kcpu *me_ = kcpu_me(); int outer_ = !me_->uc; \
	if (outer_) { me_->clean = 0; __atomic_store_n(&me_->uc, (void *)(uc_), __ATOMIC_SEQ_CST); \
		me_->clean = kfast_undo(&((ucontext_t *)(uc_))->uc_mcontext->__ss, sync); }
#define KCPU_HANDLER_END() do { if (outer_) { me_->clean = 0; __atomic_store_n(&me_->uc, NULL, __ATOMIC_SEQ_CST); __atomic_thread_fence(__ATOMIC_SEQ_CST); } } while (0)
