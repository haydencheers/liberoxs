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
/* under the lock; [0] what Windows plays, [1] what it records */
static struct stream {
	int16_t *buffer;
	uint32_t size, period;	/* bytes */
	int running;
	uint64_t start_gen;
	uint32_t at;		/* the period in hand: its offset */
	uint64_t since, ends;	/* when it began and when it ends (mach_absolute_time); 0: not yet */
} streams[2];
static enum { MIC_NONE, MIC_MAC, MIC_FILE } mic;
static int16_t (*mic_file)[2];
static uint32_t mic_frames, mic_at;

static _Atomic uint32_t gain[2] = { 65536, 65536 };	/* 16.16 */
static _Atomic int ended[2];	/* periods the kernel has not been told of */
static struct { uint64_t periods, late, lost, recorded; double worst_ms, ready; } st;

static int waiting(void)
{
	return atomic_load_explicit(&ended[0], memory_order_relaxed) != 0 || atomic_load_explicit(&ended[1], memory_order_relaxed) != 0;
}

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

/* the player and recorder, started when Windows first plays or records something */
static void start_helper(void)	/* under the lock */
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

static void on_time(void)
{
	/* macOS' own class for sound: woken on time */
	double ms = ticks_per_s() / 1000;
	thread_time_constraint_policy_data_t p = { (uint32_t)(10 * ms), (uint32_t)(0.5 * ms), (uint32_t)(2 * ms), 1 };
	thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}

static uint64_t period_ticks(const struct stream *s, double slower)
{
	return (uint64_t)(s->period / 4 * ticks_per_s() / KSOUND_RATE * slower);
}

static void tell_helper(const char *what)
{
	if (helper >= 0 && write(helper, what, 1) < 0) { /* full: it is awake already; or gone */ }
}

static void *clock_thread(void *arg)
{
	(void)arg;
	struct stream *s = &streams[0];
	double ms = ticks_per_s() / 1000;
	on_time();
	pthread_mutex_lock(&lock);
	for (;;) {
		if (!s->running) {
			if (ring) atomic_store(&ring->playing, 0);
			if (wav) { wav_header(); fflush(wav); }
			while (!s->running) pthread_cond_wait(&change, &lock);
			if (!wav) start_helper();
			if (ring) atomic_store(&ring->playing, 1);
			tell_helper("p");
		}
		uint64_t gen = s->start_gen;
		if (!s->ends) {	/* just started: begin when the Mac does, or its first sounds pile up and all is late */
			for (int i = 0; !wav && ring && s->running && gen == s->start_gen && i < 1000 && !atomic_load(&ring->awake); i++) {
				pthread_mutex_unlock(&lock);
				usleep(1000);
				pthread_mutex_lock(&lock);
			}
			if (!s->running || gen != s->start_gen) continue;
			s->since = mach_absolute_time();
			s->ends = s->since + period_ticks(s, 1);
		}
		uint64_t until = s->ends;
		pthread_mutex_unlock(&lock);
		mach_wait_until(until);
		double late = (double)(int64_t)(mach_absolute_time() - until) / ms;
		pthread_mutex_lock(&lock);
		if (!s->running || gen != s->start_gen) continue;
		if (late > 2) st.late++;
		if (late > st.worst_ms) st.worst_ms = late;
		out(s->buffer + s->at / 2, s->period / 4);
		st.periods++;
		s->at = (s->at + s->period) % s->size;
		s->since = s->ends;
		s->ends += period_ticks(s, pace());
		/* the Mac slept, or was stopped: do not play the past at once */
		if (late > 200) { s->since = mach_absolute_time(); s->ends = s->since + period_ticks(s, 1); }
		atomic_fetch_add(&ended[0], 1);
		kirq_raise(KIRQ_SOUND_LINE);
	}
	return NULL;
}

/* the next frames of what is recorded; silence for what has not come */
static void record(int16_t *to, uint32_t frames)
{
	memset(to, 0, frames * 4);
	if (mic == MIC_FILE) {
		for (uint32_t i = 0; i < frames; i++, mic_at = (mic_at + 1) % mic_frames) memcpy(to + 2 * i, mic_file[mic_at], 4);
		return;
	}
	if (!ring) return;
	uint64_t r = atomic_load(&ring->in_read), w = atomic_load(&ring->in_written);
	if (w - r > KSOUND_RATE / 10) r = w - 2 * KSOUND_AHEAD;	/* over 100 ms behind: the latest */
	uint32_t n = w - r < frames ? (uint32_t)(w - r) : frames;
	for (uint32_t i = 0; i < n; i++) memcpy(to + 2 * i, ring->in[(r + i) % KSOUND_RING], 4);
	atomic_store(&ring->in_read, r + n);
}

