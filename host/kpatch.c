// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: privileged instructions that need no trap.
//
// The kernel runs at EL0, where each access to a system register traps to
// ksys.c, at 1 to 2 microseconds. Most only read or write a register that is a
// variable of ksys. When the kernel's code is loaded, such an instruction is
// replaced by a branch to a few instructions that do the same in memory:
//   MRS of an EL1 register, or DAIF        a load
//   MSR of one                             a store
//   MSR TTBR0/1_EL1                        a store if nothing changes, or for the
//                                          empty root every switch passes through;
//                                          else the instruction itself (kmem.c)
//   MSR DAIF, DAIFSet, DAIFClr             a store; the instruction itself if this
//                                          unmasks and an interrupt waits (kirq.c)
//   With several processors IC traps, and TLBI and DSB work together: a TLBI is noted,
//   and the DSB after it tells the programs' processors, once for all of them.
//   TLBI of one address                    a note for the VM's TLB (kuser.c), and
//                                          nothing more if none of our mirrors can be there
//   IC IALLU, IC IALLUIS                   a note that code changed (kmem.c, still_right)
//   MSR PAN and other PSTATE fields        nothing (ksys does nothing for them)
// The stubs change no register but the result, and no flags. They use 16 bytes
// below SP; an interrupt may come between any two of their instructions. They are
// in the kernel's RAM, where kirq.c lets interrupts in and a branch reaches.
#include "kpatch.h"
#include "kcpu.h"
#include "kfast.h"
#include "kmem.h"
#include "ksys.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <libkern/OSCacheControl.h>

#define STUB_PAGES 128	/* 512 KiB */
static uint32_t *stubs, *at, *end;
static uint64_t stub_page;

static void put(uint32_t insn) { *at++ = insn; }
static void put_address(int r, uint64_t a)
{
	put(0xD2800000 | (uint32_t)(a & 0xFFFF) << 5 | r);	/* movz */
	for (int hw = 1; hw < 4; hw++) {
		uint32_t part = (a >> (16 * hw)) & 0xFFFF;
		if (part) put(0xF2800000 | hw << 21 | part << 5 | r);	/* movk */
	}
}
static uint32_t branch(const uint32_t *from, const uint32_t *to) { return 0x14000000 | ((uint32_t)(to - from) & 0x3FFFFFF); }
#define LDR(t, n) put(0xF9400000 | (n) << 5 | (t))
#define STR(t, n) put(0xF9000000 | (n) << 5 | (t))
#define PUSH(a, b) put(0xA9BF03E0 | (b) << 10 | (a))	/* stp a, b, [sp, #-16]! */
#define POP(a, b) put(0xA8C103E0 | (b) << 10 | (a))	/* ldp a, b, [sp], #16 */

/* one of the pieces lxdaif.h speaks of: this processor's block in xr, then a load or store there */
static void put_cpu(int r)
{
	put(0xD53BD060 | r);				/* mrs xr, tpidrro_el0 */
	put(0x927DF000 | r << 5 | r);			/* and xr, xr, #-8 */
	put(0xF9400000 | KCPU_SLOT / 8 << 10 | r << 5 | r);	/* ldr xr, [xr, #KCPU_SLOT] */
}
#define LDR_CPU(t, n, off) do { put_cpu(n); put(0xF9400000 | (uint32_t)(off) / 8 << 10 | (n) << 5 | (t)); } while (0)
#define STR_CPU(t, n, off) do { put_cpu(n); put(0xF9000000 | (uint32_t)(off) / 8 << 10 | (n) << 5 | (t)); } while (0)
#define EL1(enc) (((enc) & 2047) * 8)

/* AND/ORR x, x, #(ones consecutive 1 bits from bit `shift`), 64-bit */
static uint32_t bits(uint32_t op, int d, int n, int shift, int ones)
{
	return op | 1u << 22 | (uint32_t)((64 - shift) & 63) << 16 | (uint32_t)(ones - 1) << 10 | n << 5 | d;
}
#define ANDI 0x92000000u
#define ORRI 0xB2000000u

