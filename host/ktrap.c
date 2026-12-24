// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: deliver a synchronous exception to LiberNT, as the CPU would.
//
// LiberNT's vector (ntos/ke/arm64/trapvec.S) saves the interrupted registers in
// an ARM64_EARLY_SYNC_CONTEXT on the kernel stack and calls
// KiArm64HandleSynchronousException; KiTrapReturn then reloads the registers
// from the trap and exception frames that function filled in. Both use x18,
// which macOS clears on every trap, so the host does those two parts: it builds
// the context here, and reloads the registers when the stand-in vector
// (ktrap_asm.S) traps back with brk #0x5ec1.
#include "ktrap.h"
#include "kcpu.h"
#include "kshare.h"
#include "kdisk.h"
#include "kgpu.h"
#include "knet.h"
#include "ksound.h"
#include "kscreen.h"
#include "kmem.h"
#include "ksys.h"
#include "kuser.h"
#include "kirq.h"

void kstart_backtrace(uint64_t fp);	/* kstart.c: the frames from fp, named */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ucontext.h>

/* a buffer of each processor's own */
#define OWN(type, name, n) static type name##_all[KCPUS][n] __attribute__((aligned(16))); type *name = name##_all[kcpu_me()->no]

struct kx_targets kx_targets;
struct ktrap_stats ktrap_stats;
int ktrap_verbose;
extern void kx_sync_trampoline(void);
extern void kx_irq_trampoline(void);
extern void kx_thread_user(void);
extern __attribute__((noreturn)) void kx_enter(uint64_t at, void (*fn)(void));

/* ARM64_EARLY_SYNC_CONTEXT (ntos/ke/arm64/trapc.c), then the host's own save area */
#define CTX_SIZE	0x580
#define C_VECTOR	0x000
#define C_ESR		0x008
#define C_FAR		0x010
#define C_ELR		0x018
#define C_SPSR		0x020
#define C_X		0x028	/* x0..x30 */
#define C_SP		0x120
#define C_PC		0x128
#define C_PSTATE	0x130
#define C_TRAP_PTR	0x138
#define C_EXC_PTR	0x140
#define C_VFP		0x360	/* KARM64_VFP_STATE: Link, Fpcr, Fpsr, q0..q31 */
#define C_FPCR		0x368
#define C_FPSR		0x36C
#define C_NEON		0x370
#define H_X19		(CTX_SIZE + 0x000)	/* x19..x28 */
#define H_FPCR		(CTX_SIZE + 0x050)
#define H_FPSR		(CTX_SIZE + 0x054)
#define H_V		(CTX_SIZE + 0x060)	/* q0..q31 */
#define FRAME_SIZE	(CTX_SIZE + 0x260)
/* KTRAP_FRAME and KEXCEPTION_FRAME (ksarm64.h) */
#define TF_SAVED_IRQL	0x04
#define TF_RESERVED	0x04	/* (0x4D50 << 16) | PreviousMode << 8 | SavedIrql */
#define TF_VFP		0x10
#define TF_SPSR		0x90
#define TF_SP		0x98
#define TF_X0		0xa0	/* x0..x18 */
#define TF_LR		0x138
#define TF_FP		0x140
#define TF_PC		0x148
#define TF_SIZE		0x150
#define EX_X19		0x60	/* x19..x28 */
#define EX_FP		0xb0
#define EX_LR		0xb8
#define EX_SIZE		0xc0
#define EX_LENGTH	0xc8	/* KEXCEPTION_FRAME_LENGTH */
/* the IRQ frame of KiArm64PermVectorIrqLowerA64_Handler (trapvec.S) */
#define IRQ_SIZE	0x3D0
#define IRQ_X0		0x00	/* x0..x19 */
#define IRQ_X20		0xA0
#define IRQ_FP		0xB0
#define IRQ_ELR		0xC0
#define IRQ_SPSR	0xC8
#define IRQ_SP		0xD0
#define IRQ_NEON	0xE0
#define IRQ_FPCR	0x2E0
#define IRQ_FPSR	0x2E8
#define IRQ_X22		0x2F0	/* x22..x28 */
#define IRQ_COUNT	0x330
/* KPCR and KTHREAD (ksarm64.h) */
#define PC_CURRENT_THREAD 0x988
#define TH_DEBUG_ACTIVE	0x03
#define PC_CURRENT_IRQL	0x38
#define TH_INITIAL_STACK 0x28
#define TH_TRAP_FRAME	0x88
#define TH_TEB		0xe8
#define TH_PREVIOUS_MODE 0x252

