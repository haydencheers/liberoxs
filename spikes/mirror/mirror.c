// SPDX-License-Identifier: GPL-2.0
/*
 * Spike: can a macOS process show a Windows program's memory at the program's
 * own addresses, so that NT kernel code may use user pointers directly?
 * (docs/brainstorm.md, problem 1; route A of problem 2: 4 KiB pages in groups
 * of four, so every host mapping is one 16 KiB piece.) No ReactOS, no VM.
 *
 *  1. Survey: what macOS already has in the Windows user range
 *     (0x10000 .. 8 TiB, as ReactOS arm64; and .. 128 TiB, as Windows 10+),
 *     and the highest address a process may use.
 *  2. Reserve the free parts of the 8 TiB range (PROT_NONE).
 *  3. "Guest RAM": one shared memory file, mapped once as the VM would see it.
 *     A pretend Windows process maps 16 KiB groups of it at its own addresses.
 *  4. Mirror: the kernel side touches a user address; the fault handler finds
 *     the group in the process's table and maps it there, the access retries.
 *     Checked both ways against the guest-RAM view. Timed.
 *  5. Process switch: drop every mirrored group (one mmap over the range).
 *     Timed with 10 to 20,000 groups mapped.
 *  6. A host system call given an unmapped user pointer (EFAULT, no fault).
 */
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define G		0x4000ULL			/* host page: a group of four 4 KiB pages */
#define USER_LO		0x10000ULL
#define USER_HI_ROS	0x7FFFFFF0000ULL		/* ReactOS arm64 MI_USER_PROBE_ADDRESS */
#define USER_HI_WIN	0x7FFFFFFF0000ULL		/* Windows 10+, 128 TiB */
#define RAM		(512ULL << 20)

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC_RAW, &t); return t.tv_sec * 1e9 + t.tv_nsec; }

/* ---- 1. survey ---- */
static void survey(void)
{
	mach_vm_address_t a = 0;
	mach_vm_size_t sz;
	uint64_t in_ros = 0, in_win = 0, top = 0;
	int n = 0;
	static uint64_t plo, phi;

	printf("1. What macOS has mapped in this process (merged regions):\n");
	for (;;) {
		vm_region_basic_info_data_64_t info;
		mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
		mach_port_t obj;
		if (mach_vm_region(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj))
			break;
		uint64_t lo = a, hi = a + sz;
		top = hi;
		/* merge adjacent regions for printing */
		if (n && lo <= phi + 0x100000000ULL) {
			phi = hi;
		} else {
			if (n)
				printf("   0x%013llx - 0x%013llx  %8.2f GiB\n", plo, phi, (phi - plo) / 1073741824.0);
			plo = lo;
			phi = hi;
		}
		n++;
		uint64_t l = lo > USER_LO ? lo : USER_LO;
		if (hi > l && l < USER_HI_ROS)
			in_ros += (hi < USER_HI_ROS ? hi : USER_HI_ROS) - l;
		if (hi > l && l < USER_HI_WIN)
			in_win += (hi < USER_HI_WIN ? hi : USER_HI_WIN) - l;
		a = hi;
	}
	printf("   0x%013llx - 0x%013llx  %8.2f GiB\n", plo, phi, (phi - plo) / 1073741824.0);
	printf("   %d regions; highest mapped end 0x%llx\n", n, top);
	printf("   taken inside the ReactOS user range (8 TiB): %.2f GiB; inside 128 TiB: %.2f GiB\n",
	       in_ros / 1073741824.0, in_win / 1073741824.0);
}

/* the highest address mmap will place something at */
static void highest(void)
{
	uint64_t ok = 0;
	for (int bit = 40; bit <= 52; bit++) {
		uint64_t at = (1ULL << bit) - (64 << 20);
		void *p = mmap((void *)at, G, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);	/* a hint only */
		if (p == (void *)at)
			ok = at;
		if (p != MAP_FAILED)
			munmap(p, G);
	}
	printf("   highest address given as asked for a hint (tried 2^40 .. 2^52): 0x%llx (%.0f TiB)\n", ok,
	       ok / 1099511627776.0);
}

