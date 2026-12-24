// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: the Windows screen.
 *
 * With LIBEROXS_GUI the host puts a framebuffer in the kernel's RAM and
 * describes it as the firmware's (kstart.c); LiberNT's Basic Display driver
 * draws Windows into it: 32-bit pixels, blue, green, red, unused, rows top
 * to bottom. About 60 times a second the host copies the rows that changed into
 * memory shared with lxview (lxview.m), which shows it in a Mac window; closing the window
 * ends the run. The size follows the window's: lxview says what it is now, lxagent in Windows
 * asks for that mode, and the display driver, for which the memory is large enough from the
 * start, sets it (kscreen_call). LIBEROXS_GUI=headless: no window. At the end of a run the
 * host also saves it as a picture.
 */
#include "kirq.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <dispatch/dispatch.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include "kagent.h"
#include "kmem.h"
#include "kuser.h"
#include <sys/time.h>
#include "kscreen.h"
#include "kshare.h"

static const uint8_t *screen;
static uint32_t screen_w, screen_h;

static size_t screen_bytes;	/* of that memory: for the largest size */
static uint32_t most_w, most_h;	/* the largest screen of this run */
static uint32_t picture_w, picture_h;	/* and the largest window with pixels of its own: over all the screens */
static uint32_t want_w, want_h;	/* what lxagent asks the driver for */
static pthread_mutex_t size_lock = PTHREAD_MUTEX_INITIALIZER;

#define HEADER 4096
static uint8_t *shared;		/* 32 bits each: a count of the changes, the width, the height; at HEADER the pixels */
static int sock = -1;
static uint32_t density = 1;	/* pixels of Windows for each point of the Mac, across */
static int full;		/* LIBEROXS_SCREEN=full: the window starts in full screen */
static int apart;		/* LIBEROXS_WINDOWS=1: no window for the screen, but one of the Mac's for each of Windows' */

/* ---- each window's own pixels (LIBEROXS_WINDOWS=1), from lxagent ----
 * After the screen in the shared memory: a place for each of PICTURES windows, large enough for the largest, its rows always
 * picture_row apart. Only what is used of it takes memory. */
static size_t picture_row, picture_bytes, pictures_at;
static volatile int pictures_come;
static struct agent_picture *picture(int i) { return (struct agent_picture *)(void *)(shared + PICTURES_AT) + i; }
#define PICTURE_HEAD 32768	/* the shape's rectangles */
_Static_assert(PICTURES_AT + PICTURES * sizeof(struct agent_picture) <= HEADER && PICTURE_SHAPES * 16 <= PICTURE_HEAD, "");

struct pixels { uint32_t number, w, h, stride, flags, alpha, key, shapes; int32_t left, top, right, bottom; uint64_t at, shape; uint32_t last, zero; };

/* 1: done, 0: pages are not there, -1: no place for it */
int64_t kscreen_pixels(uint64_t va)
{
	struct pixels p;
	int free = -1, i;
	if (!shared || !picture_bytes) return -1;
	if (!km_rw(va, &p, sizeof p, 0)) return 0;
	if (!p.number || !p.w || !p.h || p.w > 32768 || p.h > 32768) return -1;
	for (i = 0; i < PICTURES && picture(i)->number != p.number; i++) if (!picture(i)->number && free < 0) free = i;
	if (i == PICTURES && (i = free) < 0) return -1;
	struct agent_picture *to = picture(i);
	uint8_t *place = shared + pictures_at + (size_t)i * picture_bytes;
	uint32_t most_wide = (uint32_t)(picture_row / 4), most_high = (uint32_t)((picture_bytes - PICTURE_HEAD) / picture_row);
	if (p.right > (int32_t)most_wide) p.right = (int32_t)most_wide;
	if (p.bottom > (int32_t)most_high) p.bottom = (int32_t)most_high;
	if (p.left < 0 || p.top < 0) return -1;
	for (int32_t y = p.top; y < p.bottom && p.left < p.right; y++)
		if (!km_rw(p.at + (uint64_t)y * p.stride + (uint64_t)p.left * 4, place + PICTURE_HEAD + (size_t)y * picture_row + (size_t)p.left * 4, (uint64_t)(p.right - p.left) * 4, 0)) return 0;
	if (!p.last) return 1;
	if (p.shapes > PICTURE_SHAPES) p.flags &= ~PICTURE_SHAPED;
	if ((p.flags & PICTURE_SHAPED) && p.shapes && !km_rw(p.shape, place, p.shapes * 16, 0)) return 0;
	to->w = p.w < most_wide ? p.w : most_wide;
	to->h = p.h < most_high ? p.h : most_high;
	to->flags = p.flags;
	to->alpha = p.alpha;
	to->key = p.key;
	to->shapes = p.shapes;
	__atomic_fetch_add(&to->changes, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&to->number, p.number, __ATOMIC_RELEASE);
	__atomic_fetch_add((uint32_t *)(void *)shared, 1, __ATOMIC_RELEASE);
	pictures_come = 1;
	return 1;
}

int64_t kscreen_left(uint64_t va, uint32_t count)
{
	uint32_t there[256];
	if (!shared || !picture_bytes || count > 256) return -1;
	if (count && !km_rw(va, there, count * 4, 0)) return 0;
	for (int i = 0; i < PICTURES; i++) {
		uint32_t n = picture(i)->number, k = 0;
		while (k < count && there[k] != n) k++;
		if (n && k == count) __atomic_store_n(&picture(i)->number, 0, __ATOMIC_RELEASE);
	}
	return 1;
}

static void place_pictures(void)
{
	if (!apart) return;
	picture_row = ((size_t)picture_w + 128) * 4;
	picture_bytes = (PICTURE_HEAD + picture_row * (picture_h + 128) + 65535) & ~(size_t)65535;
	pictures_at = (HEADER + screen_bytes + 65535) & ~(size_t)65535;
}

static void *copier(void *arg)
{
	(void)arg;
	uint32_t *head = (uint32_t *)(void *)shared;
	for (;;) {
		if (pictures_come) return NULL;	/* nothing draws on the screen any more */
		pthread_mutex_lock(&size_lock);
		size_t row = (size_t)screen_w * 4;
		int changed = head[1] != screen_w || head[2] != screen_h;
		head[1] = screen_w;
		head[2] = screen_h;
		uint8_t *to = shared + HEADER;
		for (size_t at = 0; at < row * screen_h; at += row)
			if (memcmp(to + at, screen + at, row)) { memcpy(to + at, screen + at, row); changed = 1; }
		pthread_mutex_unlock(&size_lock);
		if (changed) __atomic_fetch_add(head, 1, __ATOMIC_RELEASE);
		usleep(16000);
	}
	return NULL;
}

