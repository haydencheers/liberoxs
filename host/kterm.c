// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: several Mac terminals for one running Windows.
 *
 * The first `kstart` on a disk is Windows. It listens on a socket in the user's own temporary
 * folder, named after the disk. Another `kstart` for that disk, which cannot have it, joins:
 * it passes its terminal's keys and size to the first and writes what comes back.
 *
 * For each terminal Windows runs one lxcon.exe with a number (0: the terminal Windows was started
 * from; others 1 to 15). lxagent starts it, as the user of the desktop; without a desktop the lxcon of
 * terminal 0 does. lxcon sleeps on the event \LiberoxsConsole<number>, which the input driver
 * sets when the host queues a record of kind 6 (lxinput.c), and calls here with `brk #0x5ec8`, x3 = its number:
 *
 *   x0 = 33  write x2 bytes at x1; x0 = bytes taken (fewer when the terminal is slow), -1: it is gone
 *   x0 = 34  read up to x2 bytes of keys into x1; x0 = count, 0: none now, -1: the input has ended, -2: it is gone
 *   x0 = 35  the size: x0 = columns, x1 = rows
 *   x0 = 36  the command, as kcon.c's 4
 *   x0 = 37  the program ended with code x1. For terminal 0, x0 = 1: others are still there, wait for the event
 *   x0 = 38  who the program runs as: 0 Windows' user if Windows logs them on by itself, 1 SYSTEM, 2 the user, with a password typed
 *   x0 = 40  what of the Mac's side is not a terminal (kcon.c's kcon_streams); such a program gets pipes
 *   x0 = 41  as 33, to the Mac's standard error
 *   x0 = 39  terminal 0 only: the number of a terminal that waits for its lxcon; 0: none
 *
 * On the socket, both ways: a byte (below), a 32-bit length, that many bytes.
 */
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "kagent.h"
#include "kcon.h"
#include "kgrant.h"
#include "kmem.h"
#include "kscreen.h"
#include "kshare.h"
#include "kterm.h"

enum { T_HELLO = 1, T_KEYS, T_SIZE, T_EOF,		/* to Windows */
	T_OUTPUT = 16, T_EXIT, T_SAY, T_READY, T_ERROR };	/* from it */
struct hello { uint32_t version, window; uint16_t columns, rows; uint32_t who, streams; };	/* then the command, the folder to share and the right to it (kgrant.h), each with a 0 */
#define VERSION 3
static uint32_t who(void)	/* LIBEROXS_USER, tools/liberoxs --system and --login */
{
	const char *w = getenv("LIBEROXS_USER");
	return !w ? 0 : !strcmp(w, "system") ? 1 : !strcmp(w, "login") ? 2 : 0;
}
#define TERMS 16
#define RING 65536

struct term {
	int used, fd, eof, ready;
	int waits;		/* its lxcon: 1 to be started, 2 being started, 0 there */
	int gone, done;		/* the Mac's side has left; Windows' side has ended. Free again when both */
	uint16_t columns, rows;
	uint32_t who;
	uint8_t streams, piped, last;	/* kcon_streams; its lxcon makes pipes of them */
	char *command;
	uint8_t ring[RING];	/* the keys not yet read */
	unsigned head, count;
};
static struct term terms[TERMS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t room = PTHREAD_COND_INITIALIZER;
static int first_ended;		/* terminal 0's program has ended; Windows stays for the others */

int kterm_others(void)
{
	int n = 0;
	pthread_mutex_lock(&lock);
	for (int i = 1; i < TERMS; i++) n += terms[i].used && !terms[i].done;
	pthread_mutex_unlock(&lock);
	return n;
}

/* ---- the socket ---- */

static int send_frame(int fd, uint8_t type, const void *data, uint32_t n)
{
	uint8_t h[5] = { type };
	memcpy(h + 1, &n, 4);
	for (int part = 0; part < 2; part++) {
		const uint8_t *p = part ? data : h;
		size_t left = part ? n : 5;
		while (left) {
			ssize_t w = write(fd, p, left);
			if (w < 0 && errno == EINTR) continue;
			if (w <= 0) return 0;
			p += w;
			left -= (size_t)w;
		}
	}
	return 1;
}

static int take(int fd, void *to, size_t n)
{
	for (size_t got = 0; got < n;) {
		ssize_t r = read(fd, (char *)to + got, n - got);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) return 0;
		got += (size_t)r;
	}
	return 1;
}

