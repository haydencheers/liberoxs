// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: Windows' volume over all of a disk that has become larger (tools/liberoxs --set disk=GB, grow.sh).
//
//   grow.exe C: RESULT-FILE
#include <windows.h>
#include <winioctl.h>
#include <stdarg.h>
#include <stdio.h>

#ifndef FSCTL_EXTEND_VOLUME
#define FSCTL_EXTEND_VOLUME CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 60, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif

static const char *result;
static int say(int code, const char *f, ...)
{
	char line[400];
	va_list a;
	va_start(a, f);
	vsnprintf(line, sizeof line, f, a);
	va_end(a);
	FILE *o = result ? fopen(result, "wb") : NULL;
	if (o) { fprintf(o, "%s\n", line); fclose(o); }
	return code;
}

int main(int c, char **v)
{
	char name[32], root[8];
	STORAGE_DEVICE_NUMBER at;
	GET_LENGTH_INFORMATION length;
	PARTITION_INFORMATION_EX part;
	NTFS_VOLUME_DATA_BUFFER fs;
	DISK_GROW_PARTITION more;
	ULARGE_INTEGER total;
	DWORD got;

	if (c < 3) return 2;
	result = v[2];
	snprintf(name, sizeof name, "\\\\.\\%.2s", v[1]);
	snprintf(root, sizeof root, "%.2s\\", v[1]);
	HANDLE volume = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	if (volume == INVALID_HANDLE_VALUE) return say(1, "GROW FAILED the volume: error %lu", GetLastError());
	if (!DeviceIoControl(volume, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &at, sizeof at, &got, NULL) ||
	    !DeviceIoControl(volume, IOCTL_DISK_GET_PARTITION_INFO_EX, NULL, 0, &part, sizeof part, &got, NULL))
		return say(1, "GROW FAILED its place: error %lu", GetLastError());
	snprintf(name, sizeof name, "\\\\.\\PhysicalDrive%lu", at.DeviceNumber);
	HANDLE disk = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	if (disk == INVALID_HANDLE_VALUE || !DeviceIoControl(disk, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &length, sizeof length, &got, NULL))
		return say(1, "GROW FAILED the disk: error %lu", GetLastError());
	more.PartitionNumber = at.PartitionNumber;
	more.BytesToGrow.QuadPart = (length.Length.QuadPart - part.StartingOffset.QuadPart - part.PartitionLength.QuadPart) & ~((1ll << 20) - 1);
	if (more.BytesToGrow.QuadPart > 0 && !DeviceIoControl(disk, IOCTL_DISK_GROW_PARTITION, &more, sizeof more, NULL, 0, &got, NULL))
		return say(1, "GROW FAILED the partition: error %lu", GetLastError());
	if (!DeviceIoControl(volume, FSCTL_GET_NTFS_VOLUME_DATA, NULL, 0, &fs, sizeof fs, &got, NULL) ||
	    !DeviceIoControl(volume, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &length, sizeof length, &got, NULL))
		return say(1, "GROW FAILED the file system: error %lu", GetLastError());
	LONGLONG sectors = length.Length.QuadPart / fs.BytesPerSector;
	if (sectors > fs.NumberSectors.QuadPart + 1 && !DeviceIoControl(volume, FSCTL_EXTEND_VOLUME, &sectors, sizeof sectors, NULL, 0, &got, NULL))
		return say(1, "GROW FAILED to extend it: error %lu", GetLastError());
	FlushFileBuffers(volume);
	if (!GetDiskFreeSpaceExA(root, NULL, &total, NULL)) return say(1, "GROW FAILED to ask: error %lu", GetLastError());
	return say(0, "GROW DONE %llu", total.QuadPart >> 20);
}
