// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: the Mac's GPU for Windows programs (docs/gpu.md).
 *
 * A program's Vulkan driver (gpu/venus) turns its calls into commands, which a
 * process of its own on the Mac carries out (gpu/renderer, "lxrender"). Both
 * see the "window": memory beside Windows' RAM, in the machine from KGPU_PAGE
 * on, where commands and everything that program and GPU share is put. This
 * file gives out the window's memory, starts the renderers and passes on what
 * does not go through the window. It never looks at what is drawn.
 *
 * The kernel's device (overlay lxgpu.c) calls kgpu_call on a processor of
 * Windows, so nothing here waits: each context has a thread that writes to its
 * renderer and one that reads from it. They tell the kernel with an interrupt.
 *
 * The window's allocator and the renderers' protocol are from linoxs
 * (gpu/device.c), whose owner allows their use here under this licence.
 */
#include "kgpu.h"
#include "kirq.h"
#include "kmem.h"
#include "../gpu/renderer/gpu.h"
#include "../overlay/libernt/sdk/include/libernt/lxgpu.h"
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define PAGE 16384ull
extern char **environ;

static int memory_fd = -1, usage_fd = -1;
static uint8_t *window;
static uint64_t window_size, limit;
static _Atomic uint64_t *usage;
static char renderer_path[1200], driver_path[1024];
static struct { long contexts, submits, creates, irqs; uint64_t most; } st;

static int put(int fd, const void *p, size_t n)
{
	while (n) {
		ssize_t r = write(fd, p, n);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) return -1;
		p = (const char *)p + r;
		n -= (size_t)r;
	}
	return 0;
}

static int take(int fd, void *p, size_t n)
{
	while (n) {
		ssize_t r = read(fd, p, n);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) return -1;
		p = (char *)p + r;
		n -= (size_t)r;
	}
	return 0;
}

/* ---- the window's memory ---- */

struct piece { uint64_t at, size; int refs; struct piece *next; };
static struct piece *pieces;		/* by address */
static uint64_t in_use, used_to;	/* used_to: never used from here on, so all zeroes */
static pthread_mutex_t mem_lock = PTHREAD_MUTEX_INITIALIZER;

/* Programs get zeroes, and the Mac gets back what is freed. MADV_ZERO clears
 * shared memory in all its mappings without touching it, and with
 * MADV_FREE_REUSABLE its pages do not count as ours any more. */
static uint64_t piece_new(uint64_t size, int commands)
{
	struct piece *n = calloc(1, sizeof *n), **p;
	uint64_t at = 0;
	size = (size + PAGE - 1) / PAGE * PAGE;
	pthread_mutex_lock(&mem_lock);
	/* without memory for commands a program would end: an eighth more */
	if (!n || !size || size > limit || in_use + size > limit + (commands ? limit / 8 : 0)) goto none;
	for (p = &pieces; *p && (*p)->at - at < size; p = &(*p)->next) at = (*p)->at + (*p)->size;
	if (at + size > window_size) goto none;
	*n = (struct piece){ at, size, 1, *p };
	*p = n;
	in_use += size;
	if (in_use > st.most) st.most = in_use;
	if (at < used_to) madvise(window + at, size, MADV_FREE_REUSE);
	if (at + size > used_to) used_to = at + size;
	pthread_mutex_unlock(&mem_lock);
	return at;
none:
	pthread_mutex_unlock(&mem_lock);
	free(n);
	static _Atomic int said;
	if (!said++) fprintf(stderr, "liberoxs: no more memory for the GPU: programs can share %llu MB with it\n", (unsigned long long)(limit >> 20));
	return NOWHERE;
}

static void piece_ref(uint64_t at)
{
	pthread_mutex_lock(&mem_lock);
	for (struct piece *p = pieces; p; p = p->next) if (p->at == at) p->refs++;
	pthread_mutex_unlock(&mem_lock);
}

static void piece_unref(uint64_t at)
{
	pthread_mutex_lock(&mem_lock);
	for (struct piece **p = &pieces, *q; (q = *p); p = &q->next)
		if (q->at == at) {
			if (--q->refs) break;
			uint8_t *w = window + at;
			if (madvise(w, q->size, MADV_ZERO)) memset(w, 0, q->size);
			madvise(w, q->size, MADV_FREE_REUSABLE);
			in_use -= q->size;
			*p = q->next;
			free(q);
			break;
		}
	pthread_mutex_unlock(&mem_lock);
}

/* ---- contexts ---- */