#define U64(b, o) (*(uint64_t *)((b) + (o)))
#define U32(b, o) (*(uint32_t *)((b) + (o)))

/* the last exceptions the kernel was given, for the report of a crash */
static struct past { uint64_t pc, lr, far, thread, sp; uint32_t esr, cpu, n; } past[32];
static uint32_t pasts;
void ktrap_history(const char *(*name)(uint64_t va, uint64_t *off))
{
	for (uint32_t n = pasts > 32 ? pasts - 32 : 0; n < pasts; n++) {
		struct past *p = &past[n % 32];
		uint64_t o, l;
		const char *f = name(p->pc, &o), *g = name(p->lr, &l);
		fprintf(stderr, "  exception %u: processor %u, thread %llx, ESR %08x, address %llx, pc %s+0x%llx, lr %s+0x%llx, sp %llx\n", p->n, p->cpu, (unsigned long long)p->thread, p->esr,
			(unsigned long long)p->far, f, (unsigned long long)o, g, (unsigned long long)l, (unsigned long long)p->sp);
	}
}

uint64_t ktrap_last_far(void)
{
	for (uint32_t n = pasts, k = 0; n && k < 32; k++) if (past[--n % 32].cpu == (uint32_t)kcpu_me()->no) return past[n % 32].far;
	return 0;
}

