// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: the Windows screen (kscreen.c) */
#ifndef KSCREEN_H
#define KSCREEN_H
#include <stdint.h>

void kscreen_init(void *pixels, uint32_t width, uint32_t height);
void kscreen_save(void);	/* to LIBEROXS_SCREENSHOT, else build/screen.bmp; nothing without a screen */

#endif
