// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: the Windows screen.
 *
 * With LIBEROXS_GUI the host puts a framebuffer in the kernel's RAM and
 * describes it as the firmware's (kstart.c); LiberNT's Basic Display driver
 * draws Windows into it: 32-bit pixels, blue, green, red, unused, rows top
 * to bottom. The host copies it about 60 times a second into memory shared
 * with lxview (lxview.m), which shows it in a Mac window; closing the window
 * ends the run. LIBEROXS_GUI=headless: no window. At the end of a run the
 * host also saves it as a picture.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include "kmem.h"
#include "kscreen.h"

static const uint8_t *screen;
static uint32_t screen_w, screen_h;

static uint8_t *shared;
static int sock = -1;

static void *copier(void *arg)
{
	(void)arg;
	for (;;) {
		memcpy(shared, screen, (size_t)screen_w * screen_h * 4);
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

static int typing;

int kscreen_input(uint64_t buffer, uint32_t room)
{
	if (sock < 0 && !typing) return -1;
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

static void queue_event(input_event e)
{
	pthread_mutex_lock(&queue_lock);
	if (count == QUEUE) { head = (head + 1) % QUEUE; count--; }
	queue[(head + count++) % QUEUE] = e;
	pthread_mutex_unlock(&queue_lock);
}

/* LIBEROXS_TYPE=text: typed into Windows LIBEROXS_TYPE_AFTER seconds (default 40)
 * after start, as key presses: a test of the input path without a person */
static void *typist(void *arg)
{
	static const char row1[] = "qwertyuiop", row2[] = "asdfghjkl", row3[] = "zxcvbnm";
	const char *text = arg, *after = getenv("LIBEROXS_TYPE_AFTER");
	sleep(after ? atoi(after) : 40);
	for (; *text; text++) {
		char c = *text;
		int shift = c >= 'A' && c <= 'Z';
		uint16_t code = 0;
		if (shift) c += 32;
		const char *p;
		if ((p = strchr(row1, c)) && c) code = 0x10 + (p - row1);
		else if ((p = strchr(row2, c)) && c) code = 0x1E + (p - row2);
		else if ((p = strchr(row3, c)) && c) code = 0x2C + (p - row3);
		else if (c >= '1' && c <= '9') code = 0x02 + (c - '1');
		else if (c == '0') code = 0x0B;
		else if (c == ' ') code = 0x39;
		else if (c == '\n') code = 0x1C;
		else if (c == '.') code = 0x34;
		if (!code) continue;
		if (shift) queue_event((input_event){ .kind = 1, .code = 0x2A });
		queue_event((input_event){ .kind = 1, .code = code });
		queue_event((input_event){ .kind = 1, .code = code, .flags = 1 });
		if (shift) queue_event((input_event){ .kind = 1, .code = 0x2A, .flags = 1 });
		usleep(30000);
	}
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
		queue_event(e);
	}
	fprintf(stderr, "kstart: the window was closed\n");
	exit(0);
	return NULL;
}

static void start_window(void)
{
	size_t bytes = (size_t)screen_w * screen_h * 4;
	char name[64], self[1024], viewer[1100], a1[16], a2[16], a3[16], a4[16];
	uint32_t n = sizeof self;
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
	if (_NSGetExecutablePath(self, &n)) { fprintf(stderr, "kstart: cannot find lxview\n"); return; }
	char *slash = strrchr(self, '/');
	if (slash) *slash = 0;
	snprintf(viewer, sizeof viewer, "%s/lxview", self);
	snprintf(a1, sizeof a1, "%d", fd);
	snprintf(a2, sizeof a2, "%u", screen_w);
	snprintf(a3, sizeof a3, "%u", screen_h);
	snprintf(a4, sizeof a4, "%d", sv[1]);
	fcntl(fd, F_SETFD, 0);	/* both kept across the launch (shm_open sets close-on-exec) */
	fcntl(sv[1], F_SETFD, 0);
	fcntl(sv[0], F_SETFD, FD_CLOEXEC);
	char *argv[] = { viewer, a1, a2, a3, a4, NULL };
	extern char **environ;
	pid_t pid;
	if (posix_spawn(&pid, viewer, NULL, NULL, argv, environ)) { perror(viewer); return; }
	close(sv[1]);
	sock = sv[0];
	signal(SIGPIPE, SIG_IGN);
	pthread_t t;
	pthread_create(&t, NULL, copier, NULL);
	pthread_create(&t, NULL, watcher, NULL);
}

void kscreen_init(void *pixels, uint32_t width, uint32_t height)
{
	const char *g = getenv("LIBEROXS_GUI");
	screen = pixels;
	screen_w = width;
	screen_h = height;
	if (!(g && !strcmp(g, "headless"))) start_window();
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