static uint64_t current_thread(void);
int ktrap_deliver(void *ctx, uint32_t esr, uint64_t far)
{
	ucontext_t *uc = ctx;
	__typeof__(uc->uc_mcontext->__ss) *ss = &uc->uc_mcontext->__ss;
	__typeof__(uc->uc_mcontext->__ns) *ns = &uc->uc_mcontext->__ns;
	OWN(uint8_t, f, FRAME_SIZE);
	uint64_t sp = ss->__sp, at = (sp - 16 - FRAME_SIZE) & ~15ULL;
	uint64_t *daif = ksys_daif();
	uint64_t spsr = 5 | (ss->__cpsr & 0xF0000000u) | *daif;	/* EL1h */

	if (!kx_targets.handler) return 0;
	{
		uint32_t n = __atomic_fetch_add(&pasts, 1, __ATOMIC_RELAXED);
		past[n % 32] = (struct past){ ss->__pc, ss->__lr, far, current_thread(), sp, esr, (uint32_t)kcpu_me()->no, n };
	}
	static struct last { uint64_t far, pc; long same; } lasts[KCPUS];
	struct last *last = &lasts[kcpu_me()->no];
#define last_far last->far
#define last_pc last->pc
#define same last->same
	if (far == last_far && ss->__pc == last_pc) {
		if (same == 998) km_explain = 1;	/* so that the 1000th says why */
		if (++same == 1000) {	/* the kernel says it fixed this, and it faults again */
			fprintf(stderr, "ktrap: the same exception 1000 times: ESR 0x%08x at pc 0x%llx (lr 0x%llx), address 0x%llx; TTBR0 0x%llx\n",
				esr, (unsigned long long)ss->__pc, (unsigned long long)ss->__lr, (unsigned long long)far,
				(unsigned long long)*ksys_reg(KSYS_ENC(3, 0, 2, 0, 0)));
			km_dump_walk(far);
			fprintf(stderr, "ktrap: why the host could not do it: %s\n", km_why);
			kstart_backtrace(ss->__fp);
		}
	} else { last_far = far; last_pc = ss->__pc; same = 0; }
#undef last_far
#undef last_pc
#undef same
	if (ktrap_verbose)
		fprintf(stderr, "ktrap: exception ESR 0x%08x at pc 0x%llx (lr 0x%llx), address 0x%llx\n", esr,
			(unsigned long long)ss->__pc, (unsigned long long)ss->__lr, (unsigned long long)far);
	memset(f, 0, FRAME_SIZE);
	U64(f, C_VECTOR) = 4;	/* sync, current EL, SPx */
	U64(f, C_ESR) = esr;
	U64(f, C_FAR) = far;
	U64(f, C_ELR) = ss->__pc;
	U64(f, C_SPSR) = spsr;
	for (int i = 0; i < 29; i++) U64(f, C_X + i * 8) = ss->__x[i];
	U64(f, C_X + 29 * 8) = ss->__fp;
	U64(f, C_X + 30 * 8) = ss->__lr;
	U64(f, C_SP) = sp;
	U64(f, C_PC) = ss->__pc;
	U64(f, C_PSTATE) = spsr;
	for (int i = 0; i < 10; i++) U64(f, H_X19 + i * 8) = ss->__x[19 + i];
	U32(f, H_FPCR) = ns->__fpcr;
	U32(f, H_FPSR) = ns->__fpsr;
	memcpy(f + H_V, ns->__v, sizeof ns->__v);
	U32(f, C_FPCR) = ns->__fpcr;	/* what the vector saves (ARM64_SAVE_NEON) */
	U32(f, C_FPSR) = ns->__fpsr;
	memcpy(f + C_NEON, ns->__v, sizeof ns->__v);
	if (!km_rw(at, f, FRAME_SIZE, 1)) return 0;

	*ksys_reg(KSYS_ENC(3, 0, 4, 0, 1)) = ss->__pc;	/* ELR_EL1 */
	*ksys_reg(KSYS_ENC(3, 0, 4, 0, 0)) = spsr;	/* SPSR_EL1 */
	*ksys_reg(KSYS_ENC(3, 0, 5, 2, 0)) = esr;	/* ESR_EL1 */
	*ksys_reg(KSYS_ENC(3, 0, 6, 0, 0)) = far;	/* FAR_EL1 */
	*daif = 0x3C0;	/* exception entry masks everything */
	ss->__sp = at;
	ss->__x[0] = at;
	ss->__pc = (uint64_t)kx_sync_trampoline;
	ktrap_stats.delivered++;
	return 1;
}

static uint64_t current_thread(void)
{
	uint64_t pcr = kcpu_pcr(), thread = 0;
	km_rw(pcr + PC_CURRENT_THREAD, &thread, 8, 0);
	return thread;
}

/*
 * Programs run at IRQL 0. Leaving the kernel at another one is a mistake that
 * Windows itself only finds at the end of the thread's next system call, too
 * late to see who made it; entering at another one means that somebody wrote to
 * this processor's block while it ran a program.
 */
int ktrap_slow_ms;	/* LIBEROXS_TIMES=n: also each exception or system call that takes n ms or more */
static struct { uint64_t t, thread; uint32_t esr; uint64_t far, pc; } began[KCPUS * 64];
static uint64_t ticks(void) { return __builtin_arm_rsr64("CNTVCT_EL0"); }
static void slow_begin(uint32_t esr, uint64_t far, uint64_t pc)
{
	uint64_t th = current_thread(), i = (th >> 12) * 31 % (KCPUS * 64);
	began[i].t = ticks(); began[i].thread = th; began[i].esr = esr; began[i].far = far; began[i].pc = pc;
}
extern void kstart_time(const char *what);
static void slow_end(void)
{
	uint64_t th = current_thread(), i = (th >> 12) * 31 % (KCPUS * 64), ms10, process = 0;
	if (began[i].thread != th || (ms10 = (ticks() - began[i].t) * 10000 / __builtin_arm_rsr64("CNTFRQ_EL0")) < (uint64_t)ktrap_slow_ms * 10) return;
	char name[16] = "?", what[160];
	km_rw(th + 0x240, &process, 8, 0);
	km_rw(process + 0x328, name, 15, 0);
	name[15] = 0;
	snprintf(what, sizeof what, "    %s thread %llx: %s 0x%x (%llx) took %llu.%llu ms", name, (unsigned long long)th, began[i].esr >> 26 == 0x15 ? "system call" : "exception",
		began[i].esr >> 26 == 0x15 ? began[i].esr & 0xFFFF : began[i].esr, (unsigned long long)began[i].far, (unsigned long long)ms10 / 10, (unsigned long long)ms10 % 10);
	kstart_time(what);
}
static void check_irql(const char *when, uint64_t what)
{
	static int said;
	uint64_t pcr = kcpu_pcr();
	uint8_t irql = pcr ? *(volatile uint8_t *)(pcr + PC_CURRENT_IRQL) : 0;
	if (!irql || said++ > 20) return;
	fprintf(stderr, "ktrap: IRQL %d on processor %d %s (%llx), thread %llx\n", irql, kcpu_me()->no, when,
		(unsigned long long)what, (unsigned long long)current_thread());
}

