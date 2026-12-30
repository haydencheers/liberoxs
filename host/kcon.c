// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: the Mac terminal as the Windows console.
 *
 * A liberoxs program in the VM (lxcon.exe, overlay/libernt/base/system/lxcon)
 * runs cmd.exe in a Windows pseudo-console and passes its text through here:
 * it executes `brk #0x5ec8` with an operation in x0, and the host does it
 * without the kernel (kuser.c calls kcon_call). The host reads and writes the
 * program's buffers through the program's own page tables.
 *
 *   x0 = 1  write x2 bytes at x1 to the terminal; x0 = bytes written or -1
 *   x0 = 2  read up to x2 bytes of keys into x1 without waiting; x0 = count
 *           (0: none yet), or -1 at the end of the input
 *   x0 = 3  the terminal's size: x0 = columns, x1 = rows
 *   x0 = 4  the command to run (LIBEROXS_RUN, else "cmd.exe") into x1, at most
 *           x2 bytes of UTF-16 with a terminating 0; x0 = its length in characters
 *   x0 = 5  the program is done: exit code x1; the host stops
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include "kagent.h"
#include "kcon.h"
#include "kmem.h"
#include "kscreen.h"
#include "kterm.h"

static struct termios saved;
static int out_fd = 1;	/* the terminal, for the console's text */
static int err_fd = 2;	/* where a program's errors go when its output is not a terminal */

/* what of this process is not a terminal: 1 the input, 2 the output, 4 the errors go elsewhere than the output */
int kcon_streams(void)
{
	struct stat o, e;
	int n = isatty(0) ? 0 : 1;
	if (!isatty(out_fd)) n |= 2;
	if ((n & 2) && !fstat(out_fd, &o) && !fstat(err_fd, &e) && (o.st_dev != e.st_dev || o.st_ino != e.st_ino)) n |= 4;
	return n;
}
static int raw;		/* 1: raw with Ctrl+C still the host's; 2: every key Windows's */

static void restore(void)
{
	if (raw) tcsetattr(0, TCSANOW, &saved);
	raw = 0;
}

