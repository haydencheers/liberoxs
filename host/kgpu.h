// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: the Mac's GPU for Windows programs (see kgpu.c).
#pragma once
#include <stdint.h>
/* the window's place in the machine: above any RAM, below the VM's 64 GiB */
#define KGPU_PAGE 0xC00000ULL
/* its size in bytes, or 0: no GPU for programs. ram_end: where RAM ends, in pages */
uint64_t kgpu_init(uint64_t ram_end);
int64_t kgpu_call(const uint64_t *x);	/* brk #0x5ed0 from the kernel (overlay lxgpu.c); x0: the operation */
void kgpu_report(void);
int kgpu_find(const char **renderer, const char **driver);	/* where they are; 0: not there, or not wanted. Asked before the sandbox, then known */
