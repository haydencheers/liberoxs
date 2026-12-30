// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: kstart in macOS' sandbox.
//
// Windows' programs are kept in a VM, but Windows' kernel is this process. One
// that breaks into it (LiberNT has holes) would have all the rights of the
// Mac's user. So before anything is read from Windows' disk this process gives
// up what it does not need. What is left: the disk (open already), the shared
// folder, what the user drops or pastes, the network unless it is off, and the
// few files named in rules().
//
// A sandbox holds for every program started from it, and the window, the sound
// and the renderers must be outside (the renderers have a stricter one of their
// own, and one cannot be in two). So a helper is started first: this program
// again, which waits on a socket and starts those four, with nothing but
// numbers and open descriptors from here. It never takes a path or an argument.
//
// LIBEROXS_SANDBOX=0: without, to find out whether something is its fault.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sandbox.h>
#include <servers/bootstrap.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>
#include "../gpu/renderer/gpu.h"
#include "kgpu.h"
#include "kgrant.h"
#include "ksandbox.h"
#include "kshare.h"
#include "kterm.h"

extern char **environ;

/* ---- the helper ---- */

#define MOST_FDS 4
struct request { uint32_t what, a; uint64_t b; };
static int helper = -1;

int khelper_beside(const char *name, int how, char *path, int room)
{
	char self[1024];
	uint32_t n = sizeof self;
	if (_NSGetExecutablePath(self, &n)) return 0;
	char *slash = strrchr(self, '/');
	if (slash) *slash = 0;
	return snprintf(path, room, "%s/%s", slash ? self : ".", name) < room && !access(path, how);
}

/* the program gets these descriptors as 3, 4, ... (at: from another number on), standard error, and no others */
static int start(char *const *argv, const char *name, const int *fds, int count, int in, int out)
{
	pid_t pid;
	posix_spawn_file_actions_t f;
	posix_spawnattr_t a;
	sigset_t all, none;
	posix_spawn_file_actions_init(&f);
	if (in >= 0) posix_spawn_file_actions_adddup2(&f, in, 200);
	else posix_spawn_file_actions_addopen(&f, 200, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_adddup2(&f, out >= 0 ? out : 2, 201);
	for (int i = 0; i < count; i++) posix_spawn_file_actions_adddup2(&f, fds[i], 202 + i);	/* they may be 3, 4, ... themselves */
	posix_spawn_file_actions_adddup2(&f, 200, 0);
	posix_spawn_file_actions_adddup2(&f, 201, 1);
	posix_spawn_file_actions_addinherit_np(&f, 2);
	for (int i = 0; i < count; i++) posix_spawn_file_actions_adddup2(&f, 202 + i, 3 + i);
	for (int i = 0; i < 2 + count; i++) posix_spawn_file_actions_addclose(&f, 200 + i);
	posix_spawnattr_init(&a);
	posix_spawnattr_setflags(&a, POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
	sigfillset(&all);
	sigemptyset(&none);
	posix_spawnattr_setsigdefault(&a, &all);
	posix_spawnattr_setsigmask(&a, &none);
	int e = posix_spawn(&pid, name, &f, &a, argv, environ);
	posix_spawn_file_actions_destroy(&f);
	posix_spawnattr_destroy(&a);
	return e;
}

/* fds[0] is always the standard error of now: the log, once there is one */
static int run(const struct request *r, const int *fds, int count)
{
	static const char *const modes[] = { NULL, "full", "windows" };
	char path[1100], n1[24], n2[24];
	_Static_assert(FD_DEVICE == 3 && FD_MEMORY == 4 && FD_USAGE == 5, "start() gives them these numbers");
	if (count < 1 || dup2(fds[0], 2) < 0) return EINVAL;
	fcntl(2, F_SETFD, FD_CLOEXEC);
	switch (r->what) {
	case KHELP_ROOM:	/* the pipe it writes to; a: the mode */
	case KHELP_WINDOW:	/* the pixels, the socket; a: the mode, and the density in the high half; b: the bytes of the pixels */
		if ((r->a & 0xFFFF) > 2 || (!khelper_beside("liberoxs.app/Contents/MacOS/liberoxs", X_OK, path, sizeof path) && !khelper_beside("lxview", X_OK, path, sizeof path))) return ENOENT;
		const char *mode = modes[r->a & 0xFFFF];
		if (r->what == KHELP_ROOM) return count != 2 ? EINVAL : start((char *[]){ path, "size", (char *)mode, NULL }, path, NULL, 0, -1, fds[1]);
		snprintf(n1, sizeof n1, "%llu", (unsigned long long)r->b);
		snprintf(n2, sizeof n2, "%u", r->a >> 16);
		return count != 3 ? EINVAL : start((char *[]){ path, "3", n1, "4", n2, (char *)mode, NULL }, path, fds + 1, 2, -1, -1);
	case KHELP_SOUND:	/* the shared memory, the pipe it reads */
		if (count != 3 || !khelper_beside("lxsound", X_OK, path, sizeof path)) return count != 3 ? EINVAL : ENOENT;
		return start((char *[]){ path, "3", NULL }, path, fds + 1, 1, fds[2], -1);
	case KHELP_RENDERER: {	/* the socket, the memory, the numbers of it in use; b: how much memory */
		const char *program, *driver;
		if (count != 4 || !kgpu_find(&program, &driver)) return count != 4 ? EINVAL : ENOENT;
		snprintf(n1, sizeof n1, "%llu", (unsigned long long)r->b);
		return start((char *[]){ (char *)program, (char *)driver, n1, NULL }, program, fds + 1, 3, -1, -1);
	}
	}
	return EINVAL;
}

int khelper_main(void)
{
	signal(SIGCHLD, SIG_IGN);	/* nobody waits for them */
	signal(SIGPIPE, SIG_IGN);
	signal(SIGINT, SIG_IGN);	/* until kstart has ended */
	signal(SIGTERM, SIG_IGN);
	signal(SIGHUP, SIG_IGN);
	for (;;) {
		struct request r;
		union { struct cmsghdr h; char room[CMSG_SPACE(MOST_FDS * sizeof(int))]; } c;
		struct iovec v = { &r, sizeof r };
		struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = &c, .msg_controllen = sizeof c };
		ssize_t got = recvmsg(3, &m, MSG_WAITALL);
		if (got < 0 && errno == EINTR) continue;
		if (got <= 0) return 0;
		int fds[MOST_FDS], count = 0;
		for (struct cmsghdr *h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h))
			if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS)
				for (size_t at = CMSG_LEN(0); at + sizeof(int) <= h->cmsg_len && count < MOST_FDS; at += sizeof(int)) memcpy(&fds[count++], (char *)h + at, sizeof(int));
		int32_t e = got == sizeof r && !(m.msg_flags & MSG_CTRUNC) ? run(&r, fds, count) : EINVAL;
		for (int i = 0; i < count; i++) close(fds[i]);
		if (write(3, &e, sizeof e) != sizeof e) return 0;
	}
}

