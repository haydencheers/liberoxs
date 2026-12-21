#include "s1pt.h"
#include <errno.h>
#include <stddef.h>

#define ENTRIES 512

static inline uint64_t *table(const s1pt *pt, uint64_t pa)
{
	return pt->mem->ptr(pt->mem->ctx, pa);
}

/* Index into the table at walk step `step` (0 = root). */
static inline unsigned idx(const s1pt *pt, unsigned step, uint64_t va)
{
	unsigned shift = 12 + 9 * (pt->levels - 1 - step);
	return (unsigned)(va >> shift) & (ENTRIES - 1);
}

static inline void store(uint64_t *slot, uint64_t v)
{
	/* single-copy atomic, so a walker on another vCPU never sees a torn entry */
	__atomic_store_n(slot, v, __ATOMIC_RELEASE);
}

int s1pt_init(s1pt *pt, const s1pt_mem *mem, unsigned va_bits)
{
	if (va_bits < 25 || va_bits > 48)
		return -EINVAL;
	pt->mem = mem;
	pt->va_bits = va_bits;
	pt->levels = (va_bits - 12 + 8) / 9;
	pt->root = mem->alloc(mem->ctx);
	pt->tables = pt->root ? 1 : 0;
	return pt->root ? 0 : -ENOMEM;
}

static void free_level(s1pt *pt, uint64_t pa, unsigned step)
{
	uint64_t *t = table(pt, pa);
	if (step + 1 < pt->levels)
		for (unsigned i = 0; i < ENTRIES; i++)
			if ((t[i] & 3) == 3)
				free_level(pt, t[i] & S1_ADDR_MASK, step + 1);
	pt->mem->free(pt->mem->ctx, pa);
	pt->tables--;
}

void s1pt_destroy(s1pt *pt)
{
	if (pt->root)
		free_level(pt, pt->root, 0);
	pt->root = 0;
}

/* Walk to the leaf table for va, creating tables if `create`. */
static uint64_t *leaf_slot(s1pt *pt, uint64_t va, int create)
{
	uint64_t pa = pt->root;
	for (unsigned step = 0; step + 1 < pt->levels; step++) {
		uint64_t *slot = &table(pt, pa)[idx(pt, step, va)];
		uint64_t d = *slot;
		if (!(d & S1_VALID)) {
			if (!create)
				return NULL;
			uint64_t n = pt->mem->alloc(pt->mem->ctx);
			if (!n)
				return NULL;
			pt->tables++;
			d = n | S1_TABLE | S1_VALID;
			store(slot, d);
		}
		pa = d & S1_ADDR_MASK;
	}
	return &table(pt, pa)[idx(pt, pt->levels - 1, va)];
}

int s1pt_map(s1pt *pt, uint64_t va, uint64_t pa, uint64_t len, uint64_t attrs)
{
	if ((va | pa | len) & (S1_PAGE - 1) || (pa & ~S1_ADDR_MASK) ||
	    (attrs & (S1_VALID | S1_TABLE | S1_ADDR_MASK)))
		return -EINVAL;
	for (uint64_t off = 0; off < len; off += S1_PAGE) {
		uint64_t *slot = leaf_slot(pt, va + off, 1);
		if (!slot)
			return -ENOMEM;
		if (*slot & S1_VALID)
			return -EEXIST;
		store(slot, (pa + off) | attrs | S1_TABLE | S1_VALID);
	}
	return 0;
}

uint64_t s1pt_unmap(s1pt *pt, uint64_t va, uint64_t len,
		    void (*cb)(void *arg, uint64_t va, uint64_t desc), void *arg)
{
	uint64_t n = 0;
	for (uint64_t off = 0; off < len; off += S1_PAGE) {
		uint64_t *slot = leaf_slot(pt, va + off, 0);
		if (!slot) {
			/* skip the rest of this leaf table's span */
			uint64_t next = ((va + off) | (S1_PAGE * ENTRIES - 1)) + 1;
			off = next - va - S1_PAGE;
			continue;
		}
		uint64_t d = *slot;
		if (!(d & S1_VALID))
			continue;
		store(slot, 0);
		n++;
		if (cb)
			cb(arg, va + off, d);
	}
	return n;
}

uint64_t s1pt_lookup(const s1pt *pt, uint64_t va)
{
	uint64_t *slot = leaf_slot((s1pt *)pt, va, 0);
	return slot && (*slot & S1_VALID) ? *slot : 0;
}
