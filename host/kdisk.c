// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: Windows' hard disk, a file of the Mac.
//
// The driver (overlay lxdisk.c) calls with `brk #0x5ecf`: x0 = the operation,
// x1 to x3 its arguments; the operations are listed there. The Mac reads and
// writes straight from and to Windows' memory, through the map of all RAM. The
// calls come from several processors at once: the driver's lock and the Mac's
// file system keep them apart. The file is sparse: what was never written takes
// no room, and what Windows no longer needs is given back.
#include "kdisk.h"
#include "kmem.h"
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/uio.h>

static int file = -1;
static uint64_t size, first_byte, end_byte;
static atomic_ulong reads, writes, read_bytes, written_bytes, flushes, discarded, errors;

void kdisk_start(int fd, uint64_t bytes, uint64_t ram_first, uint64_t ram_pages)
{
	file = fd;
	size = bytes & ~511ULL;
	first_byte = ram_first << 12;
	end_byte = (ram_first + ram_pages) << 12;
}

static int64_t failed(const char *what, uint64_t at)
{
	if (errors++ < 10) fprintf(stderr, "disk: %s at byte %llu: %s\n", what, (unsigned long long)at, strerror(errno));
	return -1;
}

static int64_t transfer(int write, uint64_t table, uint64_t count, uint64_t at)
{
	struct { uint64_t address; uint32_t length, rest; } piece[128];	/* VIRTQ_DESC */
	struct iovec io[128];
	uint64_t total = 0;
	if (!count || count > 128 || !km_rw(table, piece, count * sizeof piece[0], 0)) { errno = EFAULT; return failed("a bad request", at); }
	for (uint64_t i = 0; i < count; i++) {
		if (piece[i].address < first_byte || piece[i].address > end_byte || piece[i].length > end_byte - piece[i].address) {
			errno = EFAULT;
			return failed("memory outside Windows'", at);
		}
		io[i].iov_base = (uint8_t *)km_va(0) + piece[i].address;
		io[i].iov_len = piece[i].length;
		total += piece[i].length;
	}
	if (at > size || total > size - at) { errno = ERANGE; return failed(write ? "a write past the end" : "a read past the end", at); }
	uint64_t left = total;
	struct iovec *v = io;
	while (left) {
		ssize_t n = write ? pwritev(file, v, (int)count, (off_t)at) : preadv(file, v, (int)count, (off_t)at);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) { if (!n) errno = EIO; return failed(write ? "writing" : "reading", at); }
		left -= n;
		at += n;
		while (count && (size_t)n >= v->iov_len) { n -= v->iov_len; v++; count--; }
		if (n) { v->iov_base = (uint8_t *)v->iov_base + n; v->iov_len -= n; }
	}
	if (write) { writes++; written_bytes += total; } else { reads++; read_bytes += total; }
	return 0;
}

int64_t kdisk_call(uint64_t op, uint64_t a, uint64_t b, uint64_t c)
{
	if (file < 0) return -1;
	switch (op) {
	case 1: return (int64_t)(size / 512);
	case 2: return transfer(0, a, b, c);
	case 3: return transfer(1, a, b, c);
	case 4:	/* the Mac keeps the order; it does not wait for its disk, as with a cache in a real disk */
		flushes++;
		return fcntl(file, F_BARRIERFSYNC) ? failed("flushing", 0) : 0;
	case 5: {
		if (a > size || b > size - a) { errno = ERANGE; return failed("a range past the end", a); }
		uint64_t lo = (a + 4095) & ~4095ULL, hi = (a + b) & ~4095ULL;	/* whole blocks of the Mac's */
		if (hi <= lo) return 0;
		fpunchhole_t hole = { .fp_offset = (off_t)lo, .fp_length = (off_t)(hi - lo) };
		if (fcntl(file, F_PUNCHHOLE, &hole)) return failed("giving back room", a);
		discarded += hi - lo;
		return 0;
	}
	}
	errno = EINVAL;
	return failed("an unknown call", op);
}

void kdisk_report(void)
{
	if (file < 0) return;
	fprintf(stderr, "disk: %lu reads (%lu MiB), %lu writes (%lu MiB), %lu flushes, %lu MiB given back, %lu errors\n",
		reads, read_bytes >> 20, writes, written_bytes >> 20, flushes, discarded >> 20, errors);
}
