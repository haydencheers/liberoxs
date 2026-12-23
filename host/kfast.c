// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: loads and stores that look their page up themselves.
//
// The kernel uses addresses macOS cannot map as the kernel means them: 4 KiB
// pages that are not neighbours in RAM, and (plan 7.6) the memory of programs,
// where one address means another page for each program. Such an access faults and
// the host does it (kemul.c), at 2 to 4 microseconds. When that has happened a few
// times at one instruction, the instruction is replaced by a branch to a stub:
//
//	look the page up in a table; if it is there, do the access at the page's
//	place in KSEG0; if not, do it as it was, which faults as before
//
// The table is a TLB: one half for reads, one for writes (a page only once it is
// dirty). It is filled by the accesses the host does, and emptied by the kernel's own
// TLBI instructions, as the CPU's would be. There is one for each of the last
// address spaces, told apart by the two root registers, ASID included.
//
// A stub changes no register but the instruction's own, and no flags. It uses 32
// bytes below SP. Between the look-up and the access the kernel could take the page
// away, so nothing happens there: a signal that finds a processor in a stub first
// brings it back to the kernel's instruction, or past it (kfast_undo).
//
// Each processor has tables of its own, as with TLBs, but a TLBI empties everybody's.
//
// Only private copies of code are changed, never RAM: see copy_code in kmem.c.
#include "kfast.h"
#include "kcpu.h"
#include "kmem.h"
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define G16 0x4000ULL
#define NONE (1ULL << 63)	/* a tag no address has */
#define NCTX 64
#define WORDS 48		/* of a stub */
#define NSITES (1 << 15)

struct kfast_stats kfast_stats;
int kfast_off, kfast_after = 4;
void (*kfast_filter)(uint64_t, int);

typedef struct { kfast_entry e[2][KFAST_ENTRIES]; } table;	/* reads, writes */
static table all_tables[KCPUS][NCTX] __attribute__((aligned(16384)));
static struct context { uint64_t root0, root1, used; int stale, n; uint16_t filled[2 * KFAST_ENTRIES]; } all_ctx[KCPUS][NCTX];
static int now[KCPUS];		/* the one in use; its table is kcpu.fast, read by the stubs and kfast_asm.S */
static uint64_t clock_;
/* all of this is changed under kcpu_lock */

/* ---- the tables ---- */

static void set_tag(int p, int c, int w, int i, uint64_t tag)
{
	kfast_entry *e = &all_tables[p][c].e[w][i];
	if (e->tag == tag) return;
	if (kfast_filter && e->tag != NONE) kfast_filter(e->tag, -1);
	if (kfast_filter && tag != NONE) kfast_filter(tag, 1);
	__atomic_store_n(&e->tag, tag, __ATOMIC_RELEASE);
}

static void empty(int p, int c)
{
	struct context *ctx = all_ctx[p];
	for (int k = 0; k < ctx[c].n; k++) set_tag(p, c, ctx[c].filled[k] / KFAST_ENTRIES, ctx[c].filled[k] % KFAST_ENTRIES, NONE);
	ctx[c].n = 0;
	ctx[c].stale = 0;
}

static void start(void)
{
	kcpu *me = kcpu_me();
	if (me->fast) return;
	for (int c = 0; c < NCTX; c++) for (int w = 0; w < 2; w++) for (int i = 0; i < KFAST_ENTRIES; i++) all_tables[me->no][c].e[w][i].tag = NONE;
	me->fast = &all_tables[me->no][0];
}

void kfast_fill(uint64_t va, const uint8_t *host, int write)
{
	if (kfast_off) return;
	start();
	uint64_t page = va & ~4095ULL;
	int i = (va >> 12) & (KFAST_ENTRIES - 1), p = kcpu_me()->no, c = now[p];
	table *tables = all_tables[p];
	struct context *ctx = all_ctx[p];
	for (int w = 0; w <= !!write; w++) {
		if (tables[c].e[w][i].tag == NONE) {
			if (ctx[c].n == 2 * KFAST_ENTRIES) {	/* places forgotten one by one are in the list twice */
				empty(p, c);
				w = -1;
				continue;
			}
			ctx[c].filled[ctx[c].n++] = (uint16_t)(w * KFAST_ENTRIES + i);
		}
		tables[c].e[w][i].delta = ((uint64_t)host & ~4095ULL) - page;
		set_tag(p, c, w, i, page);
	}
	kfast_stats.fills++;
}

