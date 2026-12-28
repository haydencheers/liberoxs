// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: bring the Windows files of a disk up to date (tools/liberoxs --update).
//
//   update.exe SOURCE TARGET           replace what differs
//   update.exe SOURCE TARGET /check    after a restart: is everything the same? then tidy up
//
// SOURCE\files.txt names the files, one path a line, which are in SOURCE\files. A
// file that differs is written beside the old one, gets its owner and permissions,
// and takes its name. The old one is moved to TARGET\Windows\liberoxs-old and
// deleted: at once if nothing uses it, otherwise by /check.
// Runs as SYSTEM. The disk is a copy, thrown away if this fails, so any error ends it.
#include <windows.h>
#include <aclapi.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PART (1u << 20)
#define MAXP 1024
static BYTE *ours, *theirs;
static WCHAR old_dir[MAXP], result[MAXP];	/* result: SOURCE\result.txt, read by update.sh (text on the console's screen may be redrawn in another form) */

static void tell(const char *format, ...)
{
	va_list a;
	char line[3 * MAXP];
	va_start(a, format);
	vsnprintf(line, sizeof line, format, a);
	va_end(a);
	printf("\n%s\n", line);
	FILE *f = _wfopen(result, L"wb");
	if (f) { fprintf(f, "%s\n", line); fclose(f); }
}

static int fail(const char *what, const WCHAR *path)
{
	DWORD e = GetLastError();
	tell("update: %s: %ls (error %lu)", what, path, e);
	return 0;
}

/* by number: looking the name up asks a service, which core mode does not run */
static int privilege(const WCHAR *name, DWORD number)
{
	HANDLE t;
	TOKEN_PRIVILEGES p = { .PrivilegeCount = 1 };
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t)) return fail("no token", name);
	p.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
	p.Privileges[0].Luid.LowPart = number;
	int ok = AdjustTokenPrivileges(t, FALSE, &p, 0, NULL, NULL) && GetLastError() == ERROR_SUCCESS;
	if (!ok) fail("not allowed", name);
	CloseHandle(t);
	return ok;
}

/* backup semantics: with the backup and restore privileges, permissions do not stand in the way */
static HANDLE open_file(const WCHAR *path, DWORD access, DWORD how)
{
	return CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, how,
			   FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
}

static int rename_to(const WCHAR *from, const WCHAR *to)
{
	HANDLE h = open_file(from, DELETE | SYNCHRONIZE, OPEN_EXISTING);
	if (h == INVALID_HANDLE_VALUE) return 0;
	size_t n = wcslen(to) * sizeof(WCHAR);
	FILE_RENAME_INFO *r = calloc(1, sizeof *r + n + sizeof(WCHAR));
	r->ReplaceIfExists = FALSE;
	r->FileNameLength = (DWORD)n;
	memcpy(r->FileName, to, n);
	int ok = SetFileInformationByHandle(h, FileRenameInfo, r, (DWORD)(sizeof *r + n + sizeof(WCHAR)));
	DWORD e = GetLastError();
	free(r);
	CloseHandle(h);
	SetLastError(e);
	return ok;
}

static int delete_file(const WCHAR *path)
{
	HANDLE h = open_file(path, DELETE | SYNCHRONIZE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, OPEN_EXISTING);
	if (h == INVALID_HANDLE_VALUE) return 0;
	FILE_BASIC_INFO b = { .FileAttributes = FILE_ATTRIBUTE_NORMAL };	/* a read-only file cannot be deleted */
	SetFileInformationByHandle(h, FileBasicInfo, &b, sizeof b);
	FILE_DISPOSITION_INFO d = { TRUE };
	int ok = SetFileInformationByHandle(h, FileDispositionInfo, &d, sizeof d);
	CloseHandle(h);
	return ok;
}

/* 1 the same, 0 different or not there, -1 an error */
static int same(HANDLE s, const WCHAR *path)
{
	LARGE_INTEGER a, b, zero = { .QuadPart = 0 };
	DWORD n, m;
	HANDLE t = open_file(path, GENERIC_READ, OPEN_EXISTING);
	if (t == INVALID_HANDLE_VALUE) {
		DWORD e = GetLastError();
		return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? 0 : (fail("cannot read", path), -1);
	}
	int r = GetFileSizeEx(s, &a) && GetFileSizeEx(t, &b) ? a.QuadPart == b.QuadPart : -1;
	SetFilePointerEx(s, zero, NULL, FILE_BEGIN);
	while (r == 1) {
		if (!ReadFile(s, ours, PART, &n, NULL) || !ReadFile(t, theirs, PART, &m, NULL)) { fail("cannot read", path); r = -1; break; }
		if (n != m || memcmp(ours, theirs, n)) r = 0;
		if (!n) break;
	}
	CloseHandle(t);
	return r;
}

