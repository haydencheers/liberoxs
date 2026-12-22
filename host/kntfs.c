// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: a small read-only NTFS reader. A boot loader reads the SYSTEM hive
// from Windows' own disk before there is a file system driver, and here the
// host is the boot loader. The volume is already in memory (Windows' RAM
// disk), so this walks its master file table: no index lookups, one pass over
// the table for each part of the path. Plain files only: compressed or
// encrypted ones are refused.
#include "kntfs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint64_t vcn, lcn, len; } run;	/* in clusters; lcn ~0: a hole */
typedef struct { run r[512]; int n; uint64_t size; uint8_t *resident; } data;

typedef struct {
	const uint8_t *v;
	uint64_t bytes, records;
	uint32_t sector, cluster, record;
	data mft;
} vol;

static uint16_t u16(const uint8_t *p) { uint16_t x; memcpy(&x, p, 2); return x; }
static uint32_t u32(const uint8_t *p) { uint32_t x; memcpy(&x, p, 4); return x; }
static uint64_t u64(const uint8_t *p) { uint64_t x; memcpy(&x, p, 8); return x; }

/* bytes [at, at + n) of a file's data */
static int read_data(const vol *v, const data *d, uint64_t at, uint8_t *to, uint64_t n)
{
	while (n) {
		uint64_t vcn = at / v->cluster, in = at % v->cluster, part = 0;
		for (int i = 0; i < d->n; i++) {
			const run *r = &d->r[i];
			if (vcn < r->vcn || vcn - r->vcn >= r->len) continue;
			part = (r->len - (vcn - r->vcn)) * v->cluster - in;
			if (part > n) part = n;
			if (r->lcn == ~0ULL) { memset(to, 0, part); break; }
			uint64_t from = (r->lcn + (vcn - r->vcn)) * v->cluster + in;
			if (from > v->bytes || part > v->bytes - from) return 0;
			memcpy(to, v->v + from, part);
			break;
		}
		if (!part) return 0;
		at += part; to += part; n -= part;
	}
	return 1;
}

/* record i of the master file table, its sector ends put back (the "fixup"); 1 if in use */
static int get_record(const vol *v, uint64_t i, uint8_t *b)
{
	if (!read_data(v, &v->mft, i * v->record, b, v->record) || memcmp(b, "FILE", 4)) return 0;
	unsigned at = u16(b + 4), n = u16(b + 6);
	if (!n || (n - 1) * 512u != v->record || at + 2 * n > v->record) return 0;
	for (unsigned s = 1; s < n; s++) {
		uint8_t *end = b + s * 512 - 2;
		if (memcmp(end, b + at, 2)) return 0;	/* half written */
		memcpy(end, b + at + 2 * s, 2);
	}
	return u16(b + 0x16) & 1;
}

/* the attributes of a record, one after another: start with a = NULL */
static uint8_t *next_attr(const vol *v, uint8_t *b, uint8_t *a)
{
	uint32_t at = a ? (uint32_t)(a - b) + u32(a + 4) : u16(b + 0x14);
	if (at + 24 > v->record || u32(b + at) == 0xffffffff) return NULL;
	uint32_t len = u32(b + at + 4);
	return len < 24 || len > v->record - at ? NULL : b + at;
}

/* add the unnamed $DATA of one record to d; 0 if it cannot be read */
static int add_data(const vol *v, uint8_t *b, data *d)
{
	for (uint8_t *a = NULL; (a = next_attr(v, b, a)); ) {
		uint32_t len = u32(a + 4);
		if (u32(a) != 0x80 || a[9]) continue;
		if (u16(a + 12) & 0x40ff) return 0;	/* compressed or encrypted */
		if (!a[8]) {
			uint32_t n = u32(a + 16), o = u16(a + 20);
			if (o > len || n > len - o || !(d->resident = malloc(n + 1))) return 0;
			memcpy(d->resident, a + o, n);
			d->size = n;
			continue;
		}
		if (len < 64) return 0;
		uint64_t vcn = u64(a + 16), lcn = 0;
		if (!vcn) d->size = u64(a + 48);
		for (uint8_t *p = a + u16(a + 32), *end = a + len; p < end && *p; ) {
			unsigned ln = *p & 15, on = *p >> 4;
			if (ln > 8 || on > 8 || p + 1 + ln + on > end || d->n == 512) return 0;
			uint64_t n = 0, o = 0;
			memcpy(&n, p + 1, ln);
			memcpy(&o, p + 1 + ln, on);
			if (on && on < 8 && (p[ln + on] & 0x80)) o |= ~0ULL << (8 * on);	/* signed */
			lcn += o;
			d->r[d->n++] = (run){ vcn, on ? lcn : ~0ULL, n };
			vcn += n;
			p += 1 + ln + on;
		}
	}
	return 1;
}

static int open_volume(vol *v, const uint8_t *p, uint64_t bytes)
{
	memset(v, 0, sizeof *v);
	if (bytes < 512 || memcmp(p + 3, "NTFS    ", 8)) return 0;
	v->v = p;
	v->bytes = bytes;
	v->sector = u16(p + 11);
	v->cluster = v->sector * (p[13] <= 128 ? p[13] : 1u << (256 - p[13]));
	int8_t rs = (int8_t)p[0x40];
	v->record = rs > 0 ? (uint32_t)rs * v->cluster : rs > -32 ? 1u << -rs : 0;
	if (!v->cluster || v->record < 512 || v->record > 4096) return 0;
	/* the table describes itself in its first record */
	uint8_t b[4096];
	v->mft.r[0] = (run){ 0, u64(p + 0x30), (v->record + v->cluster - 1) / v->cluster };
	v->mft.n = 1;
	if (!get_record(v, 0, b)) return 0;
	v->mft.n = 0;
	if (!add_data(v, b, &v->mft) || v->mft.resident) return 0;
	v->records = v->mft.size / v->record;
	/* a table in many pieces goes on in other records, which the first ones hold */
	for (uint64_t i = 1; i < v->records; i++)
		if (get_record(v, i, b) && (u64(b + 0x20) & 0xffffffffffffULL) == 0 && u64(b + 0x20) && !add_data(v, b, &v->mft)) return 0;
	return 1;
}

