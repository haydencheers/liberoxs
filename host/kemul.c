// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: do one arm64 load or store on the kernel's behalf.
//
// macOS maps 16 KiB at a time; when the kernel maps four 4 KiB pages that are
// not neighbours in RAM, kmem cannot mirror them. Accesses there fault, and
// this file performs the faulting instruction itself, translating each 4 KiB
// page through the kernel's tables. Another processor may use the same memory by
// itself, so atomics are atomic here too, and an exclusive store is a compare and
// swap with what the exclusive load read.
#include "kemul.h"
#include "kcpu.h"
#include <string.h>
#include <sys/ucontext.h>

struct kemul_stats kemul_stats;

static uint64_t *xr(ucontext_t *uc, int r, int sp)
{
	static uint64_t zeros[KCPUS];
	if (r == 31) {
		if (sp) return (uint64_t *)&uc->uc_mcontext->__ss.__sp;
		uint64_t *z = &zeros[kcpu_me()->no];
		*z = 0;
		return z;
	}
	if (r == 29) return (uint64_t *)&uc->uc_mcontext->__ss.__fp;
	if (r == 30) return (uint64_t *)&uc->uc_mcontext->__ss.__lr;
	return (uint64_t *)&uc->uc_mcontext->__ss.__x[r];
}

static uint8_t *vr(ucontext_t *uc, int r) { return (uint8_t *)&uc->uc_mcontext->__ns.__v[r]; }

#define xlate (kemul_owns[kcpu_me()->no].xlate_)
struct kemul_own kemul_owns[KCPUS];

/* copy between the kernel's address va and buf, a 4 KiB page at a time */
static int mem(uint64_t va, void *buf, unsigned n, int write)
{
	uint8_t *b = buf;
	while (n) {
		unsigned chunk = 4096 - (va & 4095);
		if (chunk > n) chunk = n;
		uint8_t *p = xlate(va, write);
		if (!p) { kemul_fault_va = va; return 0; }	/* as the CPU reports it: the page that failed */
		/* in one piece, where the CPU would */
		if (chunk == 8 && !((uintptr_t)p & 7)) { uint64_t t; if (write) { memcpy(&t, b, 8); *(volatile uint64_t *)p = t; } else { t = *(volatile uint64_t *)p; memcpy(b, &t, 8); } }
		else if (chunk == 4 && !((uintptr_t)p & 3)) { uint32_t t; if (write) { memcpy(&t, b, 4); *(volatile uint32_t *)p = t; } else { t = *(volatile uint32_t *)p; memcpy(b, &t, 4); } }
		else if (chunk == 2 && !((uintptr_t)p & 1)) { uint16_t t; if (write) { memcpy(&t, b, 2); *(volatile uint16_t *)p = t; } else { t = *(volatile uint16_t *)p; memcpy(b, &t, 2); } }
		else if (write) memcpy(p, b, chunk); else memcpy(b, p, chunk);
		va += chunk; b += chunk; n -= chunk;
	}
	return 1;
}

/* compare and swap at va, `size` bytes, which are aligned: 1 done, with what was there in *old
 * (the store happened if that is `want`); 0 the page is not there */
static int cas(uint64_t va, unsigned size, uint64_t want, uint64_t nv, uint64_t *old)
{
	uint8_t *p = va & (size - 1) ? NULL : xlate(va, 1);
	if (!p) { kemul_fault_va = va; return 0; }
	switch (size) {
	case 1: *old = __sync_val_compare_and_swap((uint8_t *)p, (uint8_t)want, (uint8_t)nv); break;
	case 2: *old = __sync_val_compare_and_swap((uint16_t *)p, (uint16_t)want, (uint16_t)nv); break;
	case 4: *old = __sync_val_compare_and_swap((uint32_t *)p, (uint32_t)want, (uint32_t)nv); break;
	default: *old = __sync_val_compare_and_swap((uint64_t *)p, want, nv);
	}
	return 1;
}
static int cas2(uint64_t va, unsigned es, const uint64_t want[2], const uint64_t nv[2], uint64_t old[2])	/* a pair */
{
	uint8_t *p = va & (2 * es - 1) ? NULL : xlate(va, 1);
	if (!p) { kemul_fault_va = va; return 0; }
	if (es == 4) {
		uint64_t o = __sync_val_compare_and_swap((uint64_t *)p, want[0] | want[1] << 32, (nv[0] & 0xFFFFFFFF) | nv[1] << 32);
		old[0] = o & 0xFFFFFFFF; old[1] = o >> 32;
	} else {
		unsigned __int128 o = __sync_val_compare_and_swap((unsigned __int128 *)p, (unsigned __int128)want[1] << 64 | want[0], (unsigned __int128)nv[1] << 64 | nv[0]);
		old[0] = (uint64_t)o; old[1] = (uint64_t)(o >> 64);
	}
	return 1;
}