static int make_parents(WCHAR *path)
{
	for (WCHAR *p = path + 7; *p; p++) {	/* after \\?\X:\ */
		if (*p != L'\\') continue;
		*p = 0;
		int ok = CreateDirectoryW(path, NULL) || GetLastError() == ERROR_ALREADY_EXISTS || GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
		if (!ok) fail("cannot make the folder", path);
		*p = L'\\';
		if (!ok) return 0;
	}
	return 1;
}

static int replace(HANDLE s, WCHAR *path, int number)
{
	WCHAR temp[MAXP + 16], old[MAXP + 32];
	LARGE_INTEGER zero = { .QuadPart = 0 };
	DWORD n, m, attributes = GetFileAttributesW(path);
	int there = attributes != INVALID_FILE_ATTRIBUTES, ok = 1;
	const SECURITY_INFORMATION what = OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;

	if (!there && !make_parents(path)) return 0;
	swprintf(temp, MAXP + 16, L"%ls.lxnew", path);
	HANDLE t = open_file(temp, GENERIC_WRITE | WRITE_DAC | WRITE_OWNER | READ_CONTROL, CREATE_ALWAYS);
	if (t == INVALID_HANDLE_VALUE) return fail("cannot write", temp);
	SetFilePointerEx(s, zero, NULL, FILE_BEGIN);
	while (ok && (ok = ReadFile(s, ours, PART, &n, NULL)) && n)
		ok = WriteFile(t, ours, n, &m, NULL) && m == n;
	if (!ok) fail("cannot copy", path);
	if (ok && there) {
		HANDLE h = open_file(path, READ_CONTROL, OPEN_EXISTING);
		BYTE sd[8192];
		ok = h != INVALID_HANDLE_VALUE && GetKernelObjectSecurity(h, what, sd, sizeof sd, &n) && SetKernelObjectSecurity(t, what, sd);
		if (!ok) fail("cannot keep the permissions of", path);
		if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
	}
	if (ok && !(ok = FlushFileBuffers(t))) fail("cannot write", temp);
	CloseHandle(t);
	if (!ok) return 0;
	if (there) {
		swprintf(old, MAXP + 32, L"%ls\\%d", old_dir, number);
		if (!rename_to(path, old)) return fail("cannot move the old", path);
	}
	if (!rename_to(temp, path)) return fail("cannot put in place", path);
	if (there) delete_file(old);	/* in use: /check does it */
	return 1;
}

/* the old files still there: how many are left after deleting what can be */
static int tidy(void)
{
	WCHAR p[MAXP + 32];
	WIN32_FIND_DATAW f;
	int left = 0;
	swprintf(p, MAXP + 32, L"%ls\\*", old_dir);
	HANDLE h = FindFirstFileW(p, &f);
	if (h == INVALID_HANDLE_VALUE) return 0;
	do {
		if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
		swprintf(p, MAXP + 32, L"%ls\\%ls", old_dir, f.cFileName);
		if (!delete_file(p)) left++;
	} while (FindNextFileW(h, &f));
	FindClose(h);
	return left;
}

static const WCHAR *wide(const char *s, WCHAR *w, int room)
{
	if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, w, room)) w[0] = 0;
	return w;
}

/* "type:hex" or "-": FALSE for "-" */
static BOOL value_of(const char *text, DWORD *type, BYTE *data, DWORD *size)
{
	if (!strcmp(text, "-")) return FALSE;
	char *p;
	*type = strtoul(text, &p, 10);
	*size = 0;
	for (p += *p == ':'; p[0] && p[1]; p += 2) {
		unsigned byte;
		sscanf(p, "%2x", &byte);
		data[(*size)++] = (BYTE)byte;
	}
	return TRUE;
}

/*
 * SOURCE\registry.txt (defaults.py): what a newer build's registry has that the disk's build had not.
 * A value is changed only where the disk still has the old one: what the user set stays.
 */
