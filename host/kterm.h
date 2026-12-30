// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: several Mac terminals for one running Windows (kterm.c) */
#ifndef KTERM_H
#define KTERM_H
#include <stddef.h>
#include <stdint.h>

int kterm_call(uint64_t *x);	/* brk #0x5ec8 with x0 >= 32, from lxcon; as kcon_call */
void kterm_serve(const char *disk);	/* let other terminals join the Windows of this disk */
int kterm_place(const char *disk, char *path, size_t room);	/* the socket they join at */
int kterm_others(void);		/* how many have joined */
/* the disk is in use: be a terminal of that Windows. The exit code; -1: nothing there to join */
#define ENDING 75	/* exit codes for a program's app (LIBEROXS_DOCK, lxview.m): this Windows is about to end: try again */
#define JOINED 76	/* the Windows that runs starts the program */
int kterm_join(const char *disk);
extern int kterm_claim;	/* else the disk is free: locked with this descriptor until kstart.c takes it over */

#endif
