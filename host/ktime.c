// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: the Mac's time zone, in Windows' terms.
//
// The name comes from macOS's ICU (Australia/Sydney is "AUS Eastern Standard
// Time" to Windows). The rule for daylight saving is worked out from the
// changes macOS itself has for the coming years: Windows writes one as "the
// first Sunday of October at 2:00", in the local time just before it.
#include "ktime.h"
#include <dlfcn.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static long offset_at(time_t t)
{
	struct tm tm;
	localtime_r(&t, &tm);
	return tm.tm_gmtoff;
}

/* the next change after t (within 400 days), or 0 */
static time_t next_change(time_t t)
{
	long o = offset_at(t);
	for (int d = 1; d <= 400; d++) {
		time_t lo = t + (d - 1) * 86400L, hi = t + d * 86400L;
		if (offset_at(hi) == o) continue;
		while (hi - lo > 1) {
			time_t m = lo + (hi - lo) / 2;
			if (offset_at(m) == o) lo = m; else hi = m;
		}
		return hi;
	}
	return 0;
}

static int month_days(int year, int mon)
{
	static const int n[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	return n[mon] + (mon == 1 && ((year % 4 == 0 && year % 100) || year % 400 == 0));
}

/* one change as a rule; *last stays set while every one seen was the month's last such weekday */
static void rule(time_t t, uint16_t out[8], int *seen, int *last)
{
	time_t local = t + offset_at(t - 1);	/* on the clock just before it */
	struct tm tm;
	gmtime_r(&local, &tm);
	if (tm.tm_mday + 7 <= month_days(tm.tm_year + 1900, tm.tm_mon)) *last = 0;
	if (!(*seen)++) {
		out[0] = 0;	/* every year */
		out[1] = tm.tm_mon + 1;
		out[2] = (tm.tm_mday - 1) / 7 + 1;
		out[3] = tm.tm_hour;
		out[4] = tm.tm_min;
		out[5] = tm.tm_sec;
		out[6] = 0;
		out[7] = tm.tm_wday;
	}
	if (*last) out[2] = 5;
	else if (out[2] == 5) out[2] = 4;
}

static int windows_name(uint16_t *key, int max)
{
	char path[PATH_MAX];
	const char *tz = getenv("TZ"), *id;
	if (tz) id = *tz == ':' ? tz + 1 : *tz ? tz : "UTC";	/* set but empty is UTC */
	else {
		ssize_t n = readlink("/etc/localtime", path, sizeof path - 1);
		if (n <= 0) return 0;
		path[n] = 0;
		if (!(id = strstr(path, "zoneinfo/"))) return 0;
		id += strlen("zoneinfo/");
	}
	void *icu = dlopen("/usr/lib/libicucore.dylib", RTLD_LAZY);
	int32_t (*get)(const uint16_t *, int32_t, uint16_t *, int32_t, int *) = icu ? dlsym(icu, "ucal_getWindowsTimeZoneID") : NULL;
	uint16_t wide[128];
	int32_t n = 0;
	int error = 0;
	if (!get) return 0;
	for (; id[n] && n < 127; n++) wide[n] = (uint8_t)id[n];
	int32_t got = get(wide, n, key, max - 1, &error);
	if (error > 0 || got <= 0 || got >= max) return 0;
	key[got] = 0;
	return 1;
}

void ktime_zone_get(ktime_zone *z)
{
	time_t now = time(NULL), t = now;
	long standard = offset_at(now), daylight = standard;
	int seen_s = 0, seen_d = 0, last_s = 1, last_d = 1;

	memset(z, 0, sizeof *z);
	for (int i = 0; i < 12 && (t = next_change(t)); i++) {	/* about six years */
		long before = offset_at(t - 1), after = offset_at(t);
		if (i == 0) {
			standard = before < after ? before : after;
			daylight = before < after ? after : before;
		}
		if (after < before) rule(t, z->standard_start, &seen_s, &last_s);
		else rule(t, z->daylight_start, &seen_d, &last_d);
	}
	if (!seen_s || !seen_d) {	/* no daylight saving, or one last change: what holds now */
		standard = daylight = offset_at(now);
		memset(z->standard_start, 0, sizeof z->standard_start);
		memset(z->daylight_start, 0, sizeof z->daylight_start);
	}
	z->bias = (int32_t)(-standard / 60);
	z->daylight_bias = (int32_t)(-(daylight - standard) / 60);
	z->valid = windows_name(z->key, 128);
}