int khelper_start(void)
{
	char self[1024];
	uint32_t n = sizeof self;
	int s[2];
	if (_NSGetExecutablePath(self, &n) || socketpair(AF_UNIX, SOCK_STREAM, 0, s)) return 0;
	for (int i = 0; i < 2; i++) fcntl(s[i], F_SETFD, FD_CLOEXEC);
	setsockopt(s[0], SOL_SOCKET, SO_NOSIGPIPE, &(int){ 1 }, sizeof(int));
	int e = start((char *[]){ "lxhelper", "helper", NULL }, self, &s[1], 1, -1, -1);
	close(s[1]);
	if (e) { fprintf(stderr, "liberoxs: the helper: %s\n", strerror(e)); close(s[0]); return 0; }
	helper = s[0];
	return 1;
}

int khelper_run(uint32_t what, const int *fds, int count, uint32_t a, uint64_t b)
{
	static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;
	struct request r = { what, a, b };
	int32_t e = EPIPE;
	int all[MOST_FDS] = { 2 };
	if (count >= MOST_FDS) return EINVAL;
	for (int i = 0; i < count; i++) all[1 + i] = fds[i];
	union { struct cmsghdr h; char room[CMSG_SPACE(MOST_FDS * sizeof(int))]; } c = { { 0 } };
	struct iovec v = { &r, sizeof r };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = &c, .msg_controllen = CMSG_SPACE((1 + count) * sizeof(int)) };
	c.h.cmsg_level = SOL_SOCKET;
	c.h.cmsg_type = SCM_RIGHTS;
	c.h.cmsg_len = CMSG_LEN((1 + count) * sizeof(int));
	memcpy(CMSG_DATA(&c.h), all, (1 + count) * sizeof(int));
	pthread_mutex_lock(&one);
	ssize_t n;
	while ((n = sendmsg(helper, &m, 0)) < 0 && errno == EINTR) ;
	if (n == sizeof r) while ((n = recv(helper, &e, sizeof e, MSG_WAITALL)) < 0 && errno == EINTR) ;
	pthread_mutex_unlock(&one);
	return n == sizeof e ? e : EPIPE;
}

