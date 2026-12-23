// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: the sound card.
 *
 * Windows' mixer writes into a small ring of two periods (10 ms each) in the
 * kernel's RAM, and expects a chip to read it at a steady pace and to raise an
 * interrupt at the end of each period. The clock thread here is that chip: at
 * the end of each period it takes that period's sound, puts it in a larger ring
 * shared with lxsound (host/lxsound.c), which plays it, and raises the line.
 *
 * The Mac's speakers have a clock of their own. The thread watches how much
 * sound is ready in the shared ring and runs up to 0.5% faster or slower to
 * keep it at KSOUND_AHEAD.
 */
#include "ksound.h"
#include "kirq.h"
#include "kmem.h"
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int present, helper = -1;	/* helper: the pipe that wakes lxsound, and ends it when we end */
static struct ksound_ring *ring;
static FILE *wav;
static uint64_t wav_frames;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t change = PTHREAD_COND_INITIALIZER;
/* under the lock */
static const int16_t *buffer;
static uint32_t size, period;	/* bytes */
static int running;
static uint64_t start_gen;
static uint32_t at;		/* the period being read: its offset */
static uint64_t since, ends;	/* when it began and when it ends (mach_absolute_time); 0: not yet */

static _Atomic uint32_t gain[2] = { 65536, 65536 };	/* 16.16 */
static _Atomic int ended;	/* periods the kernel has not been told of */
static struct { uint64_t periods, late, lost; double worst_ms, ready; } st;

static int waiting(void) { return atomic_load_explicit(&ended, memory_order_relaxed) != 0; }

static double ticks_per_s(void)
{
	static double t;
	if (!t) { mach_timebase_info_data_t i; mach_timebase_info(&i); t = 1e9 * i.denom / i.numer; }
	return t;
}

static void le(uint8_t *p, uint32_t v, int n) { while (n--) { *p++ = (uint8_t)v; v >>= 8; } }

static void wav_header(void)
{
	uint8_t h[44] = "RIFF....WAVEfmt ";
	uint32_t bytes = (uint32_t)(wav_frames * 4);
	le(h + 4, bytes + 36, 4); le(h + 16, 16, 4); le(h + 20, 1, 2); le(h + 22, 2, 2);
	le(h + 24, KSOUND_RATE, 4); le(h + 28, KSOUND_RATE * 4, 4); le(h + 32, 4, 2); le(h + 34, 16, 2);
	memcpy(h + 36, "data", 4); le(h + 40, bytes, 4);
	rewind(wav);
	fwrite(h, 1, sizeof h, wav);
	fseek(wav, 0, SEEK_END);
}

/* the player, started when Windows first plays something */
static void start_helper(void)
{
	static int tried;
	if (tried) return;
	tried = 1;
	char name[64], self[1024], path[1100], a1[16];
	uint32_t n = sizeof self;
	snprintf(name, sizeof name, "/liberoxs-sound-%d", (int)getpid());
	int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600), p[2];
	if (fd < 0) { perror("sound: shared memory"); return; }
	shm_unlink(name);
	void *m = ftruncate(fd, sizeof *ring) ? MAP_FAILED : mmap(NULL, sizeof *ring, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED || pipe(p)) { perror("sound: shared memory"); close(fd); return; }
	fcntl(p[1], F_SETFD, FD_CLOEXEC);
	fcntl(p[1], F_SETFL, O_NONBLOCK);
	if (_NSGetExecutablePath(self, &n)) return;
	char *slash = strrchr(self, '/');
	if (slash) *slash = 0;
	snprintf(path, sizeof path, "%s/lxsound", self);
	snprintf(a1, sizeof a1, "%d", fd);
	fcntl(fd, F_SETFD, 0);
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, p[0], 0);
	posix_spawn_file_actions_addclose(&fa, p[0]);
	char *argv[] = { path, a1, NULL };
	extern char **environ;
	pid_t pid;
	int e = posix_spawn(&pid, path, &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	close(p[0]);
	close(fd);
	if (e) { fprintf(stderr, "sound: %s: %s\n", path, strerror(e)); close(p[1]); return; }
	signal(SIGPIPE, SIG_IGN);
	helper = p[1];
	ring = m;
}

static void out(const int16_t *s, uint32_t frames)
{
	static int16_t t[65536][2];
	uint32_t l = atomic_load(&gain[0]), r = atomic_load(&gain[1]);
	if (frames > 65536) return;
	for (uint32_t i = 0; i < frames; i++) {
		t[i][0] = (int16_t)(((int64_t)s[2 * i] * l) >> 16);
		t[i][1] = (int16_t)(((int64_t)s[2 * i + 1] * r) >> 16);
	}
	if (wav) { fwrite(t, 4, frames, wav); wav_frames += frames; }
	if (!ring) return;
	uint64_t w = atomic_load(&ring->written), done = atomic_load(&ring->read);
	if (w + frames - done > KSOUND_RING) { st.lost++; return; }	/* lxsound does not play */
	for (uint32_t i = 0; i < frames; i++) memcpy(ring->frame[(w + i) % KSOUND_RING], t[i], 4);
	atomic_store(&ring->written, w + frames);
}

