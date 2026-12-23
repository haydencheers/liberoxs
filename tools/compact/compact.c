// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: give the room of deleted files back to the Mac (tools/liberoxs --compact).
//
//   compact.exe C: RESULT-FILE
//
// Windows' disk is a file of the Mac, which takes room where it was ever
// written. NTFS does not tell the disk what is free again, so this does. All
// free space but a little becomes one temporary file, so nothing else can be
// there; the disk is told that the file's own clusters are not needed (the Mac
// then makes holes of them, host/kdisk.c); and the file is deleted.
#include <windows.h>
#include <winioctl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KEEP (256ull << 20)	/* free space that stays free meanwhile */
#define RANGES 64
static const char *result;
static int say(int code, const char *f, ...)
{
	char line[400];
	va_list a;
	va_start(a, f);
	vsnprintf(line, sizeof line, f, a);
	va_end(a);
	printf("%s\n", line);
	FILE *o = result ? fopen(result, "wb") : NULL;
	if (o) { fprintf(o, "%s\n", line); fclose(o); }
	return code;
}

static int trim(HANDLE volume, DEVICE_DATA_SET_RANGE *r, int n)
{
	struct { DEVICE_MANAGE_DATA_SET_ATTRIBUTES a; DEVICE_DATA_SET_RANGE r[RANGES]; } q = { 0 };
	DWORD got;
	q.a.Size = sizeof q.a;
	q.a.Action = DeviceDsmAction_Trim;
	q.a.Flags = 0x80000000;	/* DEVICE_DSM_FLAG_TRIM_NOT_FS_ALLOCATED: nobody will read this file again */
	q.a.DataSetRangesOffset = (DWORD)((char *)q.r - (char *)&q);
	q.a.DataSetRangesLength = n * sizeof *r;
	memcpy(q.r, r, n * sizeof *r);
	return DeviceIoControl(volume, IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES, &q, sizeof q, NULL, 0, &got, NULL);
}

int main(int c, char **v)
{
	char root[8], path[64], name[16];
	DWORD spc, bps, x, y, got;
	ULARGE_INTEGER avail, total;
	unsigned long long done = 0;
	static union { RETRIEVAL_POINTERS_BUFFER b; char room[65536]; } p;
	DEVICE_DATA_SET_RANGE r[RANGES];
	int n = 0, more = 1;

	if (c < 2) return 2;
	if (c > 2) result = v[2];
	snprintf(root, sizeof root, "%.2s\\", v[1]);
	snprintf(name, sizeof name, "\\\\.\\%.2s", v[1]);
	snprintf(path, sizeof path, "%.2s\\liberoxs-compact.tmp", v[1]);
	HANDLE volume = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	if (volume == INVALID_HANDLE_VALUE) return say(1, "COMPACT cannot open %s (error %lu)", name, GetLastError());
	if (!FlushFileBuffers(volume)) return say(1, "COMPACT cannot flush %s (error %lu)", name, GetLastError());	/* deleted is deleted, also after a crash */
	if (!GetDiskFreeSpaceA(root, &spc, &bps, &x, &y) || !GetDiskFreeSpaceExA(root, &avail, &total, NULL)) return say(1, "COMPACT free space unknown (error %lu)", GetLastError());
	if (avail.QuadPart < 2 * KEEP) return say(0, "COMPACT DONE 0");
	HANDLE f = CreateFileA(path, GENERIC_READ | GENERIC_WRITE | DELETE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE | FILE_ATTRIBUTE_HIDDEN, NULL);
	if (f == INVALID_HANDLE_VALUE) return say(1, "COMPACT cannot make %s (error %lu)", path, GetLastError());
	FILE_ALLOCATION_INFO want = { .AllocationSize.QuadPart = (LONGLONG)((avail.QuadPart - KEEP) & ~0xFFFFull) };
	if (!SetFileInformationByHandle(f, FileAllocationInfo, &want, sizeof want)) return say(1, "COMPACT cannot take the free space (error %lu)", GetLastError());
	STARTING_VCN_INPUT_BUFFER from = { 0 };
	while (more) {
		more = 0;
		if (!DeviceIoControl(f, FSCTL_GET_RETRIEVAL_POINTERS, &from, sizeof from, &p, sizeof p, &got, NULL)) {
			if (GetLastError() == ERROR_HANDLE_EOF) break;
			if (GetLastError() != ERROR_MORE_DATA) return say(1, "COMPACT cannot tell where the file is (error %lu)", GetLastError());
			more = 1;
		}
		LONGLONG vcn = p.b.StartingVcn.QuadPart;
		for (DWORD i = 0; i < p.b.ExtentCount; i++) {
			LONGLONG next = p.b.Extents[i].NextVcn.QuadPart, lcn = p.b.Extents[i].Lcn.QuadPart;
			unsigned long long at = (unsigned long long)lcn * spc * bps, left = (unsigned long long)(next - vcn) * spc * bps;
			vcn = next;
			if (lcn < 0) continue;	/* a hole of the file */
			while (left) {
				unsigned long long piece = left > (1ull << 30) ? 1ull << 30 : left;
				r[n].StartingOffset = (LONGLONG)at; r[n].LengthInBytes = piece;
				at += piece; left -= piece; done += piece;
				if (++n == RANGES) { if (!trim(volume, r, n)) return say(1, "COMPACT the disk refused (error %lu)", GetLastError()); n = 0; }
			}
		}
		from.StartingVcn.QuadPart = vcn;
	}
	if (n && !trim(volume, r, n)) return say(1, "COMPACT the disk refused (error %lu)", GetLastError());
	CloseHandle(f);
	return say(0, "COMPACT DONE %llu MiB free", done >> 20);
}