/* the floating-point state a trap frame's VfpState says to restore */
static void load_vfp(uint64_t v, uint32_t *fpcr, uint32_t *fpsr, uint8_t q[32][16])
{
	OWN(uint8_t, vfp, 0x210);
	uint64_t kind = 0;
	if (v && km_rw(v, vfp, 0x210, 0)) kind = U64(vfp, 0);
	if (!v) { *fpcr = 0; *fpsr = 0; memset(q, 0, 512); return; }
	*fpcr = U32(vfp, 8);
	if (kind == 1 || kind == 2) {	/* a service frame: q8-q15 live, the rest zero */
		for (int i = 0; i < 32; i++) if (i < 8 || i > 15) memset(q[i], 0, 16);
		return;
	}
	*fpsr = U32(vfp, 12);
	memcpy(q, vfp + 0x10, 512);
}

/* KiTrapReturn: return to what the trap and exception frames hold. f is the
 * host's early context when there is one (x19-x28 without an exception frame). */
static int resume_frames(ucontext_t *uc, uint64_t tfp, uint64_t exp, const uint8_t *f)
{
	__typeof__(uc->uc_mcontext->__ss) *ss = &uc->uc_mcontext->__ss;
	__typeof__(uc->uc_mcontext->__ns) *ns = &uc->uc_mcontext->__ns;
	OWN(uint8_t, tf, TF_SIZE);
	OWN(uint8_t, ex, EX_SIZE);
	if (!tfp || !km_rw(tfp, tf, TF_SIZE, 0)) return 0;
	if (exp && !km_rw(exp, ex, EX_SIZE, 0)) return 0;
	uint64_t spsr = U32(tf, TF_SPSR), thread = current_thread();	/* a ULONG */
	uint32_t cookie = U32(tf, TF_RESERVED);
	if (thread && (cookie >> 16) == 0x4D50) {	/* the PreviousMode a Zw call saved */
		uint8_t mode = (uint8_t)(cookie >> 8);
		km_rw(thread + TH_PREVIOUS_MODE, &mode, 1, 1);
	}
	if ((spsr & 0xF) == 0) {	/* to user mode: the VM */
		OWN(kuser_regs, r_, 1);
#define r (*r_)
		uint64_t initial = 0, teb = 0;
		uint8_t debug = 0;
		for (int i = 0; i < 19; i++) r.x[i] = U64(tf, TF_X0 + i * 8);
		if (thread) {
			km_rw(thread + TH_INITIAL_STACK, &initial, 8, 0);
			km_rw(thread + TH_TEB, &teb, 8, 0);
			km_rw(thread + TH_DEBUG_ACTIVE, &debug, 1, 0);
		}
		if (!(debug & 4)) r.x[18] = teb;
		for (int i = 0; i < 10; i++)
			r.x[19 + i] = exp ? U64(ex, EX_X19 + i * 8) : f ? U64(f, H_X19 + i * 8) : ss->__x[19 + i];
		r.x[29] = exp ? U64(ex, EX_FP) : U64(tf, TF_FP);
		r.x[30] = exp ? U64(ex, EX_LR) : U64(tf, TF_LR);
		r.sp = U64(tf, TF_SP);
		r.pc = U64(tf, TF_PC);
		r.pstate = spsr & ~0x1FULL;
		memcpy(r.v, ns->__v, sizeof r.v);
		r.fpsr = ns->__fpsr;
		load_vfp(U64(tf, TF_VFP), &r.fpcr, &r.fpsr, r.v);
		ktrap_stats.to_user++;
		kuser_go(uc, &r, initial);
#undef r
		return 1;
	}
	if ((spsr & 0xF) != 5) {
		fprintf(stderr, "ktrap: return to mode 0x%llx is not done yet\n", (unsigned long long)(spsr & 0xF));
		return 0;
	}
	for (int i = 0; i < 18; i++) ss->__x[i] = U64(tf, TF_X0 + i * 8);
	for (int i = 0; i < 10; i++) ss->__x[19 + i] = exp ? U64(ex, EX_X19 + i * 8) : f ? U64(f, H_X19 + i * 8) : ss->__x[19 + i];
	ss->__fp = exp ? U64(ex, EX_FP) : U64(tf, TF_FP);
	ss->__lr = exp ? U64(ex, EX_LR) : U64(tf, TF_LR);
	ss->__sp = U64(tf, TF_SP);
	ss->__pc = U64(tf, TF_PC);
	ss->__cpsr = (ss->__cpsr & 0x0FFFFFFFu) | (uint32_t)(spsr & 0xF0000000u);
	*ksys_daif() = spsr & 0x3C0;
	uint32_t fpcr = ns->__fpcr, fpsr = ns->__fpsr;
	load_vfp(U64(tf, TF_VFP), &fpcr, &fpsr, (uint8_t (*)[16])ns->__v);
	ns->__fpcr = fpcr;
	ns->__fpsr = fpsr;
	ktrap_stats.resumed++;
	return 1;
}