/* the window's keyboard and mouse: LXINPUT_EVENT records (lxinput.c), queued for the kernel */
typedef struct { uint16_t kind, flags, code, buttons; int32_t x, y; int16_t wheel; uint16_t reserved; } input_event;
_Static_assert(sizeof(input_event) == 20, "LXINPUT_EVENT");
#define QUEUE 1024
static input_event queue[QUEUE];
static unsigned head, count;
static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;

static void queue_event(input_event e);
extern void kstart_again(void);	/* kstart.c: Windows is to start anew after this process */
static long clock_ahead;	/* seconds, for a test of the clock */
static int typing;
static volatile int asked;	/* the kernel has asked for events: its driver is there */

/* The end. The window was closed, or Ctrl-C: Windows writes its settings and files to
 * the disk first (lxinput.c, LxiClose) and then calls kscreen_stop(1). If it does not
 * within 5 s, it ends all the same. */
static int end_code;
static void close_down(const char *why)
{
	static int once;
	if (__atomic_exchange_n(&once, 1, __ATOMIC_SEQ_CST)) return;	/* Ctrl-C ends the viewer too: both come here */
	fprintf(stderr, "kstart: %s\n", why);
	if (asked) {
		queue_event((input_event){ .kind = 3 });
		sleep(5);
		fprintf(stderr, "kstart: Windows did not finish writing to its disk; the last changes may be lost\n");
	}
	exit(end_code);
}

void kscreen_quit(const char *why, int code)
{
	end_code = code;
	dispatch_async(dispatch_get_global_queue(0, 0), ^{ close_down(why); });
}

/* the kernel: 1 = all is on the disk, 2 = Windows has shut down, 3 = it wants to restart */
static void stop(uint32_t how)
{
	fprintf(stderr, "kstart: %s\n", how == 1 ? "Windows' disk is up to date" : how == 2 ? "Windows has shut down" : "Windows restarts");
	if (how == 3) kstart_again();
	exit(how == 1 ? end_code : 0);
}

static int take_events(uint64_t buffer, uint32_t room)
{
	if (!buffer && room) stop(room);
	asked = 1;
	if (!buffer) return sock < 0 && !typing ? -1 : 0;	/* is there a window? */
	int n = 0;
	pthread_mutex_lock(&queue_lock);
	while (count && (uint32_t)n < room) {
		if (!km_rw(buffer + (uint64_t)n * sizeof(input_event), &queue[head], sizeof(input_event), 1)) break;
		head = (head + 1) % QUEUE;
		count--;
		n++;
	}
	pthread_mutex_unlock(&queue_lock);
	return n;
}

static void to_view(uint32_t type, const void *data, size_t bytes);

/* SOFTGPU's pointer, as platform_root.c passes it */
struct pointer { uint32_t visible, width, height, hot_x, hot_y, generation, stride, zero; uint64_t pixels; };

static int64_t set_pointer(uint64_t at)
{
	static uint32_t was_visible = 2, was_generation;
	struct pointer p;
	if (!km_rw(at, &p, sizeof p, 0) || p.width > 256 || p.height > 256) return 0;
	if (p.visible == was_visible && p.generation == was_generation) return 1;	/* only moved: the Mac's own pointer did */
	size_t bytes = 20 + (size_t)p.width * p.height * 4;
	uint8_t *m = malloc(bytes);
	if (!m) return 0;
	memcpy(m, &p, 20);
	for (uint32_t y = 0; y < p.height; y++)
		if (!km_rw(p.pixels + (uint64_t)y * p.stride, m + 20 + (size_t)y * p.width * 4, p.width * 4, 0)) { free(m); return 0; }
	to_view(VIEW_POINTER, m, bytes);
	if (getenv("LIBEROXS_POINTER")) {	/* a test: the last one that is seen, as VIEW_POINTER has it */
		FILE *f = p.visible ? fopen(getenv("LIBEROXS_POINTER"), "wb") : NULL;
		if (f) { fwrite(m, 1, bytes, f); fclose(f); }
		fprintf(stderr, "pointer: seen %u, %ux%u\n", p.visible, p.width, p.height);
	}
	free(m);
	was_visible = p.visible;
	was_generation = p.generation;
	return 1;
}

/* brk #0x5eca from the kernel, one processor at a time:
 *   x0 = 0  the input driver: up to x2 events into x1; x0 = how many. x1 = 0: x2 = 0 asks if there is
 *           a window (-1: none), else how Windows ended (stop)
 *   x0 = 1  the display driver: the screen is x1 by x2 pixels from now on
 *   x0 = 2  the size it should offer next to its fixed ones: the width in the high 32 bits
 *   x0 = 3  the largest size its memory is for
 *   x0 = 4  the pointer, a struct at x1; x1 = 0: does the window draw it?
 *   x0 = 5  the time now, UTC, as Windows counts it */
int64_t kscreen_call(uint64_t op, uint64_t a, uint64_t b)
{
	switch (op) {
	case 0: return take_events(a, (uint32_t)b);
	case 1:
		if (!a || !b || a * b * 4 > screen_bytes) return 0;
		pthread_mutex_lock(&size_lock);
		screen_w = (uint32_t)a;
		screen_h = (uint32_t)b;
		pthread_mutex_unlock(&size_lock);
		fprintf(stderr, "screen: now %ux%u\n", screen_w, screen_h);
		return 1;
	case 2: return (int64_t)((uint64_t)want_w << 32 | want_h);
	case 3: return (int64_t)((uint64_t)most_w << 32 | most_h);
	case 4: return a ? set_pointer(a) : sock >= 0;
	case 5: {
		struct timespec t;
		clock_gettime(CLOCK_REALTIME, &t);
		return (int64_t)(((uint64_t)t.tv_sec + 11644473600ULL + (uint64_t)clock_ahead) * 10000000ULL + (uint64_t)t.tv_nsec / 100);
	}
	}
	return -1;
}

int kscreen_want(uint32_t w, uint32_t h)
{
	if (w < 320 || h < 200 || w > most_w || h > most_h) return 0;
	want_w = w;
	want_h = h;
	return 1;
}

static int input_waiting(void) { return __atomic_load_n(&count, __ATOMIC_RELAXED) != 0; }