static int registry(const WCHAR *source)
{
	static char line[1 << 21];
	static BYTE was[1 << 20], now[1 << 20], have[1 << 20];
	static WCHAR path[MAXP + 64], key[MAXP], name[MAXP];
	int count = 0;
	swprintf(path, MAXP, L"%ls\\registry.txt", source);
	FILE *f = _wfopen(path, L"rb");
	if (!f) return 0;
	while (fgets(line, sizeof line, f)) {
		char *field[5], *p = line;
		int i;
		line[strcspn(line, "\r\n")] = 0;
		for (i = 0; i < 5 && p; i++) {
			field[i] = p;
			if ((p = strchr(p, '\t'))) *p++ = 0;
		}
		if (i != 5) continue;
		HKEY root = !strcmp(field[0], "default") ? HKEY_USERS : HKEY_LOCAL_MACHINE, k;
		swprintf(path, MAXP + 64, L"%ls\\%ls", !strcmp(field[0], "software") ? L"SOFTWARE" : !strcmp(field[0], "system") ? L"SYSTEM" : L".DEFAULT",
			 wide(field[1], key, MAXP));
		BOOL alone = !strcmp(field[2], "*") && !strcmp(field[4], "+"), made = FALSE;
		DWORD disposition = 0, type = 0, size = 0, old_type, old_size, new_type, new_size;
		BOOL goes = !strcmp(field[4], "-");
		LONG e = goes ? RegOpenKeyExW(root, path, REG_OPTION_BACKUP_RESTORE, KEY_ALL_ACCESS, &k)
			      : RegCreateKeyExW(root, path, 0, NULL, REG_OPTION_BACKUP_RESTORE, KEY_ALL_ACCESS, NULL, &k, &disposition);
		if (e) { if (!goes) tell("update: a setting cannot be written (%ld): %s", e, field[1]); continue; }
		made = disposition == REG_CREATED_NEW_KEY;
		if (alone) {
			count += made;
		} else {
			wide(field[2], name, MAXP);
			size = sizeof have;
			BOOL there = !RegQueryValueExW(k, name, NULL, &type, have, &size);
			BOOL before = value_of(field[3], &old_type, was, &old_size);
			BOOL after = value_of(field[4], &new_type, now, &new_size);
			if (there == before && (!there || (type == old_type && size == old_size && !memcmp(have, was, size)))) {
				if (after ? !RegSetValueExW(k, name, 0, new_type, now, new_size) : !RegDeleteValueW(k, name)) count++;
			}
		}
		RegCloseKey(k);
	}
	fclose(f);
	return count;
}

/* SOURCE\removed.txt: files the disk's build had and this one has not */
static int removed(const WCHAR *source, const WCHAR *target, int check)
{
	char line[MAXP];
	WCHAR path[MAXP], name[MAXP], old[MAXP + 32];
	int count = 0;
	swprintf(path, MAXP, L"%ls\\removed.txt", source);
	FILE *f = _wfopen(path, L"rb");
	if (!f) return 0;
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!line[0]) continue;
		swprintf(path, MAXP, L"\\\\?\\%ls\\%ls", target, wide(line, name, MAXP));
		if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) continue;
		if (check) { tell("update: not removed: %ls", path); fclose(f); return -1; }
		swprintf(old, MAXP + 32, L"%ls\\gone%d", old_dir, count);
		if (!rename_to(path, old)) { fail("cannot remove", path); fclose(f); return -1; }
		delete_file(old);
		count++;
	}
	fclose(f);
	return count;
}

/*
 * Builds before LiberNT patch 0071 gave "Program Files (x86)" no rights of its own: any user could change the programs
 * there, and locked-down processes (Edge's pages) could not read them. It gets those of "Program Files", as do the
 * folders and files in it that inherit theirs. 1: done, 0: not needed, -1: failed.
 */
static int rights(const WCHAR *target)
{
	const SECURITY_INFORMATION what = OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
	WCHAR from[MAXP], to[MAXP];
	PSECURITY_DESCRIPTOR sd, now;
	PSID owner, group;
	PACL list, have;
	SECURITY_DESCRIPTOR_CONTROL control;
	DWORD revision, e;
	swprintf(from, MAXP, L"%ls\\Program Files", target);
	swprintf(to, MAXP, L"%ls\\Program Files (x86)", target);
	if (GetFileAttributesW(to) == INVALID_FILE_ATTRIBUTES) return 0;
	if ((e = GetNamedSecurityInfoW(to, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &have, NULL, &now))) {
		SetLastError(e); fail("cannot read the permissions of", to); return -1;
	}
	int own = GetSecurityDescriptorControl(now, &control, &revision) && (control & SE_DACL_PROTECTED);
	LocalFree(now);
	if (own) return 0;	/* its own, or set by the user */
	if ((e = GetNamedSecurityInfoW(from, SE_FILE_OBJECT, what, &owner, &group, &list, NULL, &sd))) {
		SetLastError(e); fail("cannot read the permissions of", from); return -1;
	}
	e = SetNamedSecurityInfoW(to, SE_FILE_OBJECT, what | PROTECTED_DACL_SECURITY_INFORMATION, owner, group, list, NULL);
	LocalFree(sd);
	if (e) { SetLastError(e); fail("cannot set the permissions of", to); return -1; }
	return 1;
}

