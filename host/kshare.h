// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: a Mac folder as a Windows drive (kshare.c) */
#ifndef KSHARE_H
#define KSHARE_H
#include <stddef.h>
#include <stdint.h>

int kshare_read_only(void);	/* LIBEROXS_FILES=read: the Mac's files are Windows' to read only */
int kshare_init(void);		/* 1: a folder is shared, 0: none, -1: the folder is unusable */
void kshare_call(uint64_t req);	/* brk #0x5ec9 from the kernel: x1 = the request */

/* a path in Windows for a file or folder of the Mac that the user gives it (a drop, a paste, Open With):
 * UTF-16 into w (room characters), with no 0; its length, 0 if it cannot be */
size_t kshare_path(const char *mac, uint16_t *w, size_t room);

const char *kshare_folder(int i);	/* 0 to 2: the folders of the Mac it always works in, for the sandbox; NULL: not that one */

/* the other way, for files copied in Windows (called where kshare_call is: one processor at a time) */
int kshare_letter(void);	/* the drive with the Mac's files; 0: there is none, or no window */
size_t kshare_out(uint16_t *w, size_t room);	/* a new empty folder of the Mac for them: as kshare_path */
int kshare_mac(const uint16_t *w, size_t n, char *mac, size_t room);	/* a path on that drive: where it is on the Mac; 0: nowhere */

#endif