/* the PSTATE immediate as a run of bits; 0 if it is not one */
static int run(uint32_t imm, int *shift, int *ones)
{
	if (!imm) return 0;
	*shift = __builtin_ctz(imm);
	*ones = __builtin_popcount(imm);
	return (imm >> *shift) == (1u << *ones) - 1;
}

extern uint32_t kx_msr_ttbr0[], kx_msr_ttbr1[], kx_tlbi[], kx_dsb[];
static int direct;	/* -1: LIBEROXS_NODIRECT, such an instruction traps as before (to compare) */

/* the host's code, called where it is: no signal. rt: what it gets */
static void call_host(const uint32_t *code, int rt)
{
	PUSH(30, rt);
	put_address(30, (uint64_t)code);
	put(0xD63F0000 | 30 << 5);		/* blr x30 */
	POP(30, rt);
}
/* an interrupt that came meanwhile was put off (kirq.c, take): let it in now, as a trap would have */
static void call_host_then_interrupts(const uint32_t *code, int rt, int a, int b)
{
	call_host(code, rt);
	PUSH(a, b);
	LDR_CPU(b, a, KCPU_WAITING);
	uint32_t *none = at; put(0);		/* cbz xb, over the trap */
	POP(a, b);
	put(0xD50340DF);			/* msr daifset, #0: traps, changes nothing */
	uint32_t *over = at; put(0);
	*none = 0xB4000000 | ((uint32_t)(at - none) & 0x7FFFF) << 5 | b;
	POP(a, b);
	*over = branch(over, at);
}

