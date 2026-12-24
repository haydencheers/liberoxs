// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: run user mode in a Hypervisor.framework VM.
//
// The kernel stays in this process; only user mode runs in the VM. The VM's
// physical memory is the kernel's RAM, at the same physical addresses, so the
// page tables LiberNT builds for a process (in that RAM) are the VM's TTBR0 as
// they are. TTBR1 holds one page of the host's: a vector table whose every
// entry stores the thread's registers in a page shared with the host and does an
// HVC, so whatever takes the thread out of user mode (a system call, a fault, an
// interrupt) stops the VM. (Asking for each register by hv_vcpu_get_reg and
// giving it back took longer than the way in and out of the VM.) The host hands that to the kernel as the
// CPU would have (ktrap.c), and the kernel's way back to user mode comes here.
//
// Entering goes through a stub at EL1 in the same page that loads them and ERETs to the thread.
// The kernel changes page tables and code from outside the VM, so the stub first
// empties the TLB if the kernel did a TLBI or changed TTBR0 since the last entry,
// and the I-cache if it did an IC (km_changed, set by kpatch.c and kmem.c). The timer stops the VM with hv_vcpus_exit.
#include "kuser.h"
#include "kcpu.h"
#include <mach/mach_time.h>
#include "kcon.h"
#include "ksys.h"
#include "kmem.h"
#include <Hypervisor/Hypervisor.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>

struct kuser_stats kuser_stats;
int kuser_verbose;

#define SHIM_IPA	0x10000000ULL	/* below RAM (which starts at 1 GiB) */
#define SHIM_SIZE	0x8000ULL
#define SHIM_VA		0xFFFFFFFFFFFFF000ULL	/* the last page of TTBR1's range */
#define STUB_OFF	0x800	/* I-cache and TLB */
#define STUB_TLB	(STUB_OFF + 4)
#define STUB_PLAIN	(STUB_OFF + 8)
#define STUB_FLUSH	0x900
#define SAVE_OFF	0xA00
#define SAVE_SIZE	0x4000ULL	/* a macOS page for each processor; the VM sees its first 4 KiB, at */
#define SAVE_IPA(n)	(SHIM_IPA + 0x10000 + (n) * SAVE_SIZE)
#define SAVE_SLOT(n)	(509 - (n))	/* in the same L3 table; a gap below the code */
#define SAVE_VA(n)	(SHIM_VA - (511 - SAVE_SLOT(n)) * 0x1000ULL)
#define ATTR_NORMAL	0	/* AttrIndx of Normal write-back memory in NT's MAIR */
#define NT_MAIR		0x444400FF444400FFULL	/* ARM64_NT_MAIR_VALUE (ke/arm64/boot.c) */

static int ready;
/* shared with the VM: its SP_EL1 points here while a program runs */
struct save {
	kuser_regs regs;
	uint64_t esr, far, vector;	/* 800, 808, 816 */
};
_Static_assert(__builtin_offsetof(kuser_regs, sp) == 248 && __builtin_offsetof(kuser_regs, pc) == 256 && __builtin_offsetof(kuser_regs, fpcr) == 272 &&
	       __builtin_offsetof(kuser_regs, tpidr) == 280 && __builtin_offsetof(kuser_regs, v) == 288 && __builtin_offsetof(struct save, esr) == 800, "kuser_shim knows these");

