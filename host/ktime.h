// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef KTIME_H
#define KTIME_H
#include <stdint.h>
/* the Mac's time zone as Windows keeps it (Control\TimeZoneInformation) */
typedef struct {
	int32_t bias, standard_bias, daylight_bias;	/* minutes; UTC = local + bias + one of the others */
	uint32_t valid;
	uint16_t standard_start[8], daylight_start[8];	/* TIME_FIELDS: year (0: every), month, week (5: last), hour, minute, second, ms, weekday; month 0: no daylight saving */
	uint16_t key[128];	/* "AUS Eastern Standard Time" */
} ktime_zone;
void ktime_zone_get(ktime_zone *z);
#endif
