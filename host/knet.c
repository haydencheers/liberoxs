// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: the network. Windows' adapter (overlay lxnet.c) hands Ethernet
// frames to the host with `brk #0x5ecb`; libslirp is the router behind it, as
// a home router would be: Windows at 10.0.2.15, the router at 10.0.2.2, DNS
// at 10.0.2.3, and connections out through the Mac's own sockets (so the
// Mac's VPN and DNS apply). Nothing comes in unless forwarded.
//
// libslirp is not thread-safe: one lock covers it. A thread of its own waits
// on its sockets; the kernel's thread calls in to send and to take frames.
// LIBEROXS_NET=none: no network (the adapter then does not start).
// LIBEROXS_PUBLISH=LIST: ports of the Mac that lead into Windows, separated by
// commas, each [ADDRESS:]MACPORT:WINDOWSPORT[/udp]; the address is 127.0.0.1
// (only this Mac) unless given (0.0.0.0: everyone who can reach the Mac).
// UDP to 127.x gets Windows' datagrams but none of its answers: they would go to
// the Mac's own loopback, which libslirp keeps Windows away from (below).
#include "knet.h"
#include "kirq.h"
#include "kmem.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <slirp/libslirp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FRAMES 256
#define FRAME_MAX 2048

static Slirp *slirp;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int wake_pipe[2] = { -1, -1 };
static const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
struct knet_stats knet_stats;

/* frames for Windows, oldest first (under the lock) */
static struct { uint16_t len; uint8_t data[FRAME_MAX]; } rx[FRAMES];
static unsigned rx_head, rx_count;

static int64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* LIBEROXS_NETTRACE=n: after n frames, the next 600 events with their times (us) */
static void trace(char what, uint32_t len)
{
	static long skip = -2, n;
	static int64_t last;
	if (skip == -2) { const char *e = getenv("LIBEROXS_NETTRACE"); skip = e ? atol(e) : -1; }
	if (skip < 0 || knet_stats.received < (unsigned long)skip || n >= 600) return;
	int64_t t = now_ns();
	fprintf(stderr, "net %6lld %c %u (%u waiting)\n", last ? (long long)(t - last) / 1000 : 0, what, len, rx_count);
	last = t; n++;
}

/* libslirp's callbacks, all called with the lock held */
static slirp_ssize_t send_packet(const void *buf, size_t len, void *opaque)
{
	(void)opaque;
	if (len > FRAME_MAX) return (slirp_ssize_t)len;	/* too big for the adapter: dropped */
	if (rx_count == FRAMES) { knet_stats.dropped++; return (slirp_ssize_t)len; }
	unsigned i = (rx_head + rx_count) % FRAMES;
	rx[i].len = (uint16_t)len;
	memcpy(rx[i].data, buf, len);
	__atomic_store_n(&rx_count, rx_count + 1, __ATOMIC_RELEASE);
	trace('+', (uint32_t)len);
	/* the first frame waiting: Windows looks at once, not at its next poll.
	 * While frames keep coming it polls often anyway (basicnet.c), and only
	 * goes quiet once a run of polls has found nothing, so a frame can wait
	 * unseen only after this interrupt. */
	if (rx_count == 1) kirq_raise(KIRQ_NET_LINE);
	return (slirp_ssize_t)len;
}

static void guest_error(const char *msg, void *opaque) { (void)opaque; fprintf(stderr, "net: %s\n", msg); }
static int64_t clock_get_ns(void *opaque) { (void)opaque; return now_ns(); }

/* timers: few, so a short list */
struct timer { SlirpTimerCb cb; void *cb_opaque; SlirpTimerId id; int by_id; int64_t expire; int used; };
static struct timer timers[16];

static void *timer_new(SlirpTimerCb cb, void *cb_opaque, void *opaque)
{
	(void)opaque;
	for (int i = 0; i < 16; i++)
		if (!timers[i].used) { timers[i] = (struct timer){ .cb = cb, .cb_opaque = cb_opaque, .expire = -1, .used = 1 }; return &timers[i]; }
	return NULL;
}
static void *timer_new_opaque(SlirpTimerId id, void *cb_opaque, void *opaque)
{
	(void)opaque;
	for (int i = 0; i < 16; i++)
		if (!timers[i].used) { timers[i] = (struct timer){ .id = id, .by_id = 1, .cb_opaque = cb_opaque, .expire = -1, .used = 1 }; return &timers[i]; }
	return NULL;
}
static void timer_free(void *t, void *opaque) { (void)opaque; if (t) ((struct timer *)t)->used = 0; }
static void timer_mod(void *t, int64_t expire_ms, void *opaque)
{
	(void)opaque;
	if (t) ((struct timer *)t)->expire = expire_ms * 1000000LL;	/* libslirp gives milliseconds of its clock */
}
static void notify(void *opaque)
{
	(void)opaque;
	if (wake_pipe[1] >= 0) { char c = 0; (void)!write(wake_pipe[1], &c, 1); }
}
static void register_poll_socket(slirp_os_socket s, void *opaque) { (void)s; (void)opaque; }
static void unregister_poll_socket(slirp_os_socket s, void *opaque) { (void)s; (void)opaque; }