static void queue_event(input_event e)
{
	pthread_mutex_lock(&queue_lock);
	if (count == QUEUE) { head = (head + 1) % QUEUE; count--; }
	queue[(head + count++) % QUEUE] = e;
	pthread_mutex_unlock(&queue_lock);
	kirq_raise(KIRQ_INPUT_LINE);
}

/* ---- messages for lxagent, Windows' helper (kagent.c), and from it ----
 * On the socket to lxview, both ways: a record of kind 4, code = the message's kind, x = its bytes, then those. */
void kscreen_wake_console(int terminal) { queue_event((input_event){ .kind = 6, .code = (uint16_t)terminal }); }
void kscreen_wake_agent(void) { queue_event((input_event){ .kind = 4 }); }

static int send_all(const void *p, size_t n)
{
	const char *at = p;
	while (n) {
		ssize_t w = write(sock, at, n);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) return 0;
		at += w;
		n -= (size_t)w;
	}
	return 1;
}

/* what an lxagent that starts later still needs: the Mac's clipboard, the window's size, the keyboard's layout */
static struct { uint32_t type; uint8_t *data; size_t bytes; } later[5];
static pthread_mutex_t later_lock = PTHREAD_MUTEX_INITIALIZER;

static int all_x, all_y, all_w, all_h;	/* for LIBEROXS_SCRIPT: Windows' desktop over all its screens */
static void to_windows(uint32_t type, const void *data, size_t bytes)
{
	int slot = type == AGENT_SCREEN ? 1 : type == AGENT_LAYOUT ? 2 : type == AGENT_WINDOWS ? 3 : type == AGENT_SCREENS ? 4 : type == AGENT_TEXT || type == AGENT_PICTURE || type == AGENT_FILES ? 0 : -1;
	pthread_mutex_lock(&later_lock);
	if (slot > 0 || (slot == 0 && !kagent_here())) {
		free(later[slot].data);
		later[slot].type = type;
		later[slot].bytes = bytes;
		if ((later[slot].data = malloc(bytes + 1))) memcpy(later[slot].data, data, bytes);
	}
	if (kagent_here()) kagent_send(type, data, bytes);
	pthread_mutex_unlock(&later_lock);
}

static void ask_size(uint32_t w, uint32_t h)
{
	if (w > most_w) w = most_w;
	if (h > most_h) h = most_h;
	uint32_t size[2] = { w & ~7u, h };
	to_windows(AGENT_SCREEN, size, sizeof size);
}

/* files of the Mac, for Windows: kshare.c gives each a path there */
static void paths_to_windows(uint32_t type, const char *p, size_t bytes)
{
	size_t room = 8192, have = 0;
	uint16_t *w = malloc(room * 2);
	for (const char *end = p + bytes; w && p < end; p += strlen(p) + 1) {
		if (have + 2048 > room) { uint16_t *more = realloc(w, (room *= 2) * 2); if (!more) break; w = more; }
		size_t n = kshare_path(p, w + have, 2047);
		if (!n) continue;
		w[have + n] = 0;
		if (type == AGENT_OPEN) to_windows(type, w + have, n * 2);
		else have += n + 1;
	}
	if (w && have) to_windows(type, w, have * 2);
	free(w);
}

/* on a processor of Windows: never wait for the window here */
static void to_view(uint32_t type, const void *data, size_t bytes)
{
	static dispatch_queue_t q;
	if (!q) q = dispatch_queue_create("lxview", DISPATCH_QUEUE_SERIAL);
	uint8_t *copy = sock < 0 ? NULL : malloc(bytes + 1);
	if (!copy) return;
	memcpy(copy, data, bytes);
	dispatch_async(q, ^{
		input_event e = { .kind = 4, .code = (uint16_t)type, .x = (int32_t)bytes };
		if (send_all(&e, sizeof e)) send_all(copy, bytes);
		free(copy);
	});
}

/* the programs of this Windows, for the app that lists them while it is off too (app/Manager.swift): DISK.programs, a struct agent_menu
 * for each, with an icon of 128 x 128 or none */
static void keep_menu(const struct agent_menu *m, size_t bytes)
{
	static FILE *f;
	static uint32_t next;
	static char path[1100], new[1110];
	const char *disk = getenv("LIBEROXS_DISK"), *kept = getenv("LIBEROXS_DISK_KEEP");
	if (!disk || !kept || !atoi(kept) || bytes < sizeof *m || (m->side && (m->side != 256 || bytes < sizeof *m + 256 * 256 * 4))) return;
	if (!m->index) {
		if (f) fclose(f);
		snprintf(path, sizeof path, "%s.programs", disk);
		snprintf(new, sizeof new, "%s.new", path);
		f = fopen(new, "wb");
		next = 0;
	}
	if (!f || m->index != next++) return;
	struct agent_menu h = *m;
	static uint8_t icon[128 * 128 * 4];
	h.side = m->side / 2;
	fwrite(&h, 1, sizeof h, f);
	for (uint32_t y = 0; y < h.side; y++)
		for (uint32_t x = 0; x < h.side * 4; x++) {
			const uint8_t *p = m->icon + y * 2 * 1024 + x / 4 * 8 + x % 4;
			icon[y * 512 + x] = (uint8_t)((p[0] + p[4] + p[1024] + p[1028] + 2) / 4);
		}
	if (h.side) fwrite(icon, 1, sizeof icon, f);
	if (!m->count) return;
	int bad = ferror(f);
	if (fclose(f) || bad || rename(new, path)) unlink(new);
	else fprintf(stderr, "lxagent: %u programs in the Start menu\n", m->count);
	f = NULL;
}

