// SPDX-License-Identifier: GPL-3.0-or-later
/* Several Windows processors, tried outside liberoxs: programs run side by side in
 * the VM, each processor on a Mac thread with its own page tables; the "kernel" (this
 * process) is entered by one at a time.
 *   cc -O2 -Wall -o build/many-cpus spikes/many-cpus/spike.c -framework Hypervisor
 *   codesign --sign - --force --entitlements tools/hypervisor.entitlements build/many-cpus
 * 1. same address, different memory, at the same time
 * 2. how much faster for a program's own work and the kernel's work per call
 * 3. a page table changed by one processor: do the others see it, and what does that cost */
#include <Hypervisor/Hypervisor.h>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define HV(x) do { hv_return_t r_ = (x); if (r_) { printf("%s: 0x%x\n", #x, r_); exit(1); } } while (0)
#define RAM 0x40000000ULL
#define SIZE (4u << 20)
#define CODE_VA 0x100000ULL
#define DATA_VA 0x200000ULL
#define MAX 6

__asm__(".align 4\n_guest:\n"
	"1: subs x0, x0, #1\n b.ne 1b\n ldr x2, [x1]\n hvc #0\n b _guest\n"
	".global _guest_tlbi\n_guest_tlbi: dsb ishst\n tlbi vmalle1is\n dsb ish\n isb\n hvc #1\n b _guest_tlbi\n"
	".global _guest_read\n_guest_read: ldr x2, [x1]\n cmp x2, x4\n b.eq _guest_read\n hvc #2\n b _guest_read\n"
	".global _guest_end\n_guest_end:\n");
extern const uint8_t guest[], guest_tlbi[], guest_read[], guest_end[];

static uint8_t *ram;
static double tick;	/* ns */
static double now(void) { return (double)mach_absolute_time() * tick; }
static uint64_t *page(int n) { return (uint64_t *)(ram + n * 4096); }
#define TABLE(c, l) (16 + (c) * 4 + (l))	/* page numbers */
#define DATA(c) (64 + (c))

static void tables(int c)
{
	uint64_t *l1 = page(TABLE(c, 0)), *l2 = page(TABLE(c, 1)), *l3 = page(TABLE(c, 2));
	l1[0] = (RAM + TABLE(c, 1) * 4096ULL) | 3;
	l2[0] = (RAM + TABLE(c, 2) * 4096ULL) | 3;
	l2[1] = (RAM + TABLE(c, 3) * 4096ULL) | 3;
	uint64_t attr = 3 | 1 << 10 | 3 << 8 | 1 << 11;	/* page, accessed, inner shareable, not global */
	l3[CODE_VA >> 12 & 511] = RAM | attr;
	page(TABLE(c, 3))[DATA_VA >> 12 & 511] = (RAM + DATA(c) * 4096ULL) | attr;
	*page(DATA(c)) = 1000 + c;
}

static hv_vcpu_t cpu(int c, hv_vcpu_exit_t **e)
{
	hv_vcpu_t v;
	HV(hv_vcpu_create(&v, e, NULL));
	HV(hv_vcpu_set_sys_reg(v, HV_SYS_REG_MAIR_EL1, 0xFF));
	HV(hv_vcpu_set_sys_reg(v, HV_SYS_REG_TCR_EL1, 25 | 1 << 8 | 1 << 10 | 3 << 12 | 1 << 23 | 1ULL << 32));
	HV(hv_vcpu_set_sys_reg(v, HV_SYS_REG_TTBR0_EL1, (RAM + TABLE(c, 0) * 4096ULL) | (uint64_t)(c + 1) << 48));
	HV(hv_vcpu_set_sys_reg(v, HV_SYS_REG_SCTLR_EL1, 0x30d01805));
	HV(hv_vcpu_set_reg(v, HV_REG_CPSR, 0x3c5));
	HV(hv_vcpu_set_reg(v, HV_REG_X1, DATA_VA));
	return v;
}
static void go(hv_vcpu_t v, hv_vcpu_exit_t *e, int what)
{
	HV(hv_vcpu_run(v));
	if (e->reason != HV_EXIT_REASON_EXCEPTION || e->exception.syndrome >> 26 != 0x16 || (int)(e->exception.syndrome & 0xffff) != what) {
		uint64_t pc, far, esr; hv_vcpu_get_reg(v, HV_REG_PC, &pc); hv_vcpu_get_sys_reg(v, HV_SYS_REG_FAR_EL1, &far); hv_vcpu_get_sys_reg(v, HV_SYS_REG_ESR_EL1, &esr);
		printf("exit %d esr %llx pc %llx far %llx esr1 %llx\n", e->reason, e->exception.syndrome, pc, far, esr); exit(1);
	}
}

/* the kernel's lock: a short spin, then sleep */
static os_unfair_lock big = OS_UNFAIR_LOCK_INIT;
static int holder = -1;
static uint8_t *mirror;
static int fd;
static _Atomic long handovers;
static void enter(int c)
{
	int got = 0;
	for (int i = 0; i < 2000 && !(got = os_unfair_lock_trylock(&big)); i++) __asm__("yield");
	if (!got) os_unfair_lock_lock(&big);
	if (holder != c) {	/* another program's memory: the kernel's view of it is mapped again, 4 pieces */
		for (int i = 0; i < 4; i++) {
			mmap(mirror + i * 16384, 16384, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, (c * 4 + i) * 16384);
			*(volatile uint8_t *)(mirror + i * 16384);
		}
		holder = c; handovers++;
	}
}
static void leave(void) { os_unfair_lock_unlock(&big); }
static void spin(double ns) { double t = now() + ns; while (now() < t) ; }

