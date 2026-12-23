// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: a Mac folder as a Windows drive (kshare.c) */
#ifndef KSHARE_H
#define KSHARE_H
#include <stddef.h>
#include <stdint.h>

int kshare_init(void);		/* 1: a folder is shared, 0: none, -1: the folder is unusable */
void kshare_call(uint64_t req);	/* brk #0x5ec9 from the kernel: x1 = the request */

/* a path in Windows for a file or folder of the Mac that the user gives it (a drop, a paste, Open With):
 * UTF-16 into w (room characters), with no 0; its length, 0 if it cannot be */
size_t kshare_path(const char *mac, uint16_t *w, size_t room);

#endif