/* how long the next period lasts, in ticks: 1 = as it should be */
static double pace(void)
{
	static double level = KSOUND_AHEAD;
	if (!ring) return 1;
	int64_t now = (int64_t)(atomic_load(&ring->written) - atomic_load(&ring->read));
	level += ((double)now - level) * 0.05;	/* the Mac takes it in lumps: the average */
	st.ready = level;
	double e = (level - KSOUND_AHEAD) / KSOUND_AHEAD * 0.005;
	return 1 + (e > 0.005 ? 0.005 : e < -0.005 ? -0.005 : e);
}

static void *clock_thread(void *arg)
{
	(void)arg;
	/* macOS' own class for sound: woken on time */
	double ms = ticks_per_s() / 1000;
	thread_time_constraint_policy_data_t p = { (uint32_t)(10 * ms), (uint32_t)(0.5 * ms), (uint32_t)(2 * ms), 1 };
	thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT);

	pthread_mutex_lock(&lock);
	for (;;) {
		if (!running) {
			if (ring) atomic_store(&ring->playing, 0);
			if (wav) { wav_header(); fflush(wav); }
			while (!running) pthread_cond_wait(&change, &lock);
			if (!wav) start_helper();
			if (ring) atomic_store(&ring->playing, 1);
			if (helper >= 0 && write(helper, "", 1) < 0) { /* full: it is awake already; or gone */ }
		}
		uint64_t gen = start_gen;
		if (!ends) {	/* just started: begin when the Mac does, or its first sounds pile up and all is late */
			for (int i = 0; ring && running && gen == start_gen && i < 1000 && !atomic_load(&ring->awake); i++) {
				pthread_mutex_unlock(&lock);
				usleep(1000);
				pthread_mutex_lock(&lock);
			}
			if (!running || gen != start_gen) continue;
			since = mach_absolute_time();
			ends = since + (uint64_t)(period / 4 * ticks_per_s() / KSOUND_RATE);
		}
		uint64_t until = ends;
		pthread_mutex_unlock(&lock);
		mach_wait_until(until);
		double late = (double)(int64_t)(mach_absolute_time() - until) / ms;
		pthread_mutex_lock(&lock);
		if (!running || gen != start_gen) continue;
		if (late > 2) st.late++;
		if (late > st.worst_ms) st.worst_ms = late;
		out(buffer + at / 2, period / 4);
		st.periods++;
		at = (at + period) % size;
		since = ends;
		ends += (uint64_t)(period / 4 * ticks_per_s() / KSOUND_RATE * pace());
		/* the Mac slept, or was stopped: do not play the past at once */
		if (late > 200) { since = mach_absolute_time(); ends = since + (uint64_t)(period / 4 * ticks_per_s() / KSOUND_RATE); }
		atomic_fetch_add(&ended, 1);
		kirq_raise(KIRQ_SOUND_LINE);
	}
	return NULL;
}

static uint32_t to_gain(int64_t v)	/* 1/65536 dB */
{
	return v <= -190 * 65536 ? 0 : v >= 0 ? 65536 : (uint32_t)lrint(65536 * pow(10, (double)v / 65536 / 20));
}

int64_t ksound_call(uint64_t op, uint64_t a, uint64_t b)
{
	int64_t r = 0;
	if (!present) return -1;
	if (op == 7) return atomic_exchange(&ended, 0);
	if (op == 6) {
		atomic_store(&gain[0], to_gain((int64_t)a));
		atomic_store(&gain[1], to_gain((int64_t)b));
		return 0;
	}
	pthread_mutex_lock(&lock);
	switch (op) {
	case 1: break;
	case 2:
		running = 0;
		size = (uint32_t)b;
		period = (uint32_t)(b >> 32);
		buffer = a ? km_va(a >> 12) : NULL;
		if (!a || !period || size % period || period % 4) size = period = 0;
		break;
	case 3:
		if (!size) { r = -1; break; }
		at = 0;
		since = ends = 0;
		start_gen++;
		running = 1;
		pthread_cond_signal(&change);
		break;
	case 4: running = 0; atomic_store(&ended, 0); break;
	case 5:
		if (running && ends) {
			uint64_t now = mach_absolute_time();
			double f = now <= since ? 0 : (double)(now - since) / (double)(ends - since);
			uint32_t in = (uint32_t)(f * (period / 4)) * 4;
			r = at + (in >= period ? period - 4 : in);
		}
		break;
	default: r = -1;
	}
	pthread_mutex_unlock(&lock);
	return r;
}

void ksound_init(void)
{
	const char *s = getenv("LIBEROXS_SOUND"), *g = getenv("LIBEROXS_GUI");
	if ((s && !strcmp(s, "none")) || (!s && g && !strcmp(g, "headless"))) return;
	if (s && *s) {
		if (!(wav = fopen(s, "wb"))) { perror(s); return; }
		wav_header();
	}
	present = 1;
	kirq_level(KIRQ_SOUND_LINE, waiting);
	pthread_t t;
	pthread_create(&t, NULL, clock_thread, NULL);
	pthread_detach(t);
}

void ksound_report(void)
{
	if (!st.periods) return;
	if (wav) { wav_header(); fflush(wav); }
	fprintf(stderr, "sound: %llu periods played, %llu taken over 2 ms late (worst %.1f ms), %llu lost; %llu gaps at the Mac, %.0f ms kept ready\n",
		(unsigned long long)st.periods, (unsigned long long)st.late, st.worst_ms, (unsigned long long)st.lost,
		ring ? (unsigned long long)atomic_load(&ring->gaps) : 0ULL, st.ready * 1000 / KSOUND_RATE);
}