static int64_t sext(uint64_t v, int bits) { return (int64_t)(v << (64 - bits)) >> (64 - bits); }

/* a load of `size` bytes into a general register, sign-extended as asked */
static void set_rt(ucontext_t *uc, int rt, uint64_t v, unsigned size, int sign, int to64)
{
	if (sign) v = (uint64_t)sext(v, size * 8);
	if (!to64) v &= 0xFFFFFFFFULL;
	*xr(uc, rt, 0) = v;
}

/* single register: general or SIMD&FP; returns 1 on success */
static int one(ucontext_t *uc, uint32_t insn, uint64_t va, unsigned size, int V, unsigned opc)
{
	int rt = insn & 31;
	if (V) {
		int load = opc & 1;
		if (load) {
			uint8_t t[16] = { 0 };
			if (!mem(va, t, size, 0)) return 0;
			memcpy(vr(uc, rt), t, 16);
		} else if (!mem(va, vr(uc, rt), size, 1)) return 0;
		return 1;
	}
	if (opc == 0) {	/* store */
		uint64_t v = *xr(uc, rt, 0);
		return mem(va, &v, size, 1);
	}
	if (size == 8 && opc == 2) return 1;	/* PRFM */
	uint64_t v = 0;
	if (!mem(va, &v, size, 0)) return 0;
	if (opc == 1) set_rt(uc, rt, v, size, 0, size == 8);
	else set_rt(uc, rt, v, size, 1, opc == 2);	/* opc 2: to X, 3: to W */
	return 1;
}

static uint64_t extend(uint64_t v, unsigned option, unsigned shift)
{
	switch (option) {
	case 2: v &= 0xFFFFFFFFULL; break;			/* UXTW */
	case 6: v = (uint64_t)(int64_t)(int32_t)v; break;	/* SXTW */
	default: break;						/* LSL / UXTX / SXTX */
	}
	return v << shift;
}

static int atomic_op(ucontext_t *uc, uint32_t insn, uint64_t va)
{
	unsigned size = 1u << (insn >> 30), o3 = (insn >> 15) & 1, opc = (insn >> 12) & 7;
	int rs = (insn >> 16) & 31, rt = insn & 31;
	uint64_t mask = size == 8 ? ~0ULL : (1ULL << (size * 8)) - 1;
	uint64_t old = 0, s = *xr(uc, rs, 0) & mask, nv;
	if (!mem(va, &old, size, 0)) return 0;
	uint64_t was;
again:
	if (o3) {
		if (opc == 4) { set_rt(uc, rt, old, size, 0, 1); return 1; }	/* LDAPR */
		if (opc != 0) return -1;
		nv = s;									/* SWP */
	} else {
		int64_t a = sext(old, size * 8), b = sext(s, size * 8);
		switch (opc) {
		case 0: nv = old + s; break;					/* LDADD */
		case 1: nv = old & ~s; break;					/* LDCLR */
		case 2: nv = old ^ s; break;					/* LDEOR */
		case 3: nv = old | s; break;					/* LDSET */
		case 4: nv = a > b ? old : s; break;				/* LDSMAX */
		case 5: nv = a < b ? old : s; break;				/* LDSMIN */
		case 6: nv = old > s ? old : s; break;				/* LDUMAX */
		default: nv = old < s ? old : s; break;				/* LDUMIN */
		}
	}
	nv &= mask;
	if (!cas(va, size, old, nv, &was)) return 0;
	if (was != old) { old = was; goto again; }
	if (rt != 31) set_rt(uc, rt, old, size, 0, size == 8);
	return 1;
}

