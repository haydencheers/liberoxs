// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: a Mac folder as a Windows drive (kshare.c) */
#ifndef KSHARE_H
#define KSHARE_H
#include <stdint.h>

int kshare_init(void);		/* 1: a folder is shared, 0: none, -1: the folder is unusable */
void kshare_call(uint64_t req);	/* brk #0x5ec9 from the kernel: x1 = the request */

#endif