/* what new files need in the registry, which the update otherwise leaves alone: the Vulkan driver (docs/gpu.md) */
static void settings(const WCHAR *target)
{
	static const WCHAR *const keys[] = { L"SOFTWARE\\Khronos\\Vulkan\\Drivers", L"SOFTWARE\\WOW6432Node\\Khronos\\Vulkan\\Drivers" };
	const WCHAR *driver = L"%SystemRoot%\\System32\\liberoxs_icd.json";
	WCHAR file[MAXP];
	swprintf(file, MAXP, L"%ls\\Windows\\System32\\liberoxs_icd.json", target);
	if (GetFileAttributesW(file) == INVALID_FILE_ATTRIBUTES) return;
	for (int i = 0; i < 2; i++) {
		DWORD on = 0;
		HKEY k;
		LONG e = RegCreateKeyExW(HKEY_LOCAL_MACHINE, keys[i], 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL);
		if (!e) { e = RegSetValueExW(k, driver, 0, REG_DWORD, (BYTE *)&on, sizeof on); RegCloseKey(k); }
		if (e) tell("update: the graphics driver cannot be registered (%ld)", e);	/* programs then draw in software */
	}
}

int wmain(int argc, WCHAR **argv)
{
	int check = argc > 3 && !wcscmp(argv[3], L"/check"), total = 0, done = 0, changed = 0, shown = -1;
	WCHAR list[MAXP], from[MAXP], to[MAXP], name[MAXP];
	char line[MAXP];

	if (argc < 3) { printf("update SOURCE TARGET [/check]\n"); return 2; }
	setvbuf(stdout, NULL, _IONBF, 0);
	swprintf(result, MAXP, L"%ls\\result.txt", argv[1]);
	if (!privilege(L"SeBackupPrivilege", 17) || !privilege(L"SeRestorePrivilege", 18)) return 1;
	ours = malloc(PART); theirs = malloc(PART);
	swprintf(old_dir, MAXP, L"\\\\?\\%ls\\Windows\\liberoxs-old", argv[2]);
	swprintf(list, MAXP, L"%ls\\files.txt", argv[1]);
	FILE *f = _wfopen(list, L"rb");
	if (!f || !ours || !theirs) { fail("cannot open", list); return 1; }
	while (fgets(line, sizeof line, f)) total++;
	if (!total) { tell("update: no files listed"); return 1; }
	rewind(f);
	if (!check) {
		if (!CreateDirectoryW(old_dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) { fail("cannot make", old_dir); return 1; }
		tidy();
	}
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!MultiByteToWideChar(CP_UTF8, 0, line, -1, name, MAXP)) { tell("update: a bad name: %s", line); return 1; }
		swprintf(from, MAXP, L"%ls\\files\\%ls", argv[1], name);
		swprintf(to, MAXP, L"\\\\?\\%ls\\%ls", argv[2], name);
		HANDLE s = open_file(from, GENERIC_READ, OPEN_EXISTING);
		if (s == INVALID_HANDLE_VALUE) { fail("cannot open", from); return 1; }
		int r = same(s, to);
		if (r < 0) return 1;
		if (!r) {
			if (check) { tell("update: not updated: %ls", to); return 1; }
			if (!replace(s, to, changed)) return 1;
			changed++;
		}
		CloseHandle(s);
		done++;
		if (done * 20 / total != shown) { shown = done * 20 / total; printf("\r%s %3d%%", check ? "checking" : "updating", shown * 5); }
	}
	fclose(f);
	int gone = removed(argv[1], argv[2], check);
	if (gone < 0) return 1;
	int left = tidy();
	if (check) {
		if (left) { tell("update: %d old files cannot be deleted", left); return 1; }
		RemoveDirectoryW(old_dir);
		tell("UPDATE CHECKED %d files", total);
	} else {
		settings(argv[2]);
		int values = registry(argv[1]), given = rights(argv[2]);
		if (given < 0) return 1;
		if (!changed && !gone && !values && !given) tell("UPDATE DONE NOTHING");
		else tell("UPDATE DONE %d of %d files replaced, %d removed, %d new default settings, %d old files in use until the restart",
			  changed, total, gone, values, left);
	}
	return 0;
}
