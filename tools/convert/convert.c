// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: a disk that is kept in memory becomes a hard disk (tools/liberoxs --convert, convert.sh).
//
//   convert.exe RESULT-FILE          as it starts from memory: what the hard disk's driver needs in the registry
//                                    (as lxdisk_reg.inf gives a new disk), and that the drive keeps the letter X
//   convert.exe RESULT-FILE /check   as it starts from the hard disk: is it X:, on the disk?
#include <windows.h>
#include <winioctl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static const char *result;
static int say(int code, const char *f, ...)
{
	char line[400];
	va_list a;
	va_start(a, f);
	vsnprintf(line, sizeof line, f, a);
	va_end(a);
	FILE *o = fopen(result, "wb");
	if (o) { fprintf(o, "%s\n", line); fclose(o); }
	return code;
}

static LONG put(const char *key, const char *name, DWORD type, const void *data, DWORD size)
{
	HKEY k;
	LONG e = RegCreateKeyExA(HKEY_LOCAL_MACHINE, key, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL);
	if (!e) { e = RegSetValueExA(k, name, 0, type, data, size); RegCloseKey(k); }
	return e;
}
static LONG text(const char *key, const char *name, const char *value) { return put(key, name, REG_SZ, value, (DWORD)strlen(value) + 1); }
static LONG number(const char *key, const char *name, DWORD value) { return put(key, name, REG_DWORD, &value, 4); }

#define SET "SYSTEM\\CurrentControlSet\\"
#define ENUM SET "Enum\\Root\\LXDISK\\0000"
#define GUID "{4D36E97B-E325-11CE-BFC1-08002BE10318}"
#define DEVICE SET "Control\\Class\\" GUID "\\0090"
#define SERVICE SET "Services\\lxdisk"

int main(int c, char **v)
{
	char windows[MAX_PATH];
	if (c < 2) return 2;
	result = v[1];
	if (!GetSystemDirectoryA(windows, MAX_PATH)) return say(1, "CONVERT FAILED no system folder: error %lu", GetLastError());

	if (c > 2) {
		char name[8], disk[48];
		STORAGE_DEVICE_NUMBER at;
		DWORD got;
		if (windows[0] != 'X') return say(1, "CONVERT FAILED Windows is on %c:, not on X:", windows[0]);
		snprintf(name, sizeof name, "\\\\.\\%.2s", windows);
		HANDLE volume = CreateFileA(name, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
		if (volume == INVALID_HANDLE_VALUE || !DeviceIoControl(volume, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &at, sizeof at, &got, NULL))
			return say(1, "CONVERT FAILED X: is on no disk: error %lu", GetLastError());
		snprintf(disk, sizeof disk, "disk %lu, partition %lu", at.DeviceNumber, at.PartitionNumber);
		return say(0, "CONVERT CHECKED %s", disk);
	}

	char driver[MAX_PATH + 32];
	snprintf(driver, sizeof driver, "%s\\drivers\\lxdisk.sys", windows);
	if (GetFileAttributesA(driver) == INVALID_FILE_ATTRIBUTES) return say(1, "CONVERT FAILED the disk has no lxdisk.sys: tools/liberoxs --update first");

	static const char ids[] = "ROOT\\LXDISK\0";
	static const char path[] = "system32\\drivers\\lxdisk.sys";
	LONG e = 0;
	e |= put(ENUM, "HardwareID", REG_MULTI_SZ, ids, sizeof ids);
	e |= text(ENUM, "Service", "lxdisk");
	e |= text(ENUM, "Class", "SCSIAdapter");
	e |= text(ENUM, "ClassGUID", GUID);
	e |= text(ENUM, "Driver", GUID "\\0090");
	e |= text(ENUM, "DeviceDesc", "liberoxs disk adapter");
	e |= text(ENUM, "Mfg", "liberoxs");
	e |= number(ENUM, "ConfigFlags", 0);
	e |= text(DEVICE, "DriverDesc", "liberoxs disk adapter");
	e |= text(DEVICE, "ProviderName", "liberoxs");
	e |= text(DEVICE, "MatchingDeviceId", "root\\lxdisk");
	e |= number(SERVICE, "ErrorControl", 3);
	e |= text(SERVICE, "Group", "SCSI Miniport");
	e |= put(SERVICE, "ImagePath", REG_EXPAND_SZ, path, sizeof path);
	e |= number(SERVICE, "Start", 0);
	e |= number(SERVICE, "Type", 1);
	e |= number(SERVICE "\\Parameters", "BusType", 1);

	/* the letter of the volume on the hard disk, by the disk's number in its first sector and the volume's place */
	struct { DWORD signature; DWORD low, high; } where = { 0x21658107, 133120u * 512, 0 };
	e |= put("SYSTEM\\MountedDevices", "\\DosDevices\\X:", REG_BINARY, &where, sizeof where);
	e |= number(SERVICE "\\Parameters", "LiberoxsDriveX", 1);	/* for kstart: %SystemDrive% is X: */
	if (e) return say(1, "CONVERT FAILED the registry cannot be written: %ld", e);
	return say(0, "CONVERT DONE");
}