static int exclusive(ucontext_t *uc, uint32_t insn, uint64_t va)
{
	unsigned size = 1u << (insn >> 30), o2 = (insn >> 23) & 1, L = (insn >> 22) & 1, o1 = (insn >> 21) & 1;
	int rs = (insn >> 16) & 31, rt2 = (insn >> 10) & 31, rt = insn & 31;
	uint64_t mask = size == 8 ? ~0ULL : (1ULL << (size * 8)) - 1;
	struct kemul_held *held = &kemul_owns[kcpu_me()->no].held;
	if (o2 && o1) {	/* CAS: Rs holds the expected value and gets the old one */
		uint64_t old = 0, want = *xr(uc, rs, 0) & mask, nv = *xr(uc, rt, 0) & mask;
		if (!cas(va, size, want, nv, &old)) return 0;
		set_rt(uc, rs, old, size, 0, size == 8);
		return 1;
	}
	if (o1 && !(insn >> 31)) {	/* CASP: (Rs, Rs+1) expected, (Rt, Rt+1) new, the old pair back in (Rs, Rs+1) */
		unsigned es = (insn >> 30) & 1 ? 8 : 4;
		uint64_t m = es == 8 ? ~0ULL : 0xFFFFFFFFULL, o[2] = { 0, 0 };
		uint64_t want[2] = { *xr(uc, rs, 0) & m, *xr(uc, rs + 1, 0) & m }, nv[2] = { *xr(uc, rt, 0), *xr(uc, rt + 1, 0) };
		if (!cas2(va, es, want, nv, o)) return 0;
		set_rt(uc, rs, o[0], es, 0, es == 8);
		set_rt(uc, rs + 1, o[1], es, 0, es == 8);
		return 1;
	}
	if (o1) {	/* LDXP / STXP: pairs of 32 or 64 bits */
		unsigned es = (insn >> 30) & 1 ? 8 : 4;
		if (L) {
			uint64_t a = 0, b = 0;
			if (!mem(va, &a, es, 0) || !mem(va + es, &b, es, 0)) return 0;
			set_rt(uc, rt, a, es, 0, es == 8);
			set_rt(uc, rt2, b, es, 0, es == 8);
			*held = (struct kemul_held){ va, 2 * es, { a, b } };
			return 1;
		}
		uint64_t nv[2] = { *xr(uc, rt, 0), *xr(uc, rt2, 0) }, o[2];
		if (kcpu_count == 1) { *xr(uc, rs, 0) = 0; return mem(va, &nv[0], es, 1) && mem(va + es, &nv[1], es, 1); }
		int ok = held->size == 2 * es && held->va == va;
		if (ok && !cas2(va, es, held->v, nv, o)) return 0;
		*xr(uc, rs, 0) = !(ok && o[0] == held->v[0] && o[1] == held->v[1]);
		held->size = 0;
		if (!ok) kemul_lost_va = va;
		return 1;
	}
	if (L) {	/* LDXR, LDAXR, LDAR, LDLAR */
		uint64_t v = 0;
		if (!mem(va, &v, size, 0)) return 0;
		set_rt(uc, rt, v, size, 0, size == 8);
		if (!o2) *held = (struct kemul_held){ va, size, { v, 0 } };
		return 1;
	}
	uint64_t v = *xr(uc, rt, 0) & mask;
	if (o2) return mem(va, &v, size, 1);	/* STLR, STLLR */
	/* STXR, STLXR. The load may have been the CPU's own (the page is there for reads only):
	 * then this fails, as it may, and the next load has to come here too (kemul_lost_va) */
	uint64_t o = 0;
	if (kcpu_count == 1) { *xr(uc, rs, 0) = 0; return mem(va, &v, size, 1); }	/* nobody else: it succeeds */
	int ok = held->size == size && held->va == va;
	if (ok && !cas(va, size, held->v[0], v & mask, &o)) return 0;
	*xr(uc, rs, 0) = !(ok && o == held->v[0]);
	held->size = 0;
	if (!ok) kemul_lost_va = va;
	return 1;
}