void kscreen_from_agent(uint32_t type, const void *data, size_t bytes)
{
	if (type == AGENT_STARTED) { kagent_started(data, bytes); return; }
	if (type == AGENT_MENU) { keep_menu(data, bytes); return; }
	if (type == AGENT_HELLO) {
		fprintf(stderr, "lxagent: started\n");
		pthread_mutex_lock(&later_lock);
		for (int i = 0; i < 5; i++) {
			if (later[i].data) kagent_send(later[i].type, later[i].data, later[i].bytes);
			if (!i) { free(later[i].data); later[i].data = NULL; }
		}
		pthread_mutex_unlock(&later_lock);
	}
	char *files = NULL;
	if (type == AGENT_FILES) {	/* where they are on the Mac */
		const uint16_t *w = data;
		size_t n = bytes / 2, have = 0;
		char p[4096];
		for (size_t i = 0, len; i < n && w[i]; i += len + 1) {
			for (len = 0; i + len < n && w[i + len]; len++) ;
			if (!kshare_mac(w + i, len, p, sizeof p)) continue;
			char *more = realloc(files, have + strlen(p) + 1);
			if (!more) break;
			files = more;
			strcpy(files + have, p);
			have += strlen(p) + 1;
		}
		if (bytes && !have) { free(files); return; }
		data = files;
		bytes = have;
	}
	if (sock >= 0) { to_view(type, bytes ? data : "", bytes); free(files); return; }
	/* no window: what a test looks for */
	if (type == AGENT_SCREENS && bytes == sizeof(struct agent_screens) && getenv("LIBEROXS_SCRIPT")) {
		const struct agent_screens *s = data;
		int l = 0, t = 0, r = 0, b = 0;
		for (uint32_t i = 0; i < s->count && i < 16; i++) {
			if (s->screen[i].left < l) l = s->screen[i].left;
			if (s->screen[i].top < t) t = s->screen[i].top;
			if (s->screen[i].right > r) r = s->screen[i].right;
			if (s->screen[i].bottom > b) b = s->screen[i].bottom;
		}
		all_x = l; all_y = t; all_w = r - l; all_h = b - t;
		fprintf(stderr, "screens: Windows has %u, %d,%d %dx%d\n", s->count, l, t, r - l, b - t);
	}
	if (type == AGENT_WINDOWS) {
		const struct agent_window *w = data;
		fprintf(stderr, "windows: %zu\n", bytes / sizeof *w);
		for (size_t i = 0; i < bytes / sizeof *w; i++) {
			fprintf(stderr, "windows:   %x at %d,%d %dx%d is %u of %u \"", w[i].number, w[i].x, w[i].y, w[i].w, w[i].h, w[i].is, w[i].program);
			for (int k = 0; k < 64 && w[i].title[k]; k++) fputc(w[i].title[k] < 127 ? w[i].title[k] : '?', stderr);
			fprintf(stderr, "\"\n");
		}
		return;
	}
	if (type == AGENT_PROGRAM) {
		const struct agent_program *p = data;
		fprintf(stderr, "program: %u, icon %u, \"", p->number, p->side);
		for (int k = 0; k < 64 && p->name[k]; k++) fputc(p->name[k] < 127 ? p->name[k] : '?', stderr);
		fprintf(stderr, "\"\n");
		return;
	}
	if (type == AGENT_TEXT) {
		fprintf(stderr, "clipboard: Windows has %zu characters:", bytes / 2);
		const uint16_t *w = data;
		for (size_t i = 0; i < bytes / 2 && i < 200; i++) fprintf(stderr, w[i] >= 32 && w[i] < 127 ? "%c" : "<%x>", w[i]);
		fprintf(stderr, "\n");
	} else if (type == AGENT_FILES) {
		fprintf(stderr, "clipboard: Windows has files%s\n", bytes ? ":" : ", not copied out yet");
		for (const char *p = files; p && p < files + bytes; p += strlen(p) + 1) fprintf(stderr, "clipboard: file %s\n", p);
		free(files);
	} else if (type == AGENT_LINK) fprintf(stderr, "lxagent: a link: %.*s\n", (int)bytes, (const char *)data);
	else if (type == AGENT_PICTURE) {
		FILE *f = fopen("build/clipboard.bmp", "wb");
		if (f) { fwrite(data, 1, bytes, f); fclose(f); }
		fprintf(stderr, "clipboard: Windows has a picture, %zu bytes, now build/clipboard.bmp\n", bytes);
	}
}

/* Windows' clock counts with the processor's counter, which stands still while the Mac sleeps, and is
 * not corrected as the Mac's is: when the two have drifted apart, the input driver sets it */
static void *clock_watch(void *arg)
{
	(void)arg;
	double was = 0;
	for (;; sleep(1)) {
		struct timespec wall, up;
		clock_gettime(CLOCK_REALTIME, &wall);
		clock_gettime(CLOCK_UPTIME_RAW, &up);
		double now = (double)(wall.tv_sec - up.tv_sec) + (wall.tv_nsec - up.tv_nsec) / 1e9 + clock_ahead;
		if (!was) was = now;
		if (asked && (now - was > 0.25 || was - now > 0.25)) {
			fprintf(stderr, "clock: Windows' is set %+.1f s\n", now - was);
			was = now;
			queue_event((input_event){ .kind = 5 });
		}
	}
	return NULL;
}

void kscreen_events(void)
{
	pthread_t t;
	kirq_level(KIRQ_INPUT_LINE, input_waiting);
	pthread_create(&t, NULL, clock_watch, NULL);
}

/* LIBEROXS_TYPE=text: typed into Windows LIBEROXS_TYPE_AFTER seconds (default 40)
 * after start, as key presses: a test of the input path without a person */
/* the set-1 scan code for a character on a US keyboard, and whether it takes shift; 0 for none */
static uint16_t key_for(char c, int *shift)
{
	static const char row1[] = "qwertyuiop", row2[] = "asdfghjkl", row3[] = "zxcvbnm";
	static const char plain[] = "-=[];',./\\`", shifted[] = "_+{}:\"<>?|~";
	static const uint8_t pcode[] = { 0x0C, 0x0D, 0x1A, 0x1B, 0x27, 0x28, 0x33, 0x34, 0x35, 0x2B, 0x29 };
	static const char shifted_digits[] = "!@#$%^&*(";
	const char *p;
	*shift = c >= 'A' && c <= 'Z';
	if (*shift) c += 32;
	if (!c) return 0;
	if ((p = strchr(row1, c))) return 0x10 + (p - row1);
	if ((p = strchr(row2, c))) return 0x1E + (p - row2);
	if ((p = strchr(row3, c))) return 0x2C + (p - row3);
	if (c >= '1' && c <= '9') return 0x02 + (c - '1');
	if (c == '0') return 0x0B;
	if (c == ')') { *shift = 1; return 0x0B; }
	if ((p = strchr(shifted_digits, c))) { *shift = 1; return 0x02 + (p - shifted_digits); }
	if (c == ' ') return 0x39;
	if (c == '\n') return 0x1C;
	if (c == '\t') return 0x0F;
	if ((p = strchr(plain, c))) return pcode[p - plain];
	if ((p = strchr(shifted, c))) { *shift = 1; return pcode[p - shifted]; }
	return 0;
}

