// SPDX-License-Identifier: GPL-3.0-or-later
#include "kmem.h"
#include "ksys.h"
#include "kfast.h"
#include "kcpu.h"
#include "kuser.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <libkern/OSCacheControl.h>

#define G16 0x4000ULL	/* the macOS page */

char km_why[200];
int km_explain;
int km_last_kind;	/* why the last access went one by one: 1 scattered, 2 missing */	/* 1: km_fault says why in km_why (costly: it is formatted every time) */
struct km_stats km_stats;

static uint64_t ram_first, ram_pages, next_free;	/* physical pages */
static km_run runs[KM_RUNS];
static int nruns;
static uint64_t tables_next, tables_end, root;	/* the pool the tables come from */

void *km_init(uint64_t first_page, uint64_t pages)
{
	void *ram = mmap(km_va(first_page), pages << 12, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON | MAP_FIXED, -1, 0);
	if (ram == MAP_FAILED) { perror("kmem: RAM"); exit(1); }
	mach_vm_address_t phys = KM_PHYS_MAP + (first_page << 12);
	vm_prot_t cur, max;
	kern_return_t kr = mach_vm_remap(mach_task_self(), &phys, pages << 12, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
					 mach_task_self(), (mach_vm_address_t)ram, FALSE, &cur, &max, VM_INHERIT_NONE);
	if (kr != KERN_SUCCESS) { fprintf(stderr, "kmem: physical map: %s\n", mach_error_string(kr)); exit(1); }
	ram_first = next_free = first_page;
	ram_pages = pages;
	return ram;
}

