/*
 * s1pt: build and edit arm64 stage-1 translation tables in guest RAM.
 *
 * Reusable on purpose (decision 0002 proposes shadow stage-1 tables built
 * from UML's map/unmap calls): the module knows nothing about VMs, processes
 * or the shim. The caller supplies a way to turn a guest physical address
 * into a host pointer and to allocate/free zeroed table pages.
 *
 * Granule: 4 KiB (see README for why). VA size is a parameter: 48 bits gives
 * 4 levels starting at level 0, 39 bits gives 3 levels starting at level 1.
 * Only 4 KiB leaf pages are created (no blocks).
 *
 * Concurrency and TLB: the module only writes descriptors. Removing or
 * changing a valid leaf needs TLB invalidation, which the caller must arrange
 * (in linoxs, through the shim) before the guest can rely on the change.
 * s1pt_unmap reports how many valid entries it removed so the caller knows.
 * Replacing a valid entry is refused (no silent break-before-make).
 */
#ifndef S1PT_H
#define S1PT_H
#include <stdint.h>

#define S1_PAGE 4096ULL

/* Descriptor bits (VMSAv8-64, 4 KiB granule, stage 1). */
#define S1_VALID	(1ULL << 0)
#define S1_TABLE	(1ULL << 1)	/* table at levels 0-2, page at level 3 */
#define S1_ATTR(i)	((uint64_t)(i) << 2)	/* MAIR_EL1 index */
#define S1_AP_EL1_RW	(0ULL << 6)
#define S1_AP_RW	(1ULL << 6)	/* EL1 and EL0 read/write */
#define S1_AP_EL1_RO	(2ULL << 6)
#define S1_AP_RO	(3ULL << 6)	/* EL1 and EL0 read-only */
#define S1_SH_INNER	(3ULL << 8)
#define S1_AF		(1ULL << 10)
#define S1_NG		(1ULL << 11)	/* not global: tagged with ASID */
#define S1_PXN		(1ULL << 53)
#define S1_UXN		(1ULL << 54)
#define S1_ADDR_MASK	0x0000fffffffff000ULL

/* MAIR indices the host programs (see main.c). */
#define S1_MAIR_NORMAL	0
#define S1_MAIR_DEVICE	1

/* Common leaf attribute sets. */
#define S1_NORMAL	(S1_ATTR(S1_MAIR_NORMAL) | S1_SH_INNER | S1_AF)
#define S1_USER_RX	(S1_NORMAL | S1_NG | S1_AP_RO | S1_PXN)
#define S1_USER_RO	(S1_NORMAL | S1_NG | S1_AP_RO | S1_PXN | S1_UXN)
#define S1_USER_RW	(S1_NORMAL | S1_NG | S1_AP_RW | S1_PXN | S1_UXN)
#define S1_USER_RWX	(S1_NORMAL | S1_NG | S1_AP_RW | S1_PXN)
#define S1_KERN_RX	(S1_NORMAL | S1_AP_EL1_RO | S1_UXN)
#define S1_KERN_RW	(S1_NORMAL | S1_AP_EL1_RW | S1_UXN | S1_PXN)

typedef struct s1pt_mem {
	void *ctx;
	void *(*ptr)(void *ctx, uint64_t pa);	/* host pointer for a guest PA */
	uint64_t (*alloc)(void *ctx);		/* zeroed 4 KiB page, PA; 0 = none */
	void (*free)(void *ctx, uint64_t pa);
} s1pt_mem;

typedef struct s1pt {
	const s1pt_mem *mem;
	uint64_t root;		/* PA of the top-level table */
	unsigned va_bits;	/* 25..48 */
	unsigned levels;	/* number of levels walked */
	unsigned tables;	/* table pages in use, root included */
} s1pt;

int s1pt_init(s1pt *pt, const s1pt_mem *mem, unsigned va_bits);
/* Free every table page (not the pages they map). */
void s1pt_destroy(s1pt *pt);
/*
 * Map [va, va+len) to [pa, pa+len) with leaf attributes attrs (S1_* above,
 * without S1_VALID/S1_TABLE). va, pa, len must be 4 KiB aligned. Only the low
 * va_bits of va index the tables, so TTBR1 (high) addresses work unchanged.
 * Returns 0, -ENOMEM, -EEXIST (an entry is already valid) or -EINVAL.
 * On error, pages mapped before the failure stay mapped.
 */
int s1pt_map(s1pt *pt, uint64_t va, uint64_t pa, uint64_t len, uint64_t attrs);
/*
 * Clear leaves in [va, va+len). For each valid leaf removed, call cb (may be
 * NULL) with its VA and old descriptor, e.g. to free the page and queue a TLB
 * invalidation. Returns the number of valid leaves removed. Tables emptied by
 * this are kept (cheap to reuse; s1pt_destroy frees them).
 */
uint64_t s1pt_unmap(s1pt *pt, uint64_t va, uint64_t len,
		    void (*cb)(void *arg, uint64_t va, uint64_t desc), void *arg);
/* Leaf descriptor for va, or 0 if not mapped. */
uint64_t s1pt_lookup(const s1pt *pt, uint64_t va);
#endif