static void type_text(const char *text)
{
	for (; *text; text++) {
		int shift;
		uint16_t code = key_for(*text, &shift);
		if (!code) continue;
		if (shift) queue_event((input_event){ .kind = 1, .code = 0x2A });
		queue_event((input_event){ .kind = 1, .code = code });
		queue_event((input_event){ .kind = 1, .code = code, .flags = 1 });
		if (shift) queue_event((input_event){ .kind = 1, .code = 0x2A, .flags = 1 });
		usleep(30000);
	}
}

static void *typist(void *arg)
{
	const char *text = arg, *after = getenv("LIBEROXS_TYPE_AFTER");
	sleep(after ? atoi(after) : 40);
	/* what the typing costs, apart from start-up */
	extern void kstart_reset_samples(void);
	kstart_reset_samples();
	struct km_stats k0 = km_stats;
	struct kuser_stats u0 = kuser_stats;
	struct timeval t0, t1;
	gettimeofday(&t0, NULL);
	size_t keys = strlen(text);
	size_t bytes = (size_t)screen_w * screen_h * 4;
	uint8_t *before = screen ? malloc(bytes) : NULL;
	double lat[256], settled[256];
	int nlat = 0, nset = 0;
	for (; *text; text++) {
		int shift;
		uint16_t code = key_for(*text, &shift);
		if (!code) continue;
		/* how long until the screen shows it: the first change after the key goes down */
		if (before) memcpy(before, screen, bytes);
		struct timeval k0, k1;
		gettimeofday(&k0, NULL);
		if (shift) queue_event((input_event){ .kind = 1, .code = 0x2A });
		queue_event((input_event){ .kind = 1, .code = code });
		queue_event((input_event){ .kind = 1, .code = code, .flags = 1 });
		if (shift) queue_event((input_event){ .kind = 1, .code = 0x2A, .flags = 1 });
		if (before) {
			double ms = 0;
			for (;;) {
				usleep(500);
				gettimeofday(&k1, NULL);
				ms = (k1.tv_sec - k0.tv_sec) * 1e3 + (k1.tv_usec - k0.tv_usec) / 1e3;
				if (memcmp(before, screen, bytes) || ms > 3000) break;
			}
			if (nlat < 256) lat[nlat++] = ms;
			/* then until it settles: the last change before 100 ms without one */
			double last = ms;
			memcpy(before, screen, bytes);
			for (;;) {
				usleep(1000);
				gettimeofday(&k1, NULL);
				double now = (k1.tv_sec - k0.tv_sec) * 1e3 + (k1.tv_usec - k0.tv_usec) / 1e3;
				if (memcmp(before, screen, bytes)) { memcpy(before, screen, bytes); last = now; }
				if (now - last > 100 || now > 3000) break;
			}
			if (nset < 256) settled[nset++] = last;
			if (getenv("LIBEROXS_KEYTIMES")) fprintf(stderr, "typing: %c %.0f %.0f\n", *text, ms, last);
		}
		usleep(30000);
	}
	sleep(3);	/* for the last keys to be drawn */
	if (nlat) {
		double sum = 0, worst = 0, sorted[256];
		for (int i = 0; i < nlat; i++) { sum += lat[i]; if (lat[i] > worst) worst = lat[i]; sorted[i] = lat[i]; }
		for (int i = 1; i < nlat; i++) for (int j = i; j > 0 && sorted[j - 1] > sorted[j]; j--) { double t = sorted[j]; sorted[j] = sorted[j - 1]; sorted[j - 1] = t; }
		fprintf(stderr, "typing: key to screen: median %.0f ms, average %.0f ms, worst %.0f ms (%d keys)\n",
			sorted[nlat / 2], sum / nlat, worst, nlat);
	}
	if (nset) {
		double sum = 0, worst = 0, sorted[256];
		for (int i = 0; i < nset; i++) { sum += settled[i]; if (settled[i] > worst) worst = settled[i]; sorted[i] = settled[i]; }
		for (int i = 1; i < nset; i++) for (int j = i; j > 0 && sorted[j - 1] > sorted[j]; j--) { double t = sorted[j]; sorted[j] = sorted[j - 1]; sorted[j - 1] = t; }
		fprintf(stderr, "typing: key to screen settled: median %.0f ms, average %.0f ms, worst %.0f ms\n",
			sorted[nset / 2], sum / nset, worst);
	}
	free(before);
	gettimeofday(&t1, NULL);
	fprintf(stderr, "typing: %zu keys in %.1f s: %ld accesses one by one (%ld scattered, %ld missing), %ld mirrored, %ld removed, "
		"%ld address-space switches, %ld entries to the VM, %ld system calls, %ld interrupts\n", keys,
		(t1.tv_sec - t0.tv_sec) + (t1.tv_usec - t0.tv_usec) / 1e6, km_stats.split - k0.split,
		km_stats.split_scattered - k0.split_scattered, km_stats.split_missing - k0.split_missing,
		km_stats.mirrored - k0.mirrored, km_stats.unmirrored - k0.unmirrored, km_stats.switches - k0.switches,
		kuser_stats.entries - u0.entries, kuser_stats.svc - u0.svc, kuser_stats.irqs - u0.irqs);
	return NULL;
}

/* events from lxview; the window closed when its end of the socket is gone */
static void *watcher(void *arg)
{
	(void)arg;
	input_event e;
	size_t have = 0;
	ssize_t got;
	while ((got = read(sock, (char *)&e + have, sizeof e - have)) > 0) {
		if ((have += got) < sizeof e) continue;
		have = 0;
		if (e.kind == 4) {	/* a message for lxagent follows */
			size_t bytes = (uint32_t)e.x, in = 0;
			uint8_t *m = bytes <= AGENT_MOST ? malloc(bytes + 1) : NULL;
			while (m && in < bytes && (got = read(sock, m + in, bytes - in)) > 0) in += got;
			if (m && in == bytes) {
				m[bytes] = 0;
				if (e.code == VIEW_PATHS && bytes) paths_to_windows(m[0], (char *)m + 1, bytes - 1);
				else to_windows(e.code, m, bytes);
			}
			free(m);
			if (!m || in < bytes) break;
			continue;
		}
		if (e.kind == 5) { ask_size((uint32_t)e.x, (uint32_t)e.y); continue; }	/* the window's size, in pixels */
		if (e.kind == 3) {	/* its close button: Windows shuts down, if there is a desktop to do it */
			if (kagent_here() && !getenv("LIBEROXS_RUN")) to_windows(AGENT_SHUTDOWN, "", 0);
			else kscreen_quit("the window was closed", 0);
			continue;
		}
		queue_event(e);
	}
	close_down("the window was closed");
	return NULL;
}

extern char **environ;