struct job { struct job *next; struct msg m; uint8_t p[]; };
struct resource { uint32_t id; int answered; uint64_t place; struct resource *next; };

struct context {
	uint32_t id, pid;
	pthread_mutex_t lock;	/* all that follows */
	pthread_cond_t cond;	/* jobs, or closing */
	int fd, closing, notice;
	struct job *first, **last;
	uint32_t capset_size;
	uint8_t capset[LXGPU_CAPSET];
	uint64_t status_at;
	struct lxgpu_status *status;
	struct resource *resources;
	uint64_t *held;		/* places that its renderer uses */
	size_t nheld, room;
};
static struct context *contexts[LXGPU_CONTEXTS];	/* by number, from 1; the kernel closes what it opened */
static pthread_mutex_t contexts_lock = PTHREAD_MUTEX_INITIALIZER;

/* with the lock: something that a program may wait for has changed. The kernel
 * counts itself in `waiting` before it looks at `count` a last time. */
static void changed(struct context *c)
{
	__atomic_add_fetch(&c->status->count, 1, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&c->status->waiting, __ATOMIC_SEQ_CST)) {
		__atomic_store_n(&c->notice, 1, __ATOMIC_SEQ_CST);
		st.irqs++;
		kirq_raise(LXGPU_LINE);
	}
}

/* with the lock */
static int queue(struct context *c, struct msg m, const void *p)
{
	struct job *j;
	if (c->status->dead || c->closing) return -1;
	if (!(j = malloc(sizeof *j + m.len))) return -1;
	j->next = NULL;
	j->m = m;
	if (p) memcpy(j->p, p, m.len);
	*c->last = j;
	c->last = &j->next;
	pthread_cond_signal(&c->cond);
	return 0;
}