/* the record of the file called name (n characters) in directory dir; 0 if none */
static uint64_t find(const vol *v, uint64_t dir, const char *name, size_t n)
{
	uint8_t b[4096];
	for (uint64_t i = 5; i < v->records; i++) {
		if (!get_record(v, i, b)) continue;
		for (uint8_t *a = NULL; (a = next_attr(v, b, a)); ) {
			if (u32(a) != 0x30 || a[8]) continue;
			uint32_t o = u16(a + 20), len = u32(a + 4);
			uint8_t *f = a + o;
			if (o + 66 > len || (u64(f) & 0xffffffffffffULL) != dir || f[64] != n || o + 66 + 2 * n > len) continue;
			size_t c = 0;
			while (c < n && u16(f + 66 + 2 * c) < 128 && (f[66 + 2 * c] | 0x20) == (name[c] | 0x20)) c++;
			if (c < n) continue;
			uint64_t base = u64(b + 0x20) & 0xffffffffffffULL;	/* the name may be in an extra record */
			return base ? base : i;
		}
	}
	return 0;
}

static uint8_t *read_file(const vol *v, const char *path, uint64_t *size)
{
	uint64_t at = 5;	/* the root directory */
	while (*path) {
		size_t n = strcspn(path, "/");
		if (!(at = find(v, at, path, n))) return NULL;
		path += n + (path[n] == '/');
	}
	data *d = calloc(1, sizeof *d);
	uint8_t b[4096], *out = NULL;
	int ok = d && get_record(v, at, b) && add_data(v, b, d), list = 0;
	for (uint8_t *a = NULL; ok && (a = next_attr(v, b, a)); ) list |= u32(a) == 0x20;
	if (ok && list)	/* it goes on in other records */
		for (uint64_t i = 0; ok && i < v->records; i++)
			if (i != at && get_record(v, i, b) && (u64(b + 0x20) & 0xffffffffffffULL) == at) ok = add_data(v, b, d);
	if (ok && d->resident) { out = d->resident; d->resident = NULL; *size = d->size; }
	else if (ok && d->size <= 1ULL << 30 && (out = malloc(d->size + 1))) {
		if (read_data(v, d, 0, out, d->size)) *size = d->size;
		else { free(out); out = NULL; }
	}
	if (d) free(d->resident);
	free(d);
	return out;
}

uint8_t *kntfs_read(const uint8_t *p, uint64_t bytes, const char *path, uint64_t *size)
{
	vol *v = malloc(sizeof *v);
	uint8_t *out = v && open_volume(v, p, bytes) ? read_file(v, path, size) : NULL;
	free(v);
	return out;
}

/* LiberNT's own (sdk/lib/cmlib/hivelog.c), in the library its build tools use */
extern uint8_t HvpApplyIncrementalLog(void *base, uint32_t image_length, void *log, uint32_t log_size,
				      uint8_t apply, void *applied, uint32_t *required);

/* it marks the blocks it changed, if asked to; it is not asked to here */
void RtlSetBits(void *bitmap, uint32_t at, uint32_t n) { (void)bitmap; (void)at; (void)n; }

uint8_t *kntfs_system_hive(const uint8_t *p, uint64_t bytes, uint64_t *size)
{
	uint64_t n = 0, ln = 0;
	uint8_t *h = kntfs_read(p, bytes, "Windows/System32/config/SYSTEM", &n);
	if (!h || n < 8192 || memcmp(h, "regf", 4)) { free(h); return NULL; }
	uint8_t *log = kntfs_read(p, bytes, "Windows/System32/config/SYSTEM.LOG1", &ln);
	uint32_t need = 0, seq1 = u32(h + 4), seq2 = u32(h + 8);
	if (log && HvpApplyIncrementalLog(h, 0, log, (uint32_t)(ln & ~511ULL), 0, NULL, &need)) {
		uint8_t *bigger = calloc(1, 4096ULL + need > n ? 4096ULL + need : n);
		if (bigger) {
			memcpy(bigger, h, n);
			free(h);
			h = bigger;
			if (n < 4096ULL + need) n = 4096ULL + need;
			HvpApplyIncrementalLog(h, need, log, (uint32_t)(ln & ~511ULL), 1, NULL, &need);
			uint32_t recovered = 1;	/* HBOOT_BOOT_RECOVERED_BY_HIVE_LOG: the kernel writes it back */
			memcpy(h + 4092, &recovered, 4);
			fprintf(stderr, "registry: the last run ended before SYSTEM was written; its log is applied\n");
		}
	} else if (seq1 != seq2)
		fprintf(stderr, "registry: SYSTEM on the disk was being written when the last run ended, and its log does not help\n");
	free(log);
	/* the hive ends where its header says; the file may be longer */
	uint64_t used = 4096ULL + u32(h + 0x28);
	if (used > n) { free(h); return NULL; }
	*size = used;
	return h;
}
