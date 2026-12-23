// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: do one arm64 load or store on the kernel's behalf (see kemul.c).
#pragma once
#include <stdint.h>
#include "kcpu.h"

/* the host address of the kernel's address va, or NULL if the access is not allowed */
typedef uint8_t *(*kemul_xlate_fn)(uint64_t va, int write);
/* perform the instruction at the context's pc; 1 if done (pc moved on), 0 if not */
int kemul_access(void *uc, kemul_xlate_fn xlate);
extern struct kemul_stats { long done, unknown; } kemul_stats;

/* where the last access kemul_access could not do failed: its first address in the page that is not there */
#define kemul_fault_va (kemul_owns[kcpu_me()->no].fault_va)
/* not 0: the instruction, where the word at pc is a branch of ours (kfast.c) */
#define kemul_insn (kemul_owns[kcpu_me()->no].insn)
/* not 0: an exclusive store there had no exclusive load done here before it */
#define kemul_lost_va (kemul_owns[kcpu_me()->no].lost_va)
extern struct kemul_own {
	uint64_t fault_va, lost_va;
	uint32_t insn;
	kemul_xlate_fn xlate_;
	struct kemul_held { uint64_t va; unsigned size; uint64_t v[2]; } held;
} kemul_owns[];
