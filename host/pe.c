// SPDX-License-Identifier: GPL-3.0-or-later
#include "pe.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define RD16(p) (*(uint16_t *)(p))
#define RD32(p) (*(uint32_t *)(p))
#define RD64(p) (*(uint64_t *)(p))

static int fail(pe_image *img, const char *what)
{
	fprintf(stderr, "pe: %s: %s\n", img->path, what);
	return -1;
}

int pe_load_into(pe_image *img, const char *path, uint64_t at, int premapped)
{
	memset(img, 0, sizeof(*img));
	img->path = path;
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return fail(img, strerror(errno));
	struct stat st;
	fstat(fd, &st);
	uint8_t *f = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (f == MAP_FAILED || st.st_size < 0x40 || RD16(f) != 0x5A4D)
		return fail(img, "not an MZ file");
	uint8_t *nt = f + RD32(f + 0x3C);
	if (RD32(nt) != 0x4550)
		return fail(img, "no PE header");
	uint8_t *fh = nt + 4, *oh = fh + 20;
	img->machine = RD16(fh);
	uint16_t nsec = RD16(fh + 2), ohsize = RD16(fh + 16);
	if (RD16(oh) != 0x20B)
		return fail(img, "not PE32+");
	img->entry = RD32(oh + 16);
	img->preferred = RD64(oh + 24);
	img->size = RD32(oh + 56);
	uint32_t hdrsize = RD32(oh + 60);
	img->subsystem = RD16(oh + 68);
	uint32_t ndirs = RD32(oh + 108);
	uint8_t *dirs = oh + 112;
#define DIR(i) ((i) < ndirs ? RD32(dirs + (i) * 8) : 0)
#define DIRSZ(i) ((i) < ndirs ? RD32(dirs + (i) * 8 + 4) : 0)

	/* reserve and map */
	size_t size = (img->size + 0x3FFF) & ~0x3FFFULL;
	int flags = MAP_PRIVATE | MAP_ANON | (at ? MAP_FIXED : 0);
	uint8_t *b = premapped ? (uint8_t *)at : mmap((void *)at, size, PROT_READ | PROT_WRITE, flags, -1, 0);
	if (b == MAP_FAILED)
		return fail(img, "cannot map the image there");
	img->base = b;
	memcpy(b, f, hdrsize < (uint64_t)st.st_size ? hdrsize : st.st_size);
	uint8_t *sh = oh + ohsize;
	img->nsections = nsec;
	img->sections = calloc(nsec, sizeof(*img->sections));
	for (int i = 0; i < nsec; i++, sh += 40) {
		uint32_t vsize = RD32(sh + 8), va = RD32(sh + 12), rawsize = RD32(sh + 16), raw = RD32(sh + 20);
		memcpy(img->sections[i].name, sh, 8);
		img->sections[i].va = va;
		img->sections[i].size = vsize ? vsize : rawsize;
		img->sections[i].flags = RD32(sh + 36);
		if (va + (uint64_t)img->sections[i].size > img->size)
			return fail(img, "section outside the image");
		if (rawsize)
			memcpy(b + va, f + raw, rawsize < vsize || !vsize ? rawsize : vsize);
	}

	/* base relocations */
	int64_t delta = (int64_t)((uint64_t)b - img->preferred);
	uint32_t rva = DIR(5), rsz = DIRSZ(5);
	for (uint8_t *p = b + rva; rva && p < b + rva + rsz;) {
		uint32_t page = RD32(p), blk = RD32(p + 4);
		if (blk < 8)
			break;
		for (uint32_t k = 8; k < blk; k += 2) {
			uint16_t e = RD16(p + k);
			uint16_t type = e >> 12, off = e & 0xFFF;
			if (type == 0)
				continue;
			if (type == 10) {	/* DIR64 */
				*(uint64_t *)(b + page + off) += delta;
				img->relocs_applied++;
			} else if (type == 3) {	/* HIGHLOW */
				*(uint32_t *)(b + page + off) += (uint32_t)delta;
				img->relocs_applied++;
			} else {
				fprintf(stderr, "pe: %s: relocation type %u not handled\n", path, type);
				return -1;
			}
		}
		p += blk;
	}

	/* imports */
	rva = DIR(1);
	int cap = 0;
	for (uint8_t *d = b + rva; rva && RD32(d + 12); d += 20) {
		const char *dll = (const char *)(b + RD32(d + 12));
		uint32_t lookup = RD32(d) ? RD32(d) : RD32(d + 16);
		uint64_t *iat = (uint64_t *)(b + RD32(d + 16));
		for (uint64_t *t = (uint64_t *)(b + lookup); *t; t++, iat++) {
			if (img->nimports == cap)
				img->imports = realloc(img->imports, (cap = cap ? cap * 2 : 256) * sizeof(pe_import));
			pe_import *im = &img->imports[img->nimports++];
			im->dll = dll;
			im->slot = iat;
			if (*t >> 63) {
				im->name = NULL;
				im->ordinal = (uint16_t)*t;
			} else {
				im->name = (const char *)(b + (uint32_t)*t + 2);
				im->ordinal = RD16(b + (uint32_t)*t);
			}
		}
	}

	/* exports */
	rva = DIR(0);
	if (rva) {
		uint8_t *e = b + rva;
		img->dllname = (const char *)(b + RD32(e + 12));
		uint32_t obase = RD32(e + 16), nfunc = RD32(e + 20), nnames = RD32(e + 24);
		uint32_t *funcs = (uint32_t *)(b + RD32(e + 28)), *names = (uint32_t *)(b + RD32(e + 32));
		uint16_t *ords = (uint16_t *)(b + RD32(e + 36));
		img->exports = calloc(nfunc, sizeof(*img->exports));
		img->nexports = nfunc;
		for (uint32_t i = 0; i < nfunc; i++) {
			img->exports[i].ordinal = obase + i;
			img->exports[i].addr = funcs[i] ? (uint64_t)b + funcs[i] : 0;
			/* an address inside the export directory is a forwarder: "dll.name" */
			if (funcs[i] >= rva && funcs[i] < rva + DIRSZ(0))
				img->exports[i].forward = (const char *)(b + funcs[i]);
		}
		for (uint32_t i = 0; i < nnames; i++)
			img->exports[ords[i]].name = (const char *)(b + names[i]);
	}
	img->pdata = DIR(3) ? (uint64_t)b + DIR(3) : 0;
	img->pdata_size = DIRSZ(3);
	img->entry += (uint64_t)b;
	munmap(f, st.st_size);
	return 0;
}