static void *record_thread(void *arg)
{
	(void)arg;
	struct stream *s = &streams[1];
	on_time();
	pthread_mutex_lock(&lock);
	for (;;) {
		if (!s->running) {
			if (ring && atomic_exchange(&ring->recording, 0)) tell_helper("r");	/* and the Mac's microphone goes off */
			while (!s->running) pthread_cond_wait(&change, &lock);
			if (mic == MIC_MAC) start_helper();
			if (mic == MIC_MAC && ring) {
				atomic_store(&ring->in_read, atomic_load(&ring->in_written));
				atomic_store(&ring->recording, 1);
				tell_helper("r");
			}
		}
		uint64_t gen = s->start_gen;
		if (!s->ends) {
			s->since = mach_absolute_time();
			s->ends = s->since + period_ticks(s, 1);
		}
		uint64_t until = s->ends;
		pthread_mutex_unlock(&lock);
		mach_wait_until(until);
		pthread_mutex_lock(&lock);
		if (!s->running || gen != s->start_gen) continue;
		record(s->buffer + s->at / 2, s->period / 4);
		st.recorded++;
		s->at = (s->at + s->period) % s->size;
		/* the Mac's microphone has a clock of its own: up to 0.5% to keep a little in hand */
		double e = 0;
		if (mic == MIC_MAC && ring) {
			e = ((double)(int64_t)(atomic_load(&ring->in_written) - atomic_load(&ring->in_read)) - KSOUND_AHEAD) / KSOUND_AHEAD * 0.005;
			e = e > 0.005 ? 0.005 : e < -0.005 ? -0.005 : e;
		}
		s->since = s->ends;
		s->ends += period_ticks(s, 1 - e);
		if ((int64_t)(mach_absolute_time() - s->ends) > (int64_t)(ticks_per_s() / 5)) s->ends = 0;	/* the Mac slept */
		atomic_fetch_add(&ended[1], 1);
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
	if (op == 7) {	/* periods ended: played, and recorded << 32 */
		uint64_t played = (uint32_t)atomic_exchange(&ended[0], 0);
		return (int64_t)(played | (uint64_t)atomic_exchange(&ended[1], 0) << 32);
	}
	if (op == 6) {
		atomic_store(&gain[0], to_gain((int64_t)a));
		atomic_store(&gain[1], to_gain((int64_t)b));
		return 0;
	}
	if (op == 17) return mic == MIC_NONE ? -1 : 0;
	int which = op > 16;	/* 18 to 21: as 2 to 5, of the recording */
	if (which) op -= 16;
	if (which && mic == MIC_NONE) return -1;
	struct stream *s = &streams[which];
	pthread_mutex_lock(&lock);
	switch (op) {
	case 1: break;
	case 2:
		s->running = 0;
		s->size = (uint32_t)b;
		s->period = (uint32_t)(b >> 32);
		s->buffer = a ? km_va(a >> 12) : NULL;
		if (!a || !s->period || s->size % s->period || s->period % 4) s->size = s->period = 0;
		break;
	case 3:
		if (!s->size) { r = -1; break; }
		s->at = 0;
		s->since = s->ends = 0;
		s->start_gen++;
		s->running = 1;
		pthread_cond_broadcast(&change);
		break;
	case 4: s->running = 0; atomic_store(&ended[which], 0); break;
	case 5:
		if (s->running && s->ends) {
			uint64_t now = mach_absolute_time();
			double f = now <= s->since ? 0 : (double)(now - s->since) / (double)(s->ends - s->since);
			uint32_t in = (uint32_t)(f * (s->period / 4)) * 4;
			r = s->at + (in >= s->period ? s->period - 4 : in);
		}
		break;
	default: r = -1;
	}
	pthread_mutex_unlock(&lock);
	return r;
}

/* the data of a WAV file that is 48 kHz, 16-bit, stereo */
static int read_wav(const char *name)
{
	FILE *f = fopen(name, "rb");
	uint8_t h[12], c[8];
	if (!f || fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) goto bad;
	while (fread(c, 1, 8, f) == 8) {
		uint32_t n = c[4] | c[5] << 8 | c[6] << 16 | (uint32_t)c[7] << 24;
		if (memcmp(c, "data", 4)) { fseek(f, n + (n & 1), SEEK_CUR); continue; }
		if (n < 4 || n > 100u << 20 || !(mic_file = malloc(n)) || fread(mic_file, 1, n, f) != n) goto bad;
		mic_frames = n / 4;
		fclose(f);
		return 1;
	}
bad:
	fprintf(stderr, "sound: %s: not a WAV file that can be the microphone\n", name);
	if (f) fclose(f);
	return 0;
}

void ksound_init(void)
{
	const char *s = getenv("LIBEROXS_SOUND"), *g = getenv("LIBEROXS_GUI"), *m = getenv("LIBEROXS_MICROPHONE");
	int headless = g && !strcmp(g, "headless");
	if ((s && !strcmp(s, "none")) || (!s && headless)) return;
	if (s && *s) {
		if (!(wav = fopen(s, "wb"))) { perror(s); return; }
		wav_header();
	}
	/* never the Mac's own microphone for a run that is not heard */
	if (m && *m) mic = strcmp(m, "0") && strcmp(m, "none") && read_wav(m) ? MIC_FILE : MIC_NONE;
	else mic = wav || headless ? MIC_NONE : MIC_MAC;
	present = 1;
	kirq_level(KIRQ_SOUND_LINE, waiting);
	pthread_t t;
	pthread_create(&t, NULL, clock_thread, NULL);
	pthread_detach(t);
	if (mic != MIC_NONE) {
		pthread_create(&t, NULL, record_thread, NULL);
		pthread_detach(t);
	}
}

void ksound_report(void)
{
	if (st.recorded) fprintf(stderr, "sound: %llu periods recorded\n", (unsigned long long)st.recorded);
	if (!st.periods) return;
	if (wav) { wav_header(); fflush(wav); }
	fprintf(stderr, "sound: %llu periods played, %llu taken over 2 ms late (worst %.1f ms), %llu lost; %llu gaps at the Mac, %.0f ms kept ready\n",
		(unsigned long long)st.periods, (unsigned long long)st.late, st.worst_ms, (unsigned long long)st.lost,
		ring ? (unsigned long long)atomic_load(&ring->gaps) : 0ULL, st.ready * 1000 / KSOUND_RATE);
}