/* ---- 2. reserve the free parts of the user range ---- */
static uint64_t reserved;
static void reserve(void)
{
	mach_vm_address_t a = USER_LO;
	uint64_t at = USER_LO;
	int holes = 0;

	while (at < USER_HI_ROS) {
		mach_vm_size_t sz;
		vm_region_basic_info_data_64_t info;
		mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
		mach_port_t obj;
		a = at;
		uint64_t next = USER_HI_ROS, after = USER_HI_ROS;
		if (!mach_vm_region(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj) &&
		    a < USER_HI_ROS) {
			next = a;
			after = a + sz;
		}
		if (next > at) {
			uint64_t lo = (at + G - 1) & ~(G - 1), hi = next & ~(G - 1);
			if (hi > lo) {
				mach_vm_address_t r = lo;
				if (!mach_vm_allocate(mach_task_self(), &r, hi - lo, VM_FLAGS_FIXED)) {
					mach_vm_protect(mach_task_self(), r, hi - lo, 1, VM_PROT_NONE);
					mach_vm_protect(mach_task_self(), r, hi - lo, 0, VM_PROT_NONE);
					reserved += hi - lo;
				}
			}
		}
		if (next < USER_HI_ROS)
			holes++;
		at = after;
	}
	printf("2. Reserved %.4f TiB of the 8 TiB user range for the mirror; %d pieces of it belong to macOS\n",
	       reserved / 1099511627776.0, holes);
}

/* ---- 3. guest RAM and a pretend Windows process ---- */
static int ramfd;
static uint8_t *ram;			/* the view the VM would have (hv_vm_map) */
#define MAXMAP 65536
static struct { uint64_t va, pa; } table[MAXMAP];	/* the process's groups */
static int ntable;
static uint64_t *mapped;		/* groups mirrored now */
static int nmapped;
static long faults;

static int lookup(uint64_t va, uint64_t *pa)
{
	int lo = 0, hi = ntable - 1;
	va &= ~(G - 1);
	while (lo <= hi) {
		int m = (lo + hi) / 2;
		if (table[m].va == va) { *pa = table[m].pa; return 1; }
		if (table[m].va < va) lo = m + 1; else hi = m - 1;
	}
	return 0;
}

/* ---- 4. the mirror: map on first touch ---- */
static void on_fault(int sig, siginfo_t *si, void *uc)
{
	(void)uc;
	uint64_t va = (uint64_t)si->si_addr, pa;
	if (va >= USER_LO && va < USER_HI_ROS && lookup(va, &pa)) {
		void *p = mmap((void *)(va & ~(G - 1)), G, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, ramfd, (off_t)pa);
		if (p != MAP_FAILED) {
			mapped[nmapped++] = va & ~(G - 1);
			faults++;
			return;		/* the access retries */
		}
	}
	/* a real NT kernel would raise STATUS_ACCESS_VIOLATION into its __try */
	signal(sig, SIG_DFL);
}