long kcon_reads, kcon_read_bytes;
int kcon_old;
/* at a terminal, the host's own messages go to a file, not into the console */
void kcon_log(int terminal)
{
	/* LIBEROXS_QUIET (tools/liberoxs): in a pipe too, the host's messages are not the program's */
	if (!isatty(terminal) && !getenv("LIBEROXS_QUIET")) return;
	const char *log = getenv("LIBEROXS_HOSTLOG") ? getenv("LIBEROXS_HOSTLOG") : "build/liberoxs.log";
	int lf = open(log, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
	if (lf < 0) return;
	if (isatty(terminal)) dprintf(terminal, "liberoxs: starting Windows; the host's messages go to %s\r\n", log);
	dup2(lf, 2);
	close(lf);
}

void kcon_say(const char *text)
{
	if (out_fd != 1 && isatty(out_fd)) dprintf(out_fd, "liberoxs: %s\r\n", text);
	fprintf(stderr, "liberoxs: %s\n", text);
}

/* the terminal raw from the start, so that keys typed while Windows starts
 * reach it as typed (a cooked terminal would turn Enter into a line feed);
 * Ctrl+C still stops the host until the console is there (kcon_call 2).
 * Only when the input is a terminal: a pipe or file is passed as it is. */
void kcon_init(void)
{
	int fd = dup(1);
	if (fd < 0) return;
	out_fd = fd;
	if ((fd = dup(2)) >= 0) err_fd = fd;
	kcon_log(out_fd);
	dup2(2, 1);
	if (!isatty(0) || tcgetattr(0, &saved)) return;
	struct termios t = saved;
	cfmakeraw(&t);
	t.c_oflag |= OPOST | ONLCR;	/* the host's own messages still end lines */
	t.c_lflag |= ISIG;
	if (tcsetattr(0, TCSANOW, &t)) return;
	raw = 1;
	atexit(restore);
}

/* from the console's first read on, Ctrl+C is Windows's; Ctrl+] stops the host */
static void make_raw(void)
{
	if (raw != 1) return;
	struct termios t;
	if (tcgetattr(0, &t)) return;
	t.c_lflag &= ~ISIG;
	if (!tcsetattr(0, TCSANOW, &t)) raw = 2;
	if (isatty(out_fd)) dprintf(out_fd, "liberoxs: the console is ready; Ctrl+] stops liberoxs\r\n");
}

static const char *command(void)
{
	const char *c = getenv("LIBEROXS_RUN");
	return c && *c ? c : "cmd.exe";
}

extern void kstart_time(const char *what);	/* kstart.c */
int kcon_wanted(void)
{
	const char *c = getenv("LIBEROXS_CONSOLE");
	return !(c && !strcmp(c, "none"));
}

/* UTF-8 to UTF-16, with a 0; w has room for as many as there are bytes, and one; the length */
size_t kcon_utf16(const char *text, uint16_t *w)
{
	size_t n = 0;
	for (const uint8_t *p = (const uint8_t *)text; *p;) {
		uint32_t c = *p++;
		int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
		if (more) c &= 0x3F >> more;
		while (more-- && (*p & 0xC0) == 0x80) c = c << 6 | (*p++ & 0x3F);
		if (c > 0xFFFF) { c -= 0x10000; w[n++] = (uint16_t)(0xD800 | (c >> 10 & 0x3FF)); w[n++] = (uint16_t)(0xDC00 | (c & 0x3FF)); }
		else w[n++] = (uint16_t)c;
	}
	w[n] = 0;
	return n;
}

/* a command line into a program's buffer of n bytes: its length, -1 if that cannot be */
int64_t kcon_give_command(const char *c, uint64_t va, uint64_t n)
{
	uint16_t *w = malloc((strlen(c) + 1) * 2);
	if (!w) return -1;
	int64_t len = (int64_t)kcon_utf16(c, w);
	if (n >= 2 && (uint64_t)len > n / 2 - 1) {	/* longer than lxcon's buffer (Windows' limit): say so, never cut it */
		fprintf(stderr, "liberoxs: the command is %lld characters; Windows takes at most %llu\n",
			(long long)len, (unsigned long long)(n / 2 - 1));
		len = -1;
	} else if (n >= 2 && !km_rw(va, w, (uint64_t)(len + 1) * 2, 1)) len = -1;
	free(w);
	return len;
}

/* for kterm.c, whose terminal 0 is this one */
void kcon_size(uint16_t *columns, uint16_t *rows)
{
	struct winsize ws;
	if (ioctl(out_fd, TIOCGWINSZ, &ws) || !ws.ws_col) { ws.ws_col = 80; ws.ws_row = 25; }
	*columns = ws.ws_col;
	*rows = ws.ws_row;
}
int kcon_is_raw(void) { return raw; }
void kcon_ready(void) { make_raw(); }
void kcon_tell(const char *text) { dprintf(isatty(out_fd) ? out_fd : 2, "\r\nliberoxs: %s\r\n", text); }
static int64_t write_some(int out_fd, const void *p, size_t n)	/* as much as fits now: a terminal that is held up must not hold up Windows */
{
	struct pollfd f = { .fd = out_fd, .events = POLLOUT };
	struct stat st;
	if (fstat(out_fd, &st) || !S_ISREG(st.st_mode)) {
		int r = poll(&f, 1, 0);
		if (r <= 0) return 0;
		if (n > 512) n = 512;	/* a pipe that says so has room for this much */
	}
	ssize_t w = write(out_fd, p, n);
	return w < 0 ? errno == EINTR || errno == EAGAIN ? 0 : -1 : w;
}
int64_t kcon_write(const void *p, size_t n) { return write_some(out_fd, p, n); }
int64_t kcon_write_error(const void *p, size_t n) { return write_some(err_fd, p, n); }
void kcon_stopped(void)
{
	kcon_tell("stopped with Ctrl+]");
	restore();
	kcon_exit_code = 130;
	kscreen_quit("Ctrl+]", 130);
}

int kcon_call(uint64_t *x)
{
	static char buf[65536];
	uint64_t op = x[0], va = x[1], n = x[2];
	if (op >= 32) return kterm_call(x);	/* lxcon of today; below 16: of a disk from before 24 December 2026 */
	if (op >= 16) return kagent_call(x);	/* lxagent, not lxcon */
	switch (op) {
	case 1: {	/* write */
		if (n > sizeof buf) n = sizeof buf;
		if (!km_rw(va, buf, n, 0)) { x[0] = (uint64_t)-1; return 1; }
		uint64_t done = 0;
		while (done < n) {
			ssize_t w = write(out_fd, buf + done, n - done);
			if (w < 0) { if (errno == EINTR) continue; break; }
			done += (uint64_t)w;
		}
		x[0] = done;
		return 1;
	}
	case 2: {	/* read, without waiting */
		kcon_old = 1;
		static int eof, quit;
		kcon_reads++;
		make_raw();
		if (quit) {	/* what Windows has in memory goes to its disk first */
			if (quit++ == 1) {
				restore();
				dprintf(out_fd, "\r\nliberoxs: stopped with Ctrl+]\r\n");
				kcon_exit_code = 130;
				kscreen_quit("Ctrl+]", 130);
			}
			x[0] = 0;
			return 1;
		}
		if (eof) { x[0] = (uint64_t)-1; return 1; }
		if (n > sizeof buf) n = sizeof buf;
		/* the buffer's pages must be there before keys are taken from the
		 * terminal (the host cannot bring in a page): else nothing yet */
		{
			char z = 0;
			if (!n || !km_rw(va, &z, 1, 1) || !km_rw(va + n - 1, &z, 1, 1)) { x[0] = 0; return 1; }
		}
		int fl = fcntl(0, F_GETFL);
		fcntl(0, F_SETFL, fl | O_NONBLOCK);
		ssize_t r = read(0, buf, n);
		fcntl(0, F_SETFL, fl);
		if (r == 0) { eof = 1; fprintf(stderr, "console: the input ended (after %ld reads)\n", kcon_reads); x[0] = (uint64_t)-1; return 1; }
		if (r < 0) { if (errno != EAGAIN) fprintf(stderr, "console: read: %s\n", strerror(errno)); x[0] = 0; return 1; }
		char *q = raw ? memchr(buf, 0x1D, (size_t)r) : NULL;	/* Ctrl+] */
		if (q) {
			quit = 1;
			if (q == buf) return kcon_call(x);	/* stop now */
			r = q - buf;	/* the keys before it first; stop at the next read */
		}
		if (!km_rw(va, buf, (uint64_t)r, 1)) { fprintf(stderr, "console: the keys could not be given to lxcon\n"); x[0] = (uint64_t)-1; return 1; }	/* the keys are lost: rare */
		x[0] = (uint64_t)r;
		kcon_read_bytes += r;
		return 1;
	}
	case 3: {	/* size */
		struct winsize ws;
		if (ioctl(out_fd, TIOCGWINSZ, &ws) || !ws.ws_col) { ws.ws_col = 80; ws.ws_row = 25; }
		x[0] = ws.ws_col;
		x[1] = ws.ws_row;
		return 1;
	}
	case 4: {	/* the command, in UTF-16 (ASCII only for now) */
		const char *standby = getenv("LIBEROXS_STANDBY");	/* started ahead of time: the command comes later, in this file */
		if (standby) {
			static char line[8192];
			int fd = open(standby, O_RDONLY);
			ssize_t got = fd < 0 ? 0 : read(fd, line, sizeof line - 1);
			if (fd >= 0) close(fd);
			if (got <= 0) { x[0] = (uint64_t)-2; return 1; }	/* not yet: ask again */
			line[got] = 0;
			setenv("LIBEROXS_RUN", line, 1);
			unsetenv("LIBEROXS_STANDBY");
			kstart_time("the command");
		}
		x[0] = (uint64_t)kcon_give_command(command(), va, n);
		return 1;
	}
	case 6:	/* the session manager: start only what a terminal needs? */
		x[0] = getenv("LIBEROXS_CORE") && atoi(getenv("LIBEROXS_CORE")) && !getenv("LIBEROXS_GUI");
		return 1;
	case 5:	/* done */
		restore();
		fflush(stdout);
		dprintf(isatty(out_fd) ? out_fd : 2, "\r\nliberoxs: %s exited with code %llu\r\n", command(), (unsigned long long)(uint32_t)va);
		kcon_exit_code = (int)(uint32_t)va;
		return 0;
	}
	x[0] = (uint64_t)-1;
	return 1;
}

int kcon_exit_code = -1;

/* ---- the hive: winlogon's first-boot command (SYSTEM\Setup\CmdLine) ---- */

static uint8_t *hcell(uint8_t *h, uint64_t n, uint32_t off, uint32_t *size)
{
	uint64_t o = 4096ULL + off;
	if (o + 4 > n) return NULL;
	int32_t s;
	memcpy(&s, h + o, 4);
	if (s >= 0 || o + (uint64_t)(-s) > n) return NULL;	/* free, or past the end */
	if (size) *size = (uint32_t)(-s) - 4;
	return h + o + 4;
}

static int name_is(const uint8_t *p, unsigned len, int ascii, const char *want)
{
	size_t wl = strlen(want);
	if (ascii) {
		if (len != wl) return 0;
		for (unsigned i = 0; i < len; i++) if ((p[i] | 0x20) != (want[i] | 0x20)) return 0;
	} else {
		if (len != wl * 2) return 0;
		for (unsigned i = 0; i < wl; i++) if (p[2 * i + 1] || (p[2 * i] | 0x20) != (want[i] | 0x20)) return 0;
	}
	return 1;
}

/* the subkey of the key cell nk called name; 0 if none (lf/lh/li/ri lists) */
static uint32_t subkey_in(uint8_t *h, uint64_t n, uint32_t list, const char *name)
{
	uint8_t *l = hcell(h, n, list, NULL);
	if (!l) return 0;
	uint16_t cnt;
	memcpy(&cnt, l + 2, 2);
	for (unsigned i = 0; i < cnt; i++) {
		uint32_t o;
		if (l[0] == 'l' && (l[1] == 'f' || l[1] == 'h')) memcpy(&o, l + 4 + 8 * i, 4);
		else if (l[0] == 'l' || l[0] == 'r') memcpy(&o, l + 4 + 4 * i, 4);
		else return 0;
		if (l[0] == 'r') { uint32_t r = subkey_in(h, n, o, name); if (r) return r; continue; }
		uint8_t *k = hcell(h, n, o, NULL);
		if (!k || k[0] != 'n' || k[1] != 'k') continue;
		uint16_t fl, nl;
		memcpy(&fl, k + 2, 2);
		memcpy(&nl, k + 0x48, 2);
		if (name_is(k + 0x4c, nl, fl & 0x20, name)) return o;
	}
	return 0;
}

static uint32_t subkey(uint8_t *h, uint64_t n, uint32_t nk, const char *name)
{
	uint8_t *k = hcell(h, n, nk, NULL);
	if (!k) return 0;
	uint32_t cnt, list;
	memcpy(&cnt, k + 0x14, 4);
	memcpy(&list, k + 0x1c, 4);
	return cnt ? subkey_in(h, n, list, name) : 0;
}

/* the value cell ("vk") called name in the key at path (names split by '\\') of the hive; NULL if none */
static uint8_t *value_at(uint8_t *h, uint64_t n, const char *path, const char *name)
{
	uint32_t key, nval, vlist, cap;
	char part[64];
	if (n < 4096 || memcmp(h, "regf", 4)) return NULL;
	memcpy(&key, h + 0x24, 4);
	while (*path) {
		size_t l = strcspn(path, "\\");
		if (l >= sizeof part) return NULL;
		memcpy(part, path, l);
		part[l] = 0;
		if (!(key = subkey(h, n, key, part))) return NULL;
		path += l + (path[l] != 0);
	}
	uint8_t *k = hcell(h, n, key, NULL);
	if (!k) return NULL;
	memcpy(&nval, k + 0x24, 4);
	memcpy(&vlist, k + 0x28, 4);
	uint8_t *vl = hcell(h, n, vlist, &cap);
	for (unsigned i = 0; vl && i < nval && 4 * i + 4 <= cap; i++) {
		uint32_t vo;
		uint16_t nl, fl;
		memcpy(&vo, vl + 4 * i, 4);
		uint8_t *v = hcell(h, n, vo, NULL);
		if (!v || v[0] != 'v' || v[1] != 'k') continue;
		memcpy(&nl, v + 2, 2);
		memcpy(&fl, v + 16, 2);
		if (name_is(v + 0x14, nl, fl & 1, name)) return v;
	}
	return NULL;
}

int kcon_set_setup_cmdline(void *hive, uint64_t n, const char *value)
{
	uint8_t *h = hive, *v = value_at(h, n, "Setup", "CmdLine");
	uint32_t dl, doff, type, cap;
	if (!v) return 0;
	memcpy(&dl, v + 4, 4);
	memcpy(&doff, v + 8, 4);
	memcpy(&type, v + 12, 4);
	if ((type != 1 && type != 2) || (dl & 0x80000000)) return 0;	/* REG_SZ or REG_EXPAND_SZ */
	uint8_t *d = hcell(h, n, doff, &cap);
	size_t len = strlen(value);
	if (!d || (len + 1) * 2 > cap) return 0;	/* no room in its cell */
	for (size_t j = 0; j <= len; j++) { d[2 * j] = (uint8_t)value[j]; d[2 * j + 1] = 0; }
	dl = (uint32_t)((len + 1) * 2);
	memcpy(v + 4, &dl, 4);
	return 1;
}

int kcon_dword(void *hive, uint64_t n, const char *path, const char *name, uint32_t *value, int set)
{
	uint8_t *v = value_at(hive, n, path, name);
	uint32_t dl, type;
	if (!v) return 0;
	memcpy(&dl, v + 4, 4);
	memcpy(&type, v + 12, 4);
	if (type != 4 || dl != (0x80000000 | 4)) return 0;	/* REG_DWORD, kept in the value itself */
	if (set) memcpy(v + 8, value, 4);
	else memcpy(value, v + 8, 4);
	return 1;
}

int kcon_setup_dword(void *hive, uint64_t n, const char *name, uint32_t *value, int set)
{
	return kcon_dword(hive, n, "Setup", name, value, set);
}