static int n, stop; static uint64_t loops; static double kernel_ns; static long calls[MAX]; static uint64_t seen[MAX];
static _Atomic int ready_cpus, start;
static void *run(void *arg)
{
	int c = (int)(intptr_t)arg; hv_vcpu_exit_t *e; hv_vcpu_t v = cpu(c, &e);
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	HV(hv_vcpu_set_reg(v, HV_REG_PC, CODE_VA));
	ready_cpus++; while (!start) ;
	long k = 0;
	while (!*(volatile int *)&stop) {
		HV(hv_vcpu_set_reg(v, HV_REG_X0, loops));
		go(v, e, 0);
		hv_vcpu_get_reg(v, HV_REG_X2, &seen[c]);
		if (kernel_ns > 0) { enter(c); spin(kernel_ns); leave(); }
		k++;
	}
	calls[c] = k;
	HV(hv_vcpu_destroy(v));
	return NULL;
}
static double rate(int cpus)
{
	pthread_t t[MAX]; n = cpus; stop = start = 0; ready_cpus = 0; handovers = 0; holder = -1;
	for (int i = 0; i < cpus; i++) pthread_create(&t[i], NULL, run, (void *)(intptr_t)i);
	while (ready_cpus < cpus) usleep(100);
	double t0 = now(); start = 1; usleep(400000); stop = 1; long k = 0;
	for (int i = 0; i < cpus; i++) { pthread_join(t[i], NULL); k += calls[i]; if (seen[i] != 1000u + (unsigned)i) printf("processor %d read %llu\n", i, seen[i]); }
	return (double)k / (now() - t0) * 1e9;
}

/* 3 */
static _Atomic int reading, done; static double saw;	/* `done` stays until the next round ends: the writer cannot miss it */
static void *reader(void *a)
{
	(void)a; hv_vcpu_exit_t *e; hv_vcpu_t v = cpu(1, &e);
	for (int i = 0; i < 200; i++) {
		HV(hv_vcpu_set_reg(v, HV_REG_X4, i & 1 ? 2001 : 1001));
		HV(hv_vcpu_set_reg(v, HV_REG_PC, CODE_VA + (uint64_t)(guest_read - guest)));
		reading = i + 1;
		go(v, e, 2); saw = now(); done = i + 1;
	}
	HV(hv_vcpu_destroy(v)); return NULL;
}

int main(void)
{
	mach_timebase_info_data_t tb; mach_timebase_info(&tb); tick = (double)tb.numer / tb.denom;
	HV(hv_vm_create(NULL));
	ram = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	memcpy(ram, guest, (size_t)(guest_end - guest));
	__builtin___clear_cache((char *)ram, (char *)ram + 4096);
	for (int c = 0; c < MAX; c++) tables(c);
	HV(hv_vm_map(ram, RAM, SIZE, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC));
	char name[] = "/tmp/many-cpusXXXXXX"; fd = mkstemp(name); unlink(name); ftruncate(fd, 1 << 20);
	mirror = mmap(NULL, 1 << 20, PROT_READ, MAP_ANON | MAP_PRIVATE, -1, 0);

	puts("1, 2. calls a second, against one processor (each line: a program's own time, then the kernel's, per call)");
	static const struct { double user_us, kernel_us; } w[] = { { 1000, 0 }, { 1000, 5 }, { 100, 5 }, { 30, 5 }, { 10, 5 }, { 10, 10 }, { 10, 17 } };
	loops = 1000000; kernel_ns = 0; double per = 1e9 / rate(1) / loops;
	for (unsigned i = 0; i < sizeof w / sizeof *w; i++) {
		loops = (uint64_t)(w[i].user_us * 1000 / per); kernel_ns = w[i].kernel_us * 1000;
		double one = rate(1);
		printf("%6.0f us + %2.0f us:", w[i].user_us, w[i].kernel_us);
		for (int c = 2; c <= MAX; c += 2) { double r = rate(c); printf("  %d: %.2fx (%.0fk handovers/s)", c, r / one, handovers / 400.0); }
		printf("   best possible with 4: %.2fx\n", 1 / (w[i].kernel_us / (w[i].kernel_us + w[i].user_us) > .25 ? w[i].kernel_us / (w[i].kernel_us + w[i].user_us) : .25));
	}

	puts("3. a page table changed while another processor uses the page");
	hv_vcpu_exit_t *e; hv_vcpu_t v = cpu(0, &e); pthread_t t; pthread_create(&t, NULL, reader, NULL);
	*page(DATA(1)) = 1001; *page(DATA(9)) = 2001;
	uint64_t *pte = &page(TABLE(1, 3))[DATA_VA >> 12 & 511], attr = *pte & 0xfff, sum = 0; int kept = 0; double cost = 0, worst = 0;
	for (int i = 0; i < 200; i++) {
		while (reading != i + 1) ;
		usleep(300);
		__atomic_store_n(pte, (RAM + (i & 1 ? DATA(1) : DATA(9)) * 4096ULL) | attr, __ATOMIC_SEQ_CST);
		usleep(300);
		if (done != i + 1) kept++;	/* still on the old page: its TLB has it */
		HV(hv_vcpu_set_reg(v, HV_REG_PC, CODE_VA + (uint64_t)(guest_tlbi - guest)));
		double a = now(); go(v, e, 1); double b = now(); cost += b - a; if (b - a > worst) worst = b - a;
		double lim = now() + 1e8; while (done != i + 1 && now() < lim) ;
		if (done == i + 1) sum++; else { printf("round %d: the other processor never saw the change\n", i); exit(1); }
	}
	pthread_join(t, NULL);
	printf("   %d of 200 times the old page stayed in use until the flush; after it %llu of 200 saw the new one; a flush costs %.1f us (worst %.1f)\n", kept, sum, cost / 200 / 1000, worst / 1000);
	return 0;
}