uint64_t kfast_check(int (*right)(uint64_t va, const uint8_t *host, int write), long *looked)
{
	static uint16_t wrong[NCTX][2 * KFAST_ENTRIES];
	uint64_t stays = 0;
	int p = kcpu_me()->no, now_ctx = now[p];
	table *tables = all_tables[p];
	struct context *ctx = all_ctx[p];
	if (!kcpu_me()->fast) return 0;
	for (int k = 0; k < ctx[now_ctx].n; k++) {
		int w = ctx[now_ctx].filled[k] / KFAST_ENTRIES;
		kfast_entry *e = &tables[now_ctx].e[w][ctx[now_ctx].filled[k] % KFAST_ENTRIES];
		uint16_t *bad = &wrong[now_ctx][ctx[now_ctx].filled[k]];
		if (e->tag == NONE) { if (*bad >= 20) fprintf(stderr, "check: gone after %d looks\n", *bad); *bad = 0; continue; }
		++*looked;
		if (right(e->tag, (uint8_t *)(e->tag + e->delta), w)) { if (*bad >= 20) fprintf(stderr, "check: 0x%llx right again after %d looks\n", (unsigned long long)e->tag, *bad); *bad = 0; }
		else if (*bad < 60000 && ++*bad == 20) {
			stays = e->tag;
			fprintf(stderr, "check: 0x%llx for %s is at 0x%llx in the table\n", (unsigned long long)e->tag, w ? "writes" : "reads", (unsigned long long)(e->tag + e->delta));
		}
	}
	return stays;
}

/* returns the processors that had it in the table they use now */
unsigned kfast_forget(uint64_t va)
{
	uint64_t page = va & 0x0000FFFFFFFFF000ULL;
	int i = (va >> 12) & (KFAST_ENTRIES - 1);
	unsigned had = 0;
	for (int p = 0; p < kcpu_count; p++) {
		if (!kcpus[p].fast) continue;
		for (int c = 0; c < NCTX; c++)
			for (int w = 0; w < 2; w++)
				if ((all_tables[p][c].e[w][i].tag & 0x8000FFFFFFFFF000ULL) == page) {
					set_tag(p, c, w, i, NONE);
					kfast_stats.forgotten++;
					if (c == now[p]) had |= 1u << p;
				}
	}
	return had;
}

unsigned kfast_flush(void)
{
	unsigned had = 0;
	kfast_stats.flushes++;
	for (int p = 0; p < kcpu_count; p++) {
		if (!kcpus[p].fast) continue;
		for (int c = 0; c < NCTX; c++) all_ctx[p][c].stale = 1;
		if (all_ctx[p][now[p]].n) had |= 1u << p;
		empty(p, now[p]);
	}
	return had;
}

void kfast_start(void) { start(); }

void kfast_switch(uint64_t root0, uint64_t root1)
{
	start();
	int p = kcpu_me()->no;
	struct context *ctx = all_ctx[p];
	kfast_stats.switches++;
	int old = 0;
	for (int c = 0; c < NCTX; c++) {
		if (ctx[c].root0 == root0 && ctx[c].root1 == root1) { old = c; goto found; }
		if (ctx[c].used < ctx[old].used) old = c;
	}
	empty(p, old);
	ctx[old].root0 = root0; ctx[old].root1 = root1;
	kfast_stats.fresh++;
found:
	if (ctx[old].stale) empty(p, old);
	ctx[old].used = ++clock_;
	now[p] = old;
	kcpus[p].fast = &all_tables[p][old];
}

/* ---- the stubs ---- */

static struct arena { uint64_t lo, hi, at; int first; } arenas[16];
static int narenas;
static struct site { uint64_t pc; uint32_t insn, branch, count; int next; uint64_t slow, look, access; } sites[NSITES];	/* count: before it has a stub */
static int bucket[4096], group[4096], group_next[NSITES], nsites = 1;	/* 0 ends a list */
static int owner[NSITES], nstubs;	/* the site of each stub, by number */
static int h_pc(uint64_t pc) { return (int)((pc >> 2 ^ pc >> 14) & 4095); }
static int h_group(uint64_t g) { return (int)((g >> 14 ^ g >> 26) & 4095); }

