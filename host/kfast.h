// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: loads and stores that look their page up themselves (kfast.c)
#pragma once
#include <stdint.h>
#define KFAST_ENTRIES 512
typedef struct { uint64_t tag, delta; } kfast_entry;	/* the page's address; what to add for the host's */

/* RAM the host took for code, already private and closed: the place for code near it */
void kfast_arena(uint64_t base, uint64_t size);
/* an access at pc had to be done by hand: the next ones there look the page up (after a few) */
void kfast_note(uint64_t pc, uint32_t insn);
/* va's page is at `host`: for reads, or for reads and writes */
void kfast_fill(uint64_t va, const uint8_t *host, int write);
/* the kernel's TLBI of one address, of everything; another address space (its two roots) */
unsigned kfast_forget(uint64_t va);
unsigned kfast_flush(void);	/* both: the processors that had something of it (kcpu_settle) */
void kfast_switch(uint64_t root0, uint64_t root1);
/* is pc in code of ours? */
int kfast_in(uint64_t pc);
/* a stopped processor (its _STRUCT_ARM_THREAD_STATE64) back at an instruction of the kernel's; 0: not possible there */
int kfast_undo(void *state, int sync);
int kfast_holds(uint64_t pc);
/* new contents for private code, in one go */
int kfast_place(uint64_t lo, const void *from, uint64_t n, int over);	/* over: what is there now goes; else nothing may be there */
/* a new copy of the 16 KiB of code at g, still at `words`: put the branches in again */
void kfast_apply(uint64_t g, void *words);
/* the kernel needs the 16 KiB at g, where stubs are: their branches go; 1 if the place is free now */
int kfast_evict(uint64_t g);
/* the word the kernel has at pc, if the one there now is our branch; else `now` */
uint32_t kfast_original(uint64_t pc, uint32_t now);
/* for finding bugs: a page in the table in use that `right` has refused at each of the last 20 looks, or 0
 * (the kernel changes many entries, then flushes them one by one: for a moment the table is behind) */
uint64_t kfast_check(int (*right)(uint64_t va, const uint8_t *host, int write), long *looked);
extern void (*kfast_filter)(uint64_t va, int more);	/* an entry for va came or went (km_filter) */
extern struct kfast_stats { long sites, refused, fills, forgotten, flushes, switches, fresh, evicted, copies; } kfast_stats;
extern int kfast_off, kfast_after;
#define KFAST_ROOMS 4
extern const volatile uint64_t (*kfast_rooms)[2];	/* the kernel's MiUmHostRoom: addresses for stubs near its drivers */
/* the kernel's memcpy, memmove and memset with the same table (kfast_asm.S) */
void kfast_start(void);	/* the table, before their first use */
extern uint32_t kfast_copy_forward[], kfast_copy_backward[], kfast_fill_bytes[], kfast_copy_end[], kfast_memmove[], kfast_memset[];