uint64_t pe_export(const pe_image *img, const char *name)
{
	for (int i = 0; i < img->nexports; i++)
		if (img->exports[i].name && !strcmp(img->exports[i].name, name))
			return img->exports[i].addr;
	return 0;
}

int pe_protect(pe_image *img)
{
	/* macOS protects 16 KiB pages; PE sections are 4 KiB aligned, so a 16 KiB
	 * page may hold code and data: give it the union of what its sections need */
	for (uint64_t pg = 0; pg < img->size; pg += 0x4000) {
		int prot = PROT_READ;
		for (uint32_t i = 0; i < img->nsections; i++) {
			struct pe_section *s = &img->sections[i];
			if (s->va < pg + 0x4000 && s->va + s->size > pg) {
				if (s->flags & 0x20000000) prot |= PROT_EXEC;
				if (s->flags & 0x80000000) prot |= PROT_WRITE;
			}
		}
		if ((prot & PROT_WRITE) && (prot & PROT_EXEC))
			prot &= ~PROT_WRITE;	/* W^X; a write to such a page is handled later */
		if (mprotect(img->base + pg, 0x4000, prot))
			return -1;
	}
	return 0;
}

int pe_load(pe_image *img, const char *path, uint64_t at)
{
	return pe_load_into(img, path, at, 0);
}

uint64_t pe_size(const char *path)
{
	pe_image img;
	int fd = open(path, O_RDONLY);
	if (fd < 0) return 0;
	uint8_t h[4096];
	ssize_t n = read(fd, h, sizeof h);
	close(fd);
	(void)img;
	if (n < 0x40 || RD16(h) != 0x5A4D || RD32(h + 0x3C) + 0x60 > (uint32_t)n) return 0;
	return RD32(h + RD32(h + 0x3C) + 24 + 56);
}
