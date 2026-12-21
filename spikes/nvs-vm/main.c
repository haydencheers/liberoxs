// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Spike: LiberNT's memory manager (NVS) builds a Windows process's memory,
 * and a Hypervisor.framework VM runs code at EL0 through NVS's own page
 * tables, unchanged: no shadow tables (docs/libernt-arm64.md).
 *
 * NVS runs as in LiberNT's host tests (its simulated machine), except that its
 * "physical memory" is one mmap'd block that is also the VM's RAM at IPA 0.
 * The VM's TTBR0 is the process's NVS root table. A tiny EL1 shim turns every
 * exception into an hvc; the host handles system calls and hands page faults
 * to NVS's own fault handler (MiFault), then the shim flushes the TLB and
 * returns.
 *
 * Checks: the program reads data the host wrote through NVS; a write to a
 * committed page nobody touched yet faults and NVS makes it (demand zero),
 * visible to the host afterwards; a second process with the same addresses
 * and different data gives its own result; a system call round trip is timed.
 * Then: how many of the program's 16 KiB groups NVS happened to place in four
 * contiguous, aligned frames (what the macOS-side mirror needs).
 */
#include "mmharness.h"
#include "vm.h"
#include "mirror.h"
#include <sys/mman.h>
#include <time.h>

#define FRAMES		8192			/* 32 MiB for NVS */
#define SHIM_PAGES	4			/* shim code, L1, L2, L3 for TTBR1 */
#define SHIM_VA		0xFFFFFF8000000000ULL
/* above 1 TiB: a macOS process cannot map anything below 4 GiB, and macOS
   itself uses addresses up to 448 GiB (spikes/mirror) */
#define CODE_VA		0x10000000000ULL
#define DATA_VA		0x10010000000ULL
#define STACK_VA	0x10020000000ULL
#define WORDS		(64 * 1024)		/* 512 KiB of data */

extern char shim_start[] __asm__("_shim_start"), shim_end[] __asm__("_shim_end");
extern char user_start[] __asm__("_user_start"), user_end[] __asm__("_user_end");

static uint8_t *ram;
static size_t ram_bytes;

/* machine.c's posix_memalign for guest RAM, renamed at build time: one block
 * that the VM can map (16 KiB aligned), with room for the shim after NVS's frames */
