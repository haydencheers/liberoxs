// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: files read from an NTFS volume in memory, as a boot loader does (kntfs.c)
#pragma once
#include <stdint.h>

/* the file at path ("Windows/System32/config/SYSTEM", any case) in the volume: malloc'd, or NULL */
uint8_t *kntfs_read(const uint8_t *vol, uint64_t bytes, const char *path, uint64_t *size);
/* the SYSTEM hive of the Windows in the volume, with its log applied if the last run
 * ended before the hive was written: malloc'd, or NULL */
uint8_t *kntfs_system_hive(const uint8_t *vol, uint64_t bytes, uint64_t *size);
