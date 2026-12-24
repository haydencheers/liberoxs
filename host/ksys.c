// SPDX-License-Identifier: GPL-3.0-or-later
#include "ksys.h"
#include "kcpu.h"
#include "kfast.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ucontext.h>
#include <sys/sysctl.h>
#include <unistd.h>

struct ksys_stats ksys_stats;
void (*ksys_on_bugcheck)(void *uc);
void (*ksys_on_tlbi)(uint32_t insn, uint64_t xt);
void (*ksys_on_ic)(void);
uint64_t (*ksys_on_at)(uint32_t insn, uint64_t va);
int (*ksys_on_brk)(void *uc, uint32_t imm);
void (*ksys_on_msr)(uint32_t enc, uint64_t old, uint64_t value);
void (*ksys_after)(void *uc);
void (*ksys_on_wfi)(void);

uint64_t ksys_counter(void)
{
	uint64_t v;
	__asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(v));
	return v;
}
int ksys_trace;
static uint64_t rest[KCPUS][1 << 15];	/* the virtual system registers but those with op1 = 0 (kcpu.h, el1) */
static uint64_t pcs[KCPUS];
#define daif (kcpu_me()->daif)

uint64_t *ksys_reg_of(int cpu, uint32_t enc)
{
	enc &= 0x7FFF;
	return (enc & 0x7800) == 0x4000 ? &kcpus[cpu].el1[enc & 2047] : &rest[cpu][enc];
}
uint64_t *ksys_reg(uint32_t enc) { return ksys_reg_of(kcpu_me()->no, enc); }
/* the Mac's caches, as CLIDR_EL1 and CCSIDR_EL1 tell of them: level 1 data and code, level 2 both */
static uint64_t ccsidr[2][2];	/* [level - 1][code] */
void ksys_caches(void)
{
	static const struct { const char *size; int ways, level, code; } c[] = {
		{ "l1dcachesize", 8, 0, 0 }, { "l1icachesize", 6, 0, 1 }, { "l2cachesize", 12, 1, 0 } };
	uint64_t line = 0;
	size_t l = sizeof line;
	if (sysctlbyname("hw.cachelinesize", &line, &l, NULL, 0) || !line) return;
	for (int i = 0; i < 3; i++) {
		uint64_t size = 0;
		char name[64];
		l = sizeof size;
		snprintf(name, sizeof name, "hw.perflevel0.%s", c[i].size);
		if (sysctlbyname(name, &size, &l, NULL, 0) || size < c[i].ways * line) return;
		ccsidr[c[i].level][c[i].code] = (uint64_t)__builtin_ctzll(line / 16) | (uint64_t)(c[i].ways - 1) << 3 |
						(size / (c[i].ways * line) - 1) << 13;
	}
	*ksys_reg(KSYS_ENC(3, 1, 0, 0, 1)) = 3 | 4 << 3 | 1ULL << 21 | 2ULL << 24 | 1ULL << 27;	/* CLIDR_EL1 */
}

uint64_t *ksys_daif(void) { return &daif; }
uint64_t ksys_pc(void) { return pcs[kcpu_me()->no]; }
void ksys_like_first(int cpu)	/* a new processor begins with the first one's settings */
{
	for (int i = 0; i < 2048; i++) kcpus[cpu].el1[i] = kcpus[0].el1[i];
	for (int i = 0; i < 1 << 15; i++) rest[cpu][i] = rest[0][i];
	*ksys_reg_of(cpu, KSYS_ENC(3, 3, 14, 3, 1)) = 0;	/* CNTV_CTL_EL0: its timer is off */
	*ksys_reg_of(cpu, KSYS_ENC(3, 0, 0, 0, 5)) = (uint64_t)cpu;	/* MPIDR_EL1 */
	kcpus[cpu].waiting = kcpus[cpu].mask = 0;
}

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
	static uint64_t zeros[KCPUS];
	if (r == 31) { uint64_t *z = &zeros[kcpu_me()->no]; *z = 0; return z; }	/* xzr */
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

