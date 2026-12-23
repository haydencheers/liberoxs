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
#include "kemul.h"
#include "kmem.h"
#include "kcpu.h"
#include "kfast.h"
#include "ksys.h"
#include "kuser.h"
#include <pthread.h>
#include <pthread/qos.h>
#include <mach/mach.h>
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

static int timer_asserted(int cpu)
{
	uint64_t ctl = *ksys_reg_of(cpu, CNTV_CTL);
	return (ctl & 1) && !(ctl & 2) && ksys_counter() >= *ksys_reg_of(cpu, CNTV_CVAL);
}

static int pending(int cpu)	/* the first 32 are each processor's own, the devices' go to the first */
{
	if (t.own_pending[cpu] & t.own_enabled[cpu]) return 1;
	for (int i = 1; cpu == 0 && i < KIRQ_LINES / 32; i++)
		if (t.pending[i] & t.enabled[i]) return 1;
	return 0;
}

static void latch_timer(int cpu);

/*
 * The kernel finds its processor's own data in pieces of 3 to 6 instructions that must
 * not be interrupted in the middle (lxdaif.h says why, and which): if pc is inside one,
 * its start. All of them begin with mrs xN, tpidrro_el0, which nothing else has.
 */
static uint64_t restart(uint64_t pc)
{
	const uint32_t *p = (const uint32_t *)pc;
	for (int k = 1; k <= 5; k++) {
		if (((uint64_t)(p - k) ^ pc) >> 14 && !km_present((uint64_t)(p - k))) return pc;
		if ((p[-k] & ~31u) != 0xD53BD060) continue;
		const uint32_t *w = p - k;
		uint32_t at = KCPU_DAIF / 8 << 10;
		int six = (w[3] & 0xFFFFFC00) == (0xF9400000 | at) && (w[5] & 0xFFFFFC00) == (0xF9000000 | at);	/* ldr, change, str */
		return k <= (six ? 5 : 3) ? pc - (uint64_t)k * 4 : pc;
	}
	return pc;
}

/* the CPU taking an IRQ from EL1h, if the kernel can take one now */
static void take(ucontext_t *uc)
{
	__typeof__(uc->uc_mcontext->__ss) *ss = &uc->uc_mcontext->__ss;
	kcpu *c = kcpu_me();
	uint64_t *daif = &c->daif;
	latch_timer(c->no);
	if (!pending(c->no)) { c->waiting = 0; return; }
	/* masked, or in the host's code: the kernel's next unmask traps (lxdaif.h) */
	if (*daif & 0x80) { c->waiting = 1; return; }
	if (ss->__pc < t.code_lo || ss->__pc >= t.code_hi || kfast_in(ss->__pc)) { c->waiting = 1; kirq_stats.deferred++; return; }
	c->waiting = 0;
	if (c->tlbi) { c->tlbi = 0; kuser_flush(0); }	/* the thread may go on elsewhere */
	kemul_owns[c->no].held.size = 0;	/* as an exception clears the exclusive monitor */
	ss->__pc = restart(ss->__pc);
	*ksys_reg(ELR_EL1) = ss->__pc;
	*ksys_reg(SPSR_EL1) = (ss->__cpsr & 0xF0000000u) | *daif | 5;	/* EL1h */
	*daif = 0x3C0;
	ss->__pc = t.vector;
	kirq_stats.taken++;
}

static void latch_timer(int cpu)
{
	if (timer_asserted(cpu) && !(t.own_pending[cpu] & (1u << TIMER_PPI))) {
		__atomic_fetch_or(&t.own_pending[cpu], 1u << TIMER_PPI, __ATOMIC_SEQ_CST);
		kirq_stats.timer++;
	}
}

int kirq_poll(void)
{
	int cpu = kcpu_me()->no;
	if (!t.pending) return 0;
	latch_timer(cpu);
	return pending(cpu);
}

static void on_signal(int sig, siginfo_t *si, void *ctx)
{
	(void)sig; (void)si;
	KCPU_HANDLER(ctx, 0);
	take(ctx);
	KCPU_HANDLER_END();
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

/* sleep that long, or until another thread has something for this processor (kirq_wake) */
static void doze(uint64_t ns)
{
	kcpu *c = kcpu_me();
	c->sleeping = 1;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (!pending(c->no)) semaphore_timedwait(c->wake, (mach_timespec_t){ (unsigned)(ns / 1000000000ULL), (clock_res_t)(ns % 1000000000ULL) });
	c->sleeping = 0;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);	/* before looking whether something waits (take) */
}

static void wfi(void)
{
	int cpu = kcpu_me()->no;
	static uint64_t freq;
	if (!freq) __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
	latch_timer(cpu);
	if (pending(cpu)) return;
	/* the first 2 ms of an idle stretch: wait as before (work comes back
	 * soon while something is being drawn), then sleep */
	static struct { uint64_t since, last; } idles[KCPUS];
#define idle_since idles[cpu].since
#define last idles[cpu].last
	uint64_t now0 = ksys_counter();
	if (now0 - last > freq / 5000) idle_since = now0;	/* the kernel worked since the last WFI (>200 us) */
	if (now0 - idle_since < freq / 500 && !getenv_spin_off()) {
		doze(100000);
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
		doze(first);
		kirq_stats.slept_ns += first;
	} else {
		doze(50000);
	}
	last = ksys_counter();
#undef idle_since
#undef last
}

void kirq_wake(int cpu)
{
	kcpu *c = &kcpus[cpu];
	if (!c->on) return;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (c->in_guest) kuser_kick(cpu);	/* a signal cannot stop the VM */
	else if (c->sleeping) semaphore_signal(c->wake);
	else pthread_kill(c->thread, SIGUSR2);
}

/* a device line, from any host thread (input: lxinput.c's line) */
void kirq_raise(unsigned line)
{
	if (!t.pending || line >= KIRQ_LINES) return;
	__atomic_fetch_or(&t.pending[line / 32], 1u << (line % 32), __ATOMIC_SEQ_CST);
	if (t.enabled[line / 32] & (1u << (line % 32))) kirq_wake(0);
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
		for (int c = 0; c < kcpu_count; c++)
			if (kcpus[c].on && ((timer_asserted(c) && !(t.own_pending[c] & (1u << TIMER_PPI))) || ((kcpus[c].waiting || kcpus[c].in_guest) && pending(c))))
				kirq_wake(c);
	}
	return NULL;
}

void kirq_start(const kirq_targets *targets)
{
	t = *targets;
	/* the kernel's thread is the machine's CPU: keep it on the fast cores even
	 * though it now sleeps when Windows is idle (macOS moves threads that
	 * sleep often to the efficiency cores) */
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	ksys_after = after;
	if (!getenv("LIBEROXS_WFI_SPIN")) ksys_on_wfi = wfi;	/* (LIBEROXS_WFI_SPIN=1: the old 100 us, to compare) */
	struct sigaction sa = { .sa_sigaction = on_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART };
	sigaction(SIGUSR2, &sa, NULL);
	sigset_t one;	/* (a thread made in a signal handler begins with it masked) */
	sigemptyset(&one); sigaddset(&one, SIGUSR2);
	pthread_sigmask(SIG_UNBLOCK, &one, NULL);
	pthread_t th;
	pthread_create(&th, NULL, timer_thread, NULL);
	pthread_detach(th);
}
