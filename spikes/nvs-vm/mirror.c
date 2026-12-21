// SPDX-License-Identifier: GPL-3.0-or-later
#include "mirror.h"
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>

static uint8_t *ram;
static uint64_t lo, hi;
static mirror_lookup_fn lookup;
static long faults;
static uint64_t mapped[4096];
static int nmapped;

static void on_fault(int sig, siginfo_t *si, void *uc)
{
	(void)uc;
	uint64_t va = (uint64_t)si->si_addr & ~0x3FFFULL;
	if (va >= lo && va < hi && nmapped < 4096) {
		uint64_t f = lookup(va);
		if (f) {
			mach_vm_address_t to = va;
			vm_prot_t cur, max;
			if (mach_vm_remap(mach_task_self(), &to, 0x4000, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
					  mach_task_self(), (mach_vm_address_t)(ram + f * 4096), FALSE, &cur, &max,
					  VM_INHERIT_NONE) == KERN_SUCCESS) {
				mapped[nmapped++] = va;
				faults++;
				return;
			}
		}
	}
	signal(sig, SIG_DFL);
}

int mirror_init(uint8_t *r, uint64_t l, uint64_t h, mirror_lookup_fn fn)
{
	ram = r; lo = l; hi = h; lookup = fn;
	mach_vm_address_t a = lo;
	if (mach_vm_allocate(mach_task_self(), &a, hi - lo, VM_FLAGS_FIXED))
		return -1;
	mach_vm_protect(mach_task_self(), a, hi - lo, 1, VM_PROT_NONE);
	mach_vm_protect(mach_task_self(), a, hi - lo, 0, VM_PROT_NONE);
	struct sigaction sa = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO };
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	return 0;
}

void mirror_drop(void)
{
	for (int i = 0; i < nmapped; i++)
		mmap((void *)mapped[i], 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
	nmapped = 0;
}

long mirror_faults(void) { return faults; }
