// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: do one arm64 load or store on the kernel's behalf (see kemul.c).
#pragma once
#include <stdint.h>

/* the host address of the kernel's address va, or NULL if the access is not allowed */
typedef uint8_t *(*kemul_xlate_fn)(uint64_t va, int write);
/* perform the instruction at the context's pc; 1 if done (pc moved on), 0 if not */
int kemul_access(void *uc, kemul_xlate_fn xlate);
extern struct kemul_stats { long done, unknown; } kemul_stats;