static struct site *find(uint64_t pc)
{
	for (int i = bucket[h_pc(pc)]; i; i = sites[i].next) if (sites[i].pc == pc) return &sites[i];
	return NULL;
}

void kfast_arena(uint64_t base, uint64_t size)
{
	if (narenas == 16) return;
	arenas[narenas++] = (struct arena){ base, base + size, base, nstubs };
	/* numbers for all its stubs now: a stub's number is its place */
	nstubs += (int)(size / (WORDS * 4));
	if (nstubs > NSITES) { narenas--; nstubs = arenas[narenas].first; }
}

static struct arena *arena_of(uint64_t pc)
{
	for (int i = 0; i < narenas; i++) if (pc >= arenas[i].lo && pc < arenas[i].hi) return &arenas[i];
	return NULL;
}
int kfast_in(uint64_t pc) { return arena_of(pc) != NULL; }

static uint64_t *reg(void *state, uint32_t r)
{
	_STRUCT_ARM_THREAD_STATE64 *ss = state;
	return (uint64_t *)(r == 29 ? &ss->__fp : r == 30 ? &ss->__lr : &ss->__x[r]);
}

/*
 * A processor stopped with pc in a stub or in a copy of kfast_asm.S: as if at the
 * kernel's instruction, not begun or done, so that it holds nothing from the table.
 * sync: it stopped by a fault of its own, so in a copy the registers agree (they do not
 * between any two instructions there); 0 is returned if it has to be left alone.
 */
int kfast_undo(void *state, int sync)
{
	_STRUCT_ARM_THREAD_STATE64 *ss = state;
	uint64_t pc = ss->__pc;
	if (pc >= (uint64_t)kfast_copy_forward && pc < (uint64_t)kfast_copy_end) {
		if (!sync) return 0;
		ss->__x[1] -= ss->__x[13]; ss->__x[3] -= ss->__x[14];
		ss->__x[13] = ss->__x[14] = 0;
		ss->__pc = pc >= (uint64_t)kfast_fill_bytes ? (uint64_t)kfast_fill_bytes : pc >= (uint64_t)kfast_copy_backward ? (uint64_t)kfast_copy_backward : (uint64_t)kfast_copy_forward;
		return 1;
	}
	struct arena *ar = arena_of(pc);
	if (!ar) return 1;
	uint64_t k = (pc - ar->lo) / (WORDS * 4), at = ar->lo + k * WORDS * 4;
	struct site *s = &sites[owner[ar->first + (int)k]];
	const uint32_t *w = (const uint32_t *)at;
	uint32_t a = w[0] & 31, b = w[0] >> 10 & 31, c = w[1] & 31;
	if (pc == at || pc == s->slow) { ss->__pc = s->pc; return 1; }
	if (pc > s->slow) { ss->__pc = s->pc + 4; return 1; }
	uint64_t saved[3];
	if (!km_rw(ss->__sp, saved, sizeof saved, 0)) { fprintf(stderr, "kfast: no stack at 0x%llx for the stub at 0x%llx\n", (unsigned long long)ss->__sp, (unsigned long long)pc); exit(1); }
	if (pc > s->access && pc < s->slow - 8) {	/* the access is done: the write-back, if any, then out */
		for (const uint32_t *p = (const uint32_t *)pc; (*p & 0x3F000000) == 0x11000000; p++) {
			uint64_t imm = (uint64_t)(*p >> 10 & 4095) << (*p >> 22 & 1 ? 12 : 0), n = *reg(ss, *p >> 5 & 31);
			*reg(ss, *p & 31) = *p >> 30 & 1 ? n - imm : n + imm;
		}
		ss->__pc = s->pc + 4;
		if (pc == s->slow - 12) return 1;	/* (the branch out: they are back already) */
	} else {
		ss->__pc = s->pc;
		if (pc == at + 4) saved[2] = ss->__x[c];	/* not saved yet */
	}
	ss->__x[a] = saved[0]; ss->__x[b] = saved[1]; ss->__x[c] = saved[2];
	ss->__sp += 32;
	return 1;
}