/* the VM's code at EL1, copied to SHIM_VA */
extern const uint8_t kuser_shim[], kuser_shim_end[];
__asm__(
"	.text\n	.p2align 4\n	.globl _kuser_shim, _kuser_shim_end\n_kuser_shim:\n"
"	.set i, 0\n	.rept 8\n"		/* from EL1 itself: never expected, and the thread's registers are in the page */
"	.org _kuser_shim + i * 0x80\n	hvc #i\n	b .\n	.set i, i + 1\n	.endr\n"
"	.rept 8\n"				/* from the program */
"	.org _kuser_shim + i * 0x80\n	stp x0, x1, [sp]\n	mov x0, #i\n	b 9f\n	.set i, i + 1\n	.endr\n"
"	.org _kuser_shim + 0x800\n"		/* STUB_OFF */
"	ic ialluis\n"				/* on every core, macOS moves the VM about */
"	tlbi vmalle1is\n"			/* STUB_TLB */
"	dsb ish\n	isb\n"			/* STUB_PLAIN */
"	ldp x0, x1, [sp, #256]\n	and x1, x1, #~0x1f\n	msr elr_el1, x0\n	msr spsr_el1, x1\n"	/* EL0t */
"	ldr x0, [sp, #248]\n	msr sp_el0, x0\n"
"	ldr w0, [sp, #272]\n	ldr w1, [sp, #276]\n	msr fpcr, x0\n	msr fpsr, x1\n"
"	ldr x0, [sp, #280]\n	msr tpidr_el0, x0\n"
"	ldp q0, q1, [sp, #288]\n"
"	ldp q2, q3, [sp, #320]\n"
"	ldp q4, q5, [sp, #352]\n"
"	ldp q6, q7, [sp, #384]\n"
"	ldp q8, q9, [sp, #416]\n"
"	ldp q10, q11, [sp, #448]\n"
"	ldp q12, q13, [sp, #480]\n"
"	ldp q14, q15, [sp, #512]\n"
"	ldp q16, q17, [sp, #544]\n"
"	ldp q18, q19, [sp, #576]\n"
"	ldp q20, q21, [sp, #608]\n"
"	ldp q22, q23, [sp, #640]\n"
"	ldp q24, q25, [sp, #672]\n"
"	ldp q26, q27, [sp, #704]\n"
"	ldp q28, q29, [sp, #736]\n"
"	ldp q30, q31, [sp, #768]\n"
"	ldp x2, x3, [sp, #16]\n"
"	ldp x4, x5, [sp, #32]\n"
"	ldp x6, x7, [sp, #48]\n"
"	ldp x8, x9, [sp, #64]\n"
"	ldp x10, x11, [sp, #80]\n"
"	ldp x12, x13, [sp, #96]\n"
"	ldp x14, x15, [sp, #112]\n"
"	ldp x16, x17, [sp, #128]\n"
"	ldp x18, x19, [sp, #144]\n"
"	ldp x20, x21, [sp, #160]\n"
"	ldp x22, x23, [sp, #176]\n"
"	ldp x24, x25, [sp, #192]\n"
"	ldp x26, x27, [sp, #208]\n"
"	ldp x28, x29, [sp, #224]\n"
"	ldr x30, [sp, #240]\n	ldp x0, x1, [sp]\n	eret\n"
"	.org _kuser_shim + 0x900\n"		/* STUB_FLUSH: all of it, for everybody */
"	ic ialluis\n	tlbi vmalle1is\n	dsb ish\n	isb\n	hvc #0x40\n	b .\n"
"	.org _kuser_shim + 0xa00\n"		/* SAVE_OFF */
"9:	stp x2, x3, [sp, #16]\n"
"	stp x4, x5, [sp, #32]\n"
"	stp x6, x7, [sp, #48]\n"
"	stp x8, x9, [sp, #64]\n"
"	stp x10, x11, [sp, #80]\n"
"	stp x12, x13, [sp, #96]\n"
"	stp x14, x15, [sp, #112]\n"
"	stp x16, x17, [sp, #128]\n"
"	stp x18, x19, [sp, #144]\n"
"	stp x20, x21, [sp, #160]\n"
"	stp x22, x23, [sp, #176]\n"
"	stp x24, x25, [sp, #192]\n"
"	stp x26, x27, [sp, #208]\n"
"	stp x28, x29, [sp, #224]\n"
"	mrs x1, sp_el0\n	stp x30, x1, [sp, #240]\n"
"	mrs x1, elr_el1\n	mrs x2, spsr_el1\n	stp x1, x2, [sp, #256]\n"
"	mrs x1, fpcr\n	mrs x2, fpsr\n	str w1, [sp, #272]\n	str w2, [sp, #276]\n"
"	mrs x1, tpidr_el0\n	str x1, [sp, #280]\n"
"	stp q0, q1, [sp, #288]\n"
"	stp q2, q3, [sp, #320]\n"
"	stp q4, q5, [sp, #352]\n"
"	stp q6, q7, [sp, #384]\n"
"	stp q8, q9, [sp, #416]\n"
"	stp q10, q11, [sp, #448]\n"
"	stp q12, q13, [sp, #480]\n"
"	stp q14, q15, [sp, #512]\n"
"	stp q16, q17, [sp, #544]\n"
"	stp q18, q19, [sp, #576]\n"
"	stp q20, q21, [sp, #608]\n"
"	stp q22, q23, [sp, #640]\n"
"	stp q24, q25, [sp, #672]\n"
"	stp q26, q27, [sp, #704]\n"
"	stp q28, q29, [sp, #736]\n"
"	stp q30, q31, [sp, #768]\n"
"	mrs x1, esr_el1\n	mrs x2, far_el1\n	str x1, [sp, #800]\n	str x2, [sp, #808]\n	str x0, [sp, #816]\n	hvc #8\n	b .\n"
"_kuser_shim_end:\n");
/* each processor's: */
static struct own {
	hv_vcpu_t vcpu;
	hv_vcpu_exit_t *vexit;
	struct save *save;	/* the thread in user mode */
	uint64_t cur_kernel_sp;
	int stub_cut;		/* stopped in the stub, before the ERET */
	uint64_t last_root, last_asid;
	int64_t set; int have;	/* the virtual counter's offset */
	volatile int tlb, code;	/* others changed something since it last emptied them (kuser_flush) */
	int loaded;		/* its system registers have been set, to these: */
	uint64_t mair, tcr, ttbr0, sctlr, cntkctl;
} owns[KCPUS];
static uint8_t host_stack[KCPUS][256 << 10] __attribute__((aligned(16)));
#define MINE struct own *u = &owns[kcpu_me()->no]
#define vcpu (u->vcpu)
#define vexit (u->vexit)
#define cur (u->save->regs)
#define cur_kernel_sp (u->cur_kernel_sp)

