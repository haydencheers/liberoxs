// SPDX-License-Identifier: GPL-3.0-or-later
#include "ksys.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ucontext.h>
#include <unistd.h>

struct ksys_stats ksys_stats;
void (*ksys_on_bugcheck)(void *uc);
void (*ksys_on_tlbi)(uint32_t insn, uint64_t xt);
uint64_t (*ksys_on_at)(uint32_t insn, uint64_t va);
int (*ksys_on_brk)(void *uc, uint32_t imm);
void (*ksys_on_msr)(uint32_t enc, uint64_t old, uint64_t value);
uint64_t ksys_pc;
void (*ksys_after)(void *uc);
void (*ksys_on_wfi)(void);

uint64_t ksys_counter(void)
{
	uint64_t v;
	__asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(v));
	return v;
}
int ksys_trace;
static uint64_t regs[1 << 15];	/* the virtual system registers */
static uint64_t daif_reset = 0x3C0;	/* interrupts masked at reset */
static uint64_t *daifp = &daif_reset;	/* the kernel's KiLiberoxsDaif, once it is loaded */
#define daif (*daifp)

uint64_t *ksys_reg(uint32_t enc) { return &regs[enc & 0x7FFF]; }
uint64_t *ksys_daif(void) { return daifp; }
void ksys_use_daif(uint64_t *where) { *where = *daifp; daifp = where; }

static void say(const char *s)
{
	write(2, s, strlen(s));
}

static void die(ucontext_t *uc, const char *why, uint32_t insn)
{
	char b[200];
	snprintf(b, sizeof b, "ksys: %s: instruction 0x%08x at pc 0x%llx (lr 0x%llx)\n", why, insn,
		 (unsigned long long)uc->uc_mcontext->__ss.__pc, (unsigned long long)uc->uc_mcontext->__ss.__lr);
	say(b);
	exit(70);	/* the host's end-of-run report (atexit) still runs */
}

static uint64_t *xreg(ucontext_t *uc, int r)
{
	static uint64_t zero;
	if (r == 31) { zero = 0; return &zero; }	/* xzr */
	if (r == 29) return (uint64_t *)&uc->uc_mcontext->__ss.__fp;
	if (r == 30) return (uint64_t *)&uc->uc_mcontext->__ss.__lr;
	return (uint64_t *)&uc->uc_mcontext->__ss.__x[r];
}

/* for finding what traps most: instruction and place, every 64th */
static struct { uint32_t insn; uint64_t pc; long n; } ih[1024];
static long ih_count;
void ksys_report_insns(void (*show)(uint32_t insn, uint64_t pc, long n))
{
	for (int t = 0; t < 16; t++) {
		int b = -1;
		for (int i = 0; i < 1024; i++) if (ih[i].n > 0 && (b < 0 || ih[i].n > ih[b].n)) b = i;
		if (b < 0) return;
		show(ih[b].insn, ih[b].pc, ih[b].n * 64);
		ih[b].n = -ih[b].n;
	}
}
static void note_insn(uint32_t insn, uint64_t pc)
{
	if (ih_count++ & 63) return;
	uint64_t h = ((pc >> 2) ^ insn) & 1023;
	for (int i = 0; i < 1024; i++) {
		uint64_t j = (h + i) & 1023;
		if (ih[j].n && (ih[j].pc != pc || ih[j].insn != insn)) continue;
		ih[j].pc = pc; ih[j].insn = insn; ih[j].n++;
		return;
	}
}

