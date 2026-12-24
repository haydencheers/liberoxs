// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: the firmware's table about the computer (ksmbios.c)
#pragma once
#include <stdint.h>
void ksmbios_fill(void *page, uint64_t pa, int cpus, uint64_t ram);