static int resume(ucontext_t *uc, uint64_t at)
{
	OWN(uint8_t, f, FRAME_SIZE);
	if (!km_rw(at, f, FRAME_SIZE, 0)) return 0;
	return resume_frames(uc, U64(f, C_TRAP_PTR), U64(f, C_EXC_PTR), f);
}

/* back from an interrupt taken in user mode: the IRQ frame holds the thread */
static int resume_irq(ucontext_t *uc, uint64_t at)
{
	OWN(uint8_t, q, IRQ_SIZE);
	OWN(kuser_regs, r_, 1);
#define r (*r_)
	if (!km_rw(at, q, IRQ_SIZE, 0)) return 0;
	uint64_t spsr = U64(q, IRQ_SPSR), thread = current_thread(), initial = 0;
	if ((spsr & 0xF) != 0) {
		fprintf(stderr, "ktrap: an interrupt from user mode returns to mode 0x%llx\n", (unsigned long long)(spsr & 0xF));
		return 0;
	}
	for (int i = 0; i < 20; i++) r.x[i] = U64(q, IRQ_X0 + i * 8);
	r.x[20] = U64(q, IRQ_X20);
	r.x[21] = U64(q, IRQ_X20 + 8);
	for (int i = 0; i < 7; i++) r.x[22 + i] = U64(q, IRQ_X22 + i * 8);
	r.x[29] = U64(q, IRQ_FP);
	r.x[30] = U64(q, IRQ_FP + 8);
	r.sp = U64(q, IRQ_SP);
	r.pc = U64(q, IRQ_ELR);
	r.pstate = spsr;
	r.fpcr = U32(q, IRQ_FPCR);
	r.fpsr = U32(q, IRQ_FPSR);
	memcpy(r.v, q + IRQ_NEON, sizeof r.v);
	if (thread) km_rw(thread + TH_INITIAL_STACK, &initial, 8, 0);
	ktrap_stats.to_user++;
	kuser_go(uc, &r, initial);
#undef r
	return 1;
}