/* a new renderer's socket, or -1; it says R_HELLO when it can draw */
static int spawn(void)
{
	int s[2], fd = -1;
	char lim[32];
	pid_t pid;
	posix_spawn_file_actions_t f;
	posix_spawnattr_t a;
	sigset_t all, none;
	snprintf(lim, sizeof lim, "%llu", (unsigned long long)limit);
	char *argv[] = { renderer_path, driver_path, lim, NULL };
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, s)) return -1;
	for (int i = 0; i < 2; i++) {
		fcntl(s[i], F_SETFD, FD_CLOEXEC);
		setsockopt(s[i], SOL_SOCKET, SO_SNDBUF, &(int){ 1 << 20 }, sizeof(int));
		setsockopt(s[i], SOL_SOCKET, SO_RCVBUF, &(int){ 1 << 20 }, sizeof(int));
	}
	setsockopt(s[0], SOL_SOCKET, SO_NOSIGPIPE, &(int){ 1 }, sizeof(int));
	posix_spawn_file_actions_init(&f);
	posix_spawn_file_actions_addopen(&f, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_adddup2(&f, 2, 1);
	posix_spawn_file_actions_addinherit_np(&f, 2);
	/* over 3, 4, 5, which may be the sources: by way of higher ones */
	posix_spawn_file_actions_adddup2(&f, s[1], 213);
	posix_spawn_file_actions_adddup2(&f, memory_fd, 214);
	posix_spawn_file_actions_adddup2(&f, usage_fd, 215);
	posix_spawn_file_actions_adddup2(&f, 213, FD_DEVICE);
	posix_spawn_file_actions_adddup2(&f, 214, FD_MEMORY);
	posix_spawn_file_actions_adddup2(&f, 215, FD_USAGE);
	for (int i = 213; i < 216; i++) posix_spawn_file_actions_addclose(&f, i);
	posix_spawnattr_init(&a);
	posix_spawnattr_setflags(&a, POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
	sigfillset(&all);
	sigemptyset(&none);
	posix_spawnattr_setsigdefault(&a, &all);
	posix_spawnattr_setsigmask(&a, &none);
	int e = posix_spawn(&pid, renderer_path, &f, &a, argv, environ);
	if (e) {
		fprintf(stderr, "liberoxs: %s: %s\n", renderer_path, strerror(e));
		close(s[0]);
	} else
		fd = s[0];
	posix_spawn_file_actions_destroy(&f);
	posix_spawnattr_destroy(&a);
	close(s[1]);
	return fd;
}

/* It takes a tenth of a second until a renderer can draw, most of it Metal's, so once
 * a program has asked there is always one that nobody has asked for yet. */
static int spare = -1;
static pthread_mutex_t spare_lock = PTHREAD_MUTEX_INITIALIZER;

static int renderer(struct context *c)
{
	for (int tries = 0; tries < 3; tries++) {
		pthread_mutex_lock(&spare_lock);
		int fd = spare;
		spare = -1;
		if (fd < 0) fd = spawn();
		spare = spawn();
		pthread_mutex_unlock(&spare_lock);
		struct msg m;
		uint8_t caps[LXGPU_CAPSET];
		if (fd < 0) return -1;
		if (!take(fd, &m, sizeof m) && m.type == R_HELLO && m.len <= sizeof caps && !take(fd, caps, m.len)) {
			pthread_mutex_lock(&c->lock);
			memcpy(c->capset, caps, m.len);
			c->capset_size = (uint32_t)m.len;
			pthread_mutex_unlock(&c->lock);
			return fd;
		}
		close(fd);
	}
	return -1;
}

static void hold(struct context *c, uint64_t place)
{
	if (c->nheld == c->room) {
		c->room = c->room ? c->room * 2 : 64;
		c->held = realloc(c->held, c->room * sizeof *c->held);
		if (!c->held) abort();
	}
	c->held[c->nheld++] = place;
}

static void *reader(void *arg)
{
	struct context *c = arg;
	struct msg m;
	pthread_setname_np("GPU answers");
	while (!take(c->fd, &m, sizeof m) && !m.len) {
		int ok = 0;
		uint64_t place;
		switch (m.type) {
		case R_ALLOC:
			place = piece_new(m.a, m.b == 1);
			pthread_mutex_lock(&c->lock);
			if (place != NOWHERE) hold(c, place);
			queue(c, (struct msg){ .type = R_PLACE, .a = place }, NULL);
			pthread_mutex_unlock(&c->lock);
			break;
		case R_FREE:
			pthread_mutex_lock(&c->lock);
			for (size_t i = c->nheld; i-- && !ok;)
				if (c->held[i] == m.a) { c->held[i] = c->held[--c->nheld]; ok = 1; }
			pthread_mutex_unlock(&c->lock);
			if (ok) piece_unref(m.a);
			break;
		case R_CREATED:
			pthread_mutex_lock(&c->lock);
			for (struct resource *r = c->resources; r; r = r->next)
				if (r->id == m.id && !r->answered) {
					/* a reference for the resource, while the renderer has its own */
					for (size_t i = 0; i < c->nheld && !ok; i++) ok = c->held[i] == m.a;
					if (ok) piece_ref(m.a);
					r->place = ok ? m.a : NOWHERE;
					r->answered = 1;
				}
			changed(c);
			pthread_mutex_unlock(&c->lock);
			break;
		case R_RETIRE:
			pthread_mutex_lock(&c->lock);
			if (m.id < LXGPU_RINGS && m.a > c->status->retired[m.id]) __atomic_store_n(&c->status->retired[m.id], m.a, __ATOMIC_RELEASE);
			changed(c);
			pthread_mutex_unlock(&c->lock);
			break;
		}
	}
	return NULL;
}

/* nobody is to wait for what will not be done */
static void dead(struct context *c)
{
	pthread_mutex_lock(&c->lock);
	c->status->dead = 1;
	for (struct resource *r = c->resources; r; r = r->next) if (!r->answered) { r->place = NOWHERE; r->answered = 1; }
	changed(c);
	pthread_mutex_unlock(&c->lock);
}

static void *writer(void *arg)
{
	struct context *c = arg;
	pthread_t t;
	char name[32];
	pthread_setname_np("GPU commands");
	c->fd = renderer(c);
	if (c->fd < 0) {
		dead(c);
		pthread_mutex_lock(&c->lock);
		while (!c->closing) pthread_cond_wait(&c->cond, &c->lock);
		pthread_mutex_unlock(&c->lock);
	} else {
		snprintf(name, sizeof name, "program %u", c->pid);
		struct msg start = { .type = R_START, .id = c->id, .len = strlen(name) };
		put(c->fd, &start, sizeof start);
		put(c->fd, name, start.len);
		pthread_create(&t, NULL, reader, c);
		pthread_mutex_lock(&c->lock);
		changed(c);	/* the capset is there */
		while (1) {
			while (!c->first && !c->closing) pthread_cond_wait(&c->cond, &c->lock);
			struct job *j = c->first;
			if (c->closing) break;
			if (!(c->first = j->next)) c->last = &c->first;
			pthread_mutex_unlock(&c->lock);
			int bad = put(c->fd, &j->m, sizeof j->m) || put(c->fd, j->p, j->m.len);
			free(j);
			if (bad && !c->status->dead) dead(c);
			pthread_mutex_lock(&c->lock);
		}
		pthread_mutex_unlock(&c->lock);
		shutdown(c->fd, SHUT_RDWR);	/* it ends, and so does the reader */
		pthread_join(t, NULL);
		close(c->fd);
		usage[c->id] = 0;
	}
	for (struct job *j = c->first, *n; j; j = n) { n = j->next; free(j); }
	for (struct resource *r = c->resources, *n; r; r = n) {
		n = r->next;
		if (r->answered && r->place != NOWHERE) piece_unref(r->place);
		free(r);
	}
	for (size_t i = 0; i < c->nheld; i++) piece_unref(c->held[i]);
	free(c->held);
	piece_unref(c->status_at);
	pthread_mutex_destroy(&c->lock);
	pthread_cond_destroy(&c->cond);
	pthread_mutex_lock(&contexts_lock);
	contexts[c->id] = NULL;
	pthread_mutex_unlock(&contexts_lock);
	free(c);
	return NULL;
}

static uint32_t open_context(uint32_t pid)
{
	struct context *c = calloc(1, sizeof *c);
	pthread_t t;
	pthread_attr_t a;
	if (!window || !c || (c->status_at = piece_new(PAGE, 1)) == NOWHERE) { free(c); return 0; }
	c->status = (void *)(window + c->status_at);
	c->pid = pid;
	c->fd = -1;
	c->last = &c->first;
	pthread_mutex_init(&c->lock, NULL);
	pthread_cond_init(&c->cond, NULL);
	pthread_mutex_lock(&contexts_lock);
	for (uint32_t i = 1; i < LXGPU_CONTEXTS && !c->id; i++) if (!contexts[i]) { contexts[i] = c; c->id = i; }
	pthread_mutex_unlock(&contexts_lock);
	if (!c->id) { piece_unref(c->status_at); free(c); return 0; }
	st.contexts++;
	uint32_t id = c->id;
	pthread_attr_init(&a);
	pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
	sigset_t all, was;	/* the kernel's signals are not for it */
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &was);
	pthread_create(&t, &a, writer, c);
	pthread_sigmask(SIG_SETMASK, &was, NULL);
	pthread_attr_destroy(&a);
	return id;
}