/* LD1-LD4 / ST1-ST4 (multiple structures), no offset or post-index */
static int simd_multiple(ucontext_t *uc, uint32_t insn, uint64_t base)
{
	static const int8_t rpt[16] = { 1, -1, 4, -1, 1, -1, 3, 1, 1, -1, 2, -1, -1, -1, -1, -1 };
	static const int8_t selem[16] = { 4, -1, 1, -1, 3, -1, 1, 1, 2, -1, 1, -1, -1, -1, -1, -1 };
	unsigned opcode = (insn >> 12) & 15, size = (insn >> 10) & 3, Q = (insn >> 30) & 1, L = (insn >> 22) & 1;
	int rt = insn & 31, rn = (insn >> 5) & 31;
	if (rpt[opcode] < 0 || (size == 3 && !Q && selem[opcode] > 1)) return -1;
	unsigned ebytes = 1u << size, elements = (Q ? 16 : 8) / ebytes, total = 0;
	uint8_t regs[4][16];
	int nregs = rpt[opcode] * selem[opcode];
	for (int i = 0; i < nregs; i++) memcpy(regs[i], vr(uc, (rt + i) & 31), 16);
	uint64_t va = base;
	for (int r = 0; r < rpt[opcode]; r++)
		for (unsigned e = 0; e < elements; e++)
			for (int s = 0; s < selem[opcode]; s++) {
				uint8_t *el = regs[r + s] + e * ebytes;
				if (!mem(va, el, ebytes, !L)) return 0;
				va += ebytes;
				total += ebytes;
			}
	if (L)
		for (int i = 0; i < nregs; i++) {
			if (!Q) memset(regs[i] + 8, 0, 8);
			memcpy(vr(uc, (rt + i) & 31), regs[i], 16);
		}
	if (insn & (1u << 23)) {	/* post-index: by the size, or by Xm */
		int rm = (insn >> 16) & 31;
		*xr(uc, rn, 1) = base + (rm == 31 ? total : *xr(uc, rm, 0));
	}
	return 1;
}

/* LD1-LD4 / ST1-ST4 of one element of each register, and LD1R-LD4R (one element
 * of each into every place of its register); no offset or post-index */
static int simd_single(ucontext_t *uc, uint32_t insn, uint64_t base)
{
	unsigned scale = (insn >> 14) & 3, S = (insn >> 12) & 1, size = (insn >> 10) & 3, Q = (insn >> 30) & 1, L = (insn >> 22) & 1;
	unsigned n = ((insn >> 13 & 1) << 1 | (insn >> 21 & 1)) + 1, index = 0, all = 0;
	int rt = insn & 31, rn = (insn >> 5) & 31;
	switch (scale) {
	case 0: index = Q << 3 | S << 2 | size; break;
	case 1: if (size & 1) return -1; index = Q << 2 | S << 1 | size >> 1; break;
	case 2:
		if (size & 2) return -1;
		if (!(size & 1)) index = Q << 1 | S;
		else { if (S) return -1; index = Q; scale = 3; }
		break;
	default: if (!L || S) return -1; all = 1; scale = size;
	}
	unsigned ebytes = 1u << scale;
	uint8_t el[4][8];
	for (unsigned i = 0; i < n; i++) {
		if (!L) memcpy(el[i], vr(uc, (rt + i) & 31) + index * ebytes, ebytes);
		if (!mem(base + i * ebytes, el[i], ebytes, !L)) return 0;
	}
	if (L)
		for (unsigned i = 0; i < n; i++) {
			uint8_t *v = vr(uc, (rt + i) & 31);
			if (!all) { memcpy(v + index * ebytes, el[i], ebytes); continue; }
			memset(v, 0, 16);
			for (unsigned b = 0; b < (Q ? 16 : 8); b += ebytes) memcpy(v + b, el[i], ebytes);
		}
	if (insn & (1u << 23)) {	/* post-index: by the size, or by Xm */
		int rm = (insn >> 16) & 31;
		*xr(uc, rn, 1) = base + (rm == 31 ? n * ebytes : *xr(uc, rm, 0));
	}
	return 1;
}