/* the stub for one instruction, up to its branch back; 0 if it has to trap */
static int stub(uint32_t insn, const kpatch_vars *v)
{
	int rt = insn & 31;
	uint32_t enc = (insn >> 5) & 0x7FFF, op1 = (insn >> 16) & 7;
	int is_daif = enc == KSYS_ENC(3, 3, 4, 2, 1);
	int a = 16, b = 17;	/* scratch: not Xt */
	if (rt == a) a = 15;
	if (rt == b) b = 15;

	if ((insn & 0xFFF00000) == 0xD5300000) {	/* MRS */
		int is_ctr = enc == KSYS_ENC(3, 3, 0, 0, 1);
		if (rt == 31 || (op1 != 0 && !is_daif && !is_ctr)) return 0;
		if (is_ctr) { put_address(rt, (uint64_t)ksys_reg(enc)); LDR(rt, rt); }	/* the same for all */
		else if (rt == 18) {	/* macOS clears x18 whenever it stops the thread: never look anything up through it */
			PUSH(a, b);
			LDR_CPU(a, a, is_daif ? KCPU_DAIF : EL1(enc));
			put(0xAA0003E0 | (uint32_t)a << 16 | rt);	/* mov x18, xa */
			POP(a, b);
		} else LDR_CPU(rt, rt, is_daif ? KCPU_DAIF : EL1(enc));
		return 1;
	}
	if ((insn & 0xFFF00000) == 0xD5100000 && is_daif) {
		PUSH(a, b);
		uint32_t *masks = at; put(0);		/* tbnz xt, #7, store */
		LDR_CPU(b, a, KCPU_WAITING);
		uint32_t *none = at; put(0);		/* cbz wb, store */
		POP(a, b);
		put(insn);
		uint32_t *over = at; put(0);		/* b end */
		*masks = 0x37000000 | 7u << 19 | ((uint32_t)(at - masks) & 0x3FFF) << 5 | rt;
		*none = 0x34000000 | ((uint32_t)(at - none) & 0x7FFFF) << 5 | b;
		put(bits(ANDI, b, rt, 6, 4));
		STR_CPU(b, a, KCPU_DAIF);
		POP(a, b);
		*over = branch(over, at);
		return 1;
	}
	if ((insn & 0xFFF00000) == 0xD5100000) {	/* MSR */
		if (op1 != 0) return 0;
		int root = enc == KSYS_ENC(3, 0, 2, 0, 0) ? 1 : enc == KSYS_ENC(3, 0, 2, 0, 1) ? 2 : 0;
		if (root && rt == 31) return 0;
		PUSH(a, b);
		if (root) {
			uint32_t *same, *empty = NULL;
			LDR_CPU(b, a, EL1(enc));
			put(0xCA000000 | rt << 16 | b << 5 | b);	/* eor xb, xb, xt */
			same = at; put(0);				/* cbz xb, store */
			if (root == 1) {
				put_address(b, v->empty_root);
				LDR(b, b);
				put(0xCA000000 | rt << 16 | b << 5 | b);
				empty = at; put(0);
			}
			POP(a, b);
			if (rt == 30 || direct < 0) put(insn);
			else call_host(root == 1 ? kx_msr_ttbr0 : kx_msr_ttbr1, rt);
			uint32_t *over = at; put(0);
			*same = 0xB4000000 | ((uint32_t)(at - same) & 0x7FFFF) << 5 | b;
			if (empty) *empty = 0xB4000000 | ((uint32_t)(at - empty) & 0x7FFFF) << 5 | b;
			STR_CPU(rt, a, EL1(enc));
			POP(a, b);
			*over = branch(over, at);
			return 1;
		}
		STR_CPU(rt, a, EL1(enc));
		POP(a, b);
		return 1;
	}
	if ((insn & 0xFFFFFBFF) == 0xD508711F) {	/* IC IALLUIS, IC IALLU */
		if (kcpu_count > 1) return 0;	/* the others' programs too: kmem.c */
		PUSH(a, b);
		put_address(a, (uint64_t)&km_changed.code);
		STR(a, a);	/* both halves, code and vm_code: neither half of the address is 0 */
		POP(a, b);
		return 1;
	}
	if ((insn & 0xFFFFF000) == 0xD5088000) {	/* TLBI, by address: Xt has the address >> 12 in its low 44 bits */
		uint32_t crm = (insn >> 8) & 15, op2 = (insn >> 5) & 7;
		if (!(crm & 1) || !(op2 & 1) || rt == 31) return 0;
		PUSH(a, b);
		if (kcpu_count > 1) {
			put(0xD2800020 | b);				/* mov xb, #1 */
			STR_CPU(b, a, KCPU_TLBI);			/* for the DSB below */
			put(0xD5033BBF);				/* dmb ish: km_fault counts first, and then reads the entries */
		} else {
			put_address(a, (uint64_t)&km_changed.vm_tlb);
			put(0xB9000000 | a << 5 | a);			/* str wa, [xa]: the VM's TLB is out of date (kuser.c) */
		}
		put(0xCA400000 | rt << 16 | 20u << 10 | rt << 5 | b);	/* eor xb, xt, xt, lsr #20 */
		put(0xD3400000 | 2u << 16 | (KM_FILTER_BITS + 1u) << 10 | b << 5 | b);	/* ubfx xb, xb, #2, #20: the group, as km_filter counts them */
		put_address(a, (uint64_t)km_filter);
		put(0x78607800 | b << 16 | a << 5 | b);			/* ldrh wb, [xa, xb, lsl #1] */
		uint32_t *none = at; put(0);				/* cbz wb, end */
		POP(a, b);
		if (rt == 30 || direct < 0) put(insn); else call_host_then_interrupts(kx_tlbi, rt, a, b);
		uint32_t *over = at; put(0);
		*none = 0x34000000 | ((uint32_t)(at - none) & 0x7FFFF) << 5 | b;
		POP(a, b);
		*over = branch(over, at);
		return 1;
	}
	if ((insn == 0xD5033B9F || insn == 0xD5033F9F) && kcpu_count > 1) {	/* DSB ISH, DSB SY: the TLBIs before it take effect */
		put(insn);
		PUSH(a, b);
		LDR_CPU(b, a, KCPU_TLBI);
		uint32_t *none = at; put(0);				/* cbz xb, end */
		POP(a, b);
		if (direct < 0) put(0xD4200000 | 0x5ece << 5);		/* the host: kuser_flush */
		else call_host_then_interrupts(kx_dsb, 31, a, b);
		uint32_t *over = at; put(0);
		*none = 0xB4000000 | ((uint32_t)(at - none) & 0x7FFFF) << 5 | b;
		POP(a, b);
		*over = branch(over, at);
		km_batch = 1;
		return 1;
	}
	if ((insn & 0xFFF8F01F) == 0xD500401F) {	/* DAIFSet, DAIFClr */
		uint32_t op2 = (insn >> 5) & 7, imm = (insn >> 8) & 15;
		int shift, ones;
		if (!run(imm, &shift, &ones)) return 0;
		PUSH(a, b);
		uint32_t *none = NULL, *over = NULL;
		if (op2 == 7 && (imm & 2)) {
			LDR_CPU(b, a, KCPU_WAITING);
			none = at; put(0);
			POP(a, b);
			put(insn);
			over = at; put(0);
			*none = 0x34000000 | ((uint32_t)(at - none) & 0x7FFFF) << 5 | b;
		}
		LDR_CPU(b, a, KCPU_DAIF);
		put(op2 == 6 ? bits(ORRI, b, b, 6 + shift, ones) : bits(ANDI, b, b, 6 + shift + ones, 64 - ones));
		put(0xF9000000 | KCPU_DAIF / 8 << 10 | a << 5 | b);	/* str: part of the piece */
		POP(a, b);
		if (over) *over = branch(over, at);
		return 1;
	}
	return 0;
}

