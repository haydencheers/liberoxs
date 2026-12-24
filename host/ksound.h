// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: the sound card behind Windows' driver (ksound.c), and the ring it
// shares with the program that plays (lxsound.c).
#pragma once
#include <stdint.h>

#define KSOUND_RATE 48000		/* 16-bit stereo: 4 bytes a frame */
#define KSOUND_RING 65536u		/* frames: 1.4 s */
#define KSOUND_AHEAD 1200		/* frames kept ready for the Mac: 25 ms */
struct ksound_ring {
	_Atomic uint64_t written, read;	/* frames, ever */
	_Atomic uint64_t gaps;		/* times the Mac wanted sound and none was ready while Windows played */
	_Atomic uint32_t playing;	/* Windows is playing */
	_Atomic uint32_t awake;		/* the Mac's sound is running (it takes a moment to start) */
	int16_t frame[KSOUND_RING][2];
	/* the microphone, the other way */
	_Atomic uint64_t in_written, in_read;
	_Atomic uint32_t recording;	/* Windows is recording */
	int16_t in[KSOUND_RING][2];
};

/* LIBEROXS_SOUND=none: no sound card; =FILE.wav: into the file, nothing is heard.
 * LIBEROXS_MICROPHONE=0: no microphone; =FILE.wav (48 kHz 16-bit stereo): that, over and over, instead of the Mac's.
 * Unset, it is the Mac's, when the speakers are; macOS asks its user first */
void ksound_init(void);
int64_t ksound_call(uint64_t op, uint64_t a, uint64_t b);	/* brk #0x5ecc from the driver (overlay lxaudio.cpp) */
void ksound_report(void);
