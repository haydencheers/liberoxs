// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: the kernel's memory, seen from the macOS process.
//
// RAM is one block mapped twice: at KSEG0 (the kernel's direct map) and at the
// physical map. The host builds the arm64 page tables a boot loader would
// (4 KiB pages, NVS's PTE format) inside RAM and points the virtual TTBR0/1 at
// them. Other kernel addresses are mirrored on demand: when the kernel touches
// an address macOS has nothing at, kmem walks the kernel's own tables and maps
// the RAM behind it, 16 KiB at a time; a TLBI from the kernel removes mirrors.
#pragma once
#include <stdint.h>

#define KM_KSEG0_BASE	0x400000000000ULL	/* KSEG0_BASE under LIBEROXS */
#define KM_PHYS_MAP	0x7C0000000000ULL	/* MI_ARM64_PHYS_MAP_BASE */
#define KM_SELF_MAP_L0	237			/* PXE_SELFMAP's slot */

/* memory types for the boot descriptors; keep in step with liberoxs.c */
enum { KM_FREE, KM_CODE, KM_DATA, KM_NLS, KM_REGISTRY, KM_HAL, KM_DRIVER, KM_DISK, KM_SCREEN };

/* page-table entry bits (ntos/mm/arch/arm64/pte.c) */
#define KM_VALID	(1ULL << 0)
#define KM_PAGE		(1ULL << 1)
#define KM_NORMAL	(4ULL << 2)
#define KM_READONLY	(1ULL << 7)
#define KM_SH_INNER	(3ULL << 8)
#define KM_AF		(1ULL << 10)
#define KM_NG		(1ULL << 11)
#define KM_PXN		(1ULL << 53)
#define KM_UXN		(1ULL << 54)
#define KM_SW_WRITE	(1ULL << 55)
#define KM_COW		(1ULL << 56)
#define KM_TABLE	0x00E0000000000F03ULL	/* A64_TABLE_ATTRIBUTES */
#define KM_FRAME_MASK	0x0000FFFFFFFFF000ULL

#define KM_KERNEL_RW	(KM_VALID | KM_PAGE | KM_NORMAL | KM_SH_INNER | KM_AF | KM_PXN | KM_UXN | KM_SW_WRITE)
#define KM_KERNEL_RX	(KM_VALID | KM_PAGE | KM_NORMAL | KM_SH_INNER | KM_AF | KM_UXN | KM_READONLY)
#define KM_KERNEL_RO	(KM_VALID | KM_PAGE | KM_NORMAL | KM_SH_INNER | KM_AF | KM_PXN | KM_UXN | KM_READONLY)

typedef struct { uint32_t type; uint32_t reserved; uint64_t base_page, page_count; } km_run;

/* map RAM (first_page, pages) at KSEG0 and the physical map */
void *km_init(uint64_t first_page, uint64_t pages);
/* take pages from the start of free RAM (aligned to 16 KiB); returns the physical page */
/* the shared memory fd as `pages` pages of the machine from `page` on, beside RAM (kgpu.c); NULL if it does not work */
void *km_window(uint64_t page, uint64_t pages, int fd);
uint64_t km_take(uint64_t pages, uint64_t align_pages, uint32_t type);
static inline void *km_va(uint64_t page) { return (void *)(KM_KSEG0_BASE + (page << 12)); }
/* build the boot tables: KSEG0 over all RAM, the physical map in 2 MiB blocks,
 * the self-map, and the root's frame in TTBR0_EL1/TTBR1_EL1 */
void km_build_tables(void);
/* change the leaf entries of KSEG0 pages (after km_build_tables) */
void km_set_kseg0(uint64_t page, uint64_t pages, uint64_t attrs);
/* map one 4 KiB page in the boot tables */
void km_map(uint64_t va, uint64_t page, uint64_t attrs);
/* the descriptors: what the host took, then the rest as free */
#define KM_RUNS 64	/* as LIBEROXS_BOOT has room for */
int km_runs(km_run *out, int max);
/* a fault at va: 1 if kmem mirrored it and the access can be retried, 2 if the
 * group cannot be mirrored and the access must be done through km_xlate, 0 if
 * the kernel's tables do not allow it */