#define HV(x) do { hv_return_t r_ = (x); if (r_ != HV_SUCCESS) { \
	fprintf(stderr, "kuser: %s failed: 0x%x\n", #x, (unsigned)r_); exit(70); } } while (0)

static uint64_t kreg(uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2)
{
	return *ksys_reg(KSYS_ENC(3, op1, crn, crm, op2));
}

static long svc_count[8192];	/* system calls by service number: from 0x1000 the window manager's */
/* the same for each program (LIBEROXS_SYSCALLS) */
static int svc_programs;
static struct program { uint64_t process; char name[16]; long total; int count[8192]; } *programs;
#define PROGRAMS 64
static void svc_program(unsigned number)
{
	static __thread uint64_t root; static __thread struct program *mine;
	uint64_t now = kreg(0, 2, 0, 0);
	if (now != root || !mine) {
		uint64_t thread = 0, process = 0;
		if (!km_rw(kcpu_pcr() + 0x988, &thread, 8, 0) || !km_rw(thread + 0x240, &process, 8, 0)) return;
		root = now;
		kcpu_lock();
		for (mine = programs; mine < programs + PROGRAMS - 1 && mine->process && mine->process != process; mine++) ;
		if (!mine->process) { mine->process = process; km_rw(process + 0x328, mine->name, 15, 0); }
		kcpu_unlock();
	}
	mine->total++; mine->count[number]++;
}
static void svc_top(void)
{
	for (int k = 0; k < 6; k++) {
		struct program *p = programs;
		for (int i = 1; i < PROGRAMS; i++) if (programs[i].total > p->total) p = &programs[i];
		if (p->total <= 0) return;
		fprintf(stderr, "system calls: %s: %ld:", p->name, p->total);
		for (int j = 0; j < 40; j++) {
			int best = 0;
			for (int i = 1; i < 8192; i++) if (p->count[i] > p->count[best]) best = i;
			if (p->count[best] <= 0) break;
			fprintf(stderr, " 0x%x:%d", best, p->count[best]);
			p->count[best] = 0;
		}
		fprintf(stderr, "\n");
		p->total = 0;
	}
}
/* for one service (LIBEROXS_SYSCALL_WATCH=number): its first argument and the caller's return address */
static int svc_watch = -1;
static struct { uint64_t v; long n; } svc_args[64], svc_lrs[64], svc_lrs2[64], svc_lrs3[64];
static void svc_note(typeof(svc_args[0]) *t, uint64_t v)
{
	for (int i = 0; i < 64; i++) {
		if (t[i].n && t[i].v != v) continue;
		t[i].v = v; t[i].n++;
		return;
	}
}
static void svc_arg_note(uint64_t v) { svc_note(svc_args, v); }
static void svc_lr_note(uint64_t v) { svc_note(svc_lrs, v); }
static void svc_lr2_note(uint64_t v) { svc_note(svc_lrs2, v); }
static void svc_lr3_note(uint64_t v) { svc_note(svc_lrs3, v); }
static void svc_show(const char *what, typeof(svc_args[0]) *t)
{
	fprintf(stderr, "user mode: service 0x%x by %s:", svc_watch, what);
	for (int k = 0; k < 8; k++) {
		int best = -1;
		for (int i = 0; i < 64; i++) if (t[i].n > 0 && (best < 0 || t[i].n > t[best].n)) best = i;
		if (best < 0) break;
		fprintf(stderr, " 0x%llx:%ld", (unsigned long long)t[best].v, t[best].n);
		t[best].n = -t[best].n;
	}
	fprintf(stderr, "\n");
}

void kuser_map(void *at, uint64_t phys, uint64_t bytes)
{
	HV(hv_vm_map(at, phys, bytes, HV_MEMORY_READ | HV_MEMORY_WRITE));
}

static int wide_asid;	/* the VM has 16-bit ASIDs, like the CPU the kernel sees */
int kuser_init(void *ram, uint64_t ram_phys, uint64_t ram_bytes)
{
	if (getenv("LIBEROXS_SYSCALL_WATCH")) svc_watch = (int)strtol(getenv("LIBEROXS_SYSCALL_WATCH"), NULL, 0);
	if (getenv("LIBEROXS_SYSCALLS") && (programs = calloc(PROGRAMS, sizeof *programs))) svc_programs = 1;
	hv_vm_config_t cfg = hv_vm_config_create();
	uint32_t max_ipa = 0;
	hv_vm_config_get_max_ipa_size(&max_ipa);
	if (max_ipa >= 36) hv_vm_config_set_ipa_size(cfg, 36);
	hv_return_t r = hv_vm_create(cfg);
	if (r != HV_SUCCESS) {
		fprintf(stderr, "kuser: no VM (hv_vm_create 0x%x)%s\n", (unsigned)r,
			r == HV_DENIED ? ": kstart needs the com.apple.security.hypervisor entitlement" : "");
		return 0;
	}
	HV(hv_vm_map(ram, ram_phys, ram_bytes, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC));

	/* the host's page: TTBR1 tables (L0..L3, 4 KiB granule) and the code */
	uint8_t *shim = mmap(NULL, SHIM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (shim == MAP_FAILED) { perror("kuser: shim"); return 0; }
	uint64_t *t = (uint64_t *)shim;
	for (int l = 0; l < 3; l++)	/* L0, L1, L2: a table in the last slot */
		t[l * 512 + (l == 0 ? 255 : 511)] = (SHIM_IPA + (l + 1) * 0x1000) | 3;
	t[3 * 512 + 511] = (SHIM_IPA + 0x4000) | 3 | (ATTR_NORMAL << 2) | (3 << 8) | (1 << 10) |
			   (1ULL << 7) /* EL1 read-only */ | (1ULL << 54) /* UXN */;
	for (int n = 0; n < KCPUS; n++)	/* EL1 read and write, no code, not for programs */
		t[3 * 512 + SAVE_SLOT(n)] = SAVE_IPA(n) | 3 | (ATTR_NORMAL << 2) | (3 << 8) | (1 << 10) | (3ULL << 53);
	memcpy(shim + 0x4000, kuser_shim, (size_t)(kuser_shim_end - kuser_shim));
	HV(hv_vm_map(shim, SHIM_IPA, SHIM_SIZE, HV_MEMORY_READ | HV_MEMORY_EXEC));
	uint8_t *saves = mmap(NULL, KCPUS * SAVE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (saves == MAP_FAILED) { perror("kuser: registers"); return 0; }
	HV(hv_vm_map(saves, SAVE_IPA(0), KCPUS * SAVE_SIZE, HV_MEMORY_READ | HV_MEMORY_WRITE));
	for (int n = 0; n < KCPUS; n++) owns[n].save = (struct save *)(saves + n * SAVE_SIZE);

	kuser_cpu();
	MINE;
	uint64_t mmfr0 = 0;
	HV(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ID_AA64MMFR0_EL1, &mmfr0));
	if (((mmfr0 >> 28) & 0xF) == 0xF) {
		fprintf(stderr, "kuser: the VM's CPU has no 4 KiB pages (ID_AA64MMFR0_EL1 %#llx)\n", (unsigned long long)mmfr0);
		return 0;
	}
	wide_asid = ((mmfr0 >> 4) & 0xF) == 2;
	ready = 1;
	return 1;
}

/* this processor's virtual CPU: a thread runs only one it made */
void kuser_cpu(void)
{
	MINE;
	kcpu_me()->stack_top = host_stack[kcpu_me()->no] + sizeof host_stack[0];
	u->last_root = ~0ULL;
	HV(hv_vcpu_create(&vcpu, &vexit, NULL));
	HV(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL1, SAVE_VA(kcpu_me()->no)));
	HV(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TTBR1_EL1, SHIM_IPA));
	HV(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_CPACR_EL1, 3ULL << 20));	/* FP/SIMD at EL0 */
	HV(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_VBAR_EL1, SHIM_VA));
	HV(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TPIDRRO_EL0, (uint64_t)kcpu_me()->no));	/* the processor number */
}

