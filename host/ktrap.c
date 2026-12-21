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
#include "kmem.h"
#include "ksys.h"
#include <stdio.h>
#include <string.h>
#include <sys/ucontext.h>

struct kx_targets kx_targets;
struct ktrap_stats ktrap_stats;
int ktrap_verbose;
extern void kx_sync_trampoline(void);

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
#define H_X19		(CTX_SIZE + 0x000)	/* x19..x28 */
#define H_FPCR		(CTX_SIZE + 0x050)
#define H_FPSR		(CTX_SIZE + 0x054)
#define H_V		(CTX_SIZE + 0x060)	/* q0..q31 */
#define FRAME_SIZE	(CTX_SIZE + 0x260)
/* KTRAP_FRAME and KEXCEPTION_FRAME (ksarm64.h) */
#define TF_SAVED_IRQL	0x04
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

#define U64(b, o) (*(uint64_t *)((b) + (o)))
#define U32(b, o) (*(uint32_t *)((b) + (o)))

int ktrap_deliver(void *ctx, uint32_t esr, uint64_t far)
{
	ucontext_t *uc = ctx;
	__typeof__(uc->uc_mcontext->__ss) *ss = &uc->uc_mcontext->__ss;
	__typeof__(uc->uc_mcontext->__ns) *ns = &uc->uc_mcontext->__ns;
	static uint8_t f[FRAME_SIZE];
	uint64_t sp = ss->__sp, at = (sp - 16 - FRAME_SIZE) & ~15ULL;
	uint64_t *daif = ksys_daif();
	uint64_t spsr = 5 | (ss->__cpsr & 0xF0000000u) | *daif;	/* EL1h */

	if (!kx_targets.handler) return 0;
	if (ktrap_verbose)
		fprintf(stderr, "ktrap: exception ESR 0x%08x at pc 0x%llx (lr 0x%llx), address 0x%llx\n", esr,
			(unsigned long long)ss->__pc, (unsigned long long)ss->__lr, (unsigned long long)far);
	memset(f, 0, sizeof f);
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
	if (!km_rw(at, f, sizeof f, 1)) return 0;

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

static int resume(ucontext_t *uc, uint64_t at)
{
	__typeof__(uc->uc_mcontext->__ss) *ss = &uc->uc_mcontext->__ss;
	__typeof__(uc->uc_mcontext->__ns) *ns = &uc->uc_mcontext->__ns;
	static uint8_t f[FRAME_SIZE], tf[TF_SIZE], ex[EX_SIZE], vfp[0x210];
	if (!km_rw(at, f, sizeof f, 0)) return 0;
	uint64_t tfp = U64(f, C_TRAP_PTR), exp = U64(f, C_EXC_PTR);
	if (!tfp || !km_rw(tfp, tf, sizeof tf, 0)) return 0;
	if (exp && !km_rw(exp, ex, sizeof ex, 0)) return 0;
	uint64_t spsr = U64(tf, TF_SPSR);
	if ((spsr & 0xF) != 5) {
		fprintf(stderr, "ktrap: return to mode 0x%llx is not done yet\n", (unsigned long long)(spsr & 0xF));
		return 0;
	}
	for (int i = 0; i < 18; i++) ss->__x[i] = U64(tf, TF_X0 + i * 8);
	for (int i = 0; i < 10; i++) ss->__x[19 + i] = exp ? U64(ex, EX_X19 + i * 8) : U64(f, H_X19 + i * 8);
	ss->__fp = exp ? U64(ex, EX_FP) : U64(tf, TF_FP);
	ss->__lr = exp ? U64(ex, EX_LR) : U64(tf, TF_LR);
	ss->__sp = U64(tf, TF_SP);
	ss->__pc = U64(tf, TF_PC);
	ss->__cpsr = (ss->__cpsr & 0x0FFFFFFFu) | (uint32_t)(spsr & 0xF0000000u);
	*ksys_daif() = spsr & 0x3C0;
	uint64_t v = U64(tf, TF_VFP), kind = 0;
	if (v && km_rw(v, vfp, sizeof vfp, 0)) kind = U64(vfp, 0);
	if (v && kind != 1 && kind != 2) {
		ns->__fpcr = U32(vfp, 8);
		ns->__fpsr = U32(vfp, 12);
		memcpy(ns->__v, vfp + 0x10, sizeof ns->__v);
	} else {
		ns->__fpcr = U32(f, H_FPCR);
		ns->__fpsr = U32(f, H_FPSR);
		memcpy(ns->__v, f + H_V, sizeof ns->__v);
	}
	ktrap_stats.resumed++;
	return 1;
}

int ktrap_brk(void *ctx, uint32_t imm)
{
	ucontext_t *uc = ctx;
	if (imm == 0x5ec1) {
		if (resume(uc, uc->uc_mcontext->__ss.__x[19])) return 1;
		fprintf(stderr, "ktrap: cannot resume from the kernel's frames\n");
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
