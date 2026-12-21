// SPDX-License-Identifier: GPL-2.0
/*
 * Spike, part 3: put a process's mirror back without faulting it in.
 *
 * lazy.c showed that when processes alternate at every system call, a switch
 * costs about 8.5 us, of which about 6 us is faulting the touched groups back
 * in (a signal per group). Here each process remembers the groups the kernel
 * has touched (its "kernel working set"), and a switch puts them all back
 * before the kernel runs. Ways compared, per switch, two processes alternating
 * (the worst case), with working sets of 2 to 1,024 groups:
 *
 *   refault  drop the old groups one by one; the kernel faults the new ones in
 *            (lazy.c's way)
 *   replay   drop one by one; map the new process's set with one mmap per
 *            group, no signals
 *   remap    each process has a prepared copy of its mirror at a staging
 *            address (above the user range, built once); switching = one
 *            mmap over the old span (drop) + one mach_vm_remap of the staging
 *            span onto the mirror (shares the same pages, copy = FALSE)
 *   remap1   as remap, but drop group by group
 *   remap0   as remap, with no drop: the remap overwrites the old mirror
 *
 * Same addresses in both processes, different memory: every read is checked
 * against guest RAM, writes through the mirror must reach guest RAM, and an
 * address only the other process has must fault.
 */
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define G	0x4000ULL
#define BASE	0x10000000000ULL	/* mirror: 1 TiB */
#define STAGE	0x100000000000ULL	/* staging: 16 TiB, above the 8 TiB user range */
#define SPAN	(16ULL << 30)
#define RAM	(512ULL << 20)
#define NG	(SPAN / G)
#define STRIDE	7			/* working-set groups are not neighbours */
#define ONLY0	(STRIDE * 3 + 3)	/* a group only process 0 has, inside the span */

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC_RAW, &t); return t.tv_sec * 1e9 + t.tv_nsec; }

static int ramfd;
static uint8_t *ram;
static uint64_t pa_of(int p, uint64_t i) { return ((i * 2 + p) % (RAM / G)) * G; }	/* different per process */
static int has(int p, uint64_t i) { return i < NG && (p == 0 || i != ONLY0); }

static int owner = -1, method;
static uint64_t *mapped;		/* groups in the mirror now */
static long nmapped, faults, wrong, av_got;
static sigjmp_buf av;
static volatile int in_try;

static void map_group(uint64_t base, int p, uint64_t i)
{
	if (mmap((void *)(base + i * G), G, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, ramfd, (off_t)pa_of(p, i)) == MAP_FAILED)
		perror("mmap"), exit(1);
}

static void on_fault(int sig, siginfo_t *si, void *uc)
{
	(void)uc;
	uint64_t va = (uint64_t)si->si_addr & ~(G - 1);
	if (owner >= 0 && va >= BASE && va < BASE + SPAN && has(owner, (va - BASE) / G)) {
		map_group(BASE, owner, (va - BASE) / G);
		mapped[nmapped++] = va;
		faults++;
		return;
	}
	if (in_try)
		siglongjmp(av, 1);
	signal(sig, SIG_DFL);
}

static void reserve(uint64_t at, uint64_t size)
{
	mach_vm_address_t a = at;
	if (mach_vm_allocate(mach_task_self(), &a, size, VM_FLAGS_FIXED))
		fprintf(stderr, "cannot reserve 0x%llx\n", at), exit(1);
	mach_vm_protect(mach_task_self(), a, size, 1, VM_PROT_NONE);
	mach_vm_protect(mach_task_self(), a, size, 0, VM_PROT_NONE);
}

