// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: a Mac folder as a Windows drive.
 *
 * The kernel's share driver (overlay/libernt/ntos/io/liberoxs/lxshare.c)
 * executes `brk #0x5ec9` with x1 = the kernel address of a request (struct
 * lxreq below, the same layout on both sides); ktrap.c calls kshare_call,
 * which reads the request, does it with ordinary Mac file calls inside the
 * shared folder, and writes the result back. Kernel buffers are reached
 * through the kernel's page tables (km_rw), so the driver passes locked or
 * non-paged memory only.
 *
 * Paths come as UTF-16 with backslashes, relative to the folder. A path with
 * a ".." part, a ":" (a stream) or a "/" is refused, and opens refuse
 * symbolic links anywhere in the path (O_NOFOLLOW_ANY), so the VM's programs
 * cannot reach outside the folder.
 *
 * LIBEROXS_SHARE=<Mac folder> turns it on; LIBEROXS_SHARE_DRIVE=<letter>
 * picks the letter (default M).
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include "kmem.h"
#include "kshare.h"

#ifndef O_NOFOLLOW_ANY
#define O_NOFOLLOW_ANY 0x20000000
#endif

enum { OP_INFO = 1, OP_OPEN, OP_CLOSE, OP_READ, OP_WRITE, OP_STAT, OP_READDIR, OP_TRUNCATE,
       OP_DELETE, OP_RENAME, OP_VOLUME, OP_FLUSH, OP_SETTIMES };

#define NAME_CHARS 1024
struct lxreq {
	uint32_t op;
	int32_t status;		/* an NTSTATUS */
	uint64_t handle;
	uint64_t offset;
	uint64_t length;	/* in: bytes asked; out: bytes done */
	uint64_t buffer;	/* a kernel address */
	uint32_t flags;
	uint32_t info;
	uint64_t size, alloc, ctime, atime, mtime, chtime, fileid;
	uint32_t attributes;
	uint16_t name_len, name2_len;	/* bytes */
	uint16_t name[NAME_CHARS], name2[NAME_CHARS];
};
_Static_assert(sizeof(struct lxreq) == 112 + 4 * NAME_CHARS, "the kernel's LXREQ has this layout");

#define ST_SUCCESS		0x00000000
#define ST_NO_MORE_FILES	0x80000006
#define ST_UNSUCCESSFUL		0xC0000001
#define ST_INVALID_HANDLE	0xC0000008
#define ST_INVALID_PARAMETER	0xC000000D
#define ST_END_OF_FILE		0xC0000011
#define ST_ACCESS_DENIED	0xC0000022
#define ST_NAME_INVALID		0xC0000033
#define ST_NAME_NOT_FOUND	0xC0000034
#define ST_NAME_COLLISION	0xC0000035
#define ST_PATH_NOT_FOUND	0xC000003A
#define ST_DISK_FULL		0xC000007F
#define ST_IS_A_DIRECTORY	0xC00000BA
#define ST_NOT_SUPPORTED	0xC00000BB
#define ST_DIR_NOT_EMPTY	0xC0000101
#define ST_NOT_A_DIRECTORY	0xC0000103

static char root[PATH_MAX];	/* the folder, resolved */
static size_t root_len;
static char letter = 'M';

struct handle {
	int fd;			/* -1: free */
	int isdir;
	char *path;		/* the Mac path, for delete and rename */
	char **names;		/* a directory's entries, read at open */
	int count;
};
#define HANDLES 4096
static struct handle handles[HANDLES];

int kshare_init(void)
{
	const char *dir = getenv("LIBEROXS_SHARE"), *l = getenv("LIBEROXS_SHARE_DRIVE");
	for (int i = 0; i < HANDLES; i++) handles[i].fd = -1;
	if (!dir || !*dir) return 0;
	if (!realpath(dir, root)) {
		fprintf(stderr, "kstart: the shared folder %s: %s\n", dir, strerror(errno));
		return -1;
	}
	struct stat st;
	if (stat(root, &st) || !S_ISDIR(st.st_mode)) {
		fprintf(stderr, "kstart: the shared folder %s is not a folder\n", dir);
		return -1;
	}
	root_len = strlen(root);
	if (l && ((*l >= 'A' && *l <= 'Z') || (*l >= 'a' && *l <= 'z'))) letter = *l & ~0x20;
	return 1;
}

