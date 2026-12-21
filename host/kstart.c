// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs R1: LiberNT's kernel (the LIBEROXS build) inside a macOS process.
//   kstart <ntoskrnl.exe> <ntoskrnl.syms (llvm-nm of the symbols build)> [step]
#include "ksys.h"
#include "pe.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>

#define KSEG0_BASE	0x400000000000ULL	/* the kernel's direct map of RAM */
#define PHYS_MAP_BASE	0x7C0000000000ULL	/* MI_ARM64_PHYS_MAP_BASE: a second direct map */
#define IMAGE_BASE	0x780000000000ULL	/* MI_ARM64_BOOT_IMAGE_BASE */
#define IMPORT_TRAP	0x7E0000000000ULL	/* unmapped: calls to unbound imports land here */
#define RAM_BYTES	(512ULL << 20)
#define RAM_FIRST_PAGE	0x40000ULL	/* physical 1 GiB, as on QEMU's virt machine */

/* keep in step with LIBEROXS_BOOT in overlay/libernt/ntos/ke/arm64/liberoxs.c */
typedef struct {
	uint32_t Version, Reserved;
	uint64_t RamBase, RamFirstPage, RamPageCount;
	uint64_t KernelBase, KernelSize, KernelEntry;
	const char *LoadOptions;
	void *NlsAnsi, *NlsOem, *NlsCase;
	uint64_t NlsPageCount;
} liberoxs_boot;

/* read a file to dst; returns its size rounded up to 4 KiB */
static uint64_t load_file(const char *path, uint8_t *dst, uint64_t room)
{
	FILE *f = fopen(path, "rb");
	if (!f) { perror(path); exit(1); }
	uint64_t n = fread(dst, 1, room, f);
	fclose(f);
	return (n + 4095) & ~4095ULL;
}

static pe_image k;
static void report(void);
static struct { uint64_t va; char *name; } *syms;
static int nsyms;

static void load_syms(const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) { perror(path); exit(1); }
	char line[512], t[8], name[400];
	unsigned long long a;
	int cap = 0;
	while (fgets(line, sizeof line, f))
		if (sscanf(line, "%llx %7s %399s", &a, t, name) == 3) {
			if (nsyms == cap) syms = realloc(syms, (cap = cap ? cap * 2 : 4096) * sizeof(*syms));
			syms[nsyms].va = a - k.preferred + (uint64_t)k.base;
			syms[nsyms++].name = strdup(name);
		}
	fclose(f);
}

uint64_t sym(const char *name)
{
	for (int i = 0; i < nsyms; i++)
		if (!strcmp(syms[i].name, name)) return syms[i].va;
	fprintf(stderr, "kstart: no symbol %s\n", name);
	exit(1);
}

const char *sym_at(uint64_t va, uint64_t *off)
{
	const char *best = "?";
	uint64_t bva = 0;
	for (int i = 0; i < nsyms; i++)
		if (syms[i].va <= va && syms[i].va > bva) { bva = syms[i].va; best = syms[i].name; }
	*off = va - bva;
	return best;
}

static void backtrace_from(uint64_t fp_)
{
	uint64_t *fp = (uint64_t *)fp_;
	for (int d = 0; d < 24 && fp && ((uint64_t)fp & 7) == 0 && (uint64_t)fp > 0x100000000ULL; d++, fp = (uint64_t *)fp[0]) {
		uint64_t o; const char *n = sym_at(fp[1], &o);
		fprintf(stderr, "  #%d %s+0x%llx\n", d, n, (unsigned long long)o);
	}
}

static void on_bugcheck(void *ctx)
{
	ucontext_t *uc = ctx;
	uint64_t *x = uc->uc_mcontext->__ss.__x, o;
	const char *n = sym_at(uc->uc_mcontext->__ss.__lr, &o);
	fprintf(stderr, "BUGCHECK 0x%08llx (0x%llx, 0x%llx, 0x%llx, 0x%llx) from %s+0x%llx\n",
		(unsigned long long)x[0], (unsigned long long)x[1], (unsigned long long)x[2],
		(unsigned long long)x[3], (unsigned long long)x[4], n, (unsigned long long)o);
	backtrace_from(uc->uc_mcontext->__ss.__fp);
	report();
}

static void on_segv(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	uint64_t pc = uc->uc_mcontext->__ss.__pc, off;
	if (pc >= IMPORT_TRAP && pc < IMPORT_TRAP + 4ULL * k.nimports) {
		pe_import *im = &k.imports[(pc - IMPORT_TRAP) / 4];
		fprintf(stderr, "import: %s!%s called; returning 0\n", im->dll, im->name ? im->name : "#");
		uc->uc_mcontext->__ss.__x[0] = 0;
		uc->uc_mcontext->__ss.__pc = uc->uc_mcontext->__ss.__lr;
		return;
	}
	const char *f = sym_at(pc, &off);
	uint64_t lroff; const char *lf = sym_at(uc->uc_mcontext->__ss.__lr, &lroff);
	fprintf(stderr, "kstart: signal %d, address %p, pc %s+0x%llx, lr %s+0x%llx\n", sig, si->si_addr,
		f, (unsigned long long)off, lf, (unsigned long long)lroff);
	backtrace_from(uc->uc_mcontext->__ss.__fp);
	report();
	_exit(71);
}

