// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: the Windows screen (kscreen.c) */
#ifndef KSCREEN_H
#define KSCREEN_H
#include <stdint.h>

void kscreen_init(void *pixels, uint32_t width, uint32_t height);
void kscreen_size(uint32_t *width, uint32_t *height, uint32_t *dpi);	/* the screen of this run: LIBEROXS_SCREEN, LIBEROXS_SHARP and LIBEROXS_SCALE, else what fits the Mac's */
void kscreen_save(void);
int kscreen_input(uint64_t buffer, uint32_t room);	/* brk #0x5eca: events into the kernel buffer; -1 with no window */	/* to LIBEROXS_SCREENSHOT, else build/screen.bmp; nothing without a screen */

#endif