static long drop_failed;
static void drop_all(void)		/* ---- 5. process switch ---- */
{
	for (int i = 0; i < nmapped; i++)
		if (mmap((void *)mapped[i], G, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED)
			drop_failed++;
	nmapped = 0;
}

static void drop_span(void)		/* the other way: one mapping over all of it */
{
	uint64_t lo = ~0ULL, hi = 0;
	for (int i = 0; i < nmapped; i++) {
		if (mapped[i] < lo) lo = mapped[i];
		if (mapped[i] + G > hi) hi = mapped[i] + G;
	}
	if (nmapped)
		mmap((void *)lo, hi - lo, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
	nmapped = 0;
}

static void make_process(int groups, unsigned seed)
{
	/* groups scattered over the user range, avoiding macOS's own regions:
	 * take addresses inside what we reserved (check with mach_vm_region) */
	ntable = 0;
	srand(seed);
	uint64_t va = 0x10000000000ULL;	/* from 1 TiB up, above all of macOS's own */
	for (int i = 0; i < groups && ntable < MAXMAP; i++) {
		va += G * (1 + rand() % 64);
		mach_vm_address_t a = va;
		mach_vm_size_t sz;
		vm_region_basic_info_data_64_t info;
		mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
		mach_port_t obj;
		if (mach_vm_region(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj) ||
		    a > va || info.protection != VM_PROT_NONE)
			continue;	/* not ours */
		table[ntable].va = va;
		table[ntable].pa = (uint64_t)(rand() % (int)(RAM / G)) * G;
		ntable++;
	}
}

int main(void)
{
	survey();
	highest();
	reserve();

	char name[] = "/tmp/liberoxs-ram-XXXXXX";
	ramfd = mkstemp(name);
	unlink(name);
	if (ramfd < 0 || ftruncate(ramfd, RAM))
		return perror("ram"), 1;
	ram = mmap(NULL, RAM, PROT_READ | PROT_WRITE, MAP_SHARED, ramfd, 0);
	mapped = calloc(MAXMAP, sizeof(*mapped));
	for (uint64_t i = 0; i < RAM; i += 4096)
		ram[i] = (uint8_t)(i >> 12);

	struct sigaction sa = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO };
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);

	printf("3./4. The mirror, first touch by the kernel side:\n");
	make_process(20000, 1);
	int bad = 0;
	double t = now();
	for (int i = 0; i < ntable; i++) {	/* read the last 4 KiB page of each group */
		volatile uint8_t *u = (uint8_t *)(table[i].va + 3 * 4096);
		if (*u != ram[table[i].pa + 3 * 4096])
			bad++;
	}
	double first = (now() - t) / ntable;
	t = now();
	for (int i = 0; i < ntable; i++)
		bad += *(volatile uint8_t *)(table[i].va + 3 * 4096) != ram[table[i].pa + 3 * 4096];
	double again = (now() - t) / ntable;
	for (int i = 0; i < ntable; i++) {	/* write through the mirror, read in guest RAM */
		*(volatile uint8_t *)(table[i].va + 100) = 0xA5;
		bad += ram[table[i].pa + 100] != 0xA5;
	}
	printf("   %d groups of a pretend process; %ld faults; %d wrong values (both ways)\n", ntable, faults, bad);
	printf("   first touch %.0f ns, later %.1f ns per access\n", first, again);

	printf("5. Process switch: drop all mirrored groups\n");
	int sizes[] = { 10, 100, 1000, 10000, 20000 };
	for (int k = 0; k < 5; k++) {
		double best[2] = { 1e18, 1e18 };
		int n = 0;
		for (int r = 0; r < 6; r++) {
			make_process(sizes[k], 10 + r);
			for (int i = 0; i < ntable; i++)
				(void)*(volatile uint8_t *)table[i].va;
			n = nmapped;
			t = now();
			(r & 1 ? drop_span : drop_all)();
			double d = now() - t;
			if (d < best[r & 1]) best[r & 1] = d;
		}
		printf("   %6d groups mapped: %9.1f us one by one (%4.0f ns each), %9.1f us in one call (%4.0f ns each)\n",
		       n, best[0] / 1e3, best[0] / n, best[1] / 1e3, best[1] / n);
	}
	/* after a switch, the old process's addresses must fault again */
	make_process(100, 99);
	long f0 = faults;
	for (int i = 0; i < ntable; i++)
		(void)*(volatile uint8_t *)table[i].va;
	drop_all();
	long f1 = faults;
	{
		mach_vm_address_t a = table[0].va; mach_vm_size_t sz; vm_region_basic_info_data_64_t info;
		mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t obj;
		mach_vm_region(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj);
		printf("   after dropping: %ld drops failed; first group 0x%llx protection %d (region from 0x%llx)\n",
		       drop_failed, table[0].va, info.protection, a);
	}
	for (int i = 0; i < ntable; i++)
		(void)*(volatile uint8_t *)table[i].va;
	printf("   after dropping, the same %d groups fault again: %ld faults the first time, %ld again\n", ntable, f1 - f0, faults - f1);

	printf("6. A host system call given an unmapped user pointer:\n");
	make_process(10, 7);
	drop_all();
	int pp[2];
	pipe(pp);
	ssize_t w = write(pp[1], (void *)table[0].va, 100);
	printf("   write() returns %zd (%s): the kernel side must touch user buffers before host calls\n",
	       w, w < 0 ? strerror(errno) : "ok");
	return bad != 0;
}
