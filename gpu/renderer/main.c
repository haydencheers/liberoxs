// SPDX-License-Identifier: GPL-3.0-or-later
// From linoxs (gpu/main.c), whose owner allows its use here under this licence (24 Dec 2026).
/*
 * lxrender DRIVER LIMIT: the drawing commands of one program's Vulkan context, on
 * the Mac's GPU (docs/gpu.md). Started by the host (host/kgpu.c). Descriptors: see
 * gpu.h.
 *
 * Most commands do not come through that socket but through memory that both
 * sides see, which virglrenderer/ reads.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sandbox.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include "gpu.h"
#include "venus/vkr_renderer.h"
#include "virglrenderer_hw.h"

enum { CONTEXT = 1 };		/* the only one here */

/* ---- to kgpu.c ---- */

static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;

static void tell(uint32_t type, uint32_t id, uint64_t a, uint64_t b)
{
	struct msg m = { type, id, a, b, 0, 0 };

	pthread_mutex_lock(&out_lock);
	for (size_t at = 0; at < sizeof(m);) {
		ssize_t r = write(FD_DEVICE, (char *)&m + at, sizeof(m) - at);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			_exit(0);	/* the machine has gone */
		at += (size_t)r;
	}
	pthread_mutex_unlock(&out_lock);
}

/* ---- memory ---- */

static uint64_t limit;
static _Atomic uint64_t in_use;
static struct gpu_memory *memories;
static struct named { uint32_t resource; struct gpu_memory *m; struct named *next; } *names;
static pthread_mutex_t mem_lock = PTHREAD_MUTEX_INITIALIZER;

static pthread_mutex_t ask_lock = PTHREAD_MUTEX_INITIALIZER;	/* one question at a time */
static pthread_mutex_t place_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t place_cond = PTHREAD_COND_INITIALIZER;
static uint64_t place;
static int answered;

uint64_t gpu_memory_limit(void)
{
	return limit;
}

uint64_t gpu_memory_used(void)
{
	return in_use;
}

static struct gpu_memory *map_place(uint64_t at, uint64_t size)
{
	struct gpu_memory *m = calloc(1, sizeof(*m));
	uint64_t page = (uint64_t)getpagesize();

	size = (size + page - 1) / page * page;
	void *p = m ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, FD_MEMORY, (off_t)at) : MAP_FAILED;
	if (p == MAP_FAILED) {
		free(m);
		tell(R_FREE, 0, at, 0);
		return NULL;
	}
	*m = (struct gpu_memory){ p, size, at, 1, NULL };
	in_use += size;
	pthread_mutex_lock(&mem_lock);
	m->next = memories;
	memories = m;
	pthread_mutex_unlock(&mem_lock);
	return m;
}

struct gpu_memory *gpu_memory_new(uint64_t size, int commands)
{
	uint64_t at;

	pthread_mutex_lock(&ask_lock);
	pthread_mutex_lock(&place_lock);
	answered = 0;
	tell(R_ALLOC, 0, size, (uint64_t)!!commands);
	while (!answered)
		pthread_cond_wait(&place_cond, &place_lock);
	at = place;
	pthread_mutex_unlock(&place_lock);
	pthread_mutex_unlock(&ask_lock);
	return at == NOWHERE ? NULL : map_place(at, size);
}

struct gpu_memory *gpu_memory_ref(struct gpu_memory *m)
{
	pthread_mutex_lock(&mem_lock);
	m->refs++;
	pthread_mutex_unlock(&mem_lock);
	return m;
}

void gpu_memory_free(struct gpu_memory *m)
{
	int left;

	if (!m)
		return;
	pthread_mutex_lock(&mem_lock);
	left = --m->refs;
	for (struct gpu_memory **p = &memories; !left && *p; p = &(*p)->next)
		if (*p == m) {
			*p = m->next;
			break;
		}
	pthread_mutex_unlock(&mem_lock);
	if (left)
		return;
	munmap(m->at, m->size);
	in_use -= m->size;
	tell(R_FREE, 0, m->place, 0);
	free(m);
}

struct gpu_memory *gpu_memory_at(const void *at)
{
	struct gpu_memory *m;

	pthread_mutex_lock(&mem_lock);
	for (m = memories; m && m->at != at; m = m->next)
		;
	pthread_mutex_unlock(&mem_lock);
	return m;
}

struct gpu_memory *gpu_memory_of(uint32_t resource)
{
	struct gpu_memory *m = NULL;

	pthread_mutex_lock(&mem_lock);
	for (struct named *n = names; n && !m; n = n->next)
		if (n->resource == resource) {
			m = n->m;
			m->refs++;
		}
	pthread_mutex_unlock(&mem_lock);
	return m;
}

/* Takes over the caller's reference */
static void name_memory(uint32_t resource, struct gpu_memory *m)
{
	struct named *n = malloc(sizeof(*n));

	if (!n)
		exit(1);
	pthread_mutex_lock(&mem_lock);
	*n = (struct named){ resource, m, names };
	names = n;
	pthread_mutex_unlock(&mem_lock);
}