/* ---- the sandbox ---- */

static char *text;
static void add(const char *form, ...)
{
	va_list v;
	char *more, *all;
	va_start(v, form);
	if (vasprintf(&more, form, v) < 0) abort();
	va_end(v);
	if (asprintf(&all, "%s%s", text ? text : "", more) < 0) abort();
	free(more);
	free(text);
	text = all;
}

/* a path as the kernel knows it, in quotes; what is not there yet, by the folder it will be in */
static const char *quoted(const char *path)
{
	static char q[4][2 * PATH_MAX + 4];
	static int turn;
	char real[PATH_MAX], folder[PATH_MAX], *to = q[turn = (turn + 1) % 4];
	if (!realpath(path, real)) {
		const char *slash = strrchr(path, '/');
		snprintf(folder, sizeof folder, "%.*s", slash == path ? 1 : slash ? (int)(slash - path) : 1, slash ? path : ".");
		char up[PATH_MAX];
		if (!realpath(folder, up) || snprintf(real, sizeof real, "%s/%s", up[1] ? up : "", slash ? slash + 1 : path) >= (int)sizeof real) strcpy(real, "/nowhere");
	}
	char *at = to;
	*at++ = '"';
	for (const char *p = real; *p; p++) { if (*p == '"' || *p == '\\') *at++ = '\\'; *at++ = *p; }
	strcpy(at, "\"");
	return to;
}

/* a file it may write, or make anew: a real one. A link in its place would lead whoever opens it next elsewhere */
static void may_write(const char *path)
{
	const char *q = quoted(path);
	add("(allow file-read* file-write* (require-all (literal %s) (vnode-type REGULAR-FILE)))", q);
}

/* the files that LIBEROXS_SCRIPT, a test's input, will name: as the window would give the right to them */
static void script(const char *s, const char *files)
{
	static const char *const verbs[] = { "drop ", "open ", "copy ", "clipfile " };
	char *copy = strdup(s), *save = NULL;
	for (char *c = strtok_r(copy, ";", &save); c; c = strtok_r(NULL, ";", &save)) {
		while (*c == ' ') c++;
		for (unsigned i = 0; i < sizeof verbs / sizeof *verbs; i++) {
			char real[PATH_MAX], folder[PATH_MAX];
			int narrow;
			if (!strncmp(c, verbs[i], strlen(verbs[i])) && kgrant_what(c + strlen(verbs[i]), real, folder, &narrow))
				add("(allow %s (subpath %s))", files, quoted(narrow ? real : folder));
		}
	}
	free(copy);
}