static void none(uint64_t at, uint64_t size)
{
	mmap((void *)at, size, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
}

/* the working set: groups 0, 7, 14, ... (and ONLY0 for process 0) */
static int nws;
static uint64_t ws_idx(int k) { return (uint64_t)k * STRIDE; }
static uint64_t span_lo, span_hi;	/* mirror span covering a working set */

static void prepare_staging(int p)
{
	none(STAGE + p * SPAN, SPAN);
	for (int k = 0; k < nws; k++)
		map_group(STAGE + p * SPAN, p, ws_idx(k));
	if (p == 0)
		map_group(STAGE, 0, ONLY0);
}

static void switch_to(int p)
{
	if (owner == p)
		return;
	switch (method) {
	case 0:	/* refault */
	case 1:	/* replay */
		for (long i = 0; i < nmapped; i++)
			none(mapped[i], G);
		nmapped = 0;
		owner = p;
		if (method == 1)
			for (int k = 0; k < nws; k++) {
				map_group(BASE, p, ws_idx(k));
				mapped[nmapped++] = BASE + ws_idx(k) * G;
			}
		break;
	case 2:	/* remap, drop by one mmap */
	case 3:	/* remap, drop group by group */
	case 4:	/* remap over the old one: no separate drop */
		if (method == 2)
			none(BASE + span_lo, span_hi - span_lo);
		else if (method == 3)
			for (long i = 0; i < nmapped; i++)
				none(mapped[i], G);
		nmapped = 0;
		owner = p;
		{
			mach_vm_address_t to = BASE + span_lo;
			vm_prot_t cur, max;
			kern_return_t kr = mach_vm_remap(mach_task_self(), &to, span_hi - span_lo, 0,
							 VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
							 STAGE + p * SPAN + span_lo, FALSE, &cur, &max, VM_INHERIT_NONE);
			if (kr)
				fprintf(stderr, "remap: %s\n", mach_error_string(kr)), exit(1);
		}
		for (int k = 0; k < nws; k++)
			mapped[nmapped++] = BASE + ws_idx(k) * G;
		break;
	}
}

/* the system call: the kernel reads every group of the working set */
static void kernel_touch(int p)
{
	for (int k = 0; k < nws; k++) {
		uint64_t i = ws_idx(k);
		wrong += *(volatile uint8_t *)(BASE + i * G + 8) != ram[pa_of(p, i) + 8];
	}
}

static void checks(void)
{
	/* write through the mirror, see it in guest RAM; the other process's data unchanged */
	switch_to(0);
	kernel_touch(0);
	*(volatile uint8_t *)(BASE + 9) = 0x5A;
	wrong += ram[pa_of(0, 0) + 9] != 0x5A;
	(void)*(volatile uint8_t *)(BASE + ONLY0 * G);	/* process 0 has it */
	switch_to(1);
	wrong += *(volatile uint8_t *)(BASE + 9) != ram[pa_of(1, 0) + 9];
	in_try = 1;
	if (!sigsetjmp(av, 1))
		(void)*(volatile uint8_t *)(BASE + ONLY0 * G);	/* process 1 does not */
	else
		av_got++;
	in_try = 0;
}

static const char *names[] = { "refault", "replay", "remap", "remap1", "remap0" };

int main(void)
{
	reserve(BASE, SPAN);
	reserve(STAGE, 2 * SPAN);
	char name[] = "/tmp/liberoxs-ram-XXXXXX";
	ramfd = mkstemp(name);
	unlink(name);
	if (ramfd < 0 || ftruncate(ramfd, RAM))
		return perror("ram"), 1;
	ram = mmap(NULL, RAM, PROT_READ | PROT_WRITE, MAP_SHARED, ramfd, 0);
	srand(1);
	for (uint64_t i = 0; i < RAM; i += 64)
		ram[i + 8] = (uint8_t)rand();
	mapped = calloc(NG, sizeof(*mapped));
	struct sigaction sa = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_NODEFER };
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);

	printf("Two processes alternate at every system call; each call the kernel reads its whole\n");
	printf("working set. Microseconds per switch (switch + reads), best of 5 runs of 2,000 switches.\n\n");
	printf("%10s", "groups");
	for (int m = 0; m < 5; m++)
		printf("%11s", names[m]);
	printf("%13s\n", "no switch");
	int sizes[] = { 1, 2, 4, 16, 64, 256, 1024 };
	int checks_run = 0;
	for (int s = 0; s < 7; s++) {
		nws = sizes[s];
		span_lo = 0;
		span_hi = (ws_idx(nws - 1) > ONLY0 ? ws_idx(nws - 1) : ONLY0) * G + G;
		prepare_staging(0);
		prepare_staging(1);
		printf("%10d", nws);
		for (method = 0; method < 5; method++) {
			double best = 1e18;
			for (int rep = 0; rep < 5; rep++) {
				switch_to(0);
				kernel_touch(0);
				int sw = 2000;
				double t = now();
				for (int r = 1; r <= sw; r++) {
					switch_to(r & 1);
					kernel_touch(r & 1);
				}
				double d = (now() - t) / sw;
				if (d < best)
					best = d;
			}
			printf("%11.2f", best / 1e3);
			checks();
			checks_run++;
		}
		/* the floor: the same reads with no switch at all */
		double t = now();
		for (int r = 0; r < 2000; r++)
			kernel_touch(1);
		printf("%13.2f\n", (now() - t) / 2000 / 1e3);
	}
	/* where remap's time goes, 256 groups */
	{
		nws = 256;
		span_lo = 0;
		span_hi = ws_idx(nws - 1) * G + G;
		prepare_staging(0);
		prepare_staging(1);
		method = 2;
		double t_drop = 0, t_remap = 0, t_first = 0, t_again = 0, t_will = 0;
		int n = 400;
		for (int r = 1; r <= n; r++) {
			int p = r & 1;
			double t = now();
			none(BASE + span_lo, span_hi - span_lo);
			double t1 = now();
			mach_vm_address_t to = BASE + span_lo;
			vm_prot_t cur, max;
			mach_vm_remap(mach_task_self(), &to, span_hi - span_lo, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
				      mach_task_self(), STAGE + p * SPAN, FALSE, &cur, &max, VM_INHERIT_NONE);
			owner = p;
			double t2 = now();
			if (r > n / 2)	/* second half: ask the kernel to fill the page tables first */
				madvise((void *)(BASE + span_lo), span_hi - span_lo, MADV_WILLNEED);
			double t3 = now();
			kernel_touch(p);
			double t4 = now();
			kernel_touch(p);
			double t5 = now();
			t_drop += t1 - t; t_remap += t2 - t1;
			if (r > n / 2) t_will += t3 - t2;
			if (r <= n / 2) t_first += t4 - t3; else t_again += t4 - t3;
			(void)t5;
		}
		nmapped = 0;
		owner = -1;
		printf("\n256 groups, remap's parts (us per switch): drop %.1f, remap %.1f, kernel's first reads %.1f;\n"
		       "with madvise(WILLNEED) first: %.1f for madvise, then reads %.1f\n",
		       t_drop / n / 1e3, t_remap / n / 1e3, t_first / (n / 2) / 1e3, t_will / (n / 2) / 1e3, t_again / (n / 2) / 1e3);
	}
	printf("\nwrong values: %ld; the other process's address faulted %ld of %d times\n", wrong, av_got, checks_run);
	return wrong || av_got != checks_run;
}