/* the kernel's settings, read again each entry: they are the kernel's to change */
static void load_system(void)
{
	MINE;
	uint64_t tcr = kreg(0, 2, 0, 2);
	/* the kernel's TCR (T0SZ, 4 KiB granules, cacheability), with the
	 * physical size the VM has and 8-bit ASIDs from TTBR0 */
	tcr &= ~((7ULL << 32) | (1ULL << 22) | (1ULL << 36));
	tcr |= 1ULL << 32;	/* IPS: 36 bits */
	uint64_t sctlr = kreg(0, 1, 0, 0) | 1 | (1 << 2) | (1 << 12);	/* M, C, I */
	sctlr &= ~(1ULL << 1);	/* no alignment checks */
	uint64_t mair = kreg(0, 10, 2, 0);
	static int said;
	if (kuser_verbose && !said++) fprintf(stderr, "kuser: the kernel's MAIR_EL1 is %#llx\n", (unsigned long long)mair);
	if (!mair) mair = NT_MAIR;
	uint64_t ttbr0 = kreg(0, 2, 0, 0) & 0x0000FFFFFFFFFFFEULL;
	if (kcpu_count > 1) {	/* two virtual CPUs may take turns on one core, whose TLB does not tell them apart: the ASID does */
		if (wide_asid) tcr |= 1ULL << 36;
		ttbr0 |= kreg(0, 2, 0, 1) & 0xFFFF000000000000ULL;
	}
	uint64_t cntkctl = kreg(0, 14, 1, 0) | 2;	/* EL0 reads CNTVCT */
	/* only what changed: nothing in the VM writes these */
#define SET(reg, field, v) do { if (!u->loaded || u->field != (v)) { HV(hv_vcpu_set_sys_reg(vcpu, reg, v)); u->field = (v); } } while (0)
	SET(HV_SYS_REG_MAIR_EL1, mair, mair);
	SET(HV_SYS_REG_TCR_EL1, tcr, tcr);
	SET(HV_SYS_REG_TTBR0_EL1, ttbr0, ttbr0);
	SET(HV_SYS_REG_SCTLR_EL1, sctlr, sctlr);
	SET(HV_SYS_REG_CNTKCTL_EL1, cntkctl, cntkctl);
#undef SET
	u->loaded = 1;
}