static void report(void)
{
	fprintf(stderr, "emulated: mrs %ld, msr %ld, msr #imm %ld, sys %ld, wfi %ld; debug prints %ld\n",
		ksys_stats.mrs, ksys_stats.msr, ksys_stats.msr_imm, ksys_stats.sys, ksys_stats.wfi, ksys_stats.brk_print);
}

int main(int argc, char **argv)
{
	if (argc < 3) { fprintf(stderr, "usage: kstart ntoskrnl.exe ntoskrnl.syms [step]\n"); return 2; }
	setvbuf(stdout, NULL, _IONBF, 0);
	ksys_install();
	struct sigaction sa = { .sa_sigaction = on_segv, .sa_flags = SA_SIGINFO };
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);

	void *ram = mmap((void *)(KSEG0_BASE + RAM_FIRST_PAGE * 4096), RAM_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON | MAP_FIXED, -1, 0);
	if (ram == MAP_FAILED) { perror("ram"); return 1; }
	/* the same RAM again at the physical map: one memory, two addresses */
	mach_vm_address_t phys = PHYS_MAP_BASE + RAM_FIRST_PAGE * 4096;
	vm_prot_t cur, max;
	kern_return_t kr = mach_vm_remap(mach_task_self(), &phys, RAM_BYTES, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
					 mach_task_self(), (mach_vm_address_t)ram, FALSE, &cur, &max, VM_INHERIT_NONE);
	if (kr != KERN_SUCCESS) { fprintf(stderr, "physical map: %s\n", mach_error_string(kr)); return 1; }
	if (pe_load(&k, argv[1], IMAGE_BASE)) return 1;
	for (int i = 0; i < k.nimports; i++)
		*k.imports[i].slot = IMPORT_TRAP + 4ULL * i;
	load_syms(argv[2]);
	*(uint32_t *)sym("KeBugCheckEx") = KSYS_BRK_BUGCHECK;	/* before the code goes read-only */
	ksys_on_bugcheck = on_bugcheck;
	if (pe_protect(&k)) { perror("protect"); return 1; }
	printf("ntoskrnl.exe at %p (%ld relocations), RAM %llu MiB at %p, %d symbols\n",
	       k.base, k.relocs_applied, RAM_BYTES >> 20, ram, nsyms);

	/* KUSER_SHARED_DATA, the kernel's view (KI_USER_SHARED_DATA): mapped here
	 * until the memory manager takes it over */
	if (mmap((void *)0x778000000000ULL, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED)
		{ perror("shared data"); return 1; }

	/* until KiInitializeSystem installs its own, a zeroed per-CPU block */
	static uint8_t early_pcr[0x10000] __attribute__((aligned(4096)));
	*(uint64_t *)sym("KeArm64CurrentPcr") = (uint64_t)early_pcr;

	int (*DbgPrint)(const char *, const char *, uint64_t) = (void *)pe_export(&k, "DbgPrint");
	DbgPrint("liberoxs: %s, KSEG0 at 0x%llx\n", "hello from LiberNT's DbgPrint", KSEG0_BASE);

	static liberoxs_boot boot;
	boot.Version = 2;
	{
		const char *nls = getenv("LIBEROXS_NLS");	/* folder with c_1252.nls, c_437.nls, l_intl.nls */
		char p[1024];
		uint8_t *at = ram;
		if (!nls) nls = "build/nls";
		snprintf(p, sizeof p, "%s/c_1252.nls", nls); boot.NlsAnsi = at; at += load_file(p, at, 1 << 20);
		snprintf(p, sizeof p, "%s/c_437.nls", nls); boot.NlsOem = at; at += load_file(p, at, 1 << 20);
		snprintf(p, sizeof p, "%s/l_intl.nls", nls); boot.NlsCase = at; at += load_file(p, at, 1 << 20);
		boot.NlsPageCount = (uint64_t)(at - (uint8_t *)ram) / 4096;
	}
	boot.RamBase = (uint64_t)ram;
	boot.RamFirstPage = RAM_FIRST_PAGE;
	boot.RamPageCount = RAM_BYTES / 4096;
	boot.KernelBase = (uint64_t)k.base;
	boot.KernelSize = k.size;
	boot.KernelEntry = k.entry;
	boot.LoadOptions = "DEBUG DEBUGPORT=SCREEN";
	void (*start)(liberoxs_boot *) = (void *)sym("LiberoxsStartKernel");
	atexit(report);
	start(&boot);
	printf("LiberoxsStartKernel returned\n");
	return 0;
}