static const SlirpCb callbacks = {
	.send_packet = send_packet,
	.guest_error = guest_error,
	.clock_get_ns = clock_get_ns,
	.timer_new = timer_new,
	.timer_free = timer_free,
	.timer_mod = timer_mod,
	.notify = notify,
	.timer_new_opaque = timer_new_opaque,
	.register_poll_socket = register_poll_socket,
	.unregister_poll_socket = unregister_poll_socket,
};

/* the sockets libslirp wants watched, for one round of poll() */
static struct pollfd fds[256];
static int nfds;

static int add_poll(slirp_os_socket fd, int events, void *opaque)
{
	(void)opaque;
	if (nfds >= 255) return -1;
	short e = 0;
	if (events & SLIRP_POLL_IN) e |= POLLIN;
	if (events & SLIRP_POLL_OUT) e |= POLLOUT;
	if (events & SLIRP_POLL_PRI) e |= POLLPRI;
	fds[nfds] = (struct pollfd){ .fd = fd, .events = e };
	return nfds++;
}

static int get_revents(int idx, void *opaque)
{
	(void)opaque;
	if (idx < 0 || idx >= nfds) return 0;
	short r = fds[idx].revents;
	int e = 0;
	if (r & POLLIN) e |= SLIRP_POLL_IN;
	if (r & POLLOUT) e |= SLIRP_POLL_OUT;
	if (r & POLLPRI) e |= SLIRP_POLL_PRI;
	if (r & POLLERR) e |= SLIRP_POLL_ERR;
	if (r & POLLHUP) e |= SLIRP_POLL_HUP;
	return e;
}

static void run_timers(void)
{
	int64_t now = now_ns();
	for (int i = 0; i < 16; i++) {
		struct timer *t = &timers[i];
		if (!t->used || t->expire < 0 || t->expire > now) continue;
		t->expire = -1;
		if (t->by_id) slirp_handle_timer(slirp, t->id, t->cb_opaque);
		else if (t->cb) t->cb(t->cb_opaque);
	}
}

static void *net_thread(void *arg)
{
	(void)arg;
	for (;;) {
		uint32_t timeout = 100;	/* ms */
		pthread_mutex_lock(&lock);
		nfds = 0;
		add_poll(wake_pipe[0], SLIRP_POLL_IN, NULL);
		slirp_pollfds_fill_socket(slirp, &timeout, add_poll, NULL);
		int64_t now = now_ns();
		for (int i = 0; i < 16; i++)
			if (timers[i].used && timers[i].expire >= 0) {
				int64_t ms = (timers[i].expire - now) / 1000000LL;
				if (ms < 0) ms = 0;
				if (ms < timeout) timeout = (uint32_t)ms;
			}
		pthread_mutex_unlock(&lock);

		int r = poll(fds, (nfds_t)nfds, (int)timeout);
		if (fds[0].revents & POLLIN) { char b[256]; while (read(wake_pipe[0], b, sizeof b) > 0) ; }

		pthread_mutex_lock(&lock);
		slirp_pollfds_poll(slirp, r < 0, get_revents, NULL);
		run_timers();
		pthread_mutex_unlock(&lock);
	}
	return NULL;
}