/* the registers of a thread that hv_vcpus_exit stopped in the middle of the program */
static void get_regs(kuser_regs *r)
{
	MINE;
	uint64_t v;
	for (int i = 0; i < 31; i++) HV(hv_vcpu_get_reg(vcpu, HV_REG_X0 + i, &r->x[i]));
	HV(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SP_EL0, &r->sp));
	HV(hv_vcpu_get_reg(vcpu, HV_REG_PC, &r->pc));
	HV(hv_vcpu_get_reg(vcpu, HV_REG_CPSR, &r->pstate));
	HV(hv_vcpu_get_reg(vcpu, HV_REG_FPCR, &v)); r->fpcr = (uint32_t)v;
	HV(hv_vcpu_get_reg(vcpu, HV_REG_FPSR, &v)); r->fpsr = (uint32_t)v;
	HV(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_TPIDR_EL0, &v)); kcpu_me()->tpidr = v;	/* back where the kernel keeps it */
	for (int i = 0; i < 32; i++) {
		hv_simd_fp_uchar16_t q;
		HV(hv_vcpu_get_simd_fp_reg(vcpu, HV_SIMD_FP_REG_Q0 + i, &q));
		memcpy(r->v[i], &q, 16);
	}
}

/* what this entry has to empty. Stopped in the stub, before the ERET, the thread
 * gets here again with nothing noted: then everything goes */
