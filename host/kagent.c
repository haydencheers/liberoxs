// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: messages between the Mac and lxagent, liberoxs' helper in Windows
 * (overlay/libernt/base/system/lxagent): the clipboard, the window's size, files to open.
 *
 * lxagent waits for an event that the input driver sets (lxinput.c, \LiberoxsHost) when the
 * host queues a record of kind 4, then takes the messages with `brk #0x5ec8`, as lxcon does (kcon.c):
 *
 *   x0 = 16  take: up to x2 bytes of the oldest message into x1.
 *            x0 = bytes copied, x1 = its kind (0: there is none), x2 = bytes of it still to take;
 *            x0 = -1: the buffer's pages are not there: touch them and call again
 *   x0 = 17  give: x2 bytes at x1, more of a message of kind x3; x4 = 1: this was the last of it.
 *            x0 = 1, or 0: as -1 above
 *   x0 = 20  a new Mac folder for files copied in Windows: its path there, UTF-16, into x1 (x2 bytes); x0 = its bytes,
 *            0: files do not go to the Mac, -1 as above. With x2 = 0: x0 = the letter of the drive with the Mac's files, or 0
 *   x0 = 19  the program of `--window` and all windows are gone; its exit code is x1
 *   x0 = 21  what changed of a window's own pixels (kscreen_pixels); 22: the windows there are, 32 bits each at x1, x2 of them
 *   x0 = 18  the screen will be x1 by x2 pixels next: the display driver offers that size (kscreen.c)
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kagent.h"
#include "kmem.h"
#include "kscreen.h"
#include "kshare.h"
#include "kterm.h"

struct message { struct message *next; uint32_t type; size_t bytes, taken; uint8_t data[]; };
static struct message *first;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int here;

int kagent_here(void) { return __atomic_load_n(&here, __ATOMIC_ACQUIRE); }

static int clipboard(uint32_t type) { return type == AGENT_TEXT || type == AGENT_PICTURE || type == AGENT_FILES; }

void kagent_send(uint32_t type, const void *data, size_t bytes)
{
	if (bytes > AGENT_MOST) return;
	struct message *m = malloc(sizeof *m + bytes);
	if (!m) return;
	*m = (struct message){ .type = type, .bytes = bytes };
	memcpy(m->data, data, bytes);
	pthread_mutex_lock(&lock);
	int all_kept = type == AGENT_OPEN || type == AGENT_DROP || type == AGENT_TERMINAL || type == AGENT_RUN || type == AGENT_CLOSE || type == AGENT_SMALL;
	struct message **at = &first;
	while (*at) {
		struct message *o = *at;
		int same = o->type == type || (clipboard(o->type) && clipboard(type));	/* one clipboard */
		if (same && !o->taken && !all_kept) { *at = o->next; free(o); continue; }
		at = &o->next;
	}
	*at = m;
	pthread_mutex_unlock(&lock);
	kscreen_wake_agent();
}

/* the end of `--app` and `--window`, and one more program for it: either comes first, never both */
static int ending;
static pthread_mutex_t end_lock = PTHREAD_MUTEX_INITIALIZER;
int kagent_end(void)	/* 0: not now, Windows is to start another program */
{
	int run = 0;
	pthread_mutex_lock(&end_lock);
	pthread_mutex_lock(&lock);
	for (struct message *m = first; m; m = m->next) run |= m->type == AGENT_RUN;
	pthread_mutex_unlock(&lock);
	if (!run) ending = 1;
	pthread_mutex_unlock(&end_lock);
	return !run;
}
int kagent_run(const void *command, size_t bytes)	/* 0: Windows is ending */
{
	pthread_mutex_lock(&end_lock);
	int good = !ending;
	if (good) kagent_send(AGENT_RUN, command, bytes);
	pthread_mutex_unlock(&end_lock);
	return good;
}

int kagent_call(uint64_t *x)
{
	static uint8_t *in;	/* the message being given (one lxagent, one processor at a time: kcpu_devices) */
	static size_t have;
	uint64_t op = x[0], va = x[1], n = x[2];
	switch (op) {
	case 16: {
		pthread_mutex_lock(&lock);
		struct message *m = first;
		if (!m) { x[0] = x[1] = x[2] = 0; pthread_mutex_unlock(&lock); return 1; }
		if (n > m->bytes - m->taken) n = m->bytes - m->taken;
		if (!km_rw(va, m->data + m->taken, n, 1)) x[0] = (uint64_t)-1;
		else {
			m->taken += n;
			x[0] = n;
			x[1] = m->type;
			x[2] = m->bytes - m->taken;
			if (!x[2]) { first = m->next; free(m); }
		}
		pthread_mutex_unlock(&lock);
		return 1;
	}
	case 17: {
		if (n > AGENT_MOST || have + n > AGENT_MOST) { free(in); in = NULL; have = 0; x[0] = 1; return 1; }	/* dropped */
		uint8_t *more = realloc(in, have + n + 1);
		if (!more) { x[0] = 1; return 1; }
		in = more;
		if (!km_rw(va, in + have, n, 0)) { x[0] = 0; return 1; }
		have += n;
		x[0] = 1;
		if (x[4]) {
			if (x[3] == AGENT_HELLO) __atomic_store_n(&here, 1, __ATOMIC_RELEASE);
			kscreen_from_agent((uint32_t)x[3], in, have);
			free(in);
			in = NULL;
			have = 0;
		}
		return 1;
	}
	case 20: {
		const char *off = getenv("LIBEROXS_CLIPBOARD");
		uint16_t w[200];
		if (off && !strcmp(off, "0")) { x[0] = 0; return 1; }
		if (!n) { x[0] = (uint64_t)kshare_letter(); return 1; }
		memset(w, 0, sizeof w);
		if (n < sizeof w || !km_rw(va, w, sizeof w, 1)) { x[0] = (uint64_t)-1; return 1; }	/* are its pages there? */
		size_t got = kshare_out(w, 200);
		if (got) km_rw(va, w, got * 2, 1);
		x[0] = got * 2;
		return 1;
	}
	case 19:
		if (kterm_others() || !kagent_end()) { x[0] = 1; return 1; }	/* not while terminals are there: ask again */
		kscreen_quit("the program ended", (int)x[1] & 0xFF);
		x[0] = 0;
		return 1;
	case 21:
	case 22:
		x[0] = (uint64_t)(op == 21 ? kscreen_pixels(va) : kscreen_left(va, (uint32_t)n));
		return 1;
	case 18:
		x[0] = (uint64_t)kscreen_want((uint32_t)x[1], (uint32_t)x[2]);
		return 1;
	}
	x[0] = (uint64_t)-1;
	return 1;
}