/* ---- the kernel's side ---- */

int64_t kgpu_call(const uint64_t *x)
{
	if (x[0] == LXGPU_HOST_OPEN) return open_context((uint32_t)x[1]);
	if (x[0] == LXGPU_HOST_CHANGED) {
		pthread_mutex_lock(&contexts_lock);
		int64_t r = 0;
		for (uint32_t i = 1; i < LXGPU_CONTEXTS && !r; i++)
			if (contexts[i] && __atomic_exchange_n(&contexts[i]->notice, 0, __ATOMIC_SEQ_CST)) r = i;
		pthread_mutex_unlock(&contexts_lock);
		return r;
	}
	/* the kernel uses only numbers it has from us, and none after closing it */
	struct context *c = x[1] && x[1] < LXGPU_CONTEXTS ? contexts[x[1]] : NULL;
	int64_t r = -1;
	void *copy = NULL;
	if (!c) return -1;
	if (x[0] == LXGPU_HOST_SUBMIT && x[3]) {
		if (x[3] > 64u << 20 || !(copy = malloc(x[3]))) return -1;
		if (!km_rw(x[2], copy, x[3], 0)) { free(copy); return -1; }
	}
	pthread_mutex_lock(&c->lock);
	switch (x[0]) {
	case LXGPU_HOST_CLOSE:
		c->closing = 1;
		c->notice = 0;
		pthread_cond_signal(&c->cond);
		r = 0;
		break;
	case LXGPU_HOST_STATUS:
		r = (int64_t)((KGPU_PAGE << 12) + c->status_at);
		break;
	case LXGPU_HOST_CAPSET:
		r = c->status->dead ? -1 : c->capset_size;
		if (r > 0 && ((uint64_t)r > x[3] || !km_rw(x[2], c->capset, (uint64_t)r, 1))) r = -1;
		break;
	case LXGPU_HOST_SUBMIT:
		st.submits++;
		r = 0;
		if (x[3]) r = queue(c, (struct msg){ .type = R_SUBMIT, .len = x[3] }, copy);
		if (!r && x[5]) r = queue(c, (struct msg){ .type = R_FENCE, .id = (uint32_t)x[4], .a = x[5] }, NULL);
		break;
	case LXGPU_HOST_CREATE: {
		struct resource *n = calloc(1, sizeof *n);
		st.creates++;
		if (!n || queue(c, (struct msg){ .type = R_CREATE, .id = (uint32_t)x[2], .a = x[3], .b = x[4], .c = x[5] }, NULL)) { free(n); break; }
		*n = (struct resource){ (uint32_t)x[2], 0, NOWHERE, c->resources };
		c->resources = n;
		r = 0;
		break;
	}
	case LXGPU_HOST_CREATED:
		for (struct resource *q = c->resources; q; q = q->next)
			if (q->id == (uint32_t)x[2])
				r = !q->answered ? 0 : q->place == NOWHERE ? -1 : (int64_t)((KGPU_PAGE << 12) + q->place);
		break;
	case LXGPU_HOST_UNREF:
		for (struct resource **p = &c->resources, *q; (q = *p); p = &q->next)
			if (q->id == (uint32_t)x[2]) {
				*p = q->next;
				if (q->answered && q->place != NOWHERE) piece_unref(q->place);
				queue(c, (struct msg){ .type = R_UNREF, .id = q->id }, NULL);
				free(q);
				r = 0;
				break;
			}
		break;
	case LXGPU_HOST_BUMP:
		changed(c);
		r = 0;
		break;
	}
	pthread_mutex_unlock(&c->lock);
	free(copy);
	return r;
}