/* from ktrap_asm.S, on the host's stack and not in a signal handler: back to the
 * program from the frame at `at` (kind 1: an interrupt's, 2: a trap frame, with its
 * exception frame at ex). A signal costs 2 to 3
 * microseconds, and every system call came through here with one. */
void ktrap_to_user(uint64_t at, int kind, uint64_t ex)
{
	OWN(struct __darwin_mcontext64, mc_, 1);
	OWN(ucontext_t, uc_, 1);
#define mc (*mc_)
#define uc (*uc_)
	const uint8_t *kx_fp = kcpu_me()->fp;
	int irq = kind == 1;
	kcpu_me()->in_host = 1;
	if (ktrap_slow_ms && !irq) slow_end();
	check_irql(irq ? "returning from an interrupt to a program" : "returning to a program", at);
	uc.uc_mcontext = &mc;
	memcpy(&mc.__ns.__v[8], kx_fp, 128);
	mc.__ns.__fpcr = (uint32_t)U64(kx_fp, 128);
	mc.__ns.__fpsr = (uint32_t)U64(kx_fp, 136);
	if (!(irq ? resume_irq(&uc, at) : kind == 2 ? resume_frames(&uc, at, ex, NULL) : resume(&uc, at))) {
		fprintf(stderr, "ktrap: cannot return to the program from the kernel's frames\n");
		exit(70);
	}
#undef mc
#undef uc
	kuser_run();
}

/* the CPU taking an exception from EL0: the vector's frames on SP_EL1 */
void ktrap_user_sync(const kuser_regs *r, uint64_t kernel_sp, uint32_t esr, uint64_t far)
{
	OWN(uint8_t, f, FRAME_SIZE);
	uint64_t at = (kernel_sp - 0x80 - FRAME_SIZE) & ~15ULL;
	check_irql("entering from a program", esr);
	if (ktrap_slow_ms) slow_begin(esr, far, r->pc);
	memset(f, 0, FRAME_SIZE);
	U64(f, C_VECTOR) = 8;	/* sync, lower EL, AArch64 */
	U64(f, C_ESR) = esr;
	U64(f, C_FAR) = far;
	U64(f, C_ELR) = r->pc;
	U64(f, C_SPSR) = r->pstate;
	for (int i = 0; i < 31; i++) U64(f, C_X + i * 8) = r->x[i];
	U64(f, C_SP) = r->sp;
	U64(f, C_PC) = r->pc;
	U64(f, C_PSTATE) = r->pstate;
	U32(f, C_FPCR) = r->fpcr;
	U32(f, C_FPSR) = r->fpsr;
	memcpy(f + C_NEON, r->v, sizeof r->v);
	for (int i = 0; i < 10; i++) U64(f, H_X19 + i * 8) = r->x[19 + i];
	U32(f, H_FPCR) = r->fpcr;
	U32(f, H_FPSR) = r->fpsr;
	memcpy(f + H_V, r->v, sizeof r->v);
	if (!km_rw(at, f, FRAME_SIZE, 1)) {
		fprintf(stderr, "ktrap: no kernel stack at %#llx for an exception from user mode\n", (unsigned long long)at);
		exit(70);
	}
	*ksys_reg(KSYS_ENC(3, 0, 4, 0, 1)) = r->pc;	/* ELR_EL1 */
	*ksys_reg(KSYS_ENC(3, 0, 4, 0, 0)) = r->pstate;	/* SPSR_EL1 */
	*ksys_reg(KSYS_ENC(3, 0, 5, 2, 0)) = esr;	/* ESR_EL1 */
	*ksys_reg(KSYS_ENC(3, 0, 6, 0, 0)) = far;	/* FAR_EL1 */
	*ksys_reg(KSYS_ENC(3, 0, 4, 1, 0)) = r->sp;	/* SP_EL0 */
	*ksys_daif() = 0x3C0;
	ktrap_stats.from_user++;
	kcpu_me()->in_host = 0;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);	/* before its first look-up (kcpu_settle) */
	kx_enter(at, kx_sync_trampoline);
}