long kpatch_code(uint32_t *code, uint64_t bytes, const kpatch_vars *v)
{
	long n = 0;
	if (!stubs) {
		stub_page = km_take(STUB_PAGES, 4, KM_CODE);
		at = stubs = km_va(stub_page);
		end = stubs + STUB_PAGES * 1024;
	}
	if (!direct) direct = getenv("LIBEROXS_NODIRECT") || getenv("LIBEROXS_CHECK") ? -1 : 1;
	for (uint32_t *p = code; p < code + bytes / 4; p++) {
		uint32_t insn = *p;
		if ((insn & 0xFFF8F01F) == 0xD500401F && !(((insn >> 16) & 7) == 3 && (((insn >> 5) & 7) == 6 || ((insn >> 5) & 7) == 7))) {
			*p = 0xD503201F;	/* PAN, SPSel, UAO...: a NOP */
			n++;
			continue;
		}
		if ((insn & 0xFFFFFBFF) != 0xD508711F && (insn & 0xFFFFF000) != 0xD5088000 && (insn & 0xFFD00000) != 0xD5100000 && (insn & 0xFFF8F01F) != 0xD500401F &&
		    insn != 0xD5033B9F && insn != 0xD5033F9F) continue;
		if (end - at < 64 || llabs(at - p) > (120 << 20) / 4) break;
		uint32_t *start = at;
		if (!stub(insn, v)) { at = start; continue; }
		*at = branch(at, p + 1); at++;
		*p = branch(p, start);
		n++;
	}
	/* With several processors each of these has to have its stub: without, a page is given to another
	 * program while some processor still uses it, and nothing says so (it happened) */
	long left = 0;
	for (uint32_t *p = code; kcpu_count > 1 && p < code + bytes / 4; p++) left += *p == 0xD5033B9F || *p == 0xD5033F9F;
	if (left) fprintf(stderr, "kpatch: %ld DSBs without a stub at %p: several processors are not safe\n", left, (void *)code);
	return n;
}

void kpatch_done(void)
{
	if (!stubs) return;
	sys_icache_invalidate(stubs, STUB_PAGES * 4096);
	if (mprotect(stubs, STUB_PAGES * 4096, PROT_READ | PROT_EXEC)) { perror("kpatch"); exit(1); }
	km_set_kseg0(stub_page, STUB_PAGES, KM_KERNEL_RX);
	if (!kfast_off) km_private_code((uint64_t)stubs, (uint64_t)stubs + STUB_PAGES * 4096);
}