void (*kuser_on_program)(uint64_t root);	/* a processor goes into another program than last time (LIBEROXS_TIMES) */
void (*kuser_on_wake)(void);	/* the first program after a sleep (LIBEROXS_WAKES) */
static uint64_t entry_point(void)	/* the ASID is in TTBR1: a new process can have an old one's root */
{
	MINE;
#define last_root (u->last_root)
#define last_asid (u->last_asid)
#define stub_cut (u->stub_cut)
	static int always = -1;
	if (always < 0) always = getenv("LIBEROXS_FLUSH_ALWAYS") != NULL;
	uint64_t root = kreg(0, 2, 0, 0), asid = kreg(0, 2, 0, 1);
	int code, tlb;
	if (kcpu_count > 1) {	/* a new address space needs nothing: ASIDs */
		if (kcpu_me()->tlbi) { kcpu_me()->tlbi = 0; kuser_flush(0); }
		code = __atomic_exchange_n(&u->code, 0, __ATOMIC_SEQ_CST) || stub_cut || always || last_root == ~0ULL;
		tlb = __atomic_exchange_n(&u->tlb, 0, __ATOMIC_SEQ_CST);
	} else {
		code = km_changed.vm_code || stub_cut || always; tlb = km_changed.vm_tlb || root != last_root || asid != last_asid;
		km_changed.vm_code = km_changed.vm_tlb = 0;
	}
	stub_cut = 0;
	if (kuser_on_wake && kcpu_me()->woke) kuser_on_wake();
	kcpu_me()->woke = 0;
	if (kuser_on_program && root != last_root) kuser_on_program(root);
	last_root = root; last_asid = asid;
	if (code) { kuser_stats.emptied_all++; return STUB_OFF; }
	if (tlb) { kuser_stats.emptied_tlb++; return STUB_TLB; }
	return STUB_PLAIN;
}

/* The kernel changed page tables (or code): what programs' processors remember of them has to
 * go, now, on all of them. One virtual CPU's TLBI ...IS reaches the others while they run
 * (spikes/many-cpus: 600 of 600, 1.4 us), so this processor's does it; where none runs a
 * program, a note for each one's next entry is enough. A processor on its way in says
 * in_guest first and then looks for the note; here it is the other way round. */
void kuser_flush(int code)
{
	MINE;
	int me = kcpu_me()->no, now = 0;
	/* its TLBI may have found nothing to do because another processor's had just emptied the
	 * look-up tables, and that one still waits for the accesses under way (kcpu_settle): so wait too */
	kcpu_lock(); kcpu_unlock();
	for (int i = 0; i < kcpu_count; i++) { if (code) owns[i].code = 1; owns[i].tlb = 1; }
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	for (int i = 0; i < kcpu_count; i++) if (i != me && kcpus[i].in_guest) now = 1;
	if (!now) return;
	if (!u->loaded) load_system();
	HV(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3C5));
	HV(hv_vcpu_set_reg(vcpu, HV_REG_PC, SHIM_VA + STUB_FLUSH + (code ? 0 : 4)));
	for (;;) {
		HV(hv_vcpu_run(vcpu));
		if (vexit->reason == HV_EXIT_REASON_VTIMER_ACTIVATED) HV(hv_vcpu_set_vtimer_mask(vcpu, true));
		else if (vexit->reason == HV_EXIT_REASON_EXCEPTION && (vexit->exception.syndrome >> 26) == 0x16) break;
		else if (vexit->reason != HV_EXIT_REASON_CANCELED) { fprintf(stderr, "kuser: the flush stopped for reason %u, syndrome %#llx\n", vexit->reason, (unsigned long long)vexit->exception.syndrome); exit(70); }
	}
	kuser_stats.broadcasts++;
}

/* The kernel reads the Mac's counter, which goes on while the Mac sleeps; the VM's
 * goes by mach_absolute_time, which does not. Programs compare the two (the
 * precise system time counts on from the kernel's last tick), so make them the same,
 * again whenever the Mac has slept. */
static void same_counter(void)
{
	MINE;
#define set (u->set)
#define have (u->have)
	uint64_t best = ~0ULL; int64_t off = 0;
	for (int i = 0; i < (have ? 1 : 8); i++) {
		uint64_t a, b, m;
		__asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(a));
		m = mach_absolute_time();
		__asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(b));
		if (b - a < best) { best = b - a; off = (int64_t)(m - a - (b - a) / 2); }
	}
	int64_t d = off - set;
	if (have && d < 24000 && d > -24000) return;	/* 1 ms: this thread was only interrupted between the reads */
	if (have) { have = 0; same_counter(); return; }	/* measure it well */
	have = 1; set = off;
	kuser_stats.counter_set++;
	HV(hv_vcpu_set_vtimer_offset(vcpu, (uint64_t)off));
}