/* the CPU taking an IRQ from EL0: KiArm64PermVectorIrqLowerA64_Handler's frame */
void ktrap_user_irq(const kuser_regs *r, uint64_t kernel_sp)
{
	OWN(uint8_t, q, IRQ_SIZE);
	uint64_t at = (kernel_sp - IRQ_SIZE) & ~15ULL;
	check_irql("entering from a program by an interrupt", 0);
	memset(q, 0, IRQ_SIZE);
	for (int i = 0; i < 20; i++) U64(q, IRQ_X0 + i * 8) = r->x[i];
	U64(q, IRQ_X20) = r->x[20];
	U64(q, IRQ_X20 + 8) = r->x[21];
	for (int i = 0; i < 7; i++) U64(q, IRQ_X22 + i * 8) = r->x[22 + i];
	U64(q, IRQ_FP) = r->x[29];
	U64(q, IRQ_FP + 8) = r->x[30];
	U64(q, IRQ_ELR) = r->pc;
	U64(q, IRQ_SPSR) = r->pstate;
	U64(q, IRQ_SP) = r->sp;
	memcpy(q + IRQ_NEON, r->v, sizeof r->v);
	U32(q, IRQ_FPCR) = r->fpcr;
	U32(q, IRQ_FPSR) = r->fpsr;
	U64(q, IRQ_COUNT) = ksys_counter();
	if (!km_rw(at, q, IRQ_SIZE, 1)) {
		fprintf(stderr, "ktrap: no kernel stack at %#llx for an interrupt from user mode\n", (unsigned long long)at);
		exit(70);
	}
	*ksys_reg(KSYS_ENC(3, 0, 4, 0, 1)) = r->pc;
	*ksys_reg(KSYS_ENC(3, 0, 4, 0, 0)) = r->pstate;
	*ksys_reg(KSYS_ENC(3, 0, 4, 1, 0)) = r->sp;
	*ksys_daif() = 0x3C0;
	ktrap_stats.irq_from_user++;
	kcpu_me()->in_host = 0;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);	/* before its first look-up (kcpu_settle) */
	kx_enter(at, kx_irq_trampoline);
}

/* KiThreadStartup's way to user mode: x0 = the trap frame */
void ktrap_thread_user(void *ctx, uint64_t trap)
{
	ucontext_t *uc = ctx;
	check_irql("starting a thread's program", trap);
	uc->uc_mcontext->__ss.__x[0] = trap;
	uc->uc_mcontext->__ss.__x[1] = trap - EX_LENGTH;
	uc->uc_mcontext->__ss.__pc = (uint64_t)kx_thread_user;
}