/* one entry of LIBEROXS_PUBLISH; 0: done, -1: said why not */
static int publish(const char *entry)
{
	char text[64], *part[3], *p = text, *slash;
	struct in_addr host, guest;
	int n = 0, udp = 0;
	long port[2];

	if (strlen(entry) >= sizeof text) goto bad;
	strcpy(text, entry);
	if ((slash = strchr(text, '/'))) {
		*slash = 0;
		if (!strcmp(slash + 1, "udp")) udp = 1;
		else if (strcmp(slash + 1, "tcp")) goto bad;
	}
	while (n < 3 && (part[n] = strsep(&p, ":"))) n++;
	if (n < 2 || p) goto bad;
	if (!inet_aton(n == 3 ? part[0] : "127.0.0.1", &host)) goto bad;
	for (int i = 0; i < 2; i++) {
		char *end;
		port[i] = strtol(part[n - 2 + i], &end, 10);
		if (!*part[n - 2 + i] || *end || port[i] < 1 || port[i] > 65535) goto bad;
	}
	if (udp && (ntohl(host.s_addr) >> 24) == 127)
		fprintf(stderr, "liberoxs: UDP port %ld: Windows' answers do not reach a program using 127.0.0.1; "
				"use 0.0.0.0:%ld:%ld/udp and the Mac's own address\n", port[0], port[0], port[1]);
	inet_pton(AF_INET, "10.0.2.15", &guest);
	if (slirp_add_hostfwd(slirp, udp, host, (int)port[0], guest, (int)port[1])) {
		fprintf(stderr, "liberoxs: cannot publish port %ld: it is in use, or needs rights this user has not\n", port[0]);
		return -1;
	}
	return 0;
bad:
	fprintf(stderr, "liberoxs: cannot publish \"%s\": use [ADDRESS:]MACPORT:WINDOWSPORT[/udp]\n", entry);
	return -1;
}

int knet_init(void)
{
	const char *e = getenv("LIBEROXS_NET");
	if (e && !strcmp(e, "none")) return 0;
	SlirpConfig cfg = { .version = 6, .in_enabled = true, .if_mtu = 1500, .if_mru = 1500 };
	inet_pton(AF_INET, "10.0.2.0", &cfg.vnetwork);
	inet_pton(AF_INET, "255.255.255.0", &cfg.vnetmask);
	inet_pton(AF_INET, "10.0.2.2", &cfg.vhost);
	inet_pton(AF_INET, "10.0.2.15", &cfg.vdhcp_start);
	inet_pton(AF_INET, "10.0.2.3", &cfg.vnameserver);
	cfg.vhostname = "liberoxs";
	cfg.disable_host_loopback = true;	/* 10.0.2.2 is the router, not the Mac's own services */
	if (pipe(wake_pipe)) return -1;
	/* a full pipe already means "wake up": never block the kernel's thread */
	fcntl(wake_pipe[0], F_SETFL, O_NONBLOCK);
	fcntl(wake_pipe[1], F_SETFL, O_NONBLOCK);
	slirp = slirp_new(&cfg, &callbacks, NULL);
	if (!slirp) { fprintf(stderr, "net: libslirp did not start\n"); return -1; }
	const char *list = getenv("LIBEROXS_PUBLISH");
	if (list && *list) {
		char *copy = strdup(list), *rest = copy, *one;
		while ((one = strsep(&rest, ",")))
			if (*one && publish(one)) return -1;
		free(copy);
	}
	pthread_t th;
	pthread_create(&th, NULL, net_thread, NULL);
	pthread_detach(th);
	return 0;
}

/* brk #0x5ecb from the kernel: x0 = operation, x1 = buffer, x2 = size */
int64_t knet_call(uint64_t op, uint64_t va, uint64_t size)
{
	static uint8_t buf[FRAME_MAX];
	if (!slirp) return -1;
	switch (op) {
	case 1:	/* the MAC address */
		if (size < 6 || !km_rw(va, (void *)mac, 6, 1)) return -1;
		return 6;
	case 2:	/* a frame from Windows */
		if (size > sizeof buf || !km_rw(va, buf, size, 0)) return -1;
		pthread_mutex_lock(&lock);
		trace('>', (uint32_t)size);
		slirp_input(slirp, buf, (int)size);
		pthread_mutex_unlock(&lock);
		knet_stats.sent++;
		notify(NULL);	/* libslirp may have new sockets to watch */
		return 0;
	case 3: {	/* the next frame for Windows */
		int64_t got = 0;
		pthread_mutex_lock(&lock);
		if (rx_count && rx[rx_head].len <= size) {
			if (km_rw(va, rx[rx_head].data, rx[rx_head].len, 1)) got = rx[rx_head].len;
			else got = -1;
			if (got >= 0) { rx_head = (rx_head + 1) % FRAMES; rx_count--; knet_stats.received++; }
		}
		pthread_mutex_unlock(&lock);
		trace(got ? '-' : '0', (uint32_t)got);
		if (!got) knet_stats.empty++;
		return got < 0 ? 0 : got;
	}
	}
	return -1;
}
