// SPDX-License-Identifier: GPL-3.0-or-later
/* mic.exe: record two seconds, and say what came (tests/mic.py feeds a 1000 Hz tone) */
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#define FRAMES (48000 * 2)
int main(void)
{
	static short data[FRAMES][2];
	WAVEFORMATEX f = { WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0 };
	WAVEINCAPSA caps;
	HWAVEIN in;
	/* the sound service may still be starting */
	for (int i = 0; i < 100 && !waveInGetNumDevs() && !waveOutGetNumDevs(); i++) Sleep(100);
	Sleep(1000);
	printf("devices %u\n", waveInGetNumDevs());
	if (!waveInGetNumDevs()) return 0;
	if (!waveInGetDevCapsA(0, &caps, sizeof caps)) printf("name %s\n", caps.szPname);
	HANDLE done = CreateEventA(NULL, FALSE, FALSE, NULL);
	MMRESULT r = waveInOpen(&in, WAVE_MAPPER, &f, (DWORD_PTR)done, 0, CALLBACK_EVENT);
	if (r) { printf("open %u\n", r); return 1; }
	WAVEHDR h = { .lpData = (char *)data, .dwBufferLength = sizeof data };
	waveInPrepareHeader(in, &h, sizeof h);
	waveInAddBuffer(in, &h, sizeof h);
	DWORD start = GetTickCount();
	waveInStart(in);
	while (!(h.dwFlags & WHDR_DONE) && GetTickCount() - start < 10000) WaitForSingleObject(done, 100);
	DWORD ms = GetTickCount() - start;
	waveInStop(in);
	waveInReset(in);
	int frames = h.dwBytesRecorded / 4, crossings = 0, peak = 0, quiet = 0, run = 0;
	/* from 0.2 s in: the first moment may be silence */
	for (int i = 9600; i < frames; i++) {
		int v = data[i][0];
		if ((v < 0) != (data[i - 1][0] < 0)) crossings++;
		if (v > peak) peak = v;
		if (v > -500 && v < 500) { if (++run == 48) quiet++; } else run = 0;
	}
	printf("frames %d in %lu ms\ntone %d Hz peak %d gaps %d\n", frames, ms,
	       frames > 9600 ? (int)(crossings * 24000LL / (frames - 9600)) : 0, peak, quiet);
	return 0;
}
