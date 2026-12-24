// SPDX-License-Identifier: GPL-3.0-or-later
/* lxsound FD: play liberoxs' sound on the Mac's default output, and record from its input.
 *
 * A program of its own, so that macOS' sound framework stays out of the
 * process that is Windows' kernel. FD is the ring shared with kstart
 * (ksound.h). Standard input is a pipe from it: 'p' when Windows starts to
 * play, 'r' when it starts or stops recording, the end when kstart has gone.
 * The Mac's microphone is open only while Windows records.
 */
#include "ksound.h"
#include <AudioToolbox/AudioToolbox.h>
#include <dispatch/dispatch.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define FRAMES 480	/* 10 ms */
#define BUFFERS 3

static struct ksound_ring *ring;
static AudioQueueRef queue;
static AudioQueueBufferRef buffers[BUFFERS];
static dispatch_queue_t work;
static int flowing, running, quiet;

static void fill(void *arg, AudioQueueRef q, AudioQueueBufferRef b)
{
	(void)arg;
	int16_t (*to)[2] = b->mAudioData;
	uint64_t r = atomic_load(&ring->read), w = atomic_load(&ring->written);
	uint32_t n = 0, have = (uint32_t)(w - r);
	/* after a gap, first gather a little: one gap, not many */
	if (!flowing && have >= KSOUND_AHEAD) flowing = 1;
	if (!flowing && have && !atomic_load(&ring->playing)) flowing = 1;	/* a short sound's end */
	if (flowing) {
		n = have < FRAMES ? have : FRAMES;
		for (uint32_t i = 0; i < n; i++) memcpy(to[i], ring->frame[(r + i) % KSOUND_RING], 4);
		atomic_store(&ring->read, r + n);
		if (n < FRAMES) {
			flowing = 0;
			if (atomic_load(&ring->playing)) atomic_fetch_add(&ring->gaps, 1);
		}
	}
	memset(to[n], 0, (FRAMES - n) * 4);
	if (running) atomic_store(&ring->awake, 1);
	quiet = n ? 0 : quiet + 1;
	b->mAudioDataByteSize = FRAMES * 4;
	AudioQueueEnqueueBuffer(q, b, 0, NULL);
	if (quiet > 200 && !atomic_load(&ring->playing)) {	/* 2 s of nothing: let the Mac's sound rest */
		atomic_store(&ring->awake, 0);
		AudioQueuePause(q);
		running = 0;
	}
}

static AudioQueueRef input;

static void heard(AudioQueueRef q, AudioQueueBufferRef b)
{
	const int16_t (*from)[2] = b->mAudioData;
	uint32_t n = b->mAudioDataByteSize / 4;
	uint64_t w = atomic_load(&ring->in_written);
	for (uint32_t i = 0; i < n; i++) memcpy(ring->in[(w + i) % KSOUND_RING], from[i], 4);
	atomic_store(&ring->in_written, w + n);
	if (atomic_load(&ring->recording)) AudioQueueEnqueueBuffer(q, b, 0, NULL);
}

static void record(const AudioStreamBasicDescription *d)	/* on the work queue */
{
	int wanted = atomic_load(&ring->recording) != 0;
	if (wanted == (input != NULL)) return;
	if (!wanted) {
		AudioQueueDispose(input, true);
		input = NULL;
		return;
	}
	OSStatus e = AudioQueueNewInputWithDispatchQueue(&input, d, 0, work,
		^(AudioQueueRef q, AudioQueueBufferRef b, const AudioTimeStamp *t, UInt32 n, const AudioStreamPacketDescription *p) {
			(void)t; (void)n; (void)p;
			heard(q, b);
		});
	for (int i = 0; !e && i < BUFFERS; i++) {
		AudioQueueBufferRef b;
		e = AudioQueueAllocateBuffer(input, FRAMES * 4, &b);
		if (!e) e = AudioQueueEnqueueBuffer(input, b, 0, NULL);
	}
	if (!e) e = AudioQueueStart(input, NULL);
	if (e) {	/* no microphone, or not allowed: Windows records silence */
		fprintf(stderr, "lxsound: the Mac's microphone cannot be used (%d)\n", (int)e);
		if (input) AudioQueueDispose(input, true);
		input = NULL;
	}
}

static void check(OSStatus e, const char *what)
{
	if (e) { fprintf(stderr, "lxsound: %s failed (%d)\n", what, (int)e); exit(1); }
}

int main(int argc, char **argv)
{
	if (argc < 2) return 2;
	ring = mmap(NULL, sizeof *ring, PROT_READ | PROT_WRITE, MAP_SHARED, atoi(argv[1]), 0);
	if (ring == MAP_FAILED) { perror("lxsound"); return 1; }
	static AudioStreamBasicDescription d;
	d = (AudioStreamBasicDescription){ .mSampleRate = KSOUND_RATE, .mFormatID = kAudioFormatLinearPCM,
		.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
		.mBytesPerPacket = 4, .mFramesPerPacket = 1, .mBytesPerFrame = 4, .mChannelsPerFrame = 2, .mBitsPerChannel = 16 };
	work = dispatch_queue_create("lxsound", dispatch_queue_attr_make_with_qos_class(NULL, QOS_CLASS_USER_INTERACTIVE, 0));
	check(AudioQueueNewOutputWithDispatchQueue(&queue, &d, 0, work, ^(AudioQueueRef q, AudioQueueBufferRef b) { fill(NULL, q, b); }), "opening the Mac's sound");
	for (int i = 0; i < BUFFERS; i++) {
		check(AudioQueueAllocateBuffer(queue, FRAMES * 4, &buffers[i]), "a sound buffer");
		dispatch_sync(work, ^{ fill(NULL, queue, buffers[i]); });
	}
	char c;
	while (read(0, &c, 1) == 1)
		dispatch_sync(work, ^{
			if (c == 'r') { record(&d); return; }
			quiet = 0;
			if (!running) {
				OSStatus e = AudioQueueStart(queue, NULL);
				if (e) fprintf(stderr, "lxsound: starting the Mac's sound failed (%d)\n", (int)e);
				else running = 1;
			}
		});
	return 0;
}
