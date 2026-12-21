// SPDX-License-Identifier: GPL-2.0
/*
 * Spike, part 2: lazy process switch for the mirror (see README.md).
 *
 * The NT kernel runs in the macOS process and uses user pointers directly; the
 * current process's memory is "mirrored" there at its own addresses, mapped on
 * first touch. mirror.c measured that dropping the mirror costs about 0.7 us
 * per mirrored 16 KiB group. Dropping it at every context switch (eager) pays
 * that even when nothing will touch user memory before the next switch.
 *
 * Lazy: a switch only changes `current`. The mirror keeps belonging to its
 * owner, and is dropped at the next kernel entry that may touch user memory
 * (a system call, here) made for a process other than the owner. Timer
 * interrupts, kernel worker threads and idle never touch user memory, so they
 * never drop it, and switching back to the owner then costs nothing.
 *
 * All pretend processes use the SAME virtual addresses with DIFFERENT guest
 * physical memory (as Windows processes do), so a stale mirror would give
 * wrong data, not a crash: every kernel read is checked against guest RAM, and
 * a process touching an address only another process has must fault.
 *
 * No ReactOS, no VM: the scheduler and "system calls" are simulated.
 */
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define G	0x4000ULL
#define BASE	0x10000000000ULL	/* 1 TiB: above all of macOS's own */
#define SPAN	(64ULL << 30)
#define RAM	(512ULL << 20)
#define NPROC	4
#define NGRP	4096			/* groups per process (64 MiB each) */
#define MAXMAP	(NGRP * NPROC)

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC_RAW, &t); return t.tv_sec * 1e9 + t.tv_nsec; }

static int ramfd;
static uint8_t *ram;
/* process p has group i at BASE + i*G -> pa[p][i]; group NGRP-1 exists only in process 0 */
static uint64_t pa[NPROC][NGRP];
static int ngrp[NPROC];

static int owner = -1;			/* whose memory the mirror shows */
static uint64_t mapped[MAXMAP];
static int nmapped;
static long faults, drops, dropped_groups, wrong, av_expected, av_got;
static double t_drop;

static sigjmp_buf av;			/* stands for the NT kernel's __try: STATUS_ACCESS_VIOLATION */
static volatile int in_try;

static void on_fault(int sig, siginfo_t *si, void *uc)
{
	(void)uc;
	uint64_t va = (uint64_t)si->si_addr & ~(G - 1);
	if (owner >= 0 && va >= BASE && va < BASE + SPAN) {
		uint64_t i = (va - BASE) / G;
		if (i < (uint64_t)ngrp[owner] &&
		    mmap((void *)va, G, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, ramfd, (off_t)pa[owner][i]) != MAP_FAILED) {
			mapped[nmapped++] = va;
			faults++;
			return;
		}
	}
	if (in_try)
		siglongjmp(av, 1);
	signal(sig, SIG_DFL);
}