static int device(ucontext_t *uc, uint32_t imm);
int ktrap_brk(void *ctx, uint32_t imm)
{
	ucontext_t *uc = ctx;
	if (imm >= 0x5ec9 && imm <= 0x5ecc) {	/* the host's side of a device: one processor at a time */
		kcpu_devices(1);
		int r = device(uc, imm);
		kcpu_devices(0);
		return r;
	}
	if (imm == 0x5ecf) {	/* the hard disk: x0 = operation, x1 to x3 = its arguments (kdisk.c) */
		uint64_t *x = uc->uc_mcontext->__ss.__x;
		x[0] = (uint64_t)kdisk_call(x[0], x[1], x[2], x[3]);
		uc->uc_mcontext->__ss.__pc += 4;
		return 1;
	}
	if (imm == 0x5ed0) {	/* the GPU for programs: x0 = operation, x1 to x5 = its arguments (kgpu.c) */
		uint64_t a[6];
		for (int i = 0; i < 6; i++) a[i] = uc->uc_mcontext->__ss.__x[i];
		uc->uc_mcontext->__ss.__x[0] = (uint64_t)kgpu_call(a);
		uc->uc_mcontext->__ss.__pc += 4;
		return 1;
	}
	if (imm == 0x5ece) {	/* a DSB after TLBIs (kpatch.c) */
		kcpu_me()->tlbi = 0;
		kuser_flush(0);
		uc->uc_mcontext->__ss.__pc += 4;
		return 1;
	}
	if (imm == 0x5ecd) {	/* x0 = 0: wake the processors in x1; 1: start another at x1, stack x2, argument x3 */
		__uint64_t *x = uc->uc_mcontext->__ss.__x;
		if (x[0] == 1) x[0] = (uint64_t)kcpu_start(x[1], x[2], x[3]);
		else for (int i = 0; i < KCPUS; i++) if (x[1] >> i & 1) kirq_wake(i);
		uc->uc_mcontext->__ss.__pc += 4;
		return 1;
	}
	if (imm == 0x5ec1) {
		if (resume(uc, uc->uc_mcontext->__ss.__x[19])) return 1;
		fprintf(stderr, "ktrap: cannot resume from the kernel's frames\n");
		return 0;
	}
	if (imm == 0x5ec3) {	/* thread startup: x19 = trap frame, x20 = exception frame */
		uint64_t thread = current_thread(), zero = 0;
		if (thread) km_rw(thread + TH_TRAP_FRAME, &zero, 8, 1);
		if (resume_frames(uc, uc->uc_mcontext->__ss.__x[19], uc->uc_mcontext->__ss.__x[20], NULL)) return 1;
		fprintf(stderr, "ktrap: cannot start the thread in user mode\n");
		return 0;
	}
	if (imm == 0x5ec4) {	/* back from an interrupt from user mode: x19 = the IRQ frame */
		if (resume_irq(uc, uc->uc_mcontext->__ss.__x[19])) return 1;
		fprintf(stderr, "ktrap: cannot return from an interrupt to user mode\n");
		return 0;
	}
	if (imm == 0x5ec6) {	/* from kx_trap_return: x19 = trap frame, x20 = exception frame */
		if (resume_frames(uc, uc->uc_mcontext->__ss.__x[19], uc->uc_mcontext->__ss.__x[20], NULL)) return 1;
		fprintf(stderr, "ktrap: KiTrapReturn cannot return to its frames\n");
		return 0;
	}
	if (imm == 0x5ec2) {
		uint8_t f[0x40];
		km_rw(uc->uc_mcontext->__ss.__x[19], f, sizeof f, 0);
		fprintf(stderr, "ktrap: the kernel did not handle the exception: ESR 0x%llx at 0x%llx, address 0x%llx\n",
			(unsigned long long)U64(f, C_ESR), (unsigned long long)U64(f, C_ELR), (unsigned long long)U64(f, C_FAR));
		return 0;
	}
	return 0;
}

static int device(ucontext_t *uc, uint32_t imm)
{
	if (imm == 0x5eca) {	/* the input driver (x0 = 0) and the display driver (kscreen.c) */
		__uint64_t *x = uc->uc_mcontext->__ss.__x;
		x[0] = (uint64_t)kscreen_call(x[0], x[1], x[2]);
		uc->uc_mcontext->__ss.__pc += 4;
		return 1;
	}
	if (imm == 0x5ecc) {	/* the sound card: x0 = operation, x1, x2 = its arguments (ksound.c) */
		uc->uc_mcontext->__ss.__x[0] = (uint64_t)ksound_call(uc->uc_mcontext->__ss.__x[0], uc->uc_mcontext->__ss.__x[1], uc->uc_mcontext->__ss.__x[2]);
		uc->uc_mcontext->__ss.__pc += 4;
		return 1;
	}
	if (imm == 0x5ecb) {	/* the network adapter: x0 = operation, x1 = buffer, x2 = size (knet.c) */
		uc->uc_mcontext->__ss.__x[0] = (uint64_t)knet_call(uc->uc_mcontext->__ss.__x[0], uc->uc_mcontext->__ss.__x[1], uc->uc_mcontext->__ss.__x[2]);
		uc->uc_mcontext->__ss.__pc += 4;
		return 1;
	}
	if (imm == 0x5ec9) {	/* the share driver: x1 = a request (kshare.c) */
		kshare_call(uc->uc_mcontext->__ss.__x[1]);
		uc->uc_mcontext->__ss.__pc += 4;
		return 1;
	}
	return 0;
}
