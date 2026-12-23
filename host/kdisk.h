// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: Windows' hard disk, a file of the Mac.
#pragma once
#include <stdint.h>
/* ram_first, ram_pages: the physical pages requests may name */
void kdisk_start(int fd, uint64_t bytes, uint64_t ram_first, uint64_t ram_pages);
int64_t kdisk_call(uint64_t op, uint64_t a, uint64_t b, uint64_t c);	/* brk #0x5ecf from the driver (overlay lxdisk.c) */
void kdisk_report(void);