/* data has room for most bytes and a 0 */
static int take_frame(int fd, uint8_t *type, void *data, uint32_t most, uint32_t *n)
{
	uint8_t h[5];
	if (!take(fd, h, 5)) return 0;
	*type = h[0];
	memcpy(n, h + 1, 4);
	if (*n > most || !take(fd, data, *n)) return 0;
	((char *)data)[*n] = 0;
	return 1;
}

static int address(const char *disk, struct sockaddr_un *a)
{
	struct stat st;
	char dir[80];
	size_t n = confstr(_CS_DARWIN_USER_TEMP_DIR, dir, sizeof dir);	/* only this user can enter it */
	if (!n || n > sizeof dir || stat(disk, &st)) return 0;
	*a = (struct sockaddr_un){ .sun_family = AF_UNIX };
	return snprintf(a->sun_path, sizeof a->sun_path, "%sliberoxs-%x-%llx", dir, (unsigned)st.st_dev, (unsigned long long)st.st_ino) < (int)sizeof a->sun_path;
}

int kterm_place(const char *disk, char *path, size_t room)
{
	struct sockaddr_un a;
	return address(disk, &a) && snprintf(path, room, "%s", a.sun_path) < (int)room;
}

/* ---- in the kstart that is Windows ---- */

/* input that is not typed, a pipe or a file: its line ends become the Enter key */
static size_t enters(uint8_t *b, size_t n, uint8_t *lastp)
{
	uint8_t last = *lastp;
	size_t to = 0;
	for (size_t i = 0; i < n; i++) {
		uint8_t c = b[i];
		if (c != '\n') b[to++] = c;
		else if (last != '\r') b[to++] = '\r';
		last = c;
	}
	*lastp = last;
	return to;
}

static void keys(struct term *t, const uint8_t *p, size_t n)	/* waits while Windows does not read */
{
	pthread_mutex_lock(&lock);
	for (size_t i = 0; i < n && !t->gone;) {
		if (t->count == RING) { pthread_cond_wait(&room, &lock); continue; }
		t->ring[(t->head + t->count++) % RING] = p[i++];
	}
	pthread_mutex_unlock(&lock);
	kscreen_wake_console((int)(t - terms));
}

static void release(struct term *t)	/* with the lock */
{
	pthread_cond_broadcast(&room);
	if (!t->gone || !t->done) return;
	free(t->command);
	t->command = NULL;
	t->used = 0;
}

static void say(int fd, const char *text) { send_frame(fd, T_SAY, text, (uint32_t)strlen(text)); }