int liberoxs_ram_memalign(void **out, size_t align, size_t size)
{
	(void)align;
	ram_bytes = (size + SHIM_PAGES * PAGE_SIZE + 0x3FFF) & ~(size_t)0x3FFF;
	ram = mmap(NULL, ram_bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
	if (ram == MAP_FAILED)
		return 1;
	*out = ram;
	return 0;
}

extern volatile LONG64 MiUmGroupHits, MiUmGroupMisses;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC_RAW, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static TEST_WORLD World;
static PMI_ADDRESS_SPACE Mirrored;

/* the mirror's lookup: the group's first frame if its four frames are contiguous and aligned */
static uint64_t group_frame(uint64_t va)
{
	ULONG64 f[4];
	(void)Mirrored;
	for (int k = 0; k < 4; k++)
		if (!MachineProbe(&World.Machine, 0, va + k * PAGE_SIZE, &f[k], NULL) || f[k] == 0)
			return 0;
	if (f[0] % 4 || f[1] != f[0] + 1 || f[2] != f[0] + 2 || f[3] != f[0] + 3)
		return 0;
	return f[0];
}

static void commit(PMI_ADDRESS_SPACE Space, ULONG64 Va, ULONG64 Size, ULONG Protection)
{
	ULONG64 Base = Va, Bytes = Size;
	NTSTATUS st = MiAllocateVirtualMemory(Space, &Base, &Bytes, MI_MEM_RESERVE | MI_MEM_COMMIT, Protection);
	if (!NT_SUCCESS(st) || Base != Va)
		fprintf(stderr, "allocate 0x%llx: 0x%x\n", Va, st), exit(1);
}

/* make the process: code, data (written by the host through NVS), stack, an untouched page */
static void make_process(PMI_ADDRESS_SPACE Space, ULONG64 seed, ULONG64 *expect)
{
	ProcessCreate(&World, Space);
	commit(Space, CODE_VA, 0x10000, MI_PROT_READWRITE);
	if (!NT_SUCCESS(UserWrite(&World, 0, CODE_VA, user_start, user_end - user_start)))
		fprintf(stderr, "write code\n"), exit(1);
	ULONG64 Base = CODE_VA, Size = 0x10000;
	ULONG Old;
	if (!NT_SUCCESS(MiProtectVirtualMemory(Space, &Base, &Size, MI_PROT_EXECUTE_READ, &Old)))
		fprintf(stderr, "protect code\n"), exit(1);
	commit(Space, DATA_VA, WORDS * 8 + 0x10000, MI_PROT_READWRITE);
	commit(Space, STACK_VA, 0x10000, MI_PROT_READWRITE);
	*expect = 0;
	for (ULONG i = 0; i < WORDS; i++) {
		ULONG64 v = Rng(&seed);
		*expect += v;
		UserWrite64(&World, 0, DATA_VA + i * 8, v);
	}
}

static long faults, syscalls;
static int flush_every_return = 1;

/* run until the program's exit system call; returns its x0 */
static int run(PMI_ADDRESS_SPACE Space, ULONG64 *result)
{
	vm_event ev;
	for (;;) {
		if (vm_run(&ev))
			return -1;
		uint32_t ec = (uint32_t)(ev.esr >> 26) & 0x3F;
		if (ec == 0x15) {			/* SVC from EL0 */
			syscalls++;
			if (!flush_every_return)
				vm_skip_flush();	/* page tables unchanged: no TLB flush */
			if (ev.x[8] == 0) {
				*result = ev.x[0];
				return 0;
			}
			continue;
		}
		if (ec == 0x24 || ec == 0x20) {		/* data or instruction abort from EL0 */
			MI_FAULT_ACCESS a = ec == 0x20 ? MiFaultExecute : (ev.esr & (1 << 6)) ? MiFaultWrite : MiFaultRead;
			NTSTATUS st = MiFault(Space, ev.far, a, TRUE);
			faults++;
			if (!NT_SUCCESS(st)) {
				fprintf(stderr, "fault at 0x%llx (pc 0x%llx, esr 0x%llx): NVS says 0x%x\n", ev.far, ev.elr, ev.esr, st);
				return -1;
			}
			continue;
		}
		fprintf(stderr, "exception esr 0x%llx far 0x%llx elr 0x%llx\n", ev.esr, ev.far, ev.elr);
		return -1;
	}
}

static void contiguity(PMI_ADDRESS_SPACE Space, const char *name)
{
	(void)Space;
	ULONG groups = 0, good = 0;
	for (ULONG64 va = DATA_VA; va < DATA_VA + WORDS * 8; va += 0x4000) {
		ULONG64 f[4];
		int ok = 1;
		for (int k = 0; k < 4; k++)
			if (!MachineProbe(&World.Machine, 0, va + k * PAGE_SIZE, &f[k], NULL) || f[k] == 0)
				ok = 0;
		groups++;
		if (ok && f[0] % 4 == 0 && f[1] == f[0] + 1 && f[2] == f[0] + 2 && f[3] == f[0] + 3)
			good++;
	}
	printf("   %s: %u of %u 16 KiB data groups are four contiguous, aligned frames\n", name, good, groups);
}

int main(void)
{
	WorldCreate(&World, FRAMES, 1, FRAMES);
	printf("NVS: %u frames (%u MiB) of guest RAM at host %p\n", FRAMES, FRAMES * 4 / 1024, ram);

	/* the shim, after NVS's frames: code page, then TTBR1 tables L1 -> L2 -> L3 -> code */
	uint64_t shim_pa = (uint64_t)FRAMES * PAGE_SIZE;
	memcpy(ram + shim_pa, shim_start, shim_end - shim_start);
	uint64_t *l1 = (uint64_t *)(ram + shim_pa + 1 * PAGE_SIZE);
	uint64_t *l2 = (uint64_t *)(ram + shim_pa + 2 * PAGE_SIZE);
	uint64_t *l3 = (uint64_t *)(ram + shim_pa + 3 * PAGE_SIZE);
	l1[0] = (shim_pa + 2 * PAGE_SIZE) | 3;
	l2[0] = (shim_pa + 3 * PAGE_SIZE) | 3;
	l3[0] = shim_pa | 3 | (1ULL << 10) | (3ULL << 8) | (4ULL << 2) | (1ULL << 54);	/* AF, inner, normal, EL1 only */
	if (vm_create(ram, ram_bytes))
		return 1;

	MI_ADDRESS_SPACE A, B;
	ULONG64 expect_a, expect_b, got;
	make_process(&A, 1, &expect_a);
	make_process(&B, 2, &expect_b);
	printf("Two processes made by NVS, same addresses, different data; roots: frames %llu and %llu\n",
	       (unsigned long long)A.RootFrame, (unsigned long long)B.RootFrame);

	uint64_t x[6] = { DATA_VA, WORDS, DATA_VA + WORDS * 8, 0, 0, 0 };
	WorldAttach(&World, 0, &A);
	if (vm_vcpu_init(A.RootFrame << PAGE_SHIFT, shim_pa + PAGE_SIZE, SHIM_VA + 0x800, SHIM_VA,
			 CODE_VA, STACK_VA + 0x10000, x, 6))
		return 1;
	int bad = 0;
	if (run(&A, &got))
		return 1;
	printf("1. Process A in the VM: sum %s (0x%llx), %ld faults handled by NVS\n",
	       got == expect_a ? "right" : "WRONG", (unsigned long long)got, faults);
	bad += got != expect_a;
	ULONG64 back = UserRead64(&World, 0, DATA_VA + WORDS * 8, NULL);
	printf("   the demand-zero page the program wrote, read back through NVS: %s\n", back == expect_a ? "right" : "WRONG");
	bad += back != expect_a;
	contiguity(&A, "A");

	/* 2. switch to process B: same addresses, its own tables and data */
	faults = 0;
	WorldAttach(&World, 0, &B);
	vm_set_ttbr0(B.RootFrame << PAGE_SHIFT);
	if (vm_restart(SHIM_VA, CODE_VA, STACK_VA + 0x10000, x, 6) || run(&B, &got))
		return 1;
	printf("2. Process B, same addresses: sum %s, %ld faults\n", got == expect_b ? "right" : "WRONG", faults);
	bad += got != expect_b;

	/* 3. back to A: its result again, nothing from B */
	WorldAttach(&World, 0, &A);
	vm_set_ttbr0(A.RootFrame << PAGE_SHIFT);
	if (vm_restart(SHIM_VA, CODE_VA, STACK_VA + 0x10000, x, 6) || run(&A, &got))
		return 1;
	printf("3. Back to A: sum %s\n", got == expect_a ? "right" : "WRONG");
	bad += got != expect_a;

	/* 4. system call round trip: EL0 svc -> shim -> hvc -> host -> back */
	uint64_t xs[6] = { DATA_VA, 1, DATA_VA + WORDS * 8, 0, 0, 200000 };
	syscalls = 0;
	double t = now();
	if (vm_restart(SHIM_VA, CODE_VA, STACK_VA + 0x10000, xs, 6) || run(&A, &got))
		return 1;
	t = now() - t;
	printf("4. %ld system calls: %.3f us each (EL0 -> shim -> host -> back, TLB flushed every time)\n",
	       syscalls, t / syscalls * 1e6);
	flush_every_return = 0;
	syscalls = 0;
	t = now();
	if (vm_restart(SHIM_VA, CODE_VA, STACK_VA + 0x10000, xs, 6) || run(&A, &got))
		return 1;
	t = now() - t;
	printf("   the same without the flush (only after NVS changes tables): %.3f us each\n", t / syscalls * 1e6);

	/* 5. where NVS put the frames */
	printf("5. First data frames of A:");
	for (int k = 0; k < 12; k++) {
		ULONG64 f = 0;
		MachineProbe(&World.Machine, 0, DATA_VA + k * PAGE_SIZE, &f, NULL);
		printf(" %llu", (unsigned long long)f);
	}
	printf("\n");
	/* 7. the kernel side reads the program's memory at the program's own addresses */
	if (mirror_init(ram, CODE_VA, STACK_VA + 0x10000, group_frame)) {
		printf("6. cannot reserve the mirror range\n");
		return 1;
	}
	WorldAttach(&World, 0, &A);
	Mirrored = &A;
	ULONG64 sum = 0;
	for (ULONG i = 0; i < WORDS; i++)
		sum += ((volatile ULONG64 *)DATA_VA)[i];
	printf("6. Host reads A's data at A's own addresses (mirror): sum %s, %ld groups mapped\n",
	       sum == expect_a ? "right" : "WRONG", mirror_faults());
	bad += sum != expect_a;
	((volatile ULONG64 *)DATA_VA)[0] += 1000;	/* the kernel side writes; the program must see it */
	if (vm_restart(SHIM_VA, CODE_VA, STACK_VA + 0x10000, x, 6) || run(&A, &got))
		return 1;
	printf("   host wrote through the mirror, program in the VM sees it: %s\n", got == expect_a + 1000 ? "right" : "WRONG");
	bad += got != expect_a + 1000;
	/* switch the mirror to B: drop, then B's values at the same addresses */
	mirror_drop();
	WorldAttach(&World, 0, &B);
	Mirrored = &B;
	sum = 0;
	for (ULONG i = 0; i < WORDS; i++)
		sum += ((volatile ULONG64 *)DATA_VA)[i];
	printf("   after switching the mirror to B: sum %s\n", sum == expect_b ? "right" : "WRONG");
	bad += sum != expect_b;

	printf("7. Frame choice (liberoxs hook): %lld pages placed next to their group, %lld not\n",
	       (long long)MiUmGroupHits, (long long)MiUmGroupMisses);
	printf("%s\n", bad ? "FAILED" : "all checks right");
	return bad;
}