/* a processor stopped with pc in a stub: has it looked a page up, and not done its access yet? */
int kfast_holds(uint64_t pc)
{
	struct arena *ar = arena_of(pc);
	if (!ar) return 0;
	struct site *s = &sites[owner[ar->first + (int)((pc - ar->lo) / (WORDS * 4))]];
	return pc > s->look && pc <= s->access;
}

#define REACH (120LL << 20)
const volatile uint64_t (*kfast_rooms)[2];
static struct arena *near(uint64_t pc)
{
	for (int i = 0; i < narenas; i++)
		if (arenas[i].at + WORDS * 4 <= arenas[i].hi && llabs((int64_t)(arenas[i].lo - pc)) < REACH && llabs((int64_t)(arenas[i].hi - pc)) < REACH) return &arenas[i];
	if (narenas == 16) return NULL;
	/* Only where the kernel has promised to put nothing itself (MiUmHostRoom): a page with stubs can be
	 * read, so if the kernel used the place, it would read our code and nobody would notice */
	uint64_t size = 1 << 20;
	for (int r = 0; kfast_rooms && r < KFAST_ROOMS; r++) {
		uint64_t lo = kfast_rooms[r][0], hi = kfast_rooms[r][1];
		for (mach_vm_address_t at = lo; lo && at + size <= hi; at += size) {
			if (llabs((int64_t)(at - pc)) >= REACH || llabs((int64_t)(at + size - pc)) >= REACH) continue;
			/* closed until its first stub (kfast_place); taken already: the next one */
			if (mach_vm_map(mach_task_self(), &at, size, 0, VM_FLAGS_FIXED, MEMORY_OBJECT_NULL, 0, FALSE, VM_PROT_NONE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE, VM_INHERIT_NONE) != KERN_SUCCESS) continue;
			int n = narenas;
			kfast_arena(at, size);
			return narenas > n ? &arenas[n] : NULL;
		}
	}
	return NULL;
}

/* what a load or store does, as far as a stub can do it */
typedef struct { int rn, rm, write, size, back; int64_t imm; uint32_t ext, again; uint32_t regs; } access;

static int64_t sext(uint64_t v, int bits) { return (int64_t)(v << (64 - bits)) >> (64 - bits); }

static int decode(uint32_t insn, access *a)	/* `again`: the same with the address in a register, whose number goes in bits 5-9 */
{
	int rt = insn & 31, V = (insn >> 26) & 1;
	unsigned opc = (insn >> 22) & 3, scale = insn >> 30;
	memset(a, 0, sizeof *a);
	a->rn = (insn >> 5) & 31;
	a->rm = -1;
	a->regs = 1u << a->rn | 1u << rt;
	if ((insn & 0x3A000000) == 0x28000000) {	/* LDP, STP, LDNP, STNP, LDPSW */
		unsigned op = insn >> 30, kind = (insn >> 23) & 3;
		int one = V ? 4 << op : (op & 2 ? 8 : 4);
		if (op == 3 || (!V && op == 1 && !(insn & 1u << 22))) return 0;
		int64_t imm = sext((insn >> 15) & 0x7F, 7) * one;
		a->size = 2 * one;
		a->write = !((insn >> 22) & 1);
		if (kind == 1) a->back = (int)imm; else a->imm = imm;
		if (kind == 3) a->back = (int)imm;
		a->regs |= 1u << ((insn >> 10) & 31);
		a->again = (insn & 0xFC407C1F) | 2u << 23;
		return 1;
	}
	if ((insn & 0x3F3FFC00) == 0x081FFC00 && (insn & 1u << 23)) {	/* LDAR, STLR */
		a->size = 1 << scale;
		a->write = !((insn >> 22) & 1);
		a->again = insn & ~(31u << 5);
		return 1;
	}
	if ((insn & 0x3FA07C00) == 0x08A07C00) {	/* CAS */
		a->size = 1 << scale;
		a->write = 1;
		a->regs |= 1u << ((insn >> 16) & 31);
		a->again = insn & ~(31u << 5);
		return 1;
	}
	if ((insn & 0x3F200C00) == 0x38200000) {	/* LSE atomics, LDAPR */
		a->size = 1 << scale;
		a->write = (insn & 0xF000) != 0xC000;
		if ((insn & 0x8000) && (insn & 0x7000) && a->write) return 0;
		a->regs |= 1u << ((insn >> 16) & 31);
		a->again = insn & ~(31u << 5);
		return 1;
	}
	if ((insn & 0x3A000000) != 0x38000000) return 0;
	if (V && (opc & 2)) { if (scale) return 0; scale = 4; }
	if (!V && scale == 3 && opc >= 2) return 0;	/* PRFM */
	a->size = 1 << scale;
	a->write = V ? !(opc & 1) : opc == 0;
	a->again = 0x39000000 | (insn & 0xC4C0001F);
	if (insn & 1u << 24) { a->imm = (int64_t)((insn >> 10) & 0xFFF) << scale; return 1; }
	unsigned kind = (insn >> 10) & 3;
	if (!(insn & 1u << 21)) {
		int64_t imm = sext((insn >> 12) & 0x1FF, 9);
		if (kind != 1) a->imm = imm;
		if (kind & 1) a->back = (int)imm;
		return 1;
	}
	if (kind != 2) return 0;
	a->rm = (insn >> 16) & 31;
	a->ext = (insn >> 13 & 7) << 13 | (insn & 1u << 12 ? scale << 10 : 0);
	a->regs |= 1u << a->rm;
	return 1;
}

