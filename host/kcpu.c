// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: what each Windows processor has of its own (see kcpu.h)
#include "kcpu.h"
#include "kfast.h"
#include "kmem.h"
#include "ksys.h"
#include "kuser.h"
#include <os/lock.h>
#include <pthread/qos.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

kcpu kcpus[KCPUS];
int kcpu_count = 1;

/* pthread keys are given out by number, the lowest free one first: take them until the two
 * we want have come, then give the others back */
void kcpu_init(void)
{
	pthread_key_t k[512];
	int n = 0, got = 0;
	while (n < 512 && got < 2 && !pthread_key_create(&k[n], NULL)) {
		if (k[n] == KCPU_KEY || k[n] == KPCR_KEY) got++;
		else n++;
	}
	while (n) pthread_key_delete(k[--n]);
	if (got < 2) { fprintf(stderr, "kcpu: pthread keys %d and %d are taken\n", KCPU_KEY, KPCR_KEY); exit(1); }
	for (int i = 0; i < KCPUS; i++) { kcpus[i].no = i; kcpus[i].daif = 0x3C0; }
	kcpu_be(0);
	if (kcpu_slot(KCPU_SLOT) != &kcpus[0]) { fprintf(stderr, "kcpu: macOS keeps a thread's values elsewhere\n"); exit(1); }
}

void kcpu_be(int no)
{
	kcpu *c = &kcpus[no];
	/* zeroes for a PCR until KiInitializeSystem has its own */
	void *pcr = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	pthread_setspecific(KCPU_KEY, c);
	pthread_setspecific(KPCR_KEY, pcr);
	c->thread = pthread_self();
	{ uint64_t t; __asm__("mrs %0, tpidrro_el0" : "=r"(t)); c->slots = (void *)(t & ~7ULL); }
	c->port = pthread_mach_thread_np(pthread_self());
	semaphore_create(mach_task_self(), &c->wake, SYNC_POLICY_FIFO, 0);
	__atomic_store_n(&c->on, 1, __ATOMIC_SEQ_CST);
}

/* ---- another processor ---- */

static struct { uint64_t pc, sp, arg; } begins[KCPUS];
static void *begin(void *arg)
{
	int no = (int)(intptr_t)arg;
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	kcpu_be(no);
	ksys_stack();
	kfast_start();
	kuser_cpu();
	sigset_t none;	/* (the thread was made in a signal handler) */
	sigemptyset(&none);
	pthread_sigmask(SIG_SETMASK, &none, NULL);
	register uint64_t x0 __asm__("x0") = begins[no].arg;
	__asm__ volatile("mov sp, %1\n mov x29, #0\n mov x30, #0\n br %2" :: "r"(x0), "r"(begins[no].sp), "r"(begins[no].pc) : "memory");
	__builtin_unreachable();
}

int kcpu_start(uint64_t pc, uint64_t sp, uint64_t arg)
{
	static int next = 1;
	pthread_t th;
	if (next >= kcpu_count) return 0;
	ksys_like_first(next);
	kcpus[next].daif = 0x3C0;
	begins[next].pc = pc; begins[next].sp = sp; begins[next].arg = arg;
	if (pthread_create(&th, NULL, begin, (void *)(intptr_t)next)) return 0;
	pthread_detach(th);
	fprintf(stderr, "processor %d started\n", next);
	next++;
	return 1;
}

/* ---- the lock ---- */

static os_unfair_lock one = OS_UNFAIR_LOCK_INIT;
static volatile uint64_t owner;
static int depth;
struct kcpu_stats kcpu_stats;
static uint64_t self(void) { uint64_t t; __asm__("mrs %0, tpidrro_el0" : "=r"(t)); return t; }

void kcpu_lock_(void)
{
	if (owner == self()) { depth++; return; }
	int got = 0;
	for (int i = 0; i < 2000 && !(got = os_unfair_lock_trylock(&one)); i++) __asm__("yield");
	if (!got) { kcpu_stats.slept++; os_unfair_lock_lock(&one); }
	owner = self();
	depth = 1;
	kcpu_stats.locks++;
}
void kcpu_unlock_(void)
{
	if (--depth) return;
	owner = 0;
	os_unfair_lock_unlock(&one);
}

static pthread_mutex_t devices = PTHREAD_MUTEX_INITIALIZER;
void kcpu_devices(int take)
{
	if (kcpu_count == 1) return;
	if (take) pthread_mutex_lock(&devices); else pthread_mutex_unlock(&devices);
}

/* ---- is any processor still using what was looked up? ---- */

extern const uint64_t kfast_pieces[9];
extern uint32_t kx_sync_trampoline[], kx_end[];

/* Only looked at, never changed: thread_set_state on these threads damages them, even with
 * the very state thread_get_state gave (measured: 4 processors starting programs crash in
 * most runs with it, in none without).
 * Where a stopped processor is. 1: it holds nothing; 0: look again later. seen: the two
 * pages of the piece of a copy it was in before */
static int settled(kcpu *c, uint64_t seen[2])
{
	_STRUCT_ARM_THREAD_STATE64 ss;
	mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
	int r = 0;
	if (thread_suspend(c->port) != KERN_SUCCESS) return 0;
	kcpu_stats.stopped++;
	if (thread_get_state(c->port, ARM_THREAD_STATE64, (thread_state_t)&ss, &n) != KERN_SUCCESS) goto out;
	uint64_t pc = ss.__pc;
	if (c->uc) goto out;	/* a handler began in between */
	if (kfast_in(pc)) r = !kfast_holds(pc);
	else if (pc >= KM_KSEG0_BASE) r = 1;
	else if (pc >= (uint64_t)kx_sync_trampoline && pc < (uint64_t)kx_end) r = 1;
	else if (pc >= (uint64_t)kfast_copy_forward && pc < (uint64_t)kfast_copy_end) {
		r = 1;
		for (int i = 0; i < 9; i += 3) {
			if (pc < kfast_pieces[i] || pc >= kfast_pieces[i + 2]) continue;
			r = 0;
			if (pc < kfast_pieces[i + 1]) break;	/* looking up */
			uint64_t a = (ss.__x[1] - ss.__x[13]) >> 12, b = (ss.__x[3] - ss.__x[14]) >> 12;
			if (!seen[0]) { seen[0] = a | 1ULL << 63; seen[1] = b; }
			else r = seen[0] != (a | 1ULL << 63) || seen[1] != b;	/* it has looked up again since */
		}
	}	/* else on its way into a handler or out of the host's loop */
out:
	thread_resume(c->port);
	return r;
}

void kcpu_settle(unsigned mask)
{
	int me = kcpu_me()->no;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	for (int i = 0; i < kcpu_count; i++) {
		kcpu *c = &kcpus[i];
		uint64_t seen[2] = { 0, 0 };
		if (i == me || !(mask >> i & 1) || !c->on) continue;
		for (long tries = 0; ; tries++) {
			if (c->in_host || (c->uc && c->clean)) break;
			if (!c->uc && settled(c, seen)) break;
			if (tries > 100) usleep(10); else __asm__("yield");
			if (tries == 200000) fprintf(stderr, "kcpu: processor %d does not come to rest\n", i);
		}
		kcpu_stats.settled++;
	}
}