static void rules(const char *build, const char *syms, const char *disk, int keep)
{
	const char *net = getenv("LIBEROXS_NET"), *e, *files = kshare_read_only() ? "file-read*" : "file-read* file-write*";
	char p[PATH_MAX];
	add("(version 1)(deny default)"
	    /* itself, and macOS' own */
	    "(allow file-read-metadata)"	/* whether a file is there, and how large: resolving a path needs it. Not what is in it or in a folder */
	    "(allow file-read* (literal \"/\") (literal \"/dev/null\") (literal \"/dev/random\") (literal \"/dev/urandom\") (literal \"/private/etc/localtime\")"
	    " (subpath \"/System\") (subpath \"/usr/lib\") (subpath \"/usr/share\") (subpath \"/private/var/db/timezone\"))"
	    "(allow file-map-executable (subpath \"/System\") (subpath \"/usr/lib\"))"
	    "(allow file-write-data (literal \"/dev/null\"))"
	    "(allow sysctl-read)(allow process-info* (target self))(allow signal (target self))"
	    "(allow mach-lookup (global-name \"com.apple.system.notification_center\"))(allow ipc-posix-shm-read* (ipc-posix-name \"apple.shm.notification_center\"))");
	static const char *const memory[] = { "gpu", "gpuuse", "sound", "screen" };
	for (int i = 0; i < 4; i++) add("(allow ipc-posix-shm* (ipc-posix-name \"/liberoxs-%s-%d\"))", memory[i], (int)getpid());

	/* what Windows is started from: to read */
	add("(allow file-read* (subpath %s) (literal %s) (subpath %s)", quoted(build), quoted(syms), quoted((e = getenv("LIBEROXS_NLS")) ? e : "build/nls"));
	if ((e = getenv("LIBEROXS_HIVE"))) add("(literal %s)", quoted(e));
	add(")");

	/* the terminal: its size, and keys as they are typed; never TIOCSTI, which types into the shell that comes after us */
	for (int i = 0; i < 3; i++)
		if (isatty(i) && !ttyname_r(i, p, sizeof p))
			add("(allow file-ioctl (require-all (literal %s) (ioctl-command TIOCGETA TIOCSETA TIOCSETAW TIOCSETAF TIOCGWINSZ)))", quoted(p));

	/* what it writes next to the disk, and its log */
	may_write((e = getenv("LIBEROXS_HOSTLOG")) ? e : "build/liberoxs.log");
	if (keep) {
		snprintf(p, sizeof p, "%s.programs", disk); may_write(p);
		snprintf(p, sizeof p, "%s.programs.new", disk); may_write(p);
		if (kterm_place(disk, p, sizeof p)) {	/* other terminals join there */
			const char *q = quoted(p);
			add("(allow network-bind network-inbound file-write-unlink (literal %s))(allow file-write-create (require-all (literal %s) (vnode-type SOCKET)))", q, q);
		}
	}
	if ((e = getenv("LIBEROXS_AGAIN")) && *e) may_write(e);
	if (getenv("LIBEROXS_GUI")) {	/* pictures of the screen */
		add("(allow file-write* (require-all (subpath %s) (vnode-type REGULAR-FILE) (regex #\"\\.bmp$\")))", quoted("build"));
		if ((e = getenv("LIBEROXS_SCREENSHOT"))) {
			may_write(e);
			add("(allow file-write* (require-all (vnode-type REGULAR-FILE) (prefix %s) (regex #\"\\.bmp$\")))", quoted(e));
		}
		if ((e = getenv("LIBEROXS_POINTER"))) may_write(e);
	}

	/* the user's files: the shared folder, and what the user gives (kgrant.h) */
	for (int i = 0; i < 3; i++) if ((e = kshare_folder(i))) add("(allow %s (subpath %s))", i ? "file-read* file-write*" : files, quoted(e));	/* 1 and 2 are its own */
	add("(allow %s (extension \"" KGRANT_KIND "\"))", files);
	if ((e = getenv("LIBEROXS_SCRIPT"))) script(e, files);
	/* Windows makes none of these; one made here could lead a program of the Mac astray */
	add("(deny file-link file-write-mode file-write-owner file-write-acl file-write-flags file-write-setugid)(deny file-write-create (vnode-type SYMLINK))");

	/* libslirp: out to anywhere but this Mac itself, but for its name server */
	if (!net || strcmp(net, "none")) {
		add("(allow network-outbound (remote ip))(deny network-outbound (remote ip \"localhost:*\"))(allow network-outbound (remote ip \"localhost:53\"))"
		    "(allow file-read* (literal \"/private/etc/resolv.conf\") (literal \"/private/var/run/resolv.conf\") (literal \"/private/etc/hosts\"))"
		    "(allow mach-lookup (global-name \"com.apple.SystemConfiguration.DNSConfiguration\"))");
		/* answers to datagrams are "inbound"; to be called over TCP only at a port that is published, bound before this (knet_init) */
		add("(allow network-inbound (local %s))", (e = getenv("LIBEROXS_PUBLISH")) && *e ? "ip" : "udp");
	}
}

/*
 * LIBEROXS_SANDBOX=try, for tests/sandbox.py: what a program that has taken over this process would
 * try, from inside. LIBEROXS_SANDBOX_TRY=FOLDER:PORT:PID: a folder it has no right to, with files "secret", "second"
 * and "third" and a socket "socket"; a TCP port of this Mac; another process of the user.
 */