static void *serve_one(void *arg)
{
	int fd = (int)(intptr_t)arg;
	static const char full[] = "this Windows has as many terminals as it can (15)";
	uint8_t type, *b = malloc(RING + 1);
	uint32_t n;
	struct hello h;
	struct term *t = NULL;
	if (!b || !take_frame(fd, &type, b, RING, &n) || type != T_HELLO || n < sizeof h + 2) goto end;
	memcpy(&h, b, sizeof h);
	if (h.version != VERSION) { say(fd, "the running Windows was started by another version of liberoxs; close it first"); goto end; }
	char *command = (char *)b + sizeof h, *share = command + strlen(command) + 1;
	if (share < (char *)b + n && *share) {
		char *right = share + strlen(share) + 1;	/* to that folder: we are in a sandbox, the other terminal is not */
		if (right < (char *)b + n && *right == KGRANT_MARK) sandbox_extension_consume(right + 1);
		uint16_t w[1024];
		char text[1100] = "that folder is ";
		size_t at = strlen(text), len = kshare_path(share, w, 1000);
		for (size_t i = 0; i < len; i++) text[at++] = w[i] < 127 ? (char)w[i] : '?';
		snprintf(text + at, sizeof text - at, " in this Windows%s", kshare_read_only() ? ", to read only" : "");
		say(fd, len ? text : "--share works only when Windows starts, or with a desktop open; this terminal goes without");
	}
	if (h.window) {	/* a program for the desktop */
		uint32_t code = 1;
		if (!getenv("LIBEROXS_GUI") || (!kagent_here() && !getenv("LIBEROXS_WINDOWS"))) say(fd, getenv("LIBEROXS_GUI") ? "nobody is logged on to the desktop yet" : "Windows is running in a terminal, without a desktop; close it first");
		else {
			uint16_t *w = malloc((strlen(command) + 1) * 2);
			if (w) {
				size_t len = kcon_utf16(command, w);
				uint32_t error;
				code = kagent_run(w, len * 2, &error) ? 0 : ENDING;
				if (error) {
					char text[400];
					kagent_why(error, w, text, sizeof text);
					say(fd, text);
					code = 127;
				}
				free(w);
			}
		}
		send_frame(fd, T_EXIT, &code, 4);
		goto end;
	}
	if (kcon_old) { say(fd, "Windows on this disk is from an older build, which knows one terminal; tools/liberoxs --update brings it up to date"); goto end; }
	pthread_mutex_lock(&lock);
	for (int i = 1; i < TERMS && !t; i++) if (!terms[i].used) t = &terms[i];
	if (t) {
		memset(t, 0, sizeof *t);
		*t = (struct term){ .used = 1, .fd = fd, .waits = 1, .columns = h.columns, .rows = h.rows, .who = h.who, .streams = (uint8_t)h.streams, .command = strdup(command) };
	}
	pthread_mutex_unlock(&lock);
	if (!t) { say(fd, full); goto end; }
	uint32_t number = (uint32_t)(t - terms);
	fprintf(stderr, "terminal %u: joined, for %s\n", number, command);
	if (getenv("LIBEROXS_GUI")) {
		if (!kagent_here()) say(fd, "waiting until someone is logged on to the desktop");
		kagent_send(AGENT_TERMINAL, &number, 4);	/* kept until lxagent is there */
	} else kscreen_wake_console(0);
	while (take_frame(fd, &type, b, RING, &n)) {
		if (type == T_KEYS) keys(t, b, n);
		else if (type == T_SIZE && n == 4) {
			pthread_mutex_lock(&lock);
			memcpy(&t->columns, b, 2);
			memcpy(&t->rows, b + 2, 2);
			pthread_mutex_unlock(&lock);
			kscreen_wake_console((int)number);
		} else if (type == T_EOF) {
			pthread_mutex_lock(&lock);
			t->eof = 1;
			pthread_mutex_unlock(&lock);
			kscreen_wake_console((int)number);
		}
	}
	/* the terminal has left, or its program ended and it hung up */
	pthread_mutex_lock(&lock);
	t->gone = 1;
	t->fd = -1;
	if (t->waits == 1 && !getenv("LIBEROXS_GUI")) t->done = 1;	/* nobody was asked to start one */
	release(t);
	pthread_mutex_unlock(&lock);
	kscreen_wake_console((int)number);
	fprintf(stderr, "terminal %u: left\n", number);
end:
	close(fd);
	free(b);
	return NULL;
}

static struct sockaddr_un at;
static pid_t server;
static void unlink_socket(void) { if (getpid() == server) unlink(at.sun_path); }

static void *serve(void *arg)
{
	int s = (int)(intptr_t)arg;
	for (;;) {
		int fd = accept(s, NULL, NULL), on = 1, large = 1 << 18;
		uid_t u;
		gid_t g;
		if (fd < 0) { if (errno == EINTR || errno == ECONNABORTED) continue; usleep(100000); continue; }
		fcntl(fd, F_SETFD, FD_CLOEXEC);
		setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
		setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &large, sizeof large);
		pthread_t t;
		if (getpeereid(fd, &u, &g) || u != getuid() || pthread_create(&t, NULL, serve_one, (void *)(intptr_t)fd)) close(fd);
		else pthread_detach(t);
	}
	return NULL;
}

void kterm_serve(const char *disk)
{
	pthread_t t;
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	if (s < 0 || !address(disk, &at)) { fprintf(stderr, "terminals: no others can join\n"); return; }
	fcntl(s, F_SETFD, FD_CLOEXEC);
	unlink(at.sun_path);	/* of a run that was killed: the disk is ours now */
	if (bind(s, (struct sockaddr *)&at, sizeof at) || listen(s, 8)) { perror("terminals"); close(s); return; }
	server = getpid();
	atexit(unlink_socket);
	pthread_create(&t, NULL, serve, (void *)(intptr_t)s);
}