static void ill(void *ctx)
{
	ucontext_t *uc = ctx;
	uint64_t pc = uc->uc_mcontext->__ss.__pc;
	pcs[kcpu_me()->no] = pc;
	uint32_t insn = *(uint32_t *)pc;
	int rt = insn & 31;
	uint32_t enc = (insn >> 5) & 0x7FFF;
	note_insn(insn, pc);

	if ((insn & 0xFFF00000) == 0xD5300000) {	/* MRS Xt, <sysreg> */
		ksys_stats.mrs++;
		uint64_t v = *ksys_reg(enc);
		if (enc == KSYS_ENC(3, 3, 4, 2, 1)) v = daif;	/* DAIF */
		else if (enc == KSYS_ENC(3, 1, 0, 0, 0)) {	/* CCSIDR_EL1: of the cache CSSELR_EL1 names */
			uint64_t which = *ksys_reg(KSYS_ENC(3, 2, 0, 0, 0));
			v = (which >> 1 & 7) < 2 ? ccsidr[which >> 1 & 7][which & 1] : 0;
		}
		else if (enc == KSYS_ENC(3, 3, 14, 3, 1)) {	/* CNTV_CTL_EL0: ISTATUS is the counter reaching CVAL */
			v &= 3;
			if ((v & 1) && ksys_counter() >= *ksys_reg(KSYS_ENC(3, 3, 14, 3, 2))) v |= 4;
		}
		*xreg(uc, rt) = v;
	} else if ((insn & 0xFFF00000) == 0xD5100000) {	/* MSR <sysreg>, Xt */
		ksys_stats.msr++;
		uint64_t v = *xreg(uc, rt);
		if (enc == KSYS_ENC(3, 3, 4, 2, 1)) daif = v & 0x3C0;
		else {
			uint64_t *reg = ksys_reg(enc), old = *reg;
			*reg = v;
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
			*ksys_reg(KSYS_ENC(3, 0, 7, 4, 0)) = ksys_on_at ? ksys_on_at(insn, *xreg(uc, rt)) : 1;
		else if (crn == 8 && ksys_on_tlbi)	/* TLBI */
			ksys_on_tlbi(insn, *xreg(uc, rt));
		else if (crn == 7 && op1 == 0 && ((insn >> 8) & 11) == 1 && ksys_on_ic)	/* IC IALLUIS, IALLU */
			ksys_on_ic();
	} else if (insn == 0xD69F03E0) {	/* ERET: to EL1h only, for now */
		uint64_t spsr = *ksys_reg(KSYS_ENC(3, 0, 4, 0, 0));
		if ((spsr & 0x1F) != 5) die(uc, "eret to a mode other than EL1h", insn);
		daif = spsr & 0x3C0;
		uc->uc_mcontext->__ss.__cpsr = (uc->uc_mcontext->__ss.__cpsr & ~0xF0000000u) | (uint32_t)(spsr & 0xF0000000u);
		uc->uc_mcontext->__ss.__pc = *ksys_reg(KSYS_ENC(3, 0, 4, 0, 1));
		ksys_stats.eret++;
		if (ksys_after) ksys_after(uc);
		return;
	} else if (insn == 0xD503207F || insn == 0xD503205F) {	/* WFI, WFE */
		ksys_stats.wfi++;
		if (insn == 0xD503205F && kcpu_count > 1) ;	/* waiting for another processor: the trap was the wait */
		else if (ksys_on_wfi) ksys_on_wfi();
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

static void on_ill(int sig, siginfo_t *si, void *ctx)
{
	(void)sig; (void)si;
	KCPU_HANDLER(ctx, 1);
	ill(ctx);
	KCPU_HANDLER_END();
}

static void trap(void *ctx)
{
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
	if (insn == KSYS_BRK_DEBUGGER && ksys_on_bugcheck) {
		fprintf(stderr, "Windows stopped in its kernel debugger\n");
		uc->uc_mcontext->__ss.__x[0] = 0;
		ksys_on_bugcheck(uc);
		_exit(72);
	}
	if (insn == 0xD4224680 && ksys_on_bugcheck) {	/* brk #0x1234: KeBugCheckEx, placed by the host */
		ksys_on_bugcheck(uc);
		_exit(72);
	}
	if ((insn & 0xFFE0001F) == 0xD4200000 && ksys_on_brk && ksys_on_brk(uc, (insn >> 5) & 0xFFFF))
		return;
	die(uc, "breakpoint", insn);
}

static void on_trap(int sig, siginfo_t *si, void *ctx)
{
	(void)sig; (void)si;
	KCPU_HANDLER(ctx, 1);
	trap(ctx);
	KCPU_HANDLER_END();
}

void ksys_stack(void)
{
	static uint8_t altstack[KCPUS][1 << 20] __attribute__((aligned(16)));
	stack_t ss = { .ss_sp = altstack[kcpu_me()->no], .ss_size = sizeof altstack[0] };
	sigaltstack(&ss, NULL);
}

void ksys_install(void)
{
	/* handlers run on a stack of their own: the kernel's stack may be an
	 * address the host has not mirrored yet, and macOS kills a process whose
	 * signal it cannot deliver */
	ksys_stack();
	struct sigaction sa = { .sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK };
	sa.sa_sigaction = on_ill;
	sigaction(SIGILL, &sa, NULL);
	sa.sa_sigaction = on_trap;
	sigaction(SIGTRAP, &sa, NULL);
}