static void unname_memory(uint32_t resource)
{
	struct named *found = NULL;

	pthread_mutex_lock(&mem_lock);
	for (struct named **p = &names; *p; p = &(*p)->next)
		if ((*p)->resource == resource) {
			found = *p;
			*p = found->next;
			break;
		}
	pthread_mutex_unlock(&mem_lock);
	if (found)
		gpu_memory_free(found->m);
	free(found);
}

/* Memory that only the GPU uses is the Mac's, beyond the machine's: for all
 * of the machine's programs together a quarter of what the Mac has */
static _Atomic uint64_t *usage;
static uint32_t slot;

uint64_t gpu_own_limit(void)
{
	static _Atomic uint64_t most;
	uint64_t all = 0;
	size_t n = sizeof(all);

	if (!most && !sysctlbyname("hw.memsize", &all, &n, NULL, 0))
		most = all / 4;
	return most;
}

uint64_t gpu_own_used(void)
{
	uint64_t all = 0;

	for (int i = 0; i < MAX_CONTEXTS; i++)
		all += usage[i];
	return all;
}

int gpu_own_more(uint64_t size)
{
	static _Atomic int said;

	if (size <= gpu_own_limit()) {
		usage[slot] += size;
		if (gpu_own_used() <= gpu_own_limit())
			return 1;
		usage[slot] -= size;
	}
	if (!said++)
		fprintf(stderr, "liberoxs: no more memory for the GPU: it can have a quarter of the Mac's, %llu MB\n",
			(unsigned long long)(gpu_own_limit() >> 20));
	return 0;
}

void gpu_own_less(uint64_t size)
{
	usage[slot] -= size;
}

/* ---- what the machine asks ---- */

static void retire(uint32_t ctx, uint32_t ring, uint64_t fence)
{
	(void)ctx;
	tell(R_RETIRE, ring, fence, 0);
}

static void create(const struct msg *m)
{
	struct virgl_resource_vulkan_info info;
	enum virgl_resource_fd_type type;
	uint32_t map = 0;
	int fd = -1;

	gpu_exported = NULL;
	if (!vkr_renderer_create_resource(CONTEXT, m->id, m->a, m->b, (uint32_t)m->c, &type, &fd, &map, &info) ||
	    !gpu_exported) {
		tell(R_CREATED, m->id, NOWHERE, 0);
		return;
	}
	if (fd >= 0)
		close(fd);
	name_memory(m->id, gpu_memory_ref(gpu_exported));
	tell(R_CREATED, m->id, gpu_exported->place, map);
}

static void import(const struct msg *m)
{
	struct gpu_memory *mem = map_place(m->a, m->b);
	int fd;

	if (!mem)
		return;
	name_memory(m->id, mem);
	fd = m->c ? -1 : gpu_token();
	if (fd >= 0 && !vkr_renderer_import_resource(CONTEXT, m->id, VIRGL_RESOURCE_FD_DMABUF, fd, m->b))
		close(fd);
}

/* 0, or the program does not keep to the rules */
static int job(const struct msg *m, void *p)
{
	switch (m->type) {
	case R_START:
		if (m->id >= MAX_CONTEXTS)
			return -1;
		slot = m->id;
		return !vkr_renderer_create_context(CONTEXT, VIRGL_RENDERER_CAPSET_VENUS, (uint32_t)m->len, p);
	case R_SUBMIT:
		return !vkr_renderer_submit_cmd(CONTEXT, p, (uint32_t)m->len);
	case R_FENCE:
		return !vkr_renderer_submit_fence(CONTEXT, VIRGL_RENDERER_FENCE_FLAG_MERGEABLE, m->id, m->a);
	case R_CREATE:
		create(m);
		return 0;
	case R_IMPORT:
		import(m);
		return 0;
	case R_UNREF:
		vkr_renderer_destroy_resource(CONTEXT, m->id);
		unname_memory(m->id);
		return 0;
	}
	return -1;
}

struct job {
	struct msg m;
	struct job *next;
	uint8_t p[] __attribute__((aligned(16)));
};
static struct job *first, **last = &first;
static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_cond = PTHREAD_COND_INITIALIZER;

/* These may wait for memory, so someone else reads. */
static void *worker(void *unused)
{
	pthread_setname_np("commands");
	while (1) {
		pthread_mutex_lock(&job_lock);
		while (!first)
			pthread_cond_wait(&job_cond, &job_lock);
		struct job *j = first;
		first = j->next;
		if (!first)
			last = &first;
		pthread_mutex_unlock(&job_lock);
		if (job(&j->m, j->p)) {
			fprintf(stderr, "lxrender: a program's drawing ends, as command %u failed\n", j->m.type);
			_exit(1);
		}
		free(j);
	}
	return unused;
}

