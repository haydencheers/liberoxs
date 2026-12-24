// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: the Windows screen (kscreen.c) */
#ifndef KSCREEN_H
#define KSCREEN_H
#include <stddef.h>
#include <stdint.h>

void kscreen_init(void *pixels, uint32_t width, uint32_t height, size_t bytes);	/* bytes: of the memory, for larger sizes later */
size_t kscreen_bytes(void);	/* for the largest screen of this run (after kscreen_size) */
void kscreen_size(uint32_t *width, uint32_t *height, uint32_t *dpi);	/* the screen of this run: LIBEROXS_SCREEN, LIBEROXS_SHARP and LIBEROXS_SCALE, else what fits the Mac's */
void kscreen_save(void);	/* to LIBEROXS_SCREENSHOT, else build/screen.bmp; nothing without a screen */
int64_t kscreen_call(uint64_t op, uint64_t a, uint64_t b);	/* brk #0x5eca from the kernel: its operations are in kscreen.c */
void kscreen_wake_console(int terminal);	/* an lxcon has something to do: \\LiberoxsConsole<n> */
void kscreen_events(void);	/* the input driver's line, also with no window: the clock, and a clean end */
int kscreen_want(uint32_t w, uint32_t h);	/* lxagent: the next size of the screen; 0: too large */
void kscreen_quit(const char *why, int code);	/* write Windows' disk, then end with this exit code (from any thread; returns) */
int64_t kscreen_pixels(uint64_t va);
int64_t kscreen_left(uint64_t va, uint32_t count);
void kscreen_wake_agent(void);	/* there is a message for lxagent (kagent.c) */
void kscreen_from_agent(uint32_t type, const void *data, size_t bytes);	/* lxagent gave this message: to the window's program */

#endif
