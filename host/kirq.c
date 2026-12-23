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
#include "kfast.h"
#include "ksys.h"
#include "kuser.h"
#include <pthread.h>
#include <pthread/qos.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <stdlib.h>
#include <time.h>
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
	if (ss->__pc < t.code_lo || ss->__pc >= t.code_hi || kfast_in(ss->__pc)) { if (t.waiting) *t.waiting = 1; kirq_stats.deferred++; return; }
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

/*
 * WFI: sleep until the timer's deadline, or until an interrupt waits. The
 * timer thread's signal, or a device's (kirq_raise), ends the sleep early. At most 10 ms at a time, to be safe. (It used to sleep
 * 100 us and return: an idle Windows went round its idle loop about 3,000
 * times a second, each time with traps.)
 */
static int getenv_spin_off(void)
{
	static int v = -1;
	if (v < 0) v = getenv("LIBEROXS_WFI_NOSPIN") != NULL;	/* (to compare) */
	return v;
}

static void wfi(void)
{
	static uint64_t freq;
	if (!freq) __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
	latch_timer();
	if (pending()) return;
	/* the first 2 ms of an idle stretch: wait as before (work comes back
	 * soon while something is being drawn), then sleep */
	static uint64_t idle_since, last;
	uint64_t now0 = ksys_counter();
	if (now0 - last > freq / 5000) idle_since = now0;	/* the kernel worked since the last WFI (>200 us) */
	if (now0 - idle_since < freq / 500 && !getenv_spin_off()) {
		usleep(100);
		last = ksys_counter();
		return;
	}
	uint64_t ctl = *ksys_reg(CNTV_CTL), now = ksys_counter(), ns = 10000000;
	if ((ctl & 1) && !(ctl & 2)) {
		uint64_t cval = *ksys_reg(CNTV_CVAL);
		if (cval <= now) return;
		uint64_t until = (cval - now) * 1000000000ULL / freq;
		if (until < ns) ns = until;
	}
	/* macOS may wake a sleep late (timer coalescing): sleep to 0.3 ms before
	 * the deadline, then the old short waits until it */
	if (ns > 300000) {
		uint64_t first = ns - 300000;
		struct timespec ts = { (time_t)(first / 1000000000ULL), (long)(first % 1000000000ULL) };
		nanosleep(&ts, NULL);
		kirq_stats.slept_ns += first;
	} else {
		usleep(50);
	}
	last = ksys_counter();
}

static void wake(void)
{
	if (kuser_in_guest) kuser_kick();	/* a signal cannot stop the VM */
	else pthread_kill(kernel_thread, SIGUSR2);
}

/* a device line, from any host thread (input: lxinput.c's line) */
void kirq_raise(unsigned line)
{
	if (!t.pending || line >= KIRQ_LINES) return;
	__atomic_fetch_or(&t.pending[line / 32], 1u << (line % 32), __ATOMIC_SEQ_CST);
	if (t.enabled[line / 32] & (1u << (line % 32))) wake();
}

/* level-triggered lines: each raised again while its device has work */
static struct { unsigned line; int (*asserted)(void); } levels[4];
static int nlevels;
void kirq_level(unsigned line, int (*asserted)(void))
{
	if (nlevels < 4) { levels[nlevels].line = line; levels[nlevels].asserted = asserted; __atomic_store_n(&nlevels, nlevels + 1, __ATOMIC_RELEASE); }
}

/* the timer: wake the kernel's thread when the deadline passes */
static void *timer_thread(void *arg)
{
	(void)arg;
	for (;;) {
		usleep(500);
		for (int i = 0, n = __atomic_load_n(&nlevels, __ATOMIC_ACQUIRE); i < n; i++)
			if (levels[i].asserted() && !(t.pending[levels[i].line / 32] & (1u << (levels[i].line % 32))))
				kirq_raise(levels[i].line);
		/* a new timer interrupt, or one still waiting: the kernel may have
		 * unmasked without a trap (lxdaif.h) */
		if ((timer_asserted() && !(t.pending[0] & (1u << TIMER_PPI))) || (t.waiting && *t.waiting && pending()))
			wake();
	}
	return NULL;
}

void kirq_start(const kirq_targets *targets)
{
	t = *targets;
	kernel_thread = pthread_self();
	/* the kernel's thread is the machine's CPU: keep it on the fast cores even
	 * though it now sleeps when Windows is idle (macOS moves threads that
	 * sleep often to the efficiency cores) */
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	ksys_after = after;
	if (!getenv("LIBEROXS_WFI_SPIN")) ksys_on_wfi = wfi;	/* (LIBEROXS_WFI_SPIN=1: the old 100 us, to compare) */
	struct sigaction sa = { .sa_sigaction = on_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART };
	sigaction(SIGUSR2, &sa, NULL);
	pthread_t th;
	pthread_create(&th, NULL, timer_thread, NULL);
	pthread_detach(th);
}