static uint64_t window_first, window_pages;	/* memory shared with the GPU: a program's pages can be there */
void *km_window(uint64_t page, uint64_t pages, int fd)
{
	void *at = mmap(km_va(page), pages << 12, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
	if (at == MAP_FAILED) return NULL;
	window_first = page;
	window_pages = pages;
	return at;
}

int km_back_with_file(uint64_t page, uint64_t pages, int fd, uint64_t offset)
{
	void *at = mmap(km_va(page), pages << 12, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, (off_t)offset);
	if (at == MAP_FAILED) return 0;
	mach_vm_address_t phys = KM_PHYS_MAP + (page << 12);
	vm_prot_t cur, max;
	return mach_vm_remap(mach_task_self(), &phys, pages << 12, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
			     mach_task_self(), (mach_vm_address_t)at, FALSE, &cur, &max, VM_INHERIT_NONE) == KERN_SUCCESS;
}

uint64_t km_take(uint64_t pages, uint64_t align_pages, uint32_t type)
{
	if (align_pages < 4) align_pages = 4;
	uint64_t at = (next_free + align_pages - 1) & ~(align_pages - 1);
	pages = (pages + 3) & ~3ULL;
	if (at + pages > ram_first + ram_pages) { fprintf(stderr, "kmem: out of RAM\n"); exit(1); }
	if (nruns + 2 >= KM_RUNS) { fprintf(stderr, "kmem: too many pieces of RAM to describe\n"); exit(1); }
	if (at > next_free) {	/* the alignment gap stays free */
		runs[nruns++] = (km_run){ KM_FREE, 0, next_free, at - next_free };
	}
	if (nruns && runs[nruns - 1].type == type && runs[nruns - 1].base_page + runs[nruns - 1].page_count == at)
		runs[nruns - 1].page_count += pages;
	else
		runs[nruns++] = (km_run){ type, 0, at, pages };
	next_free = at + pages;
	return at;
}

int km_runs(km_run *out, int max)
{
	int n = 0;
	for (int i = 0; i < nruns && n < max; i++) out[n++] = runs[i];
	if (next_free < ram_first + ram_pages && n < max)
		out[n++] = (km_run){ KM_FREE, 0, next_free, ram_first + ram_pages - next_free };
	return n;
}

/* ---- the boot tables ---- */

static uint64_t *table(uint64_t page) { return km_va(page); }

static uint64_t new_table(void)
{
	if (tables_next >= tables_end) { fprintf(stderr, "kmem: out of table pages\n"); exit(1); }
	memset(km_va(tables_next), 0, 4096);
	return tables_next++;
}

/* the slot for va at `level` (3: L0 .. 0: L3), making tables down to it */
static uint64_t *slot(uint64_t va, int level)
{
	uint64_t t = root;
	for (int l = 3; l > level; l--) {
		uint64_t *e = &table(t)[(va >> (12 + 9 * l)) & 511];
		if (!(*e & KM_VALID)) *e = KM_TABLE | (new_table() << 12);
		t = (*e & KM_FRAME_MASK) >> 12;
	}
	return &table(t)[(va >> (12 + 9 * level)) & 511];
}

void km_map(uint64_t va, uint64_t page, uint64_t attrs)
{
	*slot(va, 0) = attrs | (page << 12);
}

void km_set_kseg0(uint64_t page, uint64_t pages, uint64_t attrs)
{
	for (uint64_t p = page; p < page + pages; p++) km_map(KM_KSEG0_BASE + (p << 12), p, attrs);
}

void km_build_tables(void)
{
	uint64_t gib = (ram_pages + 0x3FFFF) >> 18;
	uint64_t need = 64 + (ram_pages + 511) / 512 + 4 * gib;
	tables_next = km_take(need, 4, KM_DATA);
	tables_end = tables_next + ((need + 3) & ~3ULL);
	root = new_table();
	km_set_kseg0(ram_first, ram_pages, KM_KERNEL_RW);
	/* the physical map in 2 MiB blocks: an L2 entry with the page bit clear */
	for (uint64_t p = ram_first & ~511ULL; p < ram_first + ram_pages; p += 512)
		*slot(KM_PHYS_MAP + (p << 12), 1) = (KM_KERNEL_RW & ~KM_PAGE) | (p << 12);
	table(root)[KM_SELF_MAP_L0] = KM_TABLE | (root << 12);
	*ksys_reg(KSYS_ENC(3, 0, 2, 0, 0)) = root << 12;	/* TTBR0_EL1 */
	*ksys_reg(KSYS_ENC(3, 0, 2, 0, 1)) = root << 12;	/* TTBR1_EL1 */
	/* TCR_EL1: T0SZ = T1SZ = 17, 4 KiB granules, IPS 48 bits, as kiinit.c wants it */
	*ksys_reg(KSYS_ENC(3, 0, 2, 0, 2)) = 17 | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | (17ULL << 16) |
					    (1ULL << 24) | (1ULL << 26) | (3ULL << 28) | (2ULL << 30) | (5ULL << 32);
}

/* ---- the mirror ---- */

static int in_fixed(uint64_t va)	/* mapped for good at start: KSEG0 RAM, the physical map */
{
	uint64_t lo = ram_first << 12, hi = (ram_first + ram_pages) << 12;
	return (va >= KM_KSEG0_BASE + lo && va < KM_KSEG0_BASE + hi) || (va >= KM_PHYS_MAP + lo && va < KM_PHYS_MAP + hi);
}

/*
 * The mirrored 16 KiB groups: a hash table with chains, and one list per entry
 * of the top-level table (512 GiB of addresses each), so that a switch of
 * address space looks only at the groups it concerns. held[i] is the top-level
 * entry that list i was made from.
 */
#define NSET (1 << 16)
typedef struct { uint64_t g, base, frames[4]; int32_t chain, next, prev; int writable; } mirror;
static mirror ms[NSET];	/* ms[0] is not used: 0 ends a list */
static int32_t bucket[NSET], heads[512], count[512], spare, used = 1;
static uint64_t held[512];
static long nset;
uint16_t km_filter[1 << KM_FILTER_BITS];
#define FILTER(a) km_filter[(((a) >> 14) ^ (((a) & 0xFFFFFFFFFFFFULL) >> 34)) & ((1 << KM_FILTER_BITS) - 1)]
#define KTOP ((int)(KM_KSEG0_BASE >> 39))	/* the first top-level entry of TTBR1 */
#define COPY (~0ULL)	/* base: a private copy of code (copy_code), not a view of RAM */
static uint32_t hash(uint64_t a) { return (uint32_t)((a >> 14) * 0x9E3779B97F4A7C15ULL >> 48) & (NSET - 1); }
static int top(uint64_t a) { return (int)((a >> 39) & 511); }
static mirror *set_find(uint64_t a)
{
	for (int32_t i = bucket[hash(a)]; i; i = ms[i].chain) if (ms[i].g == a) return &ms[i];
	return NULL;
}
static int set_has(uint64_t a) { return set_find(a) != NULL; }
static int set_is_copy(uint64_t a) { mirror *m = set_find(a); return m && m->base == COPY; }
static int set_del(uint64_t a)
{
	for (int32_t *p = &bucket[hash(a)]; *p; p = &ms[*p].chain) {
		int32_t i = *p;
		if (ms[i].g != a) continue;
		*p = ms[i].chain;
		if (ms[i].prev) ms[ms[i].prev].next = ms[i].next; else heads[top(a)] = ms[i].next;
		if (ms[i].next) ms[ms[i].next].prev = ms[i].prev;
		ms[i].chain = spare; spare = i;
		FILTER(a)--;
		count[top(a)]--;
		nset--;
		return 1;
	}
	return 0;
}
static void unmirror(uint64_t g);
static uint64_t *top_entry(uint64_t va);
/*
 * The table is full: with a GiB of files in Windows' cache it is. The oldest
 * eighth of the longest list goes, which is that cache, all at once as finding
 * the oldest takes a walk through the list. Code stays: it is the dearest to
 * make again, and in use (the first list's oldest used to go, always a piece
 * of win32k; it was copied again and again, and nothing else got done).
 */
static void make_room(void)
{
	int t = 0;
	for (int i = 1; i < 512; i++) if (count[i] > count[t]) t = i;
	int32_t i = heads[t];
	while (ms[i].next) i = ms[i].next;
	for (int n = count[t] / 8 + 1, p; i && n; i = p) {
		p = ms[i].prev;
		if (ms[i].base == COPY) continue;
		unmirror(ms[i].g);
		km_stats.crowded++;
		n--;
	}
	if (!spare) unmirror(ms[heads[t]].g);	/* nothing but code */
}
static void set_add(uint64_t a, uint64_t base, const uint64_t *frames, int writable)
{
	mirror *m = set_find(a);
	if (!m) {
		if (!spare && used == NSET) make_room();
		int32_t i = spare;
		if (i) spare = ms[i].chain; else i = used++;
		m = &ms[i];
		m->g = a;
		m->chain = bucket[hash(a)]; bucket[hash(a)] = i;
		m->prev = 0; m->next = heads[top(a)];
		if (m->next) ms[m->next].prev = i;
		heads[top(a)] = i;
		FILTER(a)++;
		count[top(a)]++;
		nset++;
	}
	m->base = base;
	m->writable = writable;
	memcpy(m->frames, frames, sizeof m->frames);
	uint64_t *e = top_entry(a);
	if (e) held[top(a)] = *e;
}
#define WHY(...) do { if (km_explain) snprintf(km_why, sizeof km_why, __VA_ARGS__); else strcpy(km_why, "-"); } while (0)
static int in_reserve(uint64_t g);
static void drop(uint64_t g);
static int differs(uint64_t va);
/* where scattered groups are: accesses per 1 GiB of address space (km_region_report) */
static struct { uint64_t r; long n; } regions[256];
static void km_note_region(uint64_t va)
{
	uint64_t r = va >> 30;
	for (int i = 0; i < 256; i++) {
		if (regions[i].n && regions[i].r != r) continue;
		regions[i].r = r; regions[i].n++;
		return;
	}
}
void km_region_report(void)
{
	for (int k = 0; k < 8; k++) {
		int best = -1;
		for (int i = 0; i < 256; i++) if (regions[i].n > 0 && (best < 0 || regions[i].n > regions[best].n)) best = i;
		if (best < 0) break;
		fprintf(stderr, "  scattered: %ld accesses in the GiB at 0x%llx\n", regions[best].n, (unsigned long long)(regions[best].r << 30));
		regions[best].n = -regions[best].n;
	}
}
static uint64_t ttbr_root(uint64_t va)
{
	uint64_t t = *ksys_reg(KSYS_ENC(3, 0, 2, 0, va >= KM_KSEG0_BASE ? 1 : 0));
	return (t & KM_FRAME_MASK) >> 12;
}

static int is_ram(uint64_t page);
static uint64_t *top_entry(uint64_t va)	/* in the table in use now */
{
	uint64_t t = ttbr_root(va);
	return is_ram(t) ? &table(t)[top(va)] : NULL;
}
static int is_ram(uint64_t page) { return (page >= ram_first && page < ram_first + ram_pages) || page - window_first < window_pages; }

/* the leaf entry for va in the kernel's tables; NULL if there is none */
static uint64_t *walk(uint64_t va, uint64_t *pa)
{
	uint64_t t = ttbr_root(va);
	for (int l = 3; l >= 0; l--) {
		if (!is_ram(t)) return NULL;
		uint64_t *e = &table(t)[(va >> (12 + 9 * l)) & 511];
		/* as the hardware reads them: bits 1:0 are 11 for a table or a last-level
		 * page, 01 for a block (levels 1 and 2 only); anything else faults */
		if ((*e & 3) == 0 || (*e & 3) == 2) return NULL;
		if ((*e & 3) == 1 && (l == 0 || l == 3)) return NULL;
		if (l == 0 || (*e & 3) == 1) {	/* a page, or a block */
			uint64_t size = 1ULL << (12 + 9 * l);
			*pa = (*e & KM_FRAME_MASK & ~(size - 1)) | (va & (size - 1) & ~0xFFFULL);
			return e;
		}
		t = (*e & KM_FRAME_MASK) >> 12;
	}
	return NULL;
}

/* the kernel's entry becomes dirty, unless another processor changed it just now */
static int dirty(uint64_t *e)
{
	uint64_t old = *(volatile uint64_t *)e;
	while ((old & KM_VALID) && (old & KM_SW_WRITE)) {
		if (!(old & KM_READONLY)) return 1;
		if (__atomic_compare_exchange_n(e, &old, old & ~KM_READONLY, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) { km_stats.dirtied++; return 1; }
	}
	return 0;
}

/* a write to a clean page the kernel allows to be written: mark it dirty, as DBM would */
static int writable(uint64_t *e)
{
	if (!(*e & KM_READONLY)) return 1;
	if (!(*e & KM_SW_WRITE)) return 0;
	return dirty(e);
}

/* read-only for good: not a clean page, whose first write is to be noticed, nor copy-on-write */
static int is_constant(uint64_t e) { return (e & KM_READONLY) && !(e & (KM_SW_WRITE | KM_COW)); }

uint8_t *km_xlate(uint64_t va, int write)
{
	uint64_t pa, *e = walk(va, &pa);
	if (!e || !is_ram(pa >> 12) || (write && !writable(e))) return NULL;
	return (uint8_t *)km_va(pa >> 12) + (va & 4095);
}

int km_rw(uint64_t va, void *buf, uint64_t n, int write)
{
	uint8_t *b = buf;
	while (n) {
		uint64_t chunk = 4096 - (va & 4095);
		if (chunk > n) chunk = n;
		uint8_t *p = km_xlate(va, write);
		if (!p) return 0;
		if (write) memcpy(p, b, chunk); else memcpy(b, p, chunk);
		va += chunk; b += chunk; n -= chunk;
	}
	return 1;
}

int km_present(uint64_t va)
{
	uint64_t pa;
	return walk(va, &pa) != NULL;
}

/* AT S1E1R/W as the hardware answers it: the physical address (with the
 * attribute index as Normal memory, inner shareable), or bit 0 for a fault */
uint64_t km_at(uint32_t insn, uint64_t va)
{
	uint64_t pa, *e = walk(va, &pa);
	(void)insn;
	if (!e) return 1;
	return (0xFFULL << 56) | (pa & KM_FRAME_MASK) | (3ULL << 7);
}

uint64_t km_entry(uint64_t va);

long km_fast_checked, km_fast_behind;
static int fast_right(uint64_t va, const uint8_t *host, int write)
{
	uint64_t pa, *e = walk(va, &pa);
	if (!e) return 1;	/* freed, not flushed yet: a CPU's TLB would have it still, too */
	if ((uint8_t *)km_va(pa >> 12) == host && !(write && (*e & KM_READONLY))) return 1;
	km_fast_behind++;
	return 0;
}

/* for finding bugs: is every mirror still what the kernel's tables say? (Not asked
 * where switch_root leaves them on purpose: in the empty root, and the kernel's half in System.) */
int km_check(const char **what, uint64_t *where)
{
	int empty = km_empty_root && ttbr_root(0) == (*km_empty_root & KM_FRAME_MASK) >> 12, system = ttbr_root(KM_KSEG0_BASE) == root;
	if (!empty && (*where = kfast_check(fast_right, &km_fast_checked))) { *what = "a page in the look-up table is not what the kernel's tables say"; return 0; }
	for (int t = empty ? KTOP : 0; t < 512; t++)
		for (int32_t m = heads[t]; m; m = ms[m].next) {
			if (ms[m].base == COPY) continue;	/* (a copy of code has no one place) */
			for (int i = 0; i < 4; i++) {
				uint64_t pa, *e = walk(ms[m].g + i * 4096ULL, &pa);
				if (!e && system && !(*top_entry(ms[m].g) & 1)) break;
				if (!e) { *what = "a mirrored page is no longer present"; *where = ms[m].g + i * 4096ULL; return 0; }
				if (pa != ms[m].frames[i]) { *what = "a mirrored page now has another frame"; *where = ms[m].g + i * 4096ULL; return 0; }
				if (ms[m].writable && (*e & KM_READONLY) && !(ms[m].g >= KM_KSEG0_BASE && is_constant(*e))) { *what = "a page mirrored writable is read-only"; *where = ms[m].g + i * 4096ULL; return 0; }
			}
		}
	return 1;
}

/*
 * Code the kernel runs (outside the boot images) runs from a private copy,
 * never from a view of RAM: RAM is also the VM's memory, and macOS must never
 * see a page of it as code. It keeps a type for each physical page, and a page
 * a process may run as code that the VM then touches is a page it refuses to
 * map, by stopping the whole Mac (a kernel panic, 22 Dec 2026). The boot
 * images are the one exception: they run from RAM, but the kernel never frees
 * them, so no program gets their pages.
 *
 * The copy holds all four pages of the group as they are now. Nothing writes
 * them through this address without a fault (the copy is read and execute
 * only), and that fault removes the copy (km_fault); changing the kernel's
 * tables means a TLBI, which removes it too. A write through another address
 * leaves the copy behind; for code that is the kernel patching itself, which
 * it does not do here.
 * Returns 1 when the copy is in place, -1 when it cannot be used.
 */
static int copy_code(uint64_t g, uint64_t va)
{
	uint64_t frames[4];
	for (int i = 0; i < 4; i++) {
		uint64_t pa, *e = walk(g + i * 4096ULL, &pa);
		if (!e || !is_ram(pa >> 12)) return -1;	/* a page that is not there must still fault */
		if (g + i * 4096ULL == (va & ~4095ULL) && (*e & KM_PXN)) return -1;	/* not code: the kernel's fault */
		frames[i] = pa;
	}
	int ours = set_has(g) || in_reserve(g);
	if (!ours && kfast_in(g)) kfast_evict(g);
	unsigned had = 0;
	for (int i = 0; i < 4; i++) had |= kfast_forget(g + i * 4096ULL);	/* a write there has to come here, to drop the copy */
	/* another processor may be writing there now, at a page it looked up before (a driver being
	 * loaded beside one that runs: the copy kept the zeros from before) */
	if (kcpu_count > 1) {
		if (set_has(g)) mprotect((void *)g, G16, PROT_NONE);	/* (the same through a mirror) */
		kcpu_settle(had);
	}
	static uint8_t made[G16] __attribute__((aligned(16)));
	for (int i = 0; i < 4; i++) memcpy(made + i * 4096, km_va(frames[i] >> 12), 4096);
	kfast_apply(g, made);
	/* In one go, and never over the host's own memory. (Nothing of ours may be at a kernel address
	 * for a moment before: another processor's stores went into the empty page that was there first.) */
	if (!kfast_place(g, made, G16, ours)) { if (ours) { drop(g); set_del(g); } return -1; }
	set_add(g, COPY, frames, 0);
	km_stats.mirrored++;
	km_stats.copies++;
	return 1;
}

/* where to write the kernel's address va; a private copy of code there is out of date afterwards */
static uint8_t *xlate_write(uint64_t va)
{
	uint64_t g = va & ~(G16 - 1);
	if (set_is_copy(g)) { drop(g); set_del(g); km_stats.unmirrored++; }
	return km_xlate(va, 1);
}

/*
 * Another processor's TLBI comes here only if km_filter counts something at its address
 * (kpatch.c): so count first, then read the entries, then note what they said. Either its
 * TLBI sees the count, and waits for the lock, or the new entry is what is read.
 */
static void expect(uint64_t va, int more)
{
	if (kcpu_count == 1) return;
	FILTER(va) += (uint16_t)more;
	if (more > 0) __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

uint8_t *km_xlate_fast(uint64_t va, int write)
{
	expect(va, 1);
	uint8_t *p = write ? xlate_write(va) : km_xlate(va, 0);
	if (p) kfast_fill(va, p, write);
	expect(va, -1);
	return p;
}

static void count_fast(uint64_t va, int more) { FILTER(va) += (uint16_t)more; }

static uint64_t private_lo[64], private_hi[64];
static int nprivate;
void km_private_code(uint64_t lo, uint64_t hi)
{
	static uint8_t keep[G16];
	lo &= ~(G16 - 1); hi = (hi + G16 - 1) & ~(G16 - 1);
	kfast_filter = count_fast;
	if (nprivate == 64) { fprintf(stderr, "kmem: too many pieces of code\n"); exit(1); }
	private_lo[nprivate] = lo; private_hi[nprivate++] = hi;
	for (uint64_t g = lo; g < hi; g += G16) {
		memcpy(keep, (void *)g, G16);
		if (mmap((void *)g, G16, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) != (void *)g) { perror("kmem: private code"); exit(1); }
		memcpy((void *)g, keep, G16);
		if (mprotect((void *)g, G16, PROT_READ | PROT_EXEC)) { perror("kmem: private code"); exit(1); }
	}
	sys_icache_invalidate((void *)lo, hi - lo);
}
int km_is_code(uint64_t pc)
{
	for (int i = 0; i < nprivate; i++) if (pc >= private_lo[i] && pc < private_hi[i]) return 1;
	return set_is_copy(pc & ~(G16 - 1));
}

uint64_t km_stopped_va;
int km_stopped_write;
uint64_t km_copy(uint64_t to, uint64_t from, uint64_t n, int back)
{
	uint64_t done = 0;
	while (done < n) {
		uint64_t c = n - done, a, b;
		if (back) {	/* the part of each page below its cursor */
			uint64_t t = ((to - done - 1) & 4095) + 1, f = ((from - done - 1) & 4095) + 1;
			if (c > t) c = t;
			if (c > f) c = f;
			a = to - done - c; b = from - done - c;
		} else {
			a = to + done; b = from + done;
			if (c > 4096 - (a & 4095)) c = 4096 - (a & 4095);
			if (c > 4096 - (b & 4095)) c = 4096 - (b & 4095);
		}
		uint8_t *s = km_xlate_fast(b, 0), *d = s ? km_xlate_fast(a, 1) : NULL;
		if (!d) { km_stopped_va = s ? a : b; km_stopped_write = s != NULL; break; }
		memmove(d, s, c);
		done += c;
	}
	km_stats.bulk++; km_stats.bulk_bytes += (long)done;
	return done;
}

uint64_t km_fill(uint64_t to, uint64_t fill, uint64_t n)
{
	uint64_t done = 0;
	while (done < n) {
		uint64_t a = to + done, c = 4096 - (a & 4095);
		if (c > n - done) c = n - done;
		uint8_t *d = km_xlate_fast(a, 1);
		if (!d) { km_stopped_va = a; km_stopped_write = 1; break; }
		memset(d, (int)(fill & 255), c);
		done += c;
	}
	km_stats.bulk++; km_stats.bulk_bytes += (long)done;
	return done;
}

/* With several processors: is this part of the kernel's half not the same for all of them
 * now (each process's view of its page tables, the session's memory)? Then no mirror, which
 * all would see, but access by access, by each one's own tables. */
static int differs(uint64_t va)
{
	int t = top(va);
	if (t < KTOP) return 0;
	if (t == KM_SELF_MAP_L0) return 1;
	uint64_t mine = 0;
	for (int c = 0; c < kcpu_count; c++) {
		if (!kcpus[c].on) continue;
		uint64_t r = (*ksys_reg_of(c, KSYS_ENC(3, 0, 2, 0, 1)) & KM_FRAME_MASK) >> 12;
		if (r == root) continue;	/* the System process: it never has one (switch_root) */
		uint64_t e = is_ram(r) ? table(r)[t] : 0;
		/* none yet: a new session's first process is about to make one, without a word to us.
		 * (A mirror of the other session's, made meanwhile, took the new one's drivers as they were
		 * loaded: its own pages stayed empty, and it ran zeros) */
		if (!(e & 1)) return 1;
		if (mine && mine != e) return 1;
		mine = e;
	}
	return 0;
}

void km_unshare(uint64_t va) { unmirror(va & ~(G16 - 1)); }

static int group_fault(uint64_t va, int write, int exec);
int km_fault(uint64_t va, int write, int exec)
{
	expect(va, 1);
	int r = group_fault(va, write, exec);
	expect(va, -1);
	return r;
}

static int group_fault(uint64_t va, int write, int exec)
{
	uint64_t g = va & ~(G16 - 1), base = 0, frames[4] = { 0 };
	uint64_t *e[4];
	int valid = 0, prot = VM_PROT_READ | VM_PROT_WRITE;	/* never VM_PROT_EXECUTE: see copy_code */
	km_why[0] = 0;
	if (!write && kcpu_count > 1 && in_fixed(va) && km_is_code(va)) return 1;	/* another processor is changing it (kfast_place) */
	if (in_fixed(va)) { WHY( "an access the protections forbid"); return 0; }
	if (exec) {	/* code: from a private copy only (copy_code says why) */
		if (copy_code(g, va) > 0) return 1;
		WHY( "running code at 0x%llx, which cannot be copied", (unsigned long long)va);
		return 0;
	}
	if (write && set_is_copy(g)) {	/* the copy would be out of date: gone, and the access as for any group */
		drop(g);
		set_del(g);
		km_stats.unmirrored++;
	}
	if (kfast_in(g) || kfast_in(g + G16 - 4)) kfast_evict(g);	/* the kernel uses the place where stubs were put */
	for (int i = 0; i < 4; i++) {
		uint64_t pa;
		e[i] = walk(g + i * 4096ULL, &pa);
		if (!e[i]) continue;
		uint64_t want = (pa & ~(G16 - 1)) + i * 4096ULL;
		if (!valid) base = pa - i * 4096ULL;
		frames[i] = pa;
		if (pa != want || pa - i * 4096ULL != base || !is_ram(pa >> 12)) {
			/* not four neighbours: this group's accesses are done one by one */
			WHY( "16 KiB at 0x%llx: page %d is at physical 0x%llx (entry 0x%llx), not next to the others",
				 (unsigned long long)g, i, (unsigned long long)pa, (unsigned long long)*e[i]);
			km_stats.split++; km_stats.split_scattered++; km_note_region(va); km_last_kind = 1;
			if ((km_stats.split_scattered & 0x3FFFF) == 1 && getenv("LIBEROXS_SHOWMISSING"))
				fprintf(stderr, "kmem: scattered 0x%llx: page %d at 0x%llx, base 0x%llx, ram %d\n", (unsigned long long)g, i,
					(unsigned long long)pa, (unsigned long long)base, is_ram(pa >> 12));
			return km_xlate(va, write) ? 2 : 0;
		}
		valid++;
	}
	uint64_t *mine = e[(va - g) >> 12];
	if (!mine) { WHY( "no valid entry for 0x%llx in the kernel's tables", (unsigned long long)va); return 0; }
	static int nomirror = -1;
	static uint64_t mlo, mhi = ~0ULL;
	if (nomirror < 0) {	/* for finding bugs: LIBEROXS_NOMIRROR, LIBEROXS_MIRROR=lo-hi (hex) */
		nomirror = getenv("LIBEROXS_NOMIRROR") != NULL;
		if (getenv("LIBEROXS_MIRROR")) sscanf(getenv("LIBEROXS_MIRROR"), "%llx-%llx", (unsigned long long *)&mlo, (unsigned long long *)&mhi);
	}
	/* LIBEROXS_NOUSERMIRROR: programs' memory is never mapped here, as several processors in one process would need (plan 7.6) */
	static int nouser = -1;
	if (nouser < 0) nouser = getenv("LIBEROXS_NOUSERMIRROR") != NULL;
	int user = nouser && (g < 0x100000000ULL || g >= 0x8000000000ULL) && g < 0x400000000000ULL;
	if (user) km_stats.user_direct++;
	if (kcpu_count > 1 && !user) user = differs(g);
	if (valid < 4 || nomirror || user || g < mlo || g >= mhi) {
		/* a group with empty slots goes access by access: the kernel expects a
		 * fault from an empty slot (a page made on first touch, or found from
		 * the region's description when the entry is 0), which a 16 KiB mirror
		 * would hide; and a slot filled later needs no TLBI */
		WHY( "16 KiB at 0x%llx: only %d of its pages are present", (unsigned long long)g, valid);
		km_stats.split++; km_stats.split_missing++; km_last_kind = 2;
		if ((km_stats.split_missing & 0x3FFFF) == 1 && getenv("LIBEROXS_SHOWMISSING")) {
			/* for finding the cause: the raw last-level entries of the group */
			fprintf(stderr, "kmem: group 0x%llx (access 0x%llx):", (unsigned long long)g, (unsigned long long)va);
			for (int i = 0; i < 4; i++) {
				uint64_t t = ttbr_root(g), raw = 0; int ok = 1;
				for (int l = 3; l >= 1 && ok; l--) {
					if (!is_ram(t)) { ok = 0; break; }
					uint64_t x = table(t)[((g + i * 4096ULL) >> (12 + 9 * l)) & 511];
					if ((x & 3) != 3) { ok = 0; break; }
					t = (x & KM_FRAME_MASK) >> 12;
				}
				if (ok && is_ram(t)) raw = table(t)[((g + i * 4096ULL) >> 12) & 511];
				fprintf(stderr, " %s%016llx", ok ? "" : "notable:", (unsigned long long)raw);
			}
			fprintf(stderr, "\n");
		}
		return km_xlate(va, write) ? 2 : 0;
	}
	if (write) {
		if ((*mine & KM_READONLY) && !(*mine & KM_SW_WRITE)) { WHY( "a write to read-only 0x%llx", (unsigned long long)va); return 0; }
		/* hardware dirty tracking, as DBM would do it: the whole group, since macOS maps it
		 * as one (also when this page was dirty and a neighbour is still clean) */
		for (int i = 0; i < 4; i++)
			if ((*e[i] & KM_SW_WRITE) && (*e[i] & KM_READONLY)) { dirty(e[i]); km_changed.vm_tlb = 1; }
	}
	/* macOS gives the 16 KiB one protection: writable only if all four pages are. The
	 * kernel's own constants do not count when the page beside them is written (an
	 * image's last page of .rdata, then .data): only a bug would write to them */
	int constants = write && g >= KM_KSEG0_BASE;
	for (int i = 0; i < 4; i++)
		if (e[i] && (*e[i] & KM_READONLY) && !(constants && is_constant(*e[i]))) prot &= ~VM_PROT_WRITE;
	if (write && !(prot & VM_PROT_WRITE)) {
		/* this page may be written but a neighbour may not: this access by hand */
		km_stats.split++; km_last_kind = 4;
		if ((km_stats.split & 0x3FFFF) == 1 && getenv("LIBEROXS_SHOWMISSING"))
			fprintf(stderr, "kmem: beside read-only 0x%llx: %llx %llx %llx %llx\n", (unsigned long long)va,
				(unsigned long long)*e[0], (unsigned long long)*e[1], (unsigned long long)*e[2], (unsigned long long)*e[3]);
		return km_xlate(va, write) ? 2 : 0;
	}
	/* replace only a mirror of ours: a program's addresses (and the system
	 * space) can be where macOS put the host's own memory, which stays */
	mach_vm_address_t at = g;
	vm_prot_t cur, max;
	int ours = set_has(g) || in_reserve(g);
	kern_return_t kr;
	if (kcpu_count > 1) {	/* with its protection from the start: another processor may be waiting to write */
		cur = prot; max = VM_PROT_READ | VM_PROT_WRITE;
		kr = mach_vm_remap_new(mach_task_self(), &at, G16, 0, VM_FLAGS_FIXED | (ours ? VM_FLAGS_OVERWRITE : 0), mach_task_self(),
				       (mach_vm_address_t)km_va(base >> 12), FALSE, &cur, &max, VM_INHERIT_NONE);
	} else
		kr = mach_vm_remap(mach_task_self(), &at, G16, 0, VM_FLAGS_FIXED | (ours ? VM_FLAGS_OVERWRITE : 0), mach_task_self(),
				   (mach_vm_address_t)km_va(base >> 12), FALSE, &cur, &max, VM_INHERIT_NONE);
	if (kr == KERN_SUCCESS && kcpu_count == 1) kr = mach_vm_protect(mach_task_self(), g, G16, FALSE, prot);
	if (kr != KERN_SUCCESS && !ours) {	/* the host's memory is there: this access by hand */
		WHY( "mirroring 0x%llx: %s (the host's memory is there)", (unsigned long long)g, mach_error_string(kr));
		km_stats.taken++;
		return km_xlate(va, write) ? 2 : 0;
	}
	if (kr != KERN_SUCCESS) { WHY( "mirroring 0x%llx: %s", (unsigned long long)g, mach_error_string(kr)); return 0; }
	set_add(g, base, frames, (prot & VM_PROT_WRITE) != 0);
	km_stats.mirrored++;
	return 1;
}

/* program address space the host keeps for itself, no access, so that macOS
 * puts none of the host's own memory there (km_reserve_programs) */
#define NRES 64
static struct { uint64_t lo, hi; } res[NRES];
static int nres;

static int in_reserve(uint64_t g)
{
	for (int i = 0; i < nres; i++) if (g >= res[i].lo && g + G16 <= res[i].hi) return 1;
	return 0;
}

int km_reserve_programs(uint64_t lo, uint64_t hi)
{
	mach_vm_address_t a = lo;
	int gaps = 0;
	while (a < hi && nres < NRES) {
		mach_vm_address_t r = a;
		mach_vm_size_t size = 0;
		vm_region_basic_info_data_64_t info;
		mach_msg_type_number_t c = VM_REGION_BASIC_INFO_COUNT_64;
		mach_port_t o;
		uint64_t next = hi, gap_end = hi;
		if (mach_vm_region(mach_task_self(), &r, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &c, &o) == KERN_SUCCESS && r < hi) {
			gap_end = r;
			next = r + size;
		}
		if (gap_end > a) {
			mach_vm_address_t at = a;
			if (mach_vm_allocate(mach_task_self(), &at, gap_end - a, VM_FLAGS_FIXED) == KERN_SUCCESS &&
			    mach_vm_protect(mach_task_self(), at, gap_end - a, TRUE, VM_PROT_NONE) == KERN_SUCCESS) {
				res[nres].lo = a; res[nres].hi = gap_end; nres++;
				gaps++;
			}
		}
		if (next <= a) break;
		a = next;
	}
	return gaps;
}

/* the same for one piece, all of it or nothing: 1 if macOS had nothing there */
int km_reserve_piece(uint64_t lo, uint64_t hi)
{
	mach_vm_address_t at = lo;
	if (nres == NRES || mach_vm_allocate(mach_task_self(), &at, hi - lo, VM_FLAGS_FIXED) != KERN_SUCCESS) return 0;
	mach_vm_protect(mach_task_self(), at, hi - lo, TRUE, VM_PROT_NONE);
	res[nres].lo = lo; res[nres].hi = hi; nres++;
	return 1;
}

/* take a mirror away: a reserved group goes back to no access, anything else is freed */
static void drop(uint64_t g)
{
	if (in_reserve(g)) mmap((void *)g, G16, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
	else munmap((void *)g, G16);
}

static void unmirror(uint64_t g)
{
	if (set_del(g)) { drop(g); km_stats.unmirrored++; }
}
long km_drop_user, km_drop_kernel, km_sw0, km_sw1;	/* for the report */
static void drop_list(int t)
{
	while (heads[t]) {
		if (t >= KTOP) km_drop_kernel++; else km_drop_user++;
		unmirror(ms[heads[t]].g);
	}
}
static void unmirror_all(void) { for (int t = 0; t < 512; t++) drop_list(t); }

/*
 * A new root. Where its top-level entry is the one our mirrors were made from,
 * they are right as they are. In the empty root the kernel passes through on
 * its way to the next process (KiArm64EmptyUserRootPhysical) they stay too:
 * nothing uses those addresses there, and the next process is often the one
 * before. In any other root without the entry they go. The kernel's first
 * access to a new process's memory must fault, to be given a page; through a
 * mirror left from the process before, it reaches that process's memory (the
 * kernel, clearing a child's PEB, cleared the parent's, at the same address).
 * One exception: the System process (the first root) has no session space and
 * never makes one, so the kernel's half stays as it is through it.
 */
volatile uint64_t *km_empty_root;
static void switch_root(int upper, uint64_t value)
{
	uint64_t rn = (value & KM_FRAME_MASK) >> 12;
	if (!upper && km_empty_root && *km_empty_root && rn == (*km_empty_root & KM_FRAME_MASK) >> 12) return;
	int system = upper && rn == root;
	for (int t = upper ? KTOP : 0; t < (upper ? 512 : KTOP); t++) {
		if (!heads[t]) continue;
		uint64_t e = is_ram(rn) ? table(rn)[t] : 0;
		if ((e & 1) ? e != held[t] : !system) drop_list(t);
	}
}

/* the four last-level entries of a group, side by side in one table; NULL if there is none */
static uint64_t *leaves(uint64_t g)
{
	static uint64_t region = 1, *table_of;	/* groups near each other share a table; km_flush forgets it */
	if (g == 1) { region = 1; return NULL; }
	if (g >> 21 != region) {
		uint64_t t = ttbr_root(g);
		for (int l = 3; l > 0; l--) {
			if (!is_ram(t)) return NULL;
			uint64_t e = table(t)[(g >> (12 + 9 * l)) & 511];
			if ((e & 3) != 3) return NULL;
			t = (e & KM_FRAME_MASK) >> 12;
		}
		if (!is_ram(t)) return NULL;
		region = g >> 21; table_of = table(t);
	}
	return &table_of[(g >> 12) & 511];
}

/* set by the kernel's IC IALLU (kpatch.c): some code changed since the last flush */
struct km_changed km_changed = { 1, 1, 1 };

/* a private copy of code against the page it came from: the same but for our branches (kfast.c)? */
static int same_code(uint64_t at, const void *ram)
{
	if (!memcmp((void *)at, ram, 4096)) return 1;
	const uint32_t *r = ram;
	for (int i = 0; i < 1024; i++) {
		uint32_t w = ((uint32_t *)at)[i];
		if (w != r[i] && kfast_original(at + (uint64_t)i * 4, w) != r[i]) return 0;
	}
	return 1;
}

/* is this mirror still what the kernel's tables say? */
static int still_right(mirror *m, int code_changed)
{
	uint64_t *e = leaves(m->g);
	if (!e) return 0;
	for (int i = 0; i < 4; i++) {
		if ((e[i] & 3) != 3 || (e[i] & KM_FRAME_MASK) != m->frames[i]) return 0;
		if (m->base == COPY) { if (code_changed && !same_code(m->g + i * 4096ULL, km_va(m->frames[i] >> 12))) return 0; }
		else if (m->writable && (e[i] & KM_READONLY) && !(m->g >= KM_KSEG0_BASE && is_constant(e[i]))) return 0;
	}
	return 1;
}

/* a flush of everything, or of an address space: drop what is out of date */
static void km_flush(void)
{
	/* for all processors, then for this one again (MiArchInvalidateTlbAll): once is enough */
	static uint64_t lasts[KCPUS];
	static long last_traps;
	uint64_t *last = &lasts[kcpu_me()->no], pc = ksys_pc();
	long traps = ksys_stats.mrs + ksys_stats.msr + ksys_stats.msr_imm + ksys_stats.sys;
	int again = pc > *last && pc - *last <= 16 && traps == last_traps + 1;
	*last = pc; last_traps = traps;
	if (again) return;
	km_stats.flushes++;
	unsigned had = kfast_flush();
	int changed = km_changed.code != 0;
	km_changed.code = 0;
	leaves(1);
	for (int t = 0; t < 512; t++)
		for (int32_t i = heads[t], n; i; i = n) {
			n = ms[i].next;
			km_stats.rechecked++;
			if (!still_right(&ms[i], changed)) unmirror(ms[i].g);
		}
	if (kcpu_count > 1) kcpu_settle(had);
}

/* the kernel's KiLiberoxsRoots: where it sees the two root tables in use (MiArchPteWrite) */
volatile uint64_t *km_roots;
static void msr(uint32_t enc, uint64_t old, uint64_t value);

void km_msr(uint32_t enc, uint64_t old, uint64_t value)
{
	if (enc != KSYS_ENC(3, 0, 2, 0, 0) && enc != KSYS_ENC(3, 0, 2, 0, 1)) return;
	kcpu_lock();
	msr(enc, old, value);
	kcpu_unlock();
}

/* the same from the kernel's code, without a signal (ktrap_asm.S, kx_msr_ttbr0) */
void km_msr_root(uint64_t value, int upper)
{
	kcpu *c = kcpu_me();
	uint32_t enc = KSYS_ENC(3, 0, 2, 0, upper);
	uint64_t *r = ksys_reg(enc), old = *r;
	c->in_host = 1;		/* it holds nothing from the look-up table (kcpu_settle) */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	*r = value;
	if (ksys_on_msr) ksys_on_msr(enc, old, value);
	__atomic_store_n(&c->in_host, 0, __ATOMIC_SEQ_CST);
}

/* TLBI of one address (2) and the DSB after TLBIs (3), from a stub without a signal (kpatch.c) */
void km_direct(uint64_t value, int what)
{
	kcpu *c = kcpu_me();
	c->in_host = 1;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (what == 2) km_tlbi(0xD5088320, value);	/* (VAE1IS: all forms do the same here) */
	else { c->tlbi = 0; kuser_flush(0); }
	__atomic_store_n(&c->in_host, 0, __ATOMIC_SEQ_CST);
}

static void msr(uint32_t enc, uint64_t old, uint64_t value)
{
	if ((enc == KSYS_ENC(3, 0, 2, 0, 0) || enc == KSYS_ENC(3, 0, 2, 0, 1)) && old != value) {
		km_stats.switches++;
		int upper = enc == KSYS_ENC(3, 0, 2, 0, 1);
		if (km_roots) km_roots[kcpu_me()->no * 2 + upper] = KM_PHYS_MAP + (value & KM_FRAME_MASK);
		if (enc == KSYS_ENC(3, 0, 2, 0, 0)) km_sw0++; else km_sw1++;
		static int all = -1;
		if (all < 0) all = getenv("LIBEROXS_DROP_ALL") != NULL;	/* (the old way, to compare) */
		if (all) { unmirror_all(); return; }
		switch_root(upper, value);
		if (!kfast_off) kfast_switch(*ksys_reg(KSYS_ENC(3, 0, 2, 0, 0)), *ksys_reg(KSYS_ENC(3, 0, 2, 0, 1)));
	}
}

int km_batch;
static void tlbi(uint32_t insn, uint64_t xt);
void km_tlbi(uint32_t insn, uint64_t xt)
{
	kcpu_lock();
	tlbi(insn, xt);
	kcpu_unlock();
	if (kcpu_count > 1) { if (km_batch) kcpu_me()->tlbi = 1; else kuser_flush(0); }
}

void km_ic(void)
{
	km_changed.code = 1;
	kuser_flush(1);
}

static void tlbi(uint32_t insn, uint64_t xt)
{
	uint32_t crm = (insn >> 8) & 15, op2 = (insn >> 5) & 7;
	km_stats.tlbi++;
	km_changed.vm_tlb = 1;
	if ((crm & 1) && (op2 & 1)) {	/* by address: VAE1, VAAE1, VALE1, VAALE1 and their IS/OS forms */
		uint64_t va = (xt & 0xFFFFFFFFFFFULL) << 12;
		if (!in_fixed(va)) { unmirror(va & ~(G16 - 1)); unsigned had = kfast_forget(va); if (kcpu_count > 1) kcpu_settle(had); }
		return;
	}
	km_flush();
}

uint64_t km_entry(uint64_t va)
{
	uint64_t t = ttbr_root(va);
	for (int l = 3; l > 0; l--) {
		if (!is_ram(t)) return ~0ULL;
		uint64_t e = table(t)[(va >> (12 + 9 * l)) & 511];
		if ((e & 3) != 3) return e ? e : ~0ULL;
		t = (e & KM_FRAME_MASK) >> 12;
	}
	return is_ram(t) ? table(t)[(va >> 12) & 511] : ~0ULL;
}

void km_dump_walk(uint64_t va)
{
	uint64_t t = ttbr_root(va);
	fprintf(stderr, "kmem: walk of 0x%llx: root frame 0x%llx", (unsigned long long)va, (unsigned long long)t);
	for (int l = 3; l > 0; l--) {
		uint64_t e = is_ram(t) ? table(t)[(va >> (12 + 9 * l)) & 511] : 0;
		fprintf(stderr, " -> L%d[%llu]=0x%llx", 3 - l, (unsigned long long)((va >> (12 + 9 * l)) & 511), (unsigned long long)e);
		if ((e & 3) != 3) break;
		t = (e & KM_FRAME_MASK) >> 12;
	}
	fprintf(stderr, "\n");
}
