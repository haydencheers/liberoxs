// SPDX-License-Identifier: GPL-3.0-or-later
// Load Windows PE images (LiberNT's kernel, HAL, drivers) into this macOS process.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct pe_import {
	const char *dll;	/* "hal.dll" */
	const char *name;	/* function name, or NULL for an ordinal */
	uint16_t ordinal;
	uint64_t *slot;		/* the IAT entry to fill */
} pe_import;

typedef struct pe_image {
	const char *path;
	uint8_t *base;		/* where it is loaded */
	uint64_t preferred;	/* ImageBase in the file */
	uint64_t size;		/* SizeOfImage */
	uint64_t entry;		/* absolute address of the entry point */
	uint16_t machine;
	uint16_t subsystem;
	uint32_t nsections;
	struct pe_section { char name[9]; uint64_t va, size; uint32_t flags; } *sections;
	pe_import *imports;
	int nimports;
	struct pe_export { const char *name; uint16_t ordinal; uint64_t addr; const char *forward; } *exports;
	int nexports;
	const char *dllname;	/* from the export directory */
	uint64_t pdata, pdata_size;	/* exception directory (unwind data) */
	long relocs_applied;
} pe_image;

/* map the file at `at` (0: anywhere), apply base relocations, read imports and exports */
int pe_load(pe_image *img, const char *path, uint64_t at);
/* the same, into memory already mapped at `at` (premapped != 0) */
int pe_load_into(pe_image *img, const char *path, uint64_t at, int premapped);
/* SizeOfImage, read from the headers; 0 if it is not a PE file */
uint64_t pe_size(const char *path);
/* find an export by name */
uint64_t pe_export(const pe_image *img, const char *name);
/* apply section protections (call after imports are bound) */
int pe_protect(pe_image *img);
