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

/* the window closed: lxview's end of the socket is gone */
static void *watcher(void *arg)
{
	(void)arg;
	char b[64];
	while (read(sock, b, sizeof b) > 0) ;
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