/* terminal 0: this process's own */
static void *own_keys(void *arg)
{
	(void)arg;
	struct term *t = &terms[0];
	int input = 1;
	for (;;) {
		struct pollfd p = { .fd = input ? 0 : -1, .events = POLLIN };
		uint8_t b[4096];
		uint16_t c, r;
		int n = poll(&p, 1, 250);
		kcon_size(&c, &r);	/* not by SIGWINCH: a signal could stop the thread that runs the kernel */
		if (c != t->columns || r != t->rows) {
			pthread_mutex_lock(&lock);
			t->columns = c;
			t->rows = r;
			pthread_mutex_unlock(&lock);
			kscreen_wake_console(0);
		}
		if (n <= 0 || !input) continue;
		ssize_t got = read(0, b, sizeof b);
		if (got < 0) { if (errno != EINTR && errno != EAGAIN) input = 0; continue; }
		if (!got) {
			input = 0;
			pthread_mutex_lock(&lock);
			t->eof = 1;
			pthread_mutex_unlock(&lock);
			fprintf(stderr, "console: the input ended\n");
			kscreen_wake_console(0);
			continue;
		}
		uint8_t *q = kcon_is_raw() ? memchr(b, 0x1D, (size_t)got) : NULL;	/* Ctrl+] */
		kcon_reads++;
		kcon_read_bytes += got;
		if (q != b) keys(t, b, q ? (size_t)(q - b) : (size_t)got);
		if (q) {
			if (q != b) usleep(200000);	/* the keys before it first */
			kcon_stopped();
			input = 0;
		}
	}
	return NULL;
}

int kterm_call(uint64_t *x)
{
	static uint8_t buf[16384];	/* one processor at a time: kcpu_devices */
	uint64_t op = x[0], va = x[1], n = x[2], id = x[3];
	struct term *t = id < TERMS ? &terms[id] : NULL;
	x[0] = (uint64_t)-1;
	if (!t || (id && !t->used)) { if (op == 34) x[0] = (uint64_t)-2; return 1; }
	if (!id && !t->used) {
		pthread_t p;
		t->used = 1;
		kcon_size(&t->columns, &t->rows);
		t->streams = (uint8_t)kcon_streams();
		pthread_create(&p, NULL, own_keys, NULL);
	}
	switch (op) {
	case 40:
		t->piped = (t->streams & 2) != 0;
		x[0] = t->streams;
		return 1;
	case 33:
	case 41:
		if (n > sizeof buf - 5) n = sizeof buf - 5;
		if (!km_rw(va, buf + 5, n, 0)) return 1;
		if (!id) { x[0] = (uint64_t)(op == 33 ? kcon_write(buf + 5, n) : kcon_write_error(buf + 5, n)); return 1; }
		pthread_mutex_lock(&lock);
		if (t->fd >= 0) {	/* never wait for a slow terminal here: all of Windows would */
			struct pollfd p = { .fd = t->fd, .events = POLLOUT };
			int space = 0, queued = 0;
			socklen_t l = sizeof space;
			getsockopt(t->fd, SOL_SOCKET, SO_SNDBUF, &space, &l);
			l = sizeof queued;
			getsockopt(t->fd, SOL_SOCKET, SO_NWRITE, &queued, &l);
			space -= queued + 64;
			if (poll(&p, 1, 0) <= 0 || space <= 0) x[0] = 0;
			else {
				if (n > (uint64_t)space) n = (uint64_t)space;
				if (t->ready == 2) { t->ready = 1; send_frame(t->fd, T_READY, NULL, 0); }
				x[0] = send_frame(t->fd, op == 33 ? T_OUTPUT : T_ERROR, buf + 5, (uint32_t)n) ? n : (uint64_t)-1;
			}
		}
		pthread_mutex_unlock(&lock);
		return 1;
	case 34: {
		char z = 0;	/* the host cannot bring in a page: nothing yet, if one is not there */
		if (!n || !km_rw(va, &z, 1, 1) || !km_rw(va + n - 1, &z, 1, 1)) { x[0] = 0; return 1; }
		if (!t->ready) {
			t->ready = 1;
			if (!id) kcon_ready();
			else t->ready = 2;	/* with the first output */
		}
		pthread_mutex_lock(&lock);
		if (n > sizeof buf) n = sizeof buf;
		if (n > t->count) n = t->count;
		for (uint64_t i = 0; i < n; i++) buf[i] = t->ring[(t->head + i) % RING];
		uint64_t taken = n;
		uint8_t last = t->last;
		/* lines of a pipe or file typed into a console end with Enter */
		if ((t->streams & 1) && !t->piped) n = enters(buf, n, &last);
		if (t->gone) x[0] = (uint64_t)-2;
		else if (!taken) x[0] = t->eof ? (uint64_t)-1 : 0;
		else if (!n || km_rw(va, buf, n, 1)) {
			t->head = (t->head + (unsigned)taken) % RING;
			t->count -= (unsigned)taken;
			t->last = last;
			x[0] = n;
			pthread_cond_broadcast(&room);
		} else x[0] = 0;
		pthread_mutex_unlock(&lock);
		return 1;
	}
	case 35:
		x[0] = t->columns ? t->columns : 80;
		x[1] = t->rows ? t->rows : 25;
		return 1;
	case 36:
		if (!id) { x[0] = 4; return kcon_call(x); }
		t->waits = 0;
		x[0] = t->gone ? (uint64_t)-1 : (uint64_t)kcon_give_command(t->command, va, n);
		return 1;
	case 37:
		if (!id) {
			if (kterm_others()) {
				if (!first_ended++) kcon_tell("the program has ended; Windows goes on for the other terminals, then ends (Ctrl+] ends it now)");
				x[0] = 1;
				return 1;
			}
			x[0] = 5;
			return kcon_call(x);
		}
		pthread_mutex_lock(&lock);
		if (t->fd >= 0 && !t->done) {	/* the terminal may be held up: not here */
			int fd = dup(t->fd);
			uint32_t code = (uint32_t)va;
			dispatch_async(dispatch_get_global_queue(0, 0), ^{
				send_frame(fd, T_EXIT, &code, 4);
				shutdown(fd, SHUT_RDWR);	/* serve_one ends */
				close(fd);
			});
		}
		t->done = 1;
		release(t);
		pthread_mutex_unlock(&lock);
		fprintf(stderr, "terminal %llu: its program ended with %u\n", (unsigned long long)id, (unsigned)va);
		kscreen_wake_console(0);
		x[0] = 0;
		return 1;
	case 38:
		x[0] = getenv("LIBEROXS_CORE") ? 1 : id ? t->who : who();	/* core: there is nothing to log on to */
		return 1;
	case 39:
		x[0] = 0;
		for (unsigned i = 1; i < TERMS && !x[0]; i++)
			if (terms[i].used && terms[i].waits == 1) { terms[i].waits = 2; x[0] = i; }
		return 1;
	}
	return 1;
}

