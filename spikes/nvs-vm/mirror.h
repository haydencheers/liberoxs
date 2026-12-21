// SPDX-License-Identifier: GPL-3.0-or-later
// The macOS-side mirror of a program's memory, kept apart from the NT headers.
#pragma once
#include <stddef.h>
#include <stdint.h>

/* returns the first frame of the 16 KiB group at va if its four frames are
 * contiguous and aligned, or 0 if the group cannot be mirrored */
typedef uint64_t (*mirror_lookup_fn)(uint64_t va);

int mirror_init(uint8_t *ram, uint64_t lo, uint64_t hi, mirror_lookup_fn lookup);
void mirror_drop(void);
long mirror_faults(void);