static uint32_t *put_;
static void put(uint32_t w) { *put_++ = w; }
static void put_add(int d, int n, int64_t imm)	/* no flags; |imm| < 2^24 */
{
	uint64_t u = imm < 0 ? (uint64_t)-imm : (uint64_t)imm;
	uint32_t op = imm < 0 ? 0xD1000000 : 0x91000000;
	if (u >> 12) { put(op | 1u << 22 | (uint32_t)(u >> 12) << 10 | (uint32_t)n << 5 | (uint32_t)d); n = d; }
	if ((u & 4095) || !(u >> 12)) put(op | (uint32_t)(u & 4095) << 10 | (uint32_t)n << 5 | (uint32_t)d);
}
static uint32_t branch(uint64_t from, uint64_t to) { return 0x14000000 | ((uint32_t)((int64_t)(to - from) >> 2) & 0x3FFFFFF); }

/*
 * New contents for the 16 KiB pieces of private code from lo, `n` bytes. Another processor
 * may be running there, or reading: so they are made ready elsewhere, closed for writing,
 * and put in place in one go.
 */
int kfast_place(uint64_t lo, const void *from, uint64_t n, int over)
{
	void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (p == MAP_FAILED) return 0;
	memcpy(p, from, n);
	mach_vm_address_t at = lo;
	vm_prot_t cur, max;
	int ok = !mprotect(p, n, PROT_READ | PROT_EXEC) &&
		 mach_vm_remap(mach_task_self(), &at, n, 0, VM_FLAGS_FIXED | (over ? VM_FLAGS_OVERWRITE : 0), mach_task_self(), (mach_vm_address_t)p, FALSE, &cur, &max, VM_INHERIT_NONE) == KERN_SUCCESS;
	munmap(p, n);
	if (ok) sys_icache_invalidate((void *)lo, n);
	return ok;
}

/* write words into private code */
static int write_code(uint64_t at, const uint32_t *w, int n)
{
	uint64_t lo = at & ~(G16 - 1), hi = (at + (uint64_t)n * 4 + G16 - 1) & ~(G16 - 1);
	if (kcpu_count > 1) {
		static uint8_t is[2 * G16];
		if (hi - lo > sizeof is) return 0;
		if (mprotect((void *)lo, hi - lo, PROT_READ | PROT_EXEC)) return 0;	/* (closed until its first stub: near) */
		memcpy(is, (void *)lo, hi - lo);
		memcpy(is + (at - lo), w, (size_t)n * 4);
		return kfast_place(lo, is, hi - lo, 1);
	}
	if (mprotect((void *)lo, hi - lo, PROT_READ | PROT_WRITE)) return 0;
	memcpy((void *)at, w, (size_t)n * 4);
	if (mprotect((void *)lo, hi - lo, PROT_READ | PROT_EXEC)) { perror("kfast"); exit(1); }
	sys_icache_invalidate((void *)at, (size_t)n * 4);
	return 1;
}

