// SPDX-License-Identifier: GPL-3.0-or-later
#include "kmem.h"
#include "ksys.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>

#define G16 0x4000ULL	/* the macOS page */

char km_why[200];
int km_explain;
int km_last_kind;	/* why the last access went one by one: 1 scattered, 2 missing */	/* 1: km_fault says why in km_why (costly: it is formatted every time) */
struct km_stats km_stats;

static uint64_t ram_first, ram_pages, next_free;	/* physical pages */
static km_run runs[32];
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

/* the set of mirrored 16 KiB pages: open addressing, 0 = empty, 1 = removed */
#define NSET (1 << 16)
static uint64_t set[NSET];
static uint64_t sbase[NSET];	/* the physical address each mirror shows */
static long nset;
static uint32_t hash(uint64_t a) { return (uint32_t)((a >> 14) * 0x9E3779B97F4A7C15ULL >> 48) & (NSET - 1); }
static void set_add(uint64_t a, uint64_t base)
{
	uint32_t h = hash(a);
	while (set[h] > 1 && set[h] != a) h = (h + 1) & (NSET - 1);
	if (set[h] != a) { set[h] = a; nset++; }
	sbase[h] = base;
}
#define WHY(...) do { if (km_explain) snprintf(km_why, sizeof km_why, __VA_ARGS__); else strcpy(km_why, "-"); } while (0)
static int in_reserve(uint64_t g);
static void drop(uint64_t g);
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
static int set_has(uint64_t a)
{
	for (uint32_t h = hash(a); set[h]; h = (h + 1) & (NSET - 1))
		if (set[h] == a) return 1;
	return 0;
}
static int set_is_copy(uint64_t a)	/* a private copy of code (copy_code), not a view of RAM */
{
	for (uint32_t h = hash(a); set[h]; h = (h + 1) & (NSET - 1))
		if (set[h] == a) return sbase[h] == ~0ULL;
	return 0;
}
static int set_del(uint64_t a)
{
	for (uint32_t h = hash(a); set[h]; h = (h + 1) & (NSET - 1))
		if (set[h] == a) { set[h] = 1; nset--; return 1; }
	return 0;
}

static uint64_t ttbr_root(uint64_t va)
{
	uint64_t t = *ksys_reg(KSYS_ENC(3, 0, 2, 0, va >= KM_KSEG0_BASE ? 1 : 0));
	return (t & KM_FRAME_MASK) >> 12;
}

static int is_ram(uint64_t page) { return page >= ram_first && page < ram_first + ram_pages; }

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

/* a write to a clean page the kernel allows to be written: mark it dirty, as DBM would */
static int writable(uint64_t *e)
{
	if (!(*e & KM_READONLY)) return 1;
	if (!(*e & KM_SW_WRITE)) return 0;
	*e &= ~KM_READONLY;
	km_stats.dirtied++;
	return 1;
}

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