int kemul_access(void *ctx, kemul_xlate_fn fn)
{
	ucontext_t *uc = ctx;
	uint64_t pc = uc->uc_mcontext->__ss.__pc;
	uint32_t insn = kemul_insn ? kemul_insn : *(uint32_t *)pc;
	int rn = (insn >> 5) & 31, rt = insn & 31, r = -1;
	uint64_t base = *xr(uc, rn, 1);
	xlate = fn;
	kemul_lost_va = 0;
	if (kcpu_count > 1) __atomic_thread_fence(__ATOMIC_SEQ_CST);	/* whatever order the instruction asks for */

	if ((insn & 0xFFFFFFE0) == 0xD50B7420) {	/* DC ZVA: zero 64 bytes */
		uint8_t z[64] = { 0 };
		r = mem(*xr(uc, rt, 0) & ~63ULL, z, 64, 1);
	} else if ((insn & 0x3B000000) == 0x39000000) {	/* LDR/STR, unsigned offset */
		unsigned size = 1u << (insn >> 30), V = (insn >> 26) & 1, opc = (insn >> 22) & 3;
		if (V && (opc & 2)) size = 16;
		r = one(uc, insn, base + ((insn >> 10) & 0xFFF) * size, size, V, opc);
	} else if ((insn & 0x3B200000) == 0x38000000) {	/* LDUR/STUR, pre- and post-index, LDTR */
		unsigned size = 1u << (insn >> 30), V = (insn >> 26) & 1, opc = (insn >> 22) & 3, kind = (insn >> 10) & 3;
		int64_t imm = sext((insn >> 12) & 0x1FF, 9);
		if (V && (opc & 2)) size = 16;
		uint64_t va = kind == 1 ? base : base + imm;
		r = one(uc, insn, va, size, V, opc);
		if (r == 1 && (kind == 1 || kind == 3)) *xr(uc, rn, 1) = base + imm;
	} else if ((insn & 0x3B200C00) == 0x38200800) {	/* LDR/STR, register offset */
		unsigned size = 1u << (insn >> 30), V = (insn >> 26) & 1, opc = (insn >> 22) & 3, shift;
		if (V && (opc & 2)) size = 16;
		shift = (insn >> 12) & 1 ? __builtin_ctz(size) : 0;
		r = one(uc, insn, base + extend(*xr(uc, (insn >> 16) & 31, 0), (insn >> 13) & 7, shift), size, V, opc);
	} else if ((insn & 0x3A000000) == 0x28000000) {	/* LDP/STP */
		unsigned opc = insn >> 30, V = (insn >> 26) & 1, kind = (insn >> 23) & 3, L = (insn >> 22) & 1;
		unsigned size = V ? 4u << opc : (opc & 2 ? 8 : 4);
		int sign = !V && opc == 1, rt2 = (insn >> 10) & 31;
		int64_t imm = sext((insn >> 15) & 0x7F, 7) * (int64_t)size;
		uint64_t va = kind == 1 ? base : base + imm;
		if (V) {
			if (L) {
				uint8_t a[16] = { 0 }, b[16] = { 0 };
				r = mem(va, a, size, 0) && mem(va + size, b, size, 0);
				if (r) { memcpy(vr(uc, rt), a, 16); memcpy(vr(uc, rt2), b, 16); }
			} else {
				r = mem(va, vr(uc, rt), size, 1) && mem(va + size, vr(uc, rt2), size, 1);
			}
		} else if (L) {
			uint64_t a = 0, b = 0;
			r = mem(va, &a, size, 0) && mem(va + size, &b, size, 0);
			if (r) { set_rt(uc, rt, a, size, sign, sign || size == 8); set_rt(uc, rt2, b, size, sign, sign || size == 8); }
		} else {
			uint64_t a = *xr(uc, rt, 0), b = *xr(uc, rt2, 0);
			r = mem(va, &a, size, 1) && mem(va + size, &b, size, 1);
		}
		if (r == 1 && (kind == 1 || kind == 3)) *xr(uc, rn, 1) = base + imm;
	} else if ((insn & 0x3F000000) == 0x08000000) {	/* exclusives, acquire/release, CAS */
		r = exclusive(uc, insn, base);
	} else if ((insn & 0x3B200C00) == 0x38200000) {	/* LSE atomics */
		r = atomic_op(uc, insn, base);
	} else if ((insn & 0xBFBF0000) == 0x0C000000 || (insn & 0xBFA00000) == 0x0C800000) {	/* LD1-4/ST1-4, multiple */
		r = simd_multiple(uc, insn, base);
	} else if ((insn & 0xBF9F0000) == 0x0D000000 || (insn & 0xBF800000) == 0x0D800000) {	/* LD1-4/ST1-4 single, LD1R-LD4R */
		r = simd_single(uc, insn, base);
	} else if ((insn & 0x3F200C00) == 0x19000000) {	/* STLUR / LDAPUR */
		unsigned size = 1u << (insn >> 30), opc = (insn >> 22) & 3;
		uint64_t va = base + sext((insn >> 12) & 0x1FF, 9);
		r = one(uc, insn, va, size, 0, opc == 0 ? 0 : opc == 1 ? 1 : opc == 2 ? 2 : 3);
	}
	if (r == 1) {
		if (kcpu_count > 1) __atomic_thread_fence(__ATOMIC_SEQ_CST);
		uc->uc_mcontext->__ss.__pc = pc + 4;
		kemul_stats.done++;
		return 1;
	}
	if (r < 0) kemul_stats.unknown++;
	return 0;
}