static int make(struct site *s)
{
	access x;
	if (!decode(s->insn, &x) || x.rn == 31) return 0;
	struct arena *ar = near(s->pc);
	if (!ar) return 0;
	int r[3], n = 0;
	for (int i = 9; i < 18 && n < 3; i++) if (!(x.regs & 1u << i)) r[n++] = i;
	uint32_t a = (uint32_t)r[0], b = (uint32_t)r[1], c = (uint32_t)r[2], w[WORDS];
	uint64_t at = ar->at;
	put_ = w;
	put(0xA9BE03E0 | b << 10 | a);				/* stp a, b, [sp, #-32]! */
	put(0xF9000BE0 | c);					/* str c, [sp, #16] */
	if (x.rm >= 0) put(0x8B200000 | (uint32_t)x.rm << 16 | x.ext | (uint32_t)x.rn << 5 | a);	/* add a, xn, xm, extend */
	else put_add((int)a, x.rn, x.imm);
	put(0xD53BD060 | c);					/* mrs c, tpidrro_el0 */
	put(0x927DF000 | c << 5 | c);				/* and c, c, #-8 */
	put(0xF9400000 | KCPU_SLOT / 8 << 10 | c << 5 | c);	/* ldr c, [c, #slot]: this processor */
	put(0xF9400000 | KCPU_FAST / 8 << 10 | c << 5 | c);	/* ldr c, [c, #fast]: its table */
	put(0xD3400000 | 12u << 16 | 20u << 10 | a << 5 | b);	/* ubfx b, a, #12, #9 */
	if (x.write) put(0x91400000 | (uint32_t)(sizeof(kfast_entry) * KFAST_ENTRIES >> 12) << 10 | c << 5 | c);	/* add c, c, #8192 */
	put(0x8B000000 | b << 16 | 4u << 10 | c << 5 | c);	/* add c, c, b, lsl #4 */
	uint64_t look = at + (uint64_t)(put_ - w) * 4;
	put(0xA9400000 | c << 10 | c << 5 | b);			/* ldp b, c, [c] */
	put(0xCA000000 | a << 16 | b << 5 | b);			/* eor b, b, a: the place in the page, if it is this page */
	if (x.size > 1) put_add((int)b, (int)b, x.size - 1);
	put(0xD34CFC00 | b << 5 | b);				/* lsr b, b, #12 */
	uint32_t *miss = put_; put(0);				/* cbnz b, slow */
	put(0x8B000000 | c << 16 | a << 5 | a);			/* add a, a, c */
	put(0xF9400BE0 | c);					/* ldr c, [sp, #16] */
	uint64_t access = at + (uint64_t)(put_ - w) * 4;
	put(x.again | a << 5);
	if (x.back) put_add(x.rn, x.rn, x.back);
	put(0xA8C203E0 | b << 10 | a);				/* ldp a, b, [sp], #32 */
	put(branch(at + (uint64_t)(put_ - w) * 4, s->pc + 4));
	*miss = 0xB5000000 | (uint32_t)(put_ - miss) << 5 | b;
	put(0xF9400BE0 | c);
	put(0xA8C203E0 | b << 10 | a);
	uint64_t slow = at + (uint64_t)(put_ - w) * 4;
	put(s->insn);
	put(branch(at + (uint64_t)(put_ - w) * 4, s->pc + 4));
	if (!write_code(at, w, (int)(put_ - w))) return 0;
	s->branch = branch(s->pc, at);
	s->slow = slow; s->look = look; s->access = access;
	owner[ar->first + (int)((at - ar->lo) / (WORDS * 4))] = (int)(s - sites);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (!write_code(s->pc, &s->branch, 1)) { s->branch = 0; return 0; }
	ar->at += WORDS * 4;
	uint64_t g = s->pc & ~(G16 - 1);
	group_next[s - sites] = group[h_group(g)];
	group[h_group(g)] = (int)(s - sites);
	kfast_stats.sites++;
	return 1;
}