static int shared(uint64_t size, const char *what)
{
	char name[64];
	snprintf(name, sizeof name, "/liberoxs-%s-%d", what, (int)getpid());
	int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
	if (fd < 0) return -1;
	shm_unlink(name);
	fcntl(fd, F_SETFD, FD_CLOEXEC);
	if (ftruncate(fd, (off_t)size)) { close(fd); return -1; }
	return fd;
}

uint64_t kgpu_init(uint64_t ram_end)
{
	const char *want = getenv("LIBEROXS_GPU"), *driver = getenv("LIBEROXS_GPU_DRIVER");
	char self[1024];
	uint32_t n = sizeof self;
	uint64_t all = 0;
	size_t len = sizeof all;
	if ((want && !strcmp(want, "none")) || ram_end > KGPU_PAGE || _NSGetExecutablePath(self, &n)) return 0;
	char *slash = strrchr(self, '/');
	if (slash) *slash = 0;
	/* the driver of our own (tools/kosmickrisp.sh), which Direct3D 10 and 11 need, or Homebrew's */
	char real[1024];
	snprintf(driver_path, sizeof driver_path, "%s/kk/libvulkan_kosmickrisp.dylib", self);
	if (driver) snprintf(driver_path, sizeof driver_path, "%s", driver);
	else if (access(driver_path, R_OK)) snprintf(driver_path, sizeof driver_path, "/opt/homebrew/opt/mesa/lib/libvulkan_kosmickrisp.dylib");
	else if (realpath(driver_path, real)) snprintf(driver_path, sizeof driver_path, "%s", real);
	snprintf(renderer_path, sizeof renderer_path, "%s/lxrender", self);
	if (access(driver_path, R_OK) || access(renderer_path, X_OK)) {
		if (want) fprintf(stderr, "liberoxs: no GPU for programs: %s is missing\n", access(driver_path, R_OK) ? driver_path : renderer_path);
		return 0;
	}
	sysctlbyname("hw.memsize", &all, &len, NULL, 0);
	/* a quarter of the Mac's memory, in a window twice as large, so that there is always a piece in one */
	uint64_t size = all / 2 / PAGE * PAGE;
	if (size > (0x1000000ULL - KGPU_PAGE) << 12) size = (0x1000000ULL - KGPU_PAGE) << 12;
	limit = size / 2;
	if ((memory_fd = shared(size, "gpu")) < 0 || (usage_fd = shared(MAX_CONTEXTS * 8, "gpuuse")) < 0) goto no;
	usage = mmap(NULL, MAX_CONTEXTS * 8, PROT_READ | PROT_WRITE, MAP_SHARED, usage_fd, 0);
	if (usage == MAP_FAILED || !(window = km_window(KGPU_PAGE, size >> 12, memory_fd))) goto no;
	window_size = size;
	return size;
no:
	perror("liberoxs: no GPU for programs: shared memory");
	return 0;
}

void kgpu_report(void)
{
	if (st.contexts)
		fprintf(stderr, "GPU: %ld contexts, %ld submissions, %ld blobs, %ld interrupts, at most %llu MB shared\n",
		       st.contexts, st.submits, st.creates, st.irqs, (unsigned long long)(st.most >> 20));
}