int km_fault(uint64_t va, int write, int exec);
/* the host address of the kernel's address va (through KSEG0), or NULL */
uint8_t *km_xlate(uint64_t va, int write);
/* the same for an access done by hand at an instruction that will come again (kfast.c) */
uint8_t *km_xlate_fast(uint64_t va, int write);
/* from now on the code in lo..hi of RAM runs from a private copy of it, like all other code */
void km_private_code(uint64_t lo, uint64_t hi);
/* is pc in private code? */
int km_is_code(uint64_t pc);
/* keep the free parts of lo..hi (program addresses) for the kernel's mirrors,
 * no access until then; returns the number of free ranges taken */
int km_reserve_programs(uint64_t lo, uint64_t hi);
int km_reserve_piece(uint64_t lo, uint64_t hi);
/* RAM pages page.. become the file fd from offset, shared: what the kernel
 * writes there goes to the file (a disk that keeps its changes); 1 if done */
int km_back_with_file(uint64_t page, uint64_t pages, int fd, uint64_t offset);
/* copy n bytes between the kernel's address va and buf through its tables; 0 if not allowed */
int km_rw(uint64_t va, void *buf, uint64_t n, int write);
/* copy between two kernel addresses, upwards, or downwards (back: both are one past the end);
 * from 0: fill with the byte in every byte of `fill`. Returns how much was done: it stops at a
 * page that is not there or may not be written */
uint64_t km_copy(uint64_t to, uint64_t from, uint64_t n, int back);
uint64_t km_fill(uint64_t to, uint64_t fill, uint64_t n);
extern uint64_t km_stopped_va;	/* where the last of these stopped, and whether it was to be written */
extern int km_stopped_write;
/* what km_fault found for va: 0 no valid entry, 1 valid */
int km_present(uint64_t va);
/* the raw last-level entry for va (~0 if a table above it is missing), for reports */
uint64_t km_entry(uint64_t va);
void km_dump_walk(uint64_t va);
/* an exclusive store at va failed as its load was not done by hand: the next load is to be (kemul_lost_va) */
void km_unshare(uint64_t va);
int km_check(const char **what, uint64_t *where);
extern long km_fast_checked, km_fast_behind;	/* entries of kfast.c's table it found right */
/* the kernel wrote a system register (TTBR0/1: another address space) */
void km_msr(uint32_t enc, uint64_t old, uint64_t value);
/* the kernel ran a TLBI */
void km_tlbi(uint32_t insn, uint64_t xt);
extern int km_batch;	/* the kernel's DSBs call kuser_flush (kpatch.c) */
void km_ic(void);	/* ... or an IC, with several processors */
/* AT S1E1R/W: the PAR_EL1 value */
uint64_t km_at(uint32_t insn, uint64_t va);
/* why km_fault said no, for the report */
extern char km_why[200];
extern struct km_stats { long mirrored, unmirrored, dirtied, tlbi, split, flips, switches, copies, taken, split_scattered, split_missing, user_direct, bulk, bulk_bytes, flushes, rechecked, crowded; } km_stats;
extern int km_explain;
extern int km_last_kind;
extern volatile uint64_t *km_roots;	/* two for each processor */
extern volatile uint64_t *km_empty_root;	/* the kernel's KiArm64EmptyUserRootPhysical */
extern struct km_changed {	/* what the kernel changed, by its own TLBI and IC instructions: */
	uint32_t code, vm_code;	/* since km_flush last looked; since the VM's I-cache was emptied */
	uint32_t vm_tlb;	/* since the VM's TLB was emptied (kuser.c) */
} __attribute__((aligned(8))) km_changed;
#define KM_FILTER_BITS 20
extern uint16_t km_filter[1 << KM_FILTER_BITS];	/* how many mirrors have this in bits 14-33 of the address, xor bits 34 and up */
void km_region_report(void);