void kfast_note(uint64_t pc, uint32_t insn)
{
	if (kfast_off || arena_of(pc)) return;
	struct site *s = find(pc);
	if (s && s->insn != insn) {	/* other code is there now: the old stub is only for the old word */
		if (s->branch) return;
		s->insn = insn; s->count = 0;
	}
	if (!s) {
		if (nsites == NSITES) return;
		s = &sites[nsites];
		*s = (struct site){ .pc = pc, .insn = insn, .next = bucket[h_pc(pc)] };
		bucket[h_pc(pc)] = nsites++;
	}
	if (s->branch || s->count > (uint32_t)kfast_after) return;
	if (++s->count == (uint32_t)kfast_after && !make(s)) kfast_stats.refused++;
}

int kfast_evict(uint64_t g)
{
	struct arena *a = arena_of(g);
	if (!a) a = arena_of(g + G16 - 4);
	if (!a || a->lo >= 0x400000000000ULL) return 0;	/* (not the one in RAM) */
	for (int i = 1; i < nsites; i++) {
		struct site *s = &sites[i];
		if (!s->branch || s->slow < a->lo || s->slow >= a->hi) continue;
		mach_vm_size_t got;
		uint32_t word;	/* the code may be gone by now */
		if (mach_vm_read_overwrite(mach_task_self(), s->pc, 4, (mach_vm_address_t)&word, &got) == KERN_SUCCESS && word == s->branch)
			write_code(s->pc, &s->insn, 1);
		int *p = &group[h_group(s->pc & ~(G16 - 1))];
		while (*p && *p != i) p = &group_next[*p];
		if (*p) *p = group_next[i];
		s->branch = 0; s->slow = 0; s->count = 0;
	}
	if (kcpu_count > 1) kcpu_settle(~0u);	/* nobody is in a stub there */
	mach_vm_deallocate(mach_task_self(), a->lo, a->hi - a->lo);
	a->lo = a->hi = a->at = 0;
	kfast_stats.evicted++;
	return 1;
}

/* a driver's own memcpy or memset (LiberNT's sdk/lib/crt/mem/arm64/mem_asm.s, linked into many
 * drivers): by its first words, sent to kfast_asm.S, as the kernel's own are */
static void find_copies(uint64_t g, uint32_t *w)
{
	static uint64_t seen[4096];
	static const uint32_t copy[] = { 0xAA0003EF, 0xB40048A2, 0xEB01001F, 0x54000089, 0x8B020023, 0xEB03001F, 0x540035A3, 0xEB01001F };
	static const uint32_t set[] = { 0xAA0003EF, 0xB40006C2, 0x92401C21, 0xAA012021, 0xAA014021, 0xAA018021, 0xAA0103E3, 0xB5000301 };
	if (seen[h_group(g)] == g) return;
	seen[h_group(g)] = g;
	for (int i = 0; i <= (int)(G16 / 4) - 8; i++) {
		if (w[i] != copy[0]) continue;
		int is_copy = !memcmp(w + i, copy, sizeof copy);
		if ((!is_copy && memcmp(w + i, set, sizeof set)) || find(g + (uint64_t)i * 4) || nsites + 5 > NSITES) continue;
		uint64_t to = (uint64_t)(is_copy ? kfast_memmove : kfast_memset);
		for (uint32_t k = 0; k < 5; k++) {	/* mov x16, to; br x16 */
			struct site *s = &sites[nsites];
			uint64_t pc = g + (uint64_t)i * 4 + k * 4;
			*s = (struct site){ .pc = pc, .insn = w[i + (int)k], .next = bucket[h_pc(pc)],
				.branch = k == 4 ? 0xD61F0200 : (k ? 0xF2800000 : 0xD2800000) | k << 21 | (uint32_t)(to >> (16 * k) & 0xFFFF) << 5 | 16 };
			bucket[h_pc(pc)] = nsites;
			group_next[nsites] = group[h_group(g)];
			group[h_group(g)] = nsites++;
		}
		kfast_stats.copies++;
	}
}

void kfast_apply(uint64_t g, void *words)
{
	if (kfast_off) return;
	uint32_t *w = words;
	find_copies(g, w);
	for (int i = group[h_group(g)]; i; i = group_next[i])
		if ((sites[i].pc & ~(G16 - 1)) == g && w[(sites[i].pc - g) / 4] == sites[i].insn) w[(sites[i].pc - g) / 4] = sites[i].branch;
}

uint32_t kfast_original(uint64_t pc, uint32_t now)
{
	struct site *s = find(pc);
	return s && s->branch == now ? s->insn : now;
}