static void on_ill(int sig, siginfo_t *si, void *ctx)
{
	(void)sig; (void)si;
	ucontext_t *uc = ctx;
	uint64_t pc = uc->uc_mcontext->__ss.__pc;
	ksys_pc = pc;
	uint32_t insn = *(uint32_t *)pc;
	int rt = insn & 31;
	uint32_t enc = (insn >> 5) & 0x7FFF;
	note_insn(insn, pc);

	if ((insn & 0xFFF00000) == 0xD5300000) {	/* MRS Xt, <sysreg> */
		ksys_stats.mrs++;
		uint64_t v = regs[enc];
		if (enc == KSYS_ENC(3, 3, 4, 2, 1)) v = daif;	/* DAIF */
		else if (enc == KSYS_ENC(3, 3, 14, 3, 1)) {	/* CNTV_CTL_EL0: ISTATUS is the counter reaching CVAL */
			v &= 3;
			if ((v & 1) && ksys_counter() >= regs[KSYS_ENC(3, 3, 14, 3, 2)]) v |= 4;
		}
		*xreg(uc, rt) = v;
	} else if ((insn & 0xFFF00000) == 0xD5100000) {	/* MSR <sysreg>, Xt */
		ksys_stats.msr++;
		uint64_t v = *xreg(uc, rt);
		if (enc == KSYS_ENC(3, 3, 4, 2, 1)) daif = v & 0x3C0;
		else {
			uint64_t old = regs[enc];
			regs[enc] = v;
			if (ksys_on_msr) ksys_on_msr(enc, old, v);
		}
	} else if ((insn & 0xFFF8F01F) == 0xD500401F) {	/* MSR <pstatefield>, #imm */
		ksys_stats.msr_imm++;
		uint32_t op1 = (insn >> 16) & 7, op2 = (insn >> 5) & 7, crm = (insn >> 8) & 15;
		if (op1 == 3 && op2 == 6) daif |= crm << 6;	/* DAIFSet */
		else if (op1 == 3 && op2 == 7) daif &= ~(crm << 6);	/* DAIFClr */
		/* PAN, SPSel, UAO and the rest: nothing to do here */
	} else if ((insn & 0xFFF80000) == 0xD5080000) {	/* SYS: TLBI, DC, IC, AT */
		ksys_stats.sys++;
		uint32_t op1 = (insn >> 16) & 7, crn = (insn >> 12) & 15;
		if (crn == 7 && op1 == 0 && ((insn >> 8) & 15) == 8)	/* AT S1E1*: PAR_EL1 */
			regs[KSYS_ENC(3, 0, 7, 4, 0)] = ksys_on_at ? ksys_on_at(insn, *xreg(uc, rt)) : 1;
		else if (crn == 8 && ksys_on_tlbi)	/* TLBI */
			ksys_on_tlbi(insn, *xreg(uc, rt));
	} else if (insn == 0xD69F03E0) {	/* ERET: to EL1h only, for now */
		uint64_t spsr = regs[KSYS_ENC(3, 0, 4, 0, 0)];
		if ((spsr & 0x1F) != 5) die(uc, "eret to a mode other than EL1h", insn);
		daif = spsr & 0x3C0;
		uc->uc_mcontext->__ss.__cpsr = (uc->uc_mcontext->__ss.__cpsr & ~0xF0000000u) | (uint32_t)(spsr & 0xF0000000u);
		uc->uc_mcontext->__ss.__pc = regs[KSYS_ENC(3, 0, 4, 0, 1)];
		ksys_stats.eret++;
		if (ksys_after) ksys_after(uc);
		return;
	} else if (insn == 0xD503207F || insn == 0xD503205F) {	/* WFI, WFE */
		ksys_stats.wfi++;
		if (ksys_on_wfi) ksys_on_wfi();
		else usleep(100);
	} else {
		die(uc, "unemulated privileged instruction", insn);
	}
	if (ksys_trace) {
		char b[120];
		snprintf(b, sizeof b, "ksys: 0x%08x at 0x%llx\n", insn, (unsigned long long)pc);
		say(b);
	}
	uc->uc_mcontext->__ss.__pc = pc + 4;
	if (ksys_after) ksys_after(uc);
}

static void on_trap(int sig, siginfo_t *si, void *ctx)
{
	(void)sig; (void)si;
	ucontext_t *uc = ctx;
	uint64_t pc = uc->uc_mcontext->__ss.__pc;
	uint32_t insn = *(uint32_t *)pc;
	if (insn == 0xD43E0040) {	/* brk #0xf002: NT debug service */
		uint64_t service = uc->uc_mcontext->__ss.__x[0];
		if (service == 1) {	/* BREAKPOINT_PRINT: x1 = text, x2 = length */
			ksys_stats.brk_print++;
			say("kd: ");
			write(2, (const char *)uc->uc_mcontext->__ss.__x[1], uc->uc_mcontext->__ss.__x[2] & 0xFFFF);
		} else {
			ksys_stats.brk_other++;
		}
		uc->uc_mcontext->__ss.__x[0] = 0;
		uc->uc_mcontext->__ss.__pc = pc + 4;
		return;
	}
	if (insn == 0xD4224680 && ksys_on_bugcheck) {	/* brk #0x1234: KeBugCheckEx, placed by the host */
		ksys_on_bugcheck(uc);
		_exit(72);
	}
	if ((insn & 0xFFE0001F) == 0xD4200000 && ksys_on_brk && ksys_on_brk(uc, (insn >> 5) & 0xFFFF))
		return;
	die(uc, "breakpoint", insn);
}

void ksys_install(void)
{
	/* handlers run on a stack of their own: the kernel's stack may be an
	 * address the host has not mirrored yet, and macOS kills a process whose
	 * signal it cannot deliver */
	static uint8_t altstack[1 << 20] __attribute__((aligned(16)));
	stack_t ss = { .ss_sp = altstack, .ss_size = sizeof altstack };
	sigaltstack(&ss, NULL);
	struct sigaction sa = { .sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK };
	sa.sa_sigaction = on_ill;
	sigaction(SIGILL, &sa, NULL);
	sa.sa_sigaction = on_trap;
	sigaction(SIGTRAP, &sa, NULL);
}