/* for finding bugs: is every mirror still what the kernel's tables say? */
int km_check(const char **what, uint64_t *where)
{
	for (int h = 0; h < NSET; h++) {
		if (set[h] <= 1 || sbase[h] == ~0ULL) continue;	/* (a copy of code has no one place) */
		for (int i = 0; i < 4; i++) {
			uint64_t pa, *e = walk(set[h] + i * 4096ULL, &pa);
			if (!e) { *what = "a mirrored page is no longer present"; *where = set[h] + i * 4096ULL; return 0; }
			if (pa != sbase[h] + i * 4096ULL) { *what = "a mirrored page now has another frame"; *where = set[h] + i * 4096ULL; return 0; }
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
	void *at;
	if (ours) at = mmap((void *)g, G16, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
	else {	/* never over the host's own memory */
		mach_vm_address_t a = g;
		at = mach_vm_allocate(mach_task_self(), &a, G16, VM_FLAGS_FIXED) == KERN_SUCCESS ? (void *)a : MAP_FAILED;
	}
	if (at != (void *)g) return -1;
	for (int i = 0; i < 4; i++) memcpy((uint8_t *)g + i * 4096, km_va(frames[i] >> 12), 4096);
	if (mprotect((void *)g, G16, PROT_READ | PROT_EXEC)) { drop(g); set_del(g); return -1; }
	set_add(g, ~0ULL);
	km_stats.mirrored++;
	km_stats.copies++;
	return 1;
}

int km_fault(uint64_t va, int write, int exec)
{
	uint64_t g = va & ~(G16 - 1), base = 0, frames[4] = { 0 };
	uint64_t *e[4];
	int valid = 0, prot = VM_PROT_READ | VM_PROT_WRITE;	/* never VM_PROT_EXECUTE: see copy_code */
	km_why[0] = 0;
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
	if (valid < 4 || nomirror || g < mlo || g >= mhi) {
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
	if (write && (*mine & KM_READONLY)) {
		if (!(*mine & KM_SW_WRITE)) { WHY( "a write to read-only 0x%llx", (unsigned long long)va); return 0; }
		/* hardware dirty tracking, as DBM would do it: the whole group, since macOS maps it as one */
		for (int i = 0; i < 4; i++)
			if (e[i] && (*e[i] & KM_SW_WRITE) && (*e[i] & KM_READONLY)) { *e[i] &= ~KM_READONLY; km_stats.dirtied++; }
	}
	/* macOS gives the 16 KiB one protection: writable only if all four pages are */
	for (int i = 0; i < 4; i++)
		if (e[i] && (*e[i] & KM_READONLY)) prot &= ~VM_PROT_WRITE;
	if (write && !(prot & VM_PROT_WRITE)) {
		/* this page may be written but a neighbour may not: this access by hand */
		km_stats.split++;
		return km_xlate(va, write) ? 2 : 0;
	}
	/* replace only a mirror of ours: a program's addresses (and the system
	 * space) can be where macOS put the host's own memory, which stays */
	mach_vm_address_t at = g;
	vm_prot_t cur, max;
	int ours = set_has(g) || in_reserve(g);
	kern_return_t kr = mach_vm_remap(mach_task_self(), &at, G16, 0, VM_FLAGS_FIXED | (ours ? VM_FLAGS_OVERWRITE : 0), mach_task_self(),
					 (mach_vm_address_t)km_va(base >> 12), FALSE, &cur, &max, VM_INHERIT_NONE);
	if (kr == KERN_SUCCESS) kr = mach_vm_protect(mach_task_self(), g, G16, FALSE, prot);
	if (kr != KERN_SUCCESS && !ours) {	/* the host's memory is there: this access by hand */
		WHY( "mirroring 0x%llx: %s (the host's memory is there)", (unsigned long long)g, mach_error_string(kr));
		km_stats.taken++;
		return km_xlate(va, write) ? 2 : 0;
	}
	if (kr != KERN_SUCCESS) { WHY( "mirroring 0x%llx: %s", (unsigned long long)g, mach_error_string(kr)); return 0; }
	set_add(g, base);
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
static void unmirror_all(void)
{
	if (!nset) return;
	for (int h = 0; h < NSET; h++)
		if (set[h] > 1) { if (set[h] >= KM_KSEG0_BASE) km_drop_kernel++; else km_drop_user++; drop(set[h]); km_stats.unmirrored++; }
	memset(set, 0, sizeof set);
	nset = 0;
}

/*
 * A new root for one half (TTBR0: below KM_KSEG0_BASE, TTBR1: from it up).
 * Each process has its own roots, and most of what they map is shared: the
 * same top-level entry means the same tables under it, so the mirrors there
 * stay. Only mirrors under a top-level entry that differs are dropped (the
 * process's own memory, session space). Measured before: a Notepad run
 * dropped and rebuilt about 840,000 kernel mirrors on switches.
 */
static void switch_root(int upper, uint64_t old, uint64_t value)
{
	uint64_t ro = (old & KM_FRAME_MASK) >> 12, rn = (value & KM_FRAME_MASK) >> 12;
	uint8_t differs[512];
	int lo = upper ? (int)(KM_KSEG0_BASE >> 39) : 0, hi = upper ? 512 : (int)(KM_KSEG0_BASE >> 39), any = 0;
	if (!nset) return;
	for (int i = lo; i < hi; i++) {
		differs[i] = !is_ram(ro) || !is_ram(rn) || table(ro)[i] != table(rn)[i];
		any |= differs[i];
	}
	if (!any) return;
	for (int h = 0; h < NSET; h++) {
		uint64_t g = set[h];
		if (g <= 1) continue;
		int i = (int)((g >> 39) & 511);
		if (i < lo || i >= hi || !differs[i]) continue;
		if (upper) km_drop_kernel++; else km_drop_user++;
		drop(g);
		km_stats.unmirrored++;
		set[h] = 1;
		nset--;
	}
}

void km_msr(uint32_t enc, uint64_t old, uint64_t value)
{
	if ((enc == KSYS_ENC(3, 0, 2, 0, 0) || enc == KSYS_ENC(3, 0, 2, 0, 1)) && old != value) {
		km_stats.switches++;
		if (enc == KSYS_ENC(3, 0, 2, 0, 0)) km_sw0++; else km_sw1++;
		static int all = -1;
		if (all < 0) all = getenv("LIBEROXS_DROP_ALL") != NULL;	/* (the old way, to compare) */
		if (all) { unmirror_all(); return; }
		switch_root(enc == KSYS_ENC(3, 0, 2, 0, 1), old, value);
	}
}

void km_tlbi(uint32_t insn, uint64_t xt)
{
	uint32_t crm = (insn >> 8) & 15, op2 = (insn >> 5) & 7;
	km_stats.tlbi++;
	if ((crm & 1) && (op2 & 1)) {	/* by address: VAE1, VAAE1, VALE1, VAALE1 and their IS/OS forms */
		uint64_t va = (xt & 0xFFFFFFFFFFFULL) << 12;
		if (!in_fixed(va)) unmirror(va & ~(G16 - 1));
		return;
	}
	if (!nset) return;
	for (int h = 0; h < NSET; h++)	/* everything */
		if (set[h] > 1) { munmap((void *)set[h], G16); set[h] = 1; km_stats.unmirrored++; }
	memset(set, 0, sizeof set);
	nset = 0;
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