/* the viewer lies beside this program */
static int viewer_path(char *viewer, size_t room)
{
	char self[1024];
	uint32_t n = sizeof self;
	if (_NSGetExecutablePath(self, &n)) { fprintf(stderr, "kstart: cannot find lxview\n"); return 0; }
	char *slash = strrchr(self, '/');
	if (slash) *slash = 0;
	/* in an app of its own, for the Dock's name and icon (tools/viewer.sh) */
	snprintf(viewer, room, "%s/liberoxs.app/Contents/MacOS/liberoxs", self);
	if (access(viewer, X_OK)) snprintf(viewer, room, "%s/lxview", self);
	return 1;
}

/* "lxview size" (or "size full"): the room on the Mac's screen, in points, , its pixels in a point, the largest screen's size and that of all of them together in points */
static int mac_room(uint32_t *w, uint32_t *h, uint32_t *d, uint32_t *mw, uint32_t *mh, uint32_t *aw, uint32_t *ah)
{
	char viewer[1100], line[96] = "";
	int p[2];
	pid_t pid;
	if (!viewer_path(viewer, sizeof viewer) || pipe(p)) return 0;
	char *argv[] = { viewer, "size", full ? "full" : apart ? "windows" : NULL, NULL };
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, p[1], 1);
	posix_spawn_file_actions_addclose(&fa, p[0]);
	posix_spawn_file_actions_addclose(&fa, p[1]);
	int bad = posix_spawn(&pid, viewer, &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	close(p[1]);
	size_t have = 0;
	ssize_t got;
	while (!bad && have < sizeof line - 1 && (got = read(p[0], line + have, sizeof line - 1 - have)) > 0) have += got;
	close(p[0]);
	if (!bad) waitpid(pid, NULL, 0);
	return sscanf(line, "%u %u %u %u %u %u %u", w, h, d, mw, mh, aw, ah) == 7;
}

static uint32_t number(const char *name, uint32_t least, uint32_t most, uint32_t usual)
{
	const char *s = getenv(name);
	uint32_t v;
	char end;
	if (!s || !*s) return usual;
	if (sscanf(s, "%u%c", &v, &end) == 1 && v >= least && v <= most) return v;
	fprintf(stderr, "liberoxs: %s is a number from %u to %u, not \"%s\"\n", name, least, most, s);
	exit(2);
}

/*
 * How large Windows' screen is.
 *   LIBEROXS_SCREEN=WIDTHxHEIGHT  in the Mac's points, or full; else the largest of the usual sizes with room for its window
 *   LIBEROXS_SHARP=N              Windows' pixels for each point, across; else the Mac's own (2 on a Retina screen), so
 *                                 that one of Windows' is one of the Mac's
 *   LIBEROXS_SCALE=PERCENT        how large Windows draws; else 100 for each of LIBEROXS_SHARP: things keep their size
 */
#define MOST_W 5120
#define MOST_H 2880
void kscreen_size(uint32_t *width, uint32_t *height, uint32_t *dpi)
{
	static const uint16_t usual[][2] = { { 1920, 1200 }, { 1920, 1080 }, { 1680, 1050 }, { 1600, 900 }, { 1440, 900 },
		{ 1360, 768 }, { 1280, 800 }, { 1280, 720 }, { 1024, 768 } };
	const char *s = getenv("LIBEROXS_SCREEN"), *g = getenv("LIBEROXS_GUI");
	uint32_t w = 1024, h = 768, rw = 0, rh = 0, d = 1, mw = 0, mh = 0, aw = 0, ah = 0;
	char end;
	apart = getenv("LIBEROXS_WINDOWS") && atoi(getenv("LIBEROXS_WINDOWS"));
	full = !apart && s && !strcmp(s, "full");
	int room = !(g && !strcmp(g, "headless")) && mac_room(&rw, &rh, &d, &mw, &mh, &aw, &ah);
	if (s && *s && !full) {
		if (sscanf(s, "%ux%u%c", &w, &h, &end) != 2 || w < 800 || h < 600 || w > MOST_W || h > MOST_H) {
			fprintf(stderr, "liberoxs: LIBEROXS_SCREEN is WIDTHxHEIGHT, from 800x600 to %dx%d, or full; not \"%s\"\n", MOST_W, MOST_H, s);
			exit(2);
		}
	} else if (room && (full || apart)) {
		if (rw >= 800 && rh >= 600) { w = rw; h = rh; }
	} else if (room) {
		for (unsigned i = 0; i < sizeof usual / sizeof *usual; i++)
			if (usual[i][0] <= rw && usual[i][1] <= rh) { w = usual[i][0]; h = usual[i][1]; break; }
	}
	density = number("LIBEROXS_SHARP", 1, 3, d);
	while (density > 1 && (w * density > MOST_W || h * density > MOST_H)) density--;
	*width = w * density & ~7u;	/* rows of whole 32 bytes */
	*height = h * density;
	/* the largest size it can become: the whole of the Mac's largest screen; for a test LIBEROXS_SCREEN_MOST=WxH */
	const char *most = getenv("LIBEROXS_SCREEN_MOST");
	if (most && sscanf(most, "%ux%u%c", &mw, &mh, &end) != 2) mw = mh = 0;
	most_w = mw * density > MOST_W ? MOST_W : mw * density & ~7u;
	most_h = mh * density > MOST_H ? MOST_H : mh * density;
	if (most_w < *width) most_w = *width;
	if (most_h < *height) most_h = *height;
	if (!room) { aw = 2 * most_w; ah = most_h; }	/* a test: "screens" */
	picture_w = aw * density > 20480 ? 20480 : aw * density < most_w ? most_w : aw * density;
	picture_h = ah * density > 11520 ? 11520 : ah * density < most_h ? most_h : ah * density;
	*dpi = number("LIBEROXS_SCALE", 100, 500, 100 * density) * 96 / 100;
	fprintf(stderr, "screen: %ux%u pixels, %u for each point of the Mac; Windows draws at %u%%\n", *width, *height, density, *dpi * 100 / 96);
}

size_t kscreen_bytes(void) { return (size_t)most_w * most_h * 4; }