static __attribute__((noreturn)) void run(void)
{
	MINE;
	kcpu *c = kcpu_me();
	c->in_host = 1;
	for (;;) {
		load_system();
		if (kirq_poll() && !(cur.pstate & 0x80)) {
			kuser_stats.irqs++;
			ktrap_user_irq(&cur, cur_kernel_sp);
		}
		kuser_stats.entries++;
		same_counter();
		c->in_guest = 1;
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		if (kcpu_count > 1 && kirq_poll() && !(cur.pstate & 0x80)) { c->in_guest = 0; continue; }	/* another processor's, just now */
		cur.tpidr = c->tpidr;	/* the kernel keeps it in the processor's block (the Mac thread's own is macOS's, which rewrites it) */
		HV(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3C5));	/* EL1h, masked */
		HV(hv_vcpu_set_reg(vcpu, HV_REG_PC, SHIM_VA + entry_point()));
again:;
		/* in_guest stays set on every way back to `again`: a page taken away in between would only
		 * leave a note for the next entry (kuser_flush), and the program would go on with the old one */
		hv_return_t r = hv_vcpu_run(vcpu);
		if (r != HV_SUCCESS) { fprintf(stderr, "kuser: hv_vcpu_run failed: 0x%x\n", (unsigned)r); exit(70); }
		uint64_t cpsr = 0, pc = 0;
		if (vexit->reason != HV_EXIT_REASON_EXCEPTION || (vexit->exception.syndrome >> 26) != 0x16) {
			HV(hv_vcpu_get_reg(vcpu, HV_REG_CPSR, &cpsr));
			HV(hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc));
		}
		if (vexit->reason == HV_EXIT_REASON_CANCELED) {
			kuser_stats.kicks++;
			/* The thread took an exception and the vector's HVC has not run yet:
			 * let it. Its registers are still in the VM, or half of them; starting again from cur
			 * would do everything since the last entry a second time. */
			if ((cpsr & 0xF) != 0 && (pc - SHIM_VA < STUB_OFF || pc - SHIM_VA >= SAVE_OFF)) { kuser_stats.kicks_in_vector++; goto again; }
			c->in_guest = 0;
			if ((cpsr & 0xF) == 0) get_regs(&cur);
			else stub_cut = 1;	/* still in the stub, which only reads cur: run it again */
			continue;
		}
		if (vexit->reason == HV_EXIT_REASON_VTIMER_ACTIVATED) {
			HV(hv_vcpu_set_vtimer_mask(vcpu, true));
			goto again;	/* cur is not what the thread has now */
		}
		c->in_guest = 0;
		uint64_t syn = vexit->exception.syndrome;
		if (vexit->reason != HV_EXIT_REASON_EXCEPTION || (syn >> 26) != 0x16) {
			fprintf(stderr, "kuser: the VM stopped for reason %u, syndrome %#llx, at pc %#llx (cpsr %#llx), "
				"address %#llx (IPA %#llx)\n", vexit->reason, (unsigned long long)syn, (unsigned long long)pc,
				(unsigned long long)cpsr, (unsigned long long)vexit->exception.virtual_address,
				(unsigned long long)vexit->exception.physical_address);
			exit(70);
		}
		unsigned vec = syn & 0xFFFF;
		uint64_t esr, far;
		if (vec == 8) { vec = (unsigned)u->save->vector; esr = u->save->esr; far = u->save->far; }
		else {	/* a fault in the VM's own code */
			HV(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ESR_EL1, &esr));
			HV(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_FAR_EL1, &far));
			HV(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, &cur.pc));
		}
		c->tpidr = cur.tpidr;
		if (vec == 8) {	/* synchronous, from EL0 */
			uint32_t ec = (uint32_t)(esr >> 26);
			/* a liberoxs program calling the host (kcon.c): done here, the kernel never sees it */
			if (ec == 0x3C && (esr & 0xFFFF) == KCON_BRK) {
				kuser_stats.host_calls++;
				kcpu_devices(1);
				int go = kcon_call(cur.x);
				kcpu_devices(0);
				if (!go) exit(kcon_exit_code);	/* the report comes from atexit */
				cur.pc += 4;
				continue;
			}
			if (ec == 0x15) {	/* svc #imm: the service number */
				kuser_stats.svc++; svc_count[esr & 0x1FFF]++;
				if (svc_programs) svc_program(esr & 0x1FFF);
				if ((int)(esr & 0x1FFF) == svc_watch) {	/* the caller, and two frames above it (x29 chain) */
					uint64_t fr[2] = { 0, 0 }, fr2[2] = { 0, 0 };
					svc_arg_note(cur.x[0]); svc_lr_note(cur.x[30]);
					if (km_rw(cur.x[29], fr, 16, 0)) { svc_lr2_note(fr[1]); if (km_rw(fr[0], fr2, 16, 0)) svc_lr3_note(fr2[1]); }
				}
			}
			else if (ec == 0x20 || ec == 0x24) kuser_stats.aborts++;
			else kuser_stats.other++;
			if (kuser_verbose) {
				uint64_t ttbr0 = 0, tcr = 0;
				HV(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_TTBR0_EL1, &ttbr0));
				HV(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_TCR_EL1, &tcr));
				fprintf(stderr, "kuser: exception ESR %#llx at pc %#llx, address %#llx (TTBR0 %#llx, TCR %#llx; the kernel's TTBR0 %#llx)\n",
					(unsigned long long)esr, (unsigned long long)cur.pc, (unsigned long long)far,
					(unsigned long long)ttbr0, (unsigned long long)tcr, (unsigned long long)kreg(0, 2, 0, 0));
				if (ec == 0x20 || ec == 0x24) km_dump_walk(far);
			}
			ktrap_user_sync(&cur, cur_kernel_sp, (uint32_t)esr, far);
		}
		fprintf(stderr, "kuser: the thread took exception vector %u (ESR %#llx) at pc %#llx, address %#llx\n", vec,
			(unsigned long long)esr, (unsigned long long)cur.pc, (unsigned long long)far);
		exit(70);
	}
}