static uint32_t from_errno(int e)
{
	switch (e) {
	case ENOENT: return ST_NAME_NOT_FOUND;
	case ENOTDIR: return ST_PATH_NOT_FOUND;
	case EEXIST: return ST_NAME_COLLISION;
	case EACCES: case EPERM: case EROFS: return ST_ACCESS_DENIED;
	case ENOTEMPTY: return ST_DIR_NOT_EMPTY;
	case ENOSPC: case EDQUOT: return ST_DISK_FULL;
	case EISDIR: return ST_IS_A_DIRECTORY;
	case ENAMETOOLONG: case ELOOP: case EILSEQ: return ST_NAME_INVALID;
	default: return ST_UNSUCCESSFUL;
	}
}

/* UTF-16 (backslashes, relative to the folder) to a Mac path inside it; 0 if refused */
static int mac_path(const uint16_t *w, unsigned bytes, char *out, size_t cap)
{
	unsigned n = bytes / 2;
	size_t o = root_len;
	if (n > NAME_CHARS || cap < root_len + 2) return 0;
	memcpy(out, root, root_len);
	unsigned i = 0;
	while (i < n) {
		while (i < n && w[i] == '\\') i++;
		if (i == n) break;
		size_t start = o;
		if (o + 1 >= cap) return 0;
		out[o++] = '/';
		for (; i < n && w[i] != '\\'; i++) {
			uint32_t c = w[i];
			if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && w[i + 1] >= 0xDC00 && w[i + 1] < 0xE000) {
				c = 0x10000 + ((c - 0xD800) << 10) + (w[i + 1] - 0xDC00);
				i++;
			}
			if (c == 0 || c == '/' || c == ':') return 0;
			if (o + 4 >= cap) return 0;
			if (c < 0x80) out[o++] = (char)c;
			else if (c < 0x800) { out[o++] = 0xC0 | (c >> 6); out[o++] = 0x80 | (c & 63); }
			else if (c < 0x10000) { out[o++] = 0xE0 | (c >> 12); out[o++] = 0x80 | ((c >> 6) & 63); out[o++] = 0x80 | (c & 63); }
			else { out[o++] = 0xF0 | (c >> 18); out[o++] = 0x80 | ((c >> 12) & 63); out[o++] = 0x80 | ((c >> 6) & 63); out[o++] = 0x80 | (c & 63); }
		}
		size_t len = o - start - 1;
		if (len == 1 && out[start + 1] == '.') { o = start; continue; }	/* "." */
		if (len == 2 && out[start + 1] == '.' && out[start + 2] == '.') return 0;	/* ".." */
	}
	out[o] = 0;
	return 1;
}