static void start_window(void)
{
	place_pictures();
	size_t bytes = apart ? pictures_at + PICTURES * picture_bytes : screen_bytes + HEADER;
	char name[64], viewer[1100], a1[16], a2[24], a3[16], a4[16];
	snprintf(name, sizeof name, "/liberoxs-screen-%d", (int)getpid());
	int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
	if (fd < 0) { perror("kstart: screen memory"); return; }
	shm_unlink(name);	/* the two processes keep it through their descriptors */
	if (ftruncate(fd, bytes) || (shared = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED) {
		perror("kstart: screen memory");
		close(fd);
		shared = NULL;
		return;
	}
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { perror("kstart: socketpair"); return; }
	if (!viewer_path(viewer, sizeof viewer)) return;
	snprintf(a1, sizeof a1, "%d", fd);
	snprintf(a2, sizeof a2, "%zu", bytes);
	snprintf(a3, sizeof a3, "%d", sv[1]);
	snprintf(a4, sizeof a4, "%u", density);
	((uint32_t *)(void *)shared)[1] = screen_w;
	((uint32_t *)(void *)shared)[2] = screen_h;
	if (apart) {	/* where the windows' pixels are: lxview.m, picture_of */
		((uint32_t *)(void *)shared)[3] = (uint32_t)(pictures_at >> 16);
		((uint32_t *)(void *)shared)[4] = (uint32_t)picture_row;
		((uint32_t *)(void *)shared)[5] = (uint32_t)(picture_bytes >> 16);
		((uint32_t *)(void *)shared)[6] = PICTURE_HEAD;
	}
	fcntl(fd, F_SETFD, 0);	/* both kept across the launch (shm_open sets close-on-exec) */
	fcntl(sv[1], F_SETFD, 0);
	fcntl(sv[0], F_SETFD, FD_CLOEXEC);
	char *argv[] = { viewer, a1, a2, a3, a4, full ? "full" : apart ? "windows" : NULL, NULL };
	pid_t pid;
	if (posix_spawn(&pid, viewer, NULL, NULL, argv, environ)) { perror(viewer); return; }
	close(sv[1]);
	sock = sv[0];
	signal(SIGPIPE, SIG_IGN);
	pthread_t t;
	pthread_create(&t, NULL, copier, NULL);
	pthread_create(&t, NULL, watcher, NULL);
}

/*
 * LIBEROXS_SCRIPT: input for tests without a person, commands split by ';':
 *   wait SECONDS | until PATH (a Mac file is there) | move X Y | drag X Y X2 Y2 | click X Y | dclick X Y | rclick X Y | key CODE
 *   (a set-1 scan code, 0xE0xx extended) | ctrl LETTER | type TEXT | shot NAME (the screen
 *   into build/NAME.bmp) | clip TEXT, clipfile BMP, copy PATH (the Mac's clipboard) |
 *   drop PATH, open PATH (a Mac file) | size W H (the window's, in pixels) | layout KLID | ahead SECONDS (the clock) |
 *   screens L T R B [L T R B] (the Mac's, with LIBEROXS_WINDOWS=1) | leave (the user turns to another Mac app) | shutdown | close (as if the window were). X and Y in screen pixels from the top left.
 */
static void mouse_at(int x, int y, uint16_t buttons)
{
	if (all_w) {	/* as lxview.m, put_pixel */
		queue_event((input_event){ .kind = 2, .flags = 3, .buttons = buttons, .x = ((x - all_x) * 65536 + all_w - 1) / all_w, .y = ((y - all_y) * 65536 + all_h - 1) / all_h });
		return;
	}
	queue_event((input_event){ .kind = 2, .flags = 1, .buttons = buttons,
		.x = (int32_t)((double)x * 65535 / (screen_w - 1)), .y = (int32_t)((double)y * 65535 / (screen_h - 1)) });
}

static void type_text(const char *text);
static void save_to(const char *path);

static void *scripter(void *arg)
{
	char *copy = strdup(arg), *save = NULL;
	for (char *c = strtok_r(copy, ";", &save); c; c = strtok_r(NULL, ";", &save)) {
		while (*c == ' ') c++;
		int x = 0, y = 0, x2 = 0, y2 = 0;
		unsigned code = 0;
		char name[200];
		double secs;
		if (sscanf(c, "wait %lf", &secs) == 1) usleep((useconds_t)(secs * 1e6));
		else if (!strncmp(c, "until ", 6)) while (access(c + 6, F_OK)) usleep(50000);
		else if (!strcmp(c, "logon")) while (!kagent_here()) usleep(100000);	/* its user is on the desktop */
		else if (sscanf(c, "drag %d %d %d %d", &x, &y, &x2, &y2) == 4) {
			mouse_at(x, y, 0); usleep(50000); mouse_at(x, y, 0x0001); usleep(50000);
			for (int i = 1; i <= 20; i++) { mouse_at(x + (x2 - x) * i / 20, y + (y2 - y) * i / 20, 0); usleep(20000); }
			usleep(50000); mouse_at(x2, y2, 0x0002);
		}
		else if (sscanf(c, "size %d %d", &x, &y) == 2) ask_size((uint32_t)x, (uint32_t)y);	/* as if the window were resized */
		else if (!strncmp(c, "screens ", 8)) {
			struct agent_screens s = { 0 };
			int n = sscanf(c + 8, "%d %d %d %d %d %d %d %d", &s.screen[0].left, &s.screen[0].top, &s.screen[0].right, &s.screen[0].bottom,
				&s.screen[1].left, &s.screen[1].top, &s.screen[1].right, &s.screen[1].bottom);
			s.count = (uint32_t)n / 4;
			for (uint32_t i = 0; i < 16; i++) s.screen[i].id = i + 1;
			to_windows(AGENT_SCREENS, &s, sizeof s);
		}
		else if (sscanf(c, "move %d %d", &x, &y) == 2) mouse_at(x, y, 0);
		else if (sscanf(c, "click %d %d", &x, &y) == 2) {
			mouse_at(x, y, 0); usleep(50000); mouse_at(x, y, 0x0001); usleep(50000); mouse_at(x, y, 0x0002);
		} else if (sscanf(c, "dclick %d %d", &x, &y) == 2) {
			mouse_at(x, y, 0); usleep(50000);
			for (int i = 0; i < 2; i++) { mouse_at(x, y, 0x0001); usleep(40000); mouse_at(x, y, 0x0002); usleep(80000); }
		} else if (sscanf(c, "rclick %d %d", &x, &y) == 2) {
			mouse_at(x, y, 0); usleep(50000); mouse_at(x, y, 0x0004); usleep(50000); mouse_at(x, y, 0x0008);
		} else if (sscanf(c, "key %x", &code) == 1) {
			uint16_t f = (code >> 8) == 0xE0 ? 2 : 0;
			queue_event((input_event){ .kind = 1, .code = code & 0xFF, .flags = f });
			queue_event((input_event){ .kind = 1, .code = code & 0xFF, .flags = f | 1 });
		} else if (!strncmp(c, "ctrl ", 5) && c[5]) {	/* Ctrl and a key */
			int shift;
			uint16_t k = key_for(c[5], &shift);
			queue_event((input_event){ .kind = 1, .code = 0x1D }); usleep(20000);
			queue_event((input_event){ .kind = 1, .code = k }); usleep(20000);
			queue_event((input_event){ .kind = 1, .code = k, .flags = 1 }); usleep(20000);
			queue_event((input_event){ .kind = 1, .code = 0x1D, .flags = 1 });
		} else if (!strncmp(c, "type ", 5)) type_text(c + 5);
		else if (!strncmp(c, "clip ", 5)) {	/* as if TEXT were copied on the Mac; \\n: a new line */
			uint16_t w[512];
			size_t n = 0;
			for (char *p = c + 5; *p && n < 512; p++) {
				if (p[0] == '\\' && p[1] == 'n') { w[n++] = '\n'; p++; } else w[n++] = (uint8_t)*p;
			}
			to_windows(AGENT_TEXT, w, n * 2);
		} else if (!strncmp(c, "clipfile ", 9)) {	/* a BMP file, as if copied on the Mac */
			FILE *f = fopen(c + 9, "rb");
			if (f) {
				fseek(f, 0, SEEK_END);
				size_t n = (size_t)ftell(f);
				uint8_t *m = malloc(n + 1);
				rewind(f);
				if (m && fread(m, 1, n, f) == n) to_windows(AGENT_PICTURE, m, n);
				free(m);
				fclose(f);
			} else perror(c + 9);
		}
		else if (sscanf(c, "size %d %d", &x, &y) == 2) ask_size((uint32_t)x, (uint32_t)y);
		else if (sscanf(c, "layout %x", &code) == 1) { uint32_t k = code; to_windows(AGENT_LAYOUT, &k, 4); }
		else if (sscanf(c, "ahead %d", &x) == 1) clock_ahead = x;
		else if (!strncmp(c, "drop ", 5) || !strncmp(c, "open ", 5) || !strncmp(c, "copy ", 5))
			paths_to_windows(c[0] == 'd' ? AGENT_DROP : c[0] == 'o' ? AGENT_OPEN : AGENT_FILES, c + 5, strlen(c + 5) + 1);
		else if (!strncmp(c, "leave", 5)) to_windows(AGENT_WANT, "", 0);
		else if (!strncmp(c, "shutdown", 8)) to_windows(AGENT_SHUTDOWN, "", 0);
		else if (!strncmp(c, "close", 5)) close_down("the script closes the window");
		else if (sscanf(c, "shot %199s", name) == 1) {
			char path[260];
			snprintf(path, sizeof path, "build/%s.bmp", name);
			save_to(path);
		} else fprintf(stderr, "kscreen: script: what is \"%s\"?\n", c);
		usleep(100000);
	}
	free(copy);
	fprintf(stderr, "kscreen: script done\n");
	return NULL;
}

void kscreen_init(void *pixels, uint32_t width, uint32_t height, size_t bytes)
{
	screen_bytes = bytes;
	const char *g = getenv("LIBEROXS_GUI");
	screen = pixels;
	screen_w = width;
	screen_h = height;
	if (apart) { uint32_t on = 1; to_windows(AGENT_WINDOWS, &on, 4); }
	if (!(g && !strcmp(g, "headless"))) start_window();
	else if (apart) {	/* a test without a window */
		place_pictures();
		shared = mmap(NULL, pictures_at + PICTURES * picture_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (shared == MAP_FAILED) shared = NULL;
	}
	/* Ctrl-C, or kill: the same as closing the window (set after the viewer started: it ends at once) */
	static const int ends[] = { SIGINT, SIGTERM, SIGHUP };
	for (int i = 0; i < 3; i++) {
		signal(ends[i], SIG_IGN);	/* the source below still sees it */
		dispatch_source_t d = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, ends[i], 0, dispatch_get_global_queue(0, 0));
		dispatch_source_set_event_handler(d, ^{ close_down("stopped"); });
		dispatch_resume(d);
	}
	/* tools/liberoxs --stop: programs ask to save, as from the Start menu */
	signal(SIGUSR1, SIG_IGN);
	static dispatch_source_t bye;
	bye = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGUSR1, 0, dispatch_get_global_queue(0, 0));
	dispatch_source_set_event_handler(bye, ^{ if (kagent_here()) to_windows(AGENT_SHUTDOWN, "", 0); else close_down("stopped"); });
	dispatch_resume(bye);
	const char *sc = getenv("LIBEROXS_SCRIPT");
	if (sc && *sc) {
		pthread_t th;
		typing = 1;
		pthread_create(&th, NULL, scripter, (void *)sc);
	}
	const char *t = getenv("LIBEROXS_TYPE");
	if (t && *t) {
		pthread_t th;
		typing = 1;
		pthread_create(&th, NULL, typist, (void *)t);
	}
}

