// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: what a PC's firmware says about the computer (SMBIOS 3.x), for programs that ask
// (GetSystemFirmwareTable, WMI) and for the processor's name in the registry. The Mac's model, its
// processor's name and Windows' own share of processors and memory; no serial number, on purpose.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include "ksmbios.h"

static uint8_t *at, *end;

/* one structure: its formatted part (type, length, handle, then the rest) and its strings, "" for the last */
static void add(uint8_t type, uint16_t handle, const void *rest, size_t bytes, const char *const *strings)
{
	size_t need = 4 + bytes + 2;
	for (const char *const *s = strings; *s; s++) need += strlen(*s) + 1;
	if (at + need > end) return;
	*at++ = type; *at++ = (uint8_t)(4 + bytes); *at++ = (uint8_t)handle; *at++ = handle >> 8;
	memcpy(at, rest, bytes); at += bytes;
	if (!*strings) *at++ = 0;
	for (; *strings; strings++) { size_t n = strlen(*strings) + 1; memcpy(at, *strings, n); at += n; }
	*at++ = 0;
}

static void ask(const char *name, char *to, size_t size, const char *otherwise)
{
	size_t n = size - 1;
	memset(to, 0, size);
	if (sysctlbyname(name, to, &n, NULL, 0) || !*to) snprintf(to, size, "%s", otherwise);
}

/* fills one 4 KiB page that Windows sees at physical address pa: the entry point, and the table 64 bytes on */
void ksmbios_fill(void *page, uint64_t pa, int cpus, uint64_t ram)
{
	char model[64], cpu[64];
	uint8_t *p = page;
	ask("hw.model", model, sizeof model, "Mac");
	ask("machdep.cpu.brand_string", cpu, sizeof cpu, "Apple");
	memset(p, 0, 4096);
	at = p + 64; end = p + 4096 - 8;

#pragma pack(push, 1)
	struct { uint8_t vendor, version; uint16_t segment; uint8_t date, rom; uint64_t features; uint8_t ext[2], major, minor, ecmajor, ecminor; uint16_t rom2; }
		bios = { 1, 2, 0, 3, 0, 1u << 3 /* no list of features */, { 0, 8 /* UEFI-like */ | 16 /* a virtual machine */ }, 1, 0, 255, 255, 0 };
	add(0, 0, &bios, sizeof bios, (const char *const[]){ "liberoxs", "1.0", "12/24/2026", NULL });
	struct { uint8_t maker, product, version, serial, uuid[16], wake, sku, family; }
		sys = { 1, 2, 0, 0, { 0 }, 6 /* power switch */, 0, 3 };
	add(1, 1, &sys, sizeof sys, (const char *const[]){ "Apple Inc.", model, "Mac", NULL });
	struct { uint8_t maker, type, version, serial, asset, up, power, heat, security; uint32_t oem; uint8_t height, cords, n, size, sku; }
		box = { 1, 1 /* other */, 0, 0, 0, 3, 3, 3, 2, 0, 0, 0, 0, 0, 0 };
	add(3, 3, &box, sizeof box, (const char *const[]){ "Apple Inc.", NULL });
	struct { uint8_t socket, type, family, maker; uint64_t id; uint8_t version, volts; uint16_t clock, max, now; uint8_t status, upgrade;
		 uint16_t l1, l2, l3; uint8_t serial, asset, part, cores, enabled, threads; uint16_t features, family2, cores2, enabled2, threads2; }
		pr = { 1, 3, 0xFE, 2, 0, 3, 0, 0, 0, 0, 0x41 /* in use */, 6 /* none */, 0xFFFF, 0xFFFF, 0xFFFF, 0, 0, 0,
		       (uint8_t)cpus, (uint8_t)cpus, (uint8_t)cpus, 4 /* 64-bit */, 0x101 /* ARMv8 */, (uint16_t)cpus, (uint16_t)cpus, (uint16_t)cpus };
	add(4, 4, &pr, sizeof pr, (const char *const[]){ "CPU 0", "Apple", cpu, NULL });
	struct { uint8_t where, use, ecc; uint32_t kb; uint16_t error, devices; uint64_t bytes; }
		array = { 3, 3, 3, 0x80000000, 0xFFFE, 1, ram };
	add(16, 16, &array, sizeof array, (const char *const[]){ NULL });
	struct { uint16_t array, error, width, data, size; uint8_t form, set, slot, bank, type; uint16_t detail, speed;
		 uint8_t maker, serial, asset, part, rank; uint32_t size2; uint16_t now; }
		dimm = { 16, 0xFFFE, 64, 64, 0x7FFF, 0xB /* a row of chips */, 0, 1, 0, 0x23 /* LPDDR5 */, 4, 0, 2, 0, 0, 0, 0, (uint32_t)(ram >> 20), 0 };
	add(17, 17, &dimm, sizeof dimm, (const char *const[]){ "Memory", "Apple", NULL });
	struct { uint32_t first, last; uint16_t array; uint8_t width; } map = { 0, (uint32_t)(ram >> 10) - 1, 16, 1 };
	add(19, 19, &map, sizeof map, (const char *const[]){ NULL });
	add(127, 127, "", 0, (const char *const[]){ NULL });
	struct { char anchor[5]; uint8_t sum, length, major, minor, doc, revision, reserved; uint32_t bytes; uint64_t table; }
		e = { "_SM3", 0, 24, 3, 3, 0, 1, 0, (uint32_t)(at - (p + 64)), pa + 64 };
#pragma pack(pop)
	e.anchor[4] = '_';
	uint8_t sum = 0;
	for (size_t i = 0; i < sizeof e; i++) sum += ((uint8_t *)&e)[i];
	e.sum = (uint8_t)-sum;
	memcpy(p, &e, sizeof e);
}
