// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: messages between the Mac and Windows' own helper program, lxagent (kagent.c) */
#ifndef KAGENT_H
#define KAGENT_H
#include <stdint.h>
#include <stddef.h>

/* the kinds of message; the same in lxagent.c (overlay) and lxview.m */
enum {
	AGENT_TEXT = 1,		/* both ways: the clipboard's text, UTF-16, no 0 at the end; lines end in LF */
	AGENT_PICTURE = 2,	/* both ways: the clipboard's picture, a BMP file */
	AGENT_SCREEN = 3,	/* to Windows: the screen's new size: two 32-bit numbers, pixels */
	AGENT_OPEN = 4,		/* to Windows: open this: a path or an address, UTF-16 */
	AGENT_LINK = 5,		/* to the Mac: open this web address, UTF-8 */
	AGENT_HELLO = 6,	/* to the Mac: lxagent has started */
	AGENT_LAYOUT = 7,	/* to Windows: the keyboard's layout, a Windows layout number (KLID), 32 bits */
	AGENT_DROP = 8,		/* to Windows: files dropped where the pointer is: their paths, UTF-16, each with a 0 */
	AGENT_FILES = 9,	/* both ways: files copied, for the clipboard: as above, each side's own paths (to lxview: UTF-8);
				 * from Windows with none: there are some, large, not copied out yet */
	AGENT_SHUTDOWN = 10,	/* to Windows: shut down, as from the Start menu */
	AGENT_TERMINAL = 11,	/* to Windows: start lxcon for this terminal, a 32-bit number (kterm.c) */
	AGENT_RUN = 12,		/* to Windows: a program to start on the desktop: its command line, UTF-16 */
	AGENT_WANT = 13,	/* to Windows: the user turns to the Mac: files of the clipboard are needed now */
	AGENT_WINDOWS = 14,	/* to Windows: tell of each window from now on (a 32-bit 1); to the Mac: all of them, the top one first: struct agent_window */
	AGENT_FRONT = 15,	/* to Windows: the user turned to a program on the Mac: its windows' numbers, 32 bits each, the top one first */
	AGENT_PROGRAM = 16,	/* to the Mac, before its first window: struct agent_program */
	AGENT_CLOSE = 17,	/* to Windows: close all windows of this program (a 32-bit number), as if each one's X were clicked */
	AGENT_SMALL = 18,	/* to Windows: the user minimised this window on the Mac: its number, 32 bits */
	AGENT_SCREENS = 19,	/* to Windows: the Mac's screens: struct agent_screens; back: they are Windows' monitors now */
	AGENT_MENU = 20,	/* to the Mac: a program of the Start menu: struct agent_menu; all of them soon after the start and after each change */
	AGENT_STARTED = 21,	/* to the Mac: for the program at the start and for each AGENT_RUN: 0 or Windows' error, 32 bits, then the command */
	/* between kstart and lxview only */
	VIEW_POINTER = 20,	/* the pointer: five 32-bit numbers (visible, width, height, the point's x, y), then its pixels, B G R A */
	VIEW_PATHS = 21,	/* from lxview: files: a byte (AGENT_OPEN, AGENT_DROP or AGENT_FILES), then Mac paths, UTF-8, each with a 0 */
	/* between lxview and the Mac app of each program (LIBEROXS_WINDOWS=1) */
	VIEW_LOOK = 22,		/* from the app: look at the Mac's clipboard */
	VIEW_ACTIVE,		/* from the app: it is in front on the Mac (a 32-bit 1), or no longer (0) */
	VIEW_MADE,		/* from the app: Windows' number of a window, the Mac's number of it */
	VIEW_FRONT,		/* from the app: the user turned to this window */
	VIEW_YIELD,		/* to the app: let the app of this process id come to the front, and answer the same */
	VIEW_RAISE,		/* to the app: come to the front */
	VIEW_PLACE,		/* to the app: where Windows' desktop is: struct agent_place */
	VIEW_SCRIPT,		/* to the app: a command of LIBEROXS_VIEW_SCRIPT */
	/* a spike, Mac title bars (LIBEROXS_MAC_TITLES=1): */
	AGENT_PLACE_WINDOW = 40,	/* to Windows: the user moved, sized or zoomed a window on the Mac: struct agent_move */
	AGENT_CLOSE_WINDOW = 41,	/* to Windows: close this window (a 32-bit number) */
};
struct agent_window {
	uint32_t number;	/* its HWND */
	int32_t x, y, w, h;	/* pixels of Windows' screen */
	uint32_t is;		/* 1: in front, 2: a menu, a tip or the like: never takes the keyboard, 4: minimised, 8: can be sized;
				 * bits 8-15: the height of Windows' title bar with its border, 0: none of its own; 16-23: its border */
	uint32_t program;	/* struct agent_program's number */
	uint16_t title[64];	/* UTF-16, ends with a 0 */
};
/* each window's own pixels, in the memory shared with lxview: PICTURES of these after the first 256 bytes of its first page */
#define PICTURES 64
#define PICTURES_AT 256
#define PICTURE_SHAPES 2047
struct agent_picture {
	uint32_t number;	/* whose they are; 0: nobody's */
	uint32_t changes;
	uint32_t w, h;
	uint32_t flags;		/* DWM_WIN's LayerFlags: PICTURE_... */
	uint32_t alpha, key;
	uint32_t shapes;	/* shown only inside so many rectangles: left, top, right, bottom, 32 bits each, before the pixels */
};
#define PICTURE_KEY	0x00000001u	/* pixels of the colour key are not there */
#define PICTURE_ALPHA	0x00000002u	/* all of it is see-through: alpha of 255 */
#define PICTURE_PIXELS	0x10000000u	/* each pixel has its own alpha, multiplied in */
#define PICTURE_SHAPED	0x00800000u
struct agent_move { uint32_t number, zoom; int32_t x, y, w, h; };	/* zoom 1: maximise or restore instead */
struct agent_screens {	/* sdk/include/libernt/lxscreens.h */
	uint32_t count;
	struct { uint32_t id; int32_t left, top, right, bottom; } screen[16];	/* Windows' pixels; the first is the main one, at 0,0 */
};
struct agent_place { double left, top; int32_t x, y, w, h; };	/* of 0,0 on the Mac, in points; all of the desktop, in pixels */
struct agent_program {
	uint32_t number;	/* from 0 */
	uint16_t name[64];	/* what it calls itself, UTF-16, ends with a 0 */
	uint32_t side;		/* its icon: side x side pixels, B G R A, rows top to bottom; 0: none */
	uint8_t icon[];		/* then, to the end of the message: its file in Windows, UTF-16 (not from an lxagent of before 25 December 2026) */
};
struct agent_menu {
	uint32_t index, count;	/* from 0; count only with the last one */
	uint16_t name[64], folder[64], command[260 + 512];	/* UTF-16, each ends with a 0 */
	uint32_t side;		/* its icon, as in struct agent_program */
	uint8_t icon[];
};
#define AGENT_MOST (256u << 20)	/* bytes in a message */

/* a message for Windows; one of the same kind that Windows has not taken yet is replaced,
 * but for AGENT_OPEN and AGENT_DROP, which all arrive; the clipboard's kinds count as one */
int kagent_end(void);
int kagent_run(const uint16_t *command, size_t bytes, uint32_t *error);
void kagent_started(const void *data, size_t bytes);	/* AGENT_STARTED */
void kagent_why(uint32_t error, const uint16_t *command, char *text, size_t room);	/* why it did not start, for people */
void kagent_send(uint32_t type, const void *data, size_t bytes);
/* operations 16 and up of brk #0x5ec8, from lxagent: x is the program's x0-x30 */
int kagent_call(uint64_t *x);
int kagent_here(void);	/* lxagent has started */
#endif