static void drop(void)
{
	double t = now();
	for (int i = 0; i < nmapped; i++)
		mmap((void *)mapped[i], G, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
	t_drop += now() - t;
	drops++;
	dropped_groups += nmapped;
	nmapped = 0;
	owner = -1;
}

/* ---- the simulated kernel ---- */
static int lazy;
static int current;			/* -1: kernel thread or idle */

static void context_switch(int to)
{
	current = to;
	if (!lazy && owner >= 0 && owner != to)
		drop();
	if (!lazy && to >= 0)
		owner = to;
}

/* a system call that reads `n` user groups starting at group `g` */
static void syscall_touch(int g, int n)
{
	if (lazy && owner != current) {	/* the one check lazy adds, at kernel entry */
		if (owner >= 0)
			drop();
	}
	owner = current;
	for (int k = 0; k < n; k++) {
		int i = (g + k) % (ngrp[current] - 1);
		volatile uint8_t *u = (uint8_t *)(BASE + i * G + 8);
		wrong += *u != ram[pa[current][i] + 8];
	}
}

/* a process asks the kernel to read an address it does not have */
static void syscall_bad_pointer(void)
{
	syscall_touch(0, 0);		/* kernel entry */
	av_expected++;
	in_try = 1;
	if (!sigsetjmp(av, 1))
		(void)*(volatile uint8_t *)(BASE + (NGRP - 1) * G);
	else
		av_got++;
	in_try = 0;
}

static void timer_tick_to_kernel_thread(int back_to)	/* interrupt, worker thread runs, back */
{
	context_switch(-1);
	context_switch(back_to);
}

/* ---- workloads ---- */
typedef void (*workload)(int iters);

static void w_alone(int iters)		/* one busy process, timer and kernel threads in between */
{
	context_switch(0);
	for (int r = 0; r < iters; r++) {
		syscall_touch(r * 3, 2);
		timer_tick_to_kernel_thread(0);
	}
}

static void w_pingpong(int iters)	/* client/server: switch at every system call (worst case) */
{
	for (int r = 0; r < iters; r++) {
		context_switch(r & 1);
		syscall_touch(r * 3, 2);
		if (r & 1)		/* process 1 passes process 0's address */
			syscall_bad_pointer();
	}
}

static void w_slices(int iters)	/* two busy processes time-sliced: 50 syscalls per slice, ticks inside */
{
	for (int r = 0; r < iters; r++) {
		int p = (r / 50) & 1;
		if (r % 50 == 0)
			context_switch(p);
		syscall_touch((r * 7) % 64, 2);
		if (r % 10 == 0)
			timer_tick_to_kernel_thread(p);
		if (p == 1 && r % 50 == 1)
			syscall_bad_pointer();
	}
}

static void w_bigread(int iters)	/* process 0 reads 1,000 groups at once now and then; 1 and 2 do small calls */
{
	for (int r = 0; r < iters; r++) {
		int p = r % 3;
		context_switch(p);
		syscall_touch(r, p == 0 && r % 30 == 0 ? 1000 : 2);
		timer_tick_to_kernel_thread(p);
	}
}

static void w_interactive(int iters)	/* one app runs, 3 background processes wake rarely (1 in 100) */
{
	for (int r = 0; r < iters; r++) {
		if (r % 100 == 50) {
			int p = 1 + (r / 100) % 3;
			context_switch(p);
			syscall_touch(r, 2);
			syscall_bad_pointer();
		}
		context_switch(0);
		syscall_touch(r, 3);
		timer_tick_to_kernel_thread(0);
	}
}

static void run(const char *name, workload w, int iters)
{
	double res[2][4];
	for (lazy = 0; lazy < 2; lazy++) {
		double best = 1e18;
		for (int rep = 0; rep < 5; rep++) {
			if (owner >= 0)
				drop();
			faults = drops = dropped_groups = 0;
			t_drop = 0;
			double t = now();
			w(iters);
			double d = now() - t;
			if (d < best) {
				best = d;
				res[lazy][0] = d;
				res[lazy][1] = (double)drops;
				res[lazy][2] = (double)faults;
				res[lazy][3] = t_drop;
			}
		}
	}
	printf("%-12s eager: %8.1f ms total, %6.0f drops, %7.0f faults, %7.1f ms dropping | "
	       "lazy: %8.1f ms, %6.0f drops, %7.0f faults, %7.1f ms dropping | %5.2fx\n",
	       name, res[0][0] / 1e6, res[0][1], res[0][2], res[0][3] / 1e6,
	       res[1][0] / 1e6, res[1][1], res[1][2], res[1][3] / 1e6, res[0][0] / res[1][0]);
}

int main(void)
{
	mach_vm_address_t r = BASE;
	if (mach_vm_allocate(mach_task_self(), &r, SPAN, VM_FLAGS_FIXED))
		return fprintf(stderr, "cannot reserve 1 TiB + 64 GiB\n"), 1;
	mach_vm_protect(mach_task_self(), r, SPAN, 1, VM_PROT_NONE);
	mach_vm_protect(mach_task_self(), r, SPAN, 0, VM_PROT_NONE);

	char name[] = "/tmp/liberoxs-ram-XXXXXX";
	ramfd = mkstemp(name);
	unlink(name);
	if (ramfd < 0 || ftruncate(ramfd, RAM))
		return perror("ram"), 1;
	ram = mmap(NULL, RAM, PROT_READ | PROT_WRITE, MAP_SHARED, ramfd, 0);
	srand(1);
	for (uint64_t i = 0; i < RAM; i += 64)
		ram[i + 8] = (uint8_t)rand();
	/* every process: same addresses, its own physical groups, all different */
	for (int p = 0; p < NPROC; p++) {
		ngrp[p] = p == 0 ? NGRP : NGRP - 1;	/* the last group is process 0's only */
		for (int i = 0; i < ngrp[p]; i++)
			pa[p][i] = (uint64_t)(p * NGRP + i) * G;
	}

	struct sigaction sa = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_NODEFER };
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);

	printf("Same virtual addresses in every process, different memory; times best of 5.\n");
	printf("Each syscall reads 2-3 user groups (1,000 for a big read); a timer tick runs a kernel thread.\n\n");
	run("alone", w_alone, 20000);
	run("ping-pong", w_pingpong, 20000);
	run("slices", w_slices, 20000);
	run("big read", w_bigread, 3000);
	run("interactive", w_interactive, 20000);
	printf("\nwrong values read through the mirror: %ld\n", wrong);
	printf("bad pointers: %ld expected to fault, %ld did\n", av_expected, av_got);
	return wrong || av_got != av_expected;
}
