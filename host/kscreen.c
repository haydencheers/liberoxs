// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: the Windows screen.
 *
 * With LIBEROXS_GUI the host puts a framebuffer in the kernel's RAM and
 * describes it as the firmware's (kstart.c); LiberNT's Basic Display driver
 * draws Windows into it: 32-bit pixels, blue, green, red, unused, rows top
 * to bottom. For now the host saves it as a picture when a run ends; a Mac
 * window comes next.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kscreen.h"

static const uint8_t *screen;
static uint32_t screen_w, screen_h;

void kscreen_init(void *pixels, uint32_t width, uint32_t height)
{
	screen = pixels;
	screen_w = width;
	screen_h = height;
}

static void le32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

void kscreen_save(void)
{
	if (!screen) return;
	const char *path = getenv("LIBEROXS_SCREENSHOT");
	if (!path) path = "build/screen.bmp";
	FILE *f = fopen(path, "wb");
	if (!f) { perror(path); return; }
	uint32_t bytes = screen_w * screen_h * 4;
	uint8_t h[54] = { 'B', 'M' };
	le32(h + 2, 54 + bytes);
	le32(h + 10, 54);
	le32(h + 14, 40);
	le32(h + 18, screen_w);
	le32(h + 22, (uint32_t)-(int32_t)screen_h);	/* negative: rows top to bottom */
	h[26] = 1;
	h[28] = 32;
	le32(h + 34, bytes);
	fwrite(h, 1, sizeof h, f);
	fwrite(screen, 1, bytes, f);
	fclose(f);
	fprintf(stderr, "kstart: the screen is in %s\n", path);
}
