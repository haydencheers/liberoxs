// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: interrupts for the kernel in this process.
//
// The kernel's interrupt controller (ke/arm64/liberoxs.c) is a set of pending
// and enabled bits in kernel memory. The host is the hardware around it: the
// virtual timer (PPI 27, CNTV_CTL/CVAL, which ksys keeps), and the CPU's IRQ
// entry. A thread watches the timer's deadline and signals the kernel's thread;
// the interrupt goes in when the kernel's code runs with IRQs unmasked, the way
// the CPU takes it: ELR/SPSR saved, DAIF masked, the kernel's own IRQ vector.
// Where the signal finds the host's code instead (an emulated instruction, a
// trampoline), the interrupt waits for the next emulated instruction. While one
// waits, KiLiberoxsIrqWaiting makes the kernel's next unmask trap.
#include "kirq.h"
#include "ksys.h"
#include "kuser.h"
#include <pthread.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <unistd.h>

#define TIMER_PPI 27
#define CNTV_CTL KSYS_ENC(3, 3, 14, 3, 1)
#define CNTV_CVAL KSYS_ENC(3, 3, 14, 3, 2)
#define ELR_EL1 KSYS_ENC(3, 0, 4, 0, 1)
#define SPSR_EL1 KSYS_ENC(3, 0, 4, 0, 0)

struct kirq_stats kirq_stats;
static kirq_targets t;
static pthread_t kernel_thread;

static int timer_asserted(void)
{
	uint64_t ctl = *ksys_reg(CNTV_CTL);
	return (ctl & 1) && !(ctl & 2) && ksys_counter() >= *ksys_reg(CNTV_CVAL);
}

static int pending(void)
{
	for (int i = 0; i < KIRQ_LINES / 32; i++)
		if (t.pending[i] & t.enabled[i]) return 1;
	return 0;
}

static void latch_timer(void);

/* the CPU taking an IRQ from EL1h, if the kernel can take one now */
static void take(ucontext_t *uc)
{
	__typeof__(uc->uc_mcontext->__ss) *ss = &uc->uc_mcontext->__ss;
	uint64_t *daif = ksys_daif();
	latch_timer();
	if (!pending()) { if (t.waiting) *t.waiting = 0; return; }
	/* masked, or in the host's code: the kernel's next unmask traps (lxdaif.h) */
	if (*daif & 0x80) { if (t.waiting) *t.waiting = 1; return; }
	if (ss->__pc < t.code_lo || ss->__pc >= t.code_hi) { if (t.waiting) *t.waiting = 1; kirq_stats.deferred++; return; }
	if (t.waiting) *t.waiting = 0;
	*ksys_reg(ELR_EL1) = ss->__pc;
	*ksys_reg(SPSR_EL1) = (ss->__cpsr & 0xF0000000u) | *daif | 5;	/* EL1h */
	*daif = 0x3C0;
	ss->__pc = t.vector;
	kirq_stats.taken++;
}

static void latch_timer(void)
{
	if (timer_asserted() && !(t.pending[0] & (1u << TIMER_PPI))) {
		__atomic_fetch_or(&t.pending[0], 1u << TIMER_PPI, __ATOMIC_SEQ_CST);
		kirq_stats.timer++;
	}
}

int kirq_poll(void)
{
	latch_timer();
	return pending();
}

static void on_signal(int sig, siginfo_t *si, void *ctx)
{
	(void)sig; (void)si;
	take(ctx);
}

static void after(void *uc) { take(uc); }

/* the timer: wake the kernel's thread when the deadline passes */
static void *timer_thread(void *arg)
{
	(void)arg;
	for (;;) {
		usleep(500);
		/* a new timer interrupt, or one still waiting: the kernel may have
		 * unmasked without a trap (lxdaif.h) */
		if ((timer_asserted() && !(t.pending[0] & (1u << TIMER_PPI))) || (t.waiting && *t.waiting && pending())) {
			if (kuser_in_guest) kuser_kick();	/* a signal cannot stop the VM */
			else pthread_kill(kernel_thread, SIGUSR2);
		}
	}
	return NULL;
}

void kirq_start(const kirq_targets *targets)
{
	t = *targets;
	kernel_thread = pthread_self();
	ksys_after = after;
	struct sigaction sa = { .sa_sigaction = on_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART };
	sigaction(SIGUSR2, &sa, NULL);
	pthread_t th;
	pthread_create(&th, NULL, timer_thread, NULL);
	pthread_detach(th);
}