void kuser_run(void) { run(); }

void kuser_go(void *ctx, const kuser_regs *r, uint64_t kernel_sp)
{
	MINE;
	ucontext_t *uc = ctx;
	if (!ready) {
		fprintf(stderr, "kuser: user mode at pc %#llx, but there is no VM\n", (unsigned long long)r->pc);
		exit(70);
	}
	cur = *r;
	cur_kernel_sp = kernel_sp;
	uc->uc_mcontext->__ss.__pc = (uint64_t)run;
	uc->uc_mcontext->__ss.__sp = (uint64_t)kcpu_me()->stack_top;
	uc->uc_mcontext->__ss.__fp = 0;
	uc->uc_mcontext->__ss.__lr = 0;
}

void kuser_kick(int cpu)
{
	struct own *u = &owns[cpu];
	if (kcpus[cpu].in_guest) hv_vcpus_exit(&vcpu, 1);
}

void kuser_report(void)
{
	if (!ready) return;
	if (getenv("LIBEROXS_SYSCALLS")) {	/* the busiest system calls, by number (LIBEROXS_SYSCALLS=1) */
		fprintf(stderr, "user mode: system calls by number:");
		for (int k = 0; k < 12; k++) {
			int best = -1;
			for (int i = 0; i < 8192; i++) if (svc_count[i] > 0 && (best < 0 || svc_count[i] > svc_count[best])) best = i;
			if (best < 0) break;
			fprintf(stderr, " 0x%x:%ld", best, svc_count[best]);
			svc_count[best] = -svc_count[best];
		}
		fprintf(stderr, "\n");
		if (svc_programs) svc_top();
		if (svc_watch >= 0) { svc_show("first argument", svc_args); svc_show("caller", svc_lrs); svc_show("caller's caller", svc_lrs2); svc_show("third frame", svc_lrs3); }
	}
	for (int i = 0; i < KCPUS; i++) {
		if (!kcpus[i].on) continue;
		struct own *u = &owns[i];
		if (kcpu_count > 1) fprintf(stderr, "processor %d: ", i);
	fprintf(stderr, "user mode: the thread last at pc %#llx, pstate %#llx, sp %#llx%s; timer pending %d\n",
		(unsigned long long)cur.pc, (unsigned long long)cur.pstate, (unsigned long long)cur.sp,
		kcpus[i].in_guest ? ", in the VM" : "", kirq_poll());
	}
}
