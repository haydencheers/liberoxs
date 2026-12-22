// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: privileged instructions that need no trap (kpatch.c)
#pragma once
#include <stdint.h>

typedef struct { uint64_t daif, waiting, empty_root; } kpatch_vars;	/* addresses of the kernel's variables */
/* rewrite the code at [code, code + bytes); returns how many instructions no longer trap */
long kpatch_code(uint32_t *code, uint64_t bytes, const kpatch_vars *v);
void kpatch_done(void);	/* the stubs become code: before the kernel starts */