static void le32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

void kscreen_save(void)
{
	const char *path = getenv("LIBEROXS_SCREENSHOT");
	save_to(path ? path : "build/screen.bmp");
}

static void save_bmp(const char *path, const uint8_t *from, uint32_t w, uint32_t h, size_t row);

/* and with LIBEROXS_WINDOWS=1 each window's own pixels, in PATH.number.bmp */
static void save_to(const char *path)
{
	if (!screen) return;
	save_bmp(path, screen, screen_w, screen_h, (size_t)screen_w * 4);
	fprintf(stderr, "kstart: the screen is in %s\n", path);
	for (int i = 0; shared && picture_bytes && i < PICTURES; i++) {
		struct agent_picture *p = picture(i);
		char name[1200];
		if (!p->number) continue;
		snprintf(name, sizeof name, "%s.%x.bmp", path, p->number);
		save_bmp(name, shared + pictures_at + (size_t)i * picture_bytes + PICTURE_HEAD, p->w, p->h, picture_row);
		fprintf(stderr, "picture: %x is %ux%u, changed %u times, flags %x, alpha %u, %u shapes\n", p->number, p->w, p->h, p->changes, p->flags, p->alpha, p->shapes);
	}
}

static void save_bmp(const char *path, const uint8_t *from, uint32_t screen_w, uint32_t screen_h, size_t row)
{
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
	for (uint32_t y = 0; y < screen_h; y++) fwrite(from + y * row, 4, screen_w, f);
	fclose(f);
}