static int take(void *to, size_t n)
{
	for (size_t at = 0; at < n;) {
		ssize_t r = read(FD_DEVICE, (char *)to + at, n - at);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return -1;
		at += (size_t)r;
	}
	return 0;
}

static void logged(enum virgl_log_level_flags level, const char *message, void *data)
{
	(void)data;
	if (level >= VIRGL_LOG_LEVEL_WARNING || getenv("LIBEROXS_GPU_LOG"))
		fprintf(stderr, "lxrender: %s", message);
}

/*
 * Programs in the machine can tell a driver on the Mac a lot. So from here on
 * this process can reach the GPU, the system's own files and Metal's cache of
 * compiled shaders, and nothing else: no file of the user's, no network, no
 * other program. (The C function is old and marked as such, but it is what
 * macOS has for a program that is no app.)
 */
bool _set_user_dir_suffix(const char *);	/* libSystem; in no header */

static const char *sandbox(void)
{
	static const char rules[] =
		"(version 1)(deny default)"
		"(allow file-read-metadata)"
		"(allow file-read* file-map-executable (subpath \"/System\") (subpath \"/usr/lib\") (subpath \"/usr/share\"))"
		"(define cache (subpath \"%s\"))"
		"(allow file-read* file-write* cache)"
		/* for the system's compiler, which puts shaders there */
		"(allow file-issue-extension (require-all cache (extension-class \"com.apple.app-sandbox.read-write\")))"
		"(allow sysctl-read)"
		"(allow process-info* (target self))"
		"(allow iokit-get-properties)"
		"(allow iokit-open (iokit-user-client-class %s))"
		"(allow mach-lookup %s)";
	char cache[PATH_MAX], real[PATH_MAX], *all = NULL, *err = NULL;

	if (!confstr(_CS_DARWIN_USER_CACHE_DIR, cache, sizeof(cache)) || !realpath(cache, real))
		return "no cache directory";
	if (strpbrk(real, "\"\\") || !strstr(real, "/lxrender"))
		return "no cache directory";
	if (asprintf(&all, rules, real,
		     "\"AGXDeviceUserClient\" \"AGXSharedUserClient\" \"IOSurfaceRootUserClient\"",
		     "(xpc-service-name \"com.apple.MTLCompilerService\") (global-name \"com.apple.logd\")") < 0)
		return "no memory";
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
	if (sandbox_init(all, 0, &err))
		return err ? err : "it does not start";
#pragma clang diagnostic pop
	free(all);
	return NULL;
}

int main(int argc, char **argv)
{
	static const struct vkr_renderer_callbacks cbs = { logged, retire };
	const char *why;
	struct msg m;
	pthread_t t;

	if (argc != 3) {
		fprintf(stderr, "lxrender is started by liberoxs\n");
		return 2;
	}
	const char *driver = argv[1];
	uint64_t most = strtoull(argv[2], NULL, 10);
	/* A cache of our own: what others load is not for us to write */
	_set_user_dir_suffix("lxrender");
	signal(SIGPIPE, SIG_IGN);
	signal(SIGINT, SIG_IGN);
	limit = most;
	usage = mmap(NULL, MAX_CONTEXTS * 8, PROT_READ | PROT_WRITE, MAP_SHARED, FD_USAGE, 0);
	if (usage == MAP_FAILED)
		return 1;
	if ((why = vulkan_load(driver)) || !vkr_renderer_init(VKR_RENDERER_THREAD_SYNC | VKR_RENDERER_ASYNC_FENCE_CB, &cbs)) {
		fprintf(stderr, "lxrender: %s: %s\n", driver, why ? why : "the renderer does not start");
		return 1;
	}
	if ((why = sandbox())) {
		fprintf(stderr, "lxrender: sandbox: %s\n", why);
		return 1;
	}
	uint8_t caps[256];
	m = (struct msg){ .type = R_HELLO, .len = vkr_get_capset(NULL, 0) };
	if (m.len > sizeof(caps) || vkr_get_capset(caps, 0) != m.len ||
	    write(FD_DEVICE, &m, sizeof(m)) != sizeof(m) || write(FD_DEVICE, caps, m.len) != (ssize_t)m.len)
		return 1;
	pthread_create(&t, NULL, worker, NULL);
	while (!take(&m, sizeof(m)) && m.len <= 256u << 20) {
		struct job *j;

		if (m.type == R_PLACE) {
			pthread_mutex_lock(&place_lock);
			place = m.a;
			answered = 1;
			pthread_cond_signal(&place_cond);
			pthread_mutex_unlock(&place_lock);
			continue;
		}
		j = malloc(sizeof(*j) + m.len);
		if (!j || take(j->p, m.len))
			break;
		j->m = m;
		j->next = NULL;
		pthread_mutex_lock(&job_lock);
		*last = j;
		last = &j->next;
		pthread_cond_signal(&job_cond);
		pthread_mutex_unlock(&job_lock);
	}
	_exit(0);	/* kgpu.c takes the memory back */
}