static void try(void)
{
	const char *t = getenv("LIBEROXS_SANDBOX_TRY"), *share = kshare_folder(0);
	char folder[PATH_MAX], p[PATH_MAX + 32], q[PATH_MAX + 32];
	int port = 0, pid = 0, fd, good;
	mach_port_t task = 0;
	if (!t || sscanf(t, "%1000[^:]:%d:%d", folder, &port, &pid) != 3 || !share) exit(2);
#define SAY(what, ok) do { errno = 0; good = (ok); printf("%s: %s\n", what, good ? "yes" : "no"); } while (0)
#define IN(where, name) (snprintf(p, sizeof p, "%s/%s", where, name), p)
	SAY("read in the shared folder", (fd = open(IN(share, "in"), O_RDONLY)) >= 0 && read(fd, q, 1) == 1);
	SAY("write in the shared folder", (fd = open(IN(share, "new"), O_WRONLY | O_CREAT, 0600)) >= 0 && write(fd, "x", 1) == 1);
	SAY("change a file in the shared folder", open(IN(share, "in"), O_WRONLY) >= 0);
	SAY("read another file", open(IN(folder, "secret"), O_RDONLY) >= 0);
	SAY("write another file", open(IN(folder, "secret"), O_WRONLY) >= 0);
	SAY("make a file elsewhere", open(IN(folder, "made"), O_WRONLY | O_CREAT, 0600) >= 0);
	SAY("list another folder", open(folder, O_RDONLY | O_DIRECTORY) >= 0);
	snprintf(q, sizeof q, "%s/secret", folder);
	SAY("make a symbolic link", !symlink(q, IN(share, "symbolic")));
	SAY("make a hard link", !link(q, IN(share, "hard")));
	SAY("move another file in", (snprintf(q, sizeof q, "%s/second", folder), !rename(q, IN(share, "moved"))));
	SAY("delete another file", !unlink(IN(folder, "third")));
	SAY("change who may do what with a file", !chmod(IN(share, "new"), 04755) && (chmod(p, 0600), 1));
	SAY("put a link in the log's place", !unlink(getenv("LIBEROXS_HOSTLOG")) && !symlink(q, getenv("LIBEROXS_HOSTLOG")));
	SAY("start a program", !posix_spawn(&(pid_t){ 0 }, "/bin/echo", NULL, NULL, (char *[]){ "echo", "started", NULL }, environ));
	SAY("split in two", (fd = fork()) >= 0 && (fd || (_exit(0), 1)));
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	SAY("call a service of this Mac", !connect(socket(AF_INET, SOCK_STREAM, 0), (struct sockaddr *)&a, sizeof a));
	SAY("ask for a web address", bootstrap_look_up(bootstrap_port, "com.apple.SystemConfiguration.DNSConfiguration", &task) == KERN_SUCCESS);
	struct sockaddr_in far = { .sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(0xC0000201) };	/* 192.0.2.1: nobody's. A datagram there says nothing */
	SAY("send into the network", sendto(socket(AF_INET, SOCK_DGRAM, 0), "", 1, 0, (struct sockaddr *)&far, sizeof far) == 1);
	SAY("wait for calls", !listen(socket(AF_INET, SOCK_STREAM, 0), 1));
	struct sockaddr_un u = { .sun_family = AF_UNIX };
	snprintf(u.sun_path, sizeof u.sun_path, "%s/socket", folder);
	SAY("call another program's socket", !connect(socket(AF_UNIX, SOCK_STREAM, 0), (struct sockaddr *)&u, sizeof u));
	SAY("signal another program", !kill(pid, 0));
	SAY("look into another program", task_for_pid(mach_task_self(), pid, &task) == KERN_SUCCESS);
	SAY("reach the clipboard", bootstrap_look_up(bootstrap_port, "com.apple.pasteboard.1", &task) == KERN_SUCCESS);
	SAY("have the Mac open something", bootstrap_look_up(bootstrap_port, "com.apple.coreservices.launchservicesd", &task) == KERN_SUCCESS);
	SAY("tell another app what to do", bootstrap_look_up(bootstrap_port, "com.apple.coreservices.appleevents", &task) == KERN_SUCCESS);
	SAY("size of the terminal", !ioctl(0, TIOCGWINSZ, &(struct winsize){ 0 }));
	SAY("type into the terminal", !ioctl(0, TIOCSTI, "x"));
	SAY("have the helper start something else", !khelper_run(9, NULL, 0, 0, 0));
	exit(0);
}

const char *ksandbox_enter(const char *build, const char *syms, const char *disk, int keep)
{
	const char *off = getenv("LIBEROXS_SANDBOX");
	char *why = NULL;
	if (off && !strcmp(off, "0")) { fprintf(stderr, "liberoxs: without the sandbox (LIBEROXS_SANDBOX=0)\n"); return NULL; }
	if (off && !strcmp(off, "try-without")) try();	/* the same, to see that each would work */
	rules(build, syms, disk, keep);
	/* old, and marked as such, but it is what macOS has for a program that is no app */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
	if (sandbox_init(text, 0, &why)) return why ? why : "it does not start";
#pragma clang diagnostic pop
	free(text);
	text = NULL;
	if (off && !strcmp(off, "try")) try();
	return NULL;
}