/* a Mac name (UTF-8) as UTF-16; its length in bytes */
static uint16_t to_utf16(const char *s, uint16_t *w)
{
	unsigned n = 0;
	const unsigned char *p = (const unsigned char *)s;
	while (*p && n + 2 < NAME_CHARS) {
		uint32_t c = *p++;
		if (c >= 0xF0 && p[0] && p[1] && p[2]) { c = ((c & 7) << 18) | ((p[0] & 63) << 12) | ((p[1] & 63) << 6) | (p[2] & 63); p += 3; }
		else if (c >= 0xE0 && p[0] && p[1]) { c = ((c & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63); p += 2; }
		else if (c >= 0xC0 && p[0]) { c = ((c & 31) << 6) | (p[0] & 63); p += 1; }
		if (c >= 0x10000) { c -= 0x10000; w[n++] = 0xD800 + (c >> 10); w[n++] = 0xDC00 + (c & 0x3FF); }
		else w[n++] = (uint16_t)c;
	}
	return (uint16_t)(n * 2);
}

static uint64_t nt_time(struct timespec t)
{
	return ((uint64_t)t.tv_sec + 11644473600ULL) * 10000000ULL + (uint64_t)t.tv_nsec / 100;
}

static void put_attrs(struct lxreq *r, const struct stat *st, const char *name)
{
	r->size = S_ISDIR(st->st_mode) ? 0 : (uint64_t)st->st_size;
	r->alloc = S_ISDIR(st->st_mode) ? 0 : (uint64_t)st->st_blocks * 512;
	r->ctime = nt_time(st->st_birthtimespec);
	r->atime = nt_time(st->st_atimespec);
	r->mtime = nt_time(st->st_mtimespec);
	r->chtime = nt_time(st->st_ctimespec);
	r->fileid = st->st_ino;
	uint32_t a = S_ISDIR(st->st_mode) ? 0x10 : 0x20;	/* DIRECTORY : ARCHIVE */
	if (!(st->st_mode & S_IWUSR)) a |= 0x1;			/* READONLY */
	if (name && name[0] == '.' && strcmp(name, ".") && strcmp(name, "..")) a |= 0x2;	/* HIDDEN, as the Finder does */
	r->attributes = a;
}

static struct handle *get(uint64_t h)
{
	return h < HANDLES && handles[h].fd >= 0 ? &handles[h] : NULL;
}

static void release(struct handle *h)
{
	close(h->fd);
	for (int i = 0; i < h->count; i++) free(h->names[i]);
	free(h->names);
	free(h->path);
	memset(h, 0, sizeof *h);
	h->fd = -1;
}

static int by_name(const void *a, const void *b)
{
	return strcasecmp(*(char *const *)a, *(char *const *)b);
}

static void read_names(struct handle *h, int is_root)
{
	int fd = dup(h->fd);
	DIR *d = fd >= 0 ? fdopendir(fd) : NULL;
	int cap = 64;
	h->names = malloc(cap * sizeof *h->names);
	h->count = 0;
	if (!is_root) { h->names[h->count++] = strdup("."); h->names[h->count++] = strdup(".."); }
	if (!d) { if (fd >= 0) close(fd); return; }
	struct dirent *e;
	while ((e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
		if (h->count == cap) h->names = realloc(h->names, (cap *= 2) * sizeof *h->names);
		h->names[h->count++] = strdup(e->d_name);
	}
	closedir(d);
	qsort(h->names + (is_root ? 0 : 2), h->count - (is_root ? 0 : 2), sizeof *h->names, by_name);
}

/* the parent of a path, resolved, is inside the folder (for calls that follow links in the parent) */
static int parent_inside(const char *path)
{
	char parent[PATH_MAX], real[PATH_MAX];
	const char *slash = strrchr(path, '/');
	if (!slash || (size_t)(slash - path) >= sizeof parent) return 0;
	memcpy(parent, path, slash - path);
	parent[slash - path] = 0;
	if (!realpath(parent, real)) return 0;
	return !strncmp(real, root, root_len) && (real[root_len] == 0 || real[root_len] == '/');
}

static void do_open(struct lxreq *r)
{
	static char path[PATH_MAX];
	unsigned disp = r->flags & 0xFF;
	int want_dir = r->flags & 0x100, want_file = r->flags & 0x200, want_write = r->flags & 0x400;
	if (!mac_path(r->name, r->name_len, path, sizeof path)) { r->status = ST_NAME_INVALID; return; }
	int is_root = strlen(path) == root_len;
	struct stat st;
	int exists = !lstat(path, &st);
	if (exists && S_ISLNK(st.st_mode)) { r->status = ST_ACCESS_DENIED; return; }
	if (!exists && errno != ENOENT) { r->status = errno == ENOTDIR ? ST_PATH_NOT_FOUND : from_errno(errno); return; }
	if (!exists && !parent_inside(path)) { r->status = ST_PATH_NOT_FOUND; return; }
	if (exists && disp == 2) { r->status = ST_NAME_COLLISION; return; }	/* FILE_CREATE */
	if (!exists && (disp == 1 || disp == 4)) { r->status = ST_NAME_NOT_FOUND; return; }	/* FILE_OPEN, FILE_OVERWRITE */
	if (exists && S_ISDIR(st.st_mode) && want_file) { r->status = ST_IS_A_DIRECTORY; return; }
	if (exists && !S_ISDIR(st.st_mode) && want_dir) { r->status = ST_NOT_A_DIRECTORY; return; }

	int h;
	for (h = 0; h < HANDLES && handles[h].fd >= 0; h++) ;
	if (h == HANDLES) { r->status = 0xC000009A; return; }	/* STATUS_INSUFFICIENT_RESOURCES */

	int fd, dir = exists ? S_ISDIR(st.st_mode) : want_dir;
	uint32_t info;
	if (dir) {
		if (!exists && mkdir(path, 0777)) { r->status = from_errno(errno); return; }
		fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC);
		info = exists ? 1 : 2;	/* FILE_OPENED : FILE_CREATED */
	} else {
		int truncate = exists && (disp == 0 || disp == 4 || disp == 5);
		int o = (want_write || truncate || !exists ? O_RDWR : O_RDONLY) | O_NOFOLLOW_ANY | O_CLOEXEC;
		if (!exists) o |= O_CREAT | O_EXCL;
		if (truncate) o |= O_TRUNC;
		fd = open(path, o, 0666);
		if (fd < 0 && errno == EACCES && !want_write && !truncate && exists)
			fd = open(path, O_RDONLY | O_NOFOLLOW_ANY | O_CLOEXEC);
		info = !exists ? 2 : disp == 0 ? 0 : truncate ? 3 : 1;	/* CREATED, SUPERSEDED, OVERWRITTEN, OPENED */
	}
	if (fd < 0) { r->status = from_errno(errno); return; }
	fstat(fd, &st);
	handles[h] = (struct handle){ .fd = fd, .isdir = dir, .path = strdup(path) };
	if (dir) read_names(&handles[h], is_root);
	const char *base = strrchr(path, '/');
	put_attrs(r, &st, is_root ? NULL : base + 1);
	r->handle = h;
	r->info = info;
	r->status = ST_SUCCESS;
}

/* moves between the file and a kernel buffer in pieces */
static void do_rw(struct lxreq *r, int write)
{
	static uint8_t buf[1 << 16];
	struct handle *h = get(r->handle);
	if (!h) { r->status = ST_INVALID_HANDLE; return; }
	if (h->isdir) { r->status = ST_IS_A_DIRECTORY; return; }
	uint64_t done = 0;
	while (done < r->length) {
		size_t n = r->length - done > sizeof buf ? sizeof buf : r->length - done;
		ssize_t got;
		if (write) {
			if (!km_rw(r->buffer + done, buf, n, 0)) { r->status = ST_INVALID_PARAMETER; return; }
			got = pwrite(h->fd, buf, n, r->offset + done);
		} else {
			got = pread(h->fd, buf, n, r->offset + done);
			if (got > 0 && !km_rw(r->buffer + done, buf, got, 1)) { r->status = ST_INVALID_PARAMETER; return; }
		}
		if (got < 0) { if (!done) { r->status = from_errno(errno); return; } break; }
		done += got;
		if ((size_t)got < n) break;
	}
	r->length = done;
	r->status = ST_SUCCESS;
}

void kshare_call(uint64_t req)
{
	static struct lxreq r;
	if (!km_rw(req, &r, sizeof r, 0)) return;
	struct handle *h;
	struct stat st;
	switch (r.op) {
	case OP_INFO:
		r.status = root_len ? ST_SUCCESS : ST_NOT_SUPPORTED;
		r.length = letter;
		break;
	case OP_OPEN:
		do_open(&r);
		break;
	case OP_CLOSE:
		if ((h = get(r.handle))) release(h);
		r.status = ST_SUCCESS;
		break;
	case OP_READ:
	case OP_WRITE:
		do_rw(&r, r.op == OP_WRITE);
		break;
	case OP_STAT:
		if (!(h = get(r.handle))) { r.status = ST_INVALID_HANDLE; break; }
		fstat(h->fd, &st);
		put_attrs(&r, &st, strlen(h->path) == root_len ? NULL : strrchr(h->path, '/') + 1);
		r.status = ST_SUCCESS;
		break;
	case OP_READDIR:	/* entry number r.offset of a directory */
		if (!(h = get(r.handle)) || !h->isdir) { r.status = ST_INVALID_HANDLE; break; }
		for (;;) {
			if (r.offset >= (uint64_t)h->count) { r.status = ST_NO_MORE_FILES; break; }
			const char *n = h->names[r.offset];
			if (!fstatat(h->fd, n, &st, AT_SYMLINK_NOFOLLOW)) {
				put_attrs(&r, &st, n);
				r.name_len = to_utf16(n, r.name);
				r.status = ST_SUCCESS;
				break;
			}
			r.offset++;	/* gone since the listing */
		}
		break;
	case OP_TRUNCATE:
		if (!(h = get(r.handle))) { r.status = ST_INVALID_HANDLE; break; }
		r.status = ftruncate(h->fd, r.offset) ? from_errno(errno) : ST_SUCCESS;
		break;
	case OP_DELETE:
		if (!(h = get(r.handle))) { r.status = ST_INVALID_HANDLE; break; }
		if (strlen(h->path) == root_len) { r.status = ST_ACCESS_DENIED; break; }
		r.status = (h->isdir ? rmdir(h->path) : unlink(h->path)) ? from_errno(errno) : ST_SUCCESS;
		break;
	case OP_RENAME: {
		static char to[PATH_MAX];
		if (!(h = get(r.handle))) { r.status = ST_INVALID_HANDLE; break; }
		if (!mac_path(r.name2, r.name2_len, to, sizeof to) || strlen(to) == root_len) { r.status = ST_NAME_INVALID; break; }
		if (!parent_inside(to)) { r.status = ST_PATH_NOT_FOUND; break; }
		if (!(r.flags & 1) && !lstat(to, &st) && strcasecmp(to, h->path)) { r.status = ST_NAME_COLLISION; break; }
		if (rename(h->path, to)) { r.status = from_errno(errno); break; }
		free(h->path);
		h->path = strdup(to);
		r.status = ST_SUCCESS;
		break;
	}
	case OP_VOLUME: {
		struct statfs fs;
		if (statfs(root, &fs)) { r.status = from_errno(errno); break; }
		r.size = (uint64_t)fs.f_blocks * fs.f_bsize;
		r.alloc = (uint64_t)fs.f_bavail * fs.f_bsize;
		r.length = fs.f_bsize;
		r.status = ST_SUCCESS;
		break;
	}
	case OP_FLUSH:
		if (!(h = get(r.handle))) { r.status = ST_INVALID_HANDLE; break; }
		fsync(h->fd);
		r.status = ST_SUCCESS;
		break;
	case OP_SETTIMES: {	/* r.atime, r.mtime as NT times; 0 keeps one */
		if (!(h = get(r.handle))) { r.status = ST_INVALID_HANDLE; break; }
		struct timespec ts[2] = { { .tv_nsec = UTIME_OMIT }, { .tv_nsec = UTIME_OMIT } };
		uint64_t t[2] = { r.atime, r.mtime };
		for (int i = 0; i < 2; i++)
			if (t[i] && t[i] != ~0ULL && t[i] >= 116444736000000000ULL) {
				uint64_t u = t[i] - 116444736000000000ULL;
				ts[i].tv_sec = u / 10000000; ts[i].tv_nsec = (u % 10000000) * 100;
			}
		r.status = futimens(h->fd, ts) ? from_errno(errno) : ST_SUCCESS;
		break;
	}
	default:
		r.status = ST_NOT_SUPPORTED;
	}
	km_rw(req, &r, sizeof r, 1);
}