/* ---- in a kstart that joins ---- */

static struct termios before;
static int is_raw;
static void cooked(void) { if (is_raw) tcsetattr(0, TCSANOW, &before); is_raw = 0; }
static volatile sig_atomic_t resized;
static void on_size(int s) { (void)s; resized = 1; }
static void on_end(int s) { cooked(); _exit(128 + s); }

int kterm_claim = -1;
int kterm_join(const char *disk)
{
	struct sockaddr_un a;
	const char *run = getenv("LIBEROXS_RUN"), *share = getenv("LIBEROXS_SHARE");
	kterm_claim = open(disk, O_RDONLY | O_CLOEXEC);
	if (kterm_claim < 0 || !flock(kterm_claim, LOCK_EX | LOCK_NB)) return -1;	/* free, and ours */
	close(kterm_claim);
	kterm_claim = -1;
	if (!address(disk, &a)) return -1;
	int window = getenv("LIBEROXS_GUI") != NULL, dock = window && getenv("LIBEROXS_DOCK");
	if (window && !(run && *run)) return -1;	/* a second desktop: no */
	int s = -1;
	for (int i = 0; i < 50 && s < 0; i++) {	/* it may be starting just now */
		s = socket(AF_UNIX, SOCK_STREAM, 0);
		if (connect(s, (struct sockaddr *)&a, sizeof a)) { close(s); s = -1; usleep(100000); }
	}
	if (s < 0) return -1;
	int on = 1;
	setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
	if (!run || !*run) run = "cmd.exe";
	if (!share) share = "";
	static uint8_t b[RING + 1];
	struct winsize ws = { 0 };
	int tty = !window && isatty(0), out = isatty(1);
	if (ioctl(1, TIOCGWINSZ, &ws) && ioctl(0, TIOCGWINSZ, &ws)) ws.ws_col = 0;
	struct stat os, es;
	int streams = window ? 0 : (isatty(0) ? 0 : 1) | (out ? 0 : 2);
	if ((streams & 2) && !fstat(1, &os) && !fstat(2, &es) && (os.st_dev != es.st_dev || os.st_ino != es.st_ino)) streams |= 4;
	struct hello h = { VERSION, (uint32_t)window, ws.ws_col, ws.ws_row, who(), (uint32_t)streams };
	size_t rl = strlen(run) + 1, sl = strlen(share) + 1;
	char *right = *share ? kgrant_right(share) : NULL;
	size_t gl = right ? strlen(right) + 2 : 0;
	if (sizeof h + rl + sl + gl > RING) { fprintf(stderr, "liberoxs: the command is too long\n"); return 1; }
	memcpy(b, &h, sizeof h);
	memcpy(b + sizeof h, run, rl);
	memcpy(b + sizeof h + rl, share, sl);
	if (gl) { b[sizeof h + rl + sl] = KGRANT_MARK; memcpy(b + sizeof h + rl + sl + 1, right, gl - 1); }
	if (!send_frame(s, T_HELLO, b, (uint32_t)(sizeof h + rl + sl + gl))) return -1;
	if (out && !window) fprintf(stderr, "liberoxs: joining the Windows that is running\r\n");
	if (tty && !tcgetattr(0, &before)) {
		struct termios t = before;
		cfmakeraw(&t);
		t.c_oflag |= OPOST | ONLCR;
		is_raw = 1;
		atexit(cooked);
		signal(SIGTERM, on_end);
		signal(SIGHUP, on_end);
		if (tcsetattr(0, TCSANOW, &t)) is_raw = 0;
	}
	struct sigaction sa = { .sa_handler = on_size };
	sigaction(SIGWINCH, &sa, NULL);
	int input = !window;
	for (;;) {
		struct pollfd p[2] = { { s, POLLIN, 0 }, { input ? 0 : -1, POLLIN, 0 } };
		if (resized) {
			resized = 0;
			if (!ioctl(1, TIOCGWINSZ, &ws) || !ioctl(0, TIOCGWINSZ, &ws)) send_frame(s, T_SIZE, (uint16_t[]){ ws.ws_col, ws.ws_row }, 4);
		}
		if (poll(p, 2, -1) < 0) { if (errno == EINTR) continue; return 1; }
		if (p[0].revents) {
			uint8_t type;
			uint32_t n;
			if (!take_frame(s, &type, b, RING, &n)) { cooked(); fprintf(stderr, "\nliberoxs: Windows has ended\n"); return dock ? ENDING : 1; }
			if (type == T_OUTPUT) for (uint32_t w = 0; w < n;) { ssize_t r = write(1, b + w, n - w); if (r < 0 && errno != EINTR) return 1; if (r > 0) w += (uint32_t)r; }
			else if (type == T_ERROR) for (uint32_t w = 0; w < n;) { ssize_t r = write(2, b + w, n - w); if (r < 0 && errno != EINTR) break; if (r > 0) w += (uint32_t)r; }
			else if (type == T_SAY) fprintf(stderr, "liberoxs: %s%s\n", b, is_raw ? "\r" : "");
			else if (type == T_READY) { if (out) fprintf(stderr, "liberoxs: the console is ready; Ctrl+] leaves, Windows goes on\r\n"); }
			else if (type == T_EXIT && n == 4) {
				uint32_t code;
				memcpy(&code, b, 4);
				cooked();
				if (dock && !code) return JOINED;
				if (!window && (out || isatty(2))) fprintf(stderr, "\nliberoxs: %s exited with code %u\n", run, code);
				return (int)(code & 0xFF);
			}
		}
		if (p[1].revents) {
			ssize_t r = read(0, b, 4096);
			if (r < 0) { if (errno == EINTR) continue; r = 0; }
			if (!r) { input = 0; send_frame(s, T_EOF, NULL, 0); continue; }
			uint8_t *q = is_raw ? memchr(b, 0x1D, (size_t)r) : NULL;
			if (q) r = q - b;
			if (r) send_frame(s, T_KEYS, b, (uint32_t)r);
			if (q) {
				if (r) usleep(200000);
				cooked();
				fprintf(stderr, "\nliberoxs: left with Ctrl+]; Windows goes on\n");
				return 130;
			}
		}
	}
}
