// SPDX-License-Identifier: GPL-3.0-or-later
/* locks.exe FOLDER: who may open a file beside whom, and byte-range locks. Prints what differs from NTFS */
#include <windows.h>
#include <stdio.h>
static int bad;
static void is(const char *what, DWORD got, DWORD want)
{
	if (got != want) bad++;
	printf("%-52s %s", what, got == want ? "ok\n" : "FAILED ");
	if (got != want) printf("%lu, not %lu\n", got, want);
}
static HANDLE op(const char *p, DWORD access, DWORD share, DWORD how)
{
	return CreateFileA(p, access, share, NULL, how, FILE_ATTRIBUTE_NORMAL, NULL);
}
static DWORD err(HANDLE h)
{
	DWORD e = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
	if (!e) CloseHandle(h);
	return e;
}
int main(int n, char **v)
{
	char p[MAX_PATH], q[MAX_PATH], b[16];
	DWORD done = 0;
	const char *dir = n > 1 ? v[1] : ".";
	snprintf(p, sizeof p, "%s\\locks.dat", dir);
	snprintf(q, sizeof q, "%s\\LOCKS.DAT", dir);
	DeleteFileA(p);

	HANDLE a = op(p, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, CREATE_NEW);
	is("make a file", a == INVALID_HANDLE_VALUE, 0);
	WriteFile(a, "0123456789", 10, &done, NULL);
	is("a second writer is refused", err(op(p, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING)), ERROR_SHARING_VIOLATION);
	is("by another spelling too", err(op(q, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING)), ERROR_SHARING_VIOLATION);
	is("a reader that lets it write may", err(op(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING)), 0);
	is("a reader that does not is refused", err(op(p, GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING)), ERROR_SHARING_VIOLATION);
	is("emptying it is refused", err(op(p, GENERIC_WRITE, 7, CREATE_ALWAYS)), ERROR_SHARING_VIOLATION);
	is("and it kept its bytes", GetFileSize(a, NULL), 10);
	is("deleting it is refused", DeleteFileA(p) ? 0 : GetLastError(), ERROR_SHARING_VIOLATION);
	is("renaming it is refused", MoveFileA(p, "locks.moved") ? 0 : GetLastError(), ERROR_SHARING_VIOLATION);
	CloseHandle(a);
	is("closed: a writer may", err(op(p, GENERIC_WRITE, 0, OPEN_EXISTING)), 0);

	a = op(p, GENERIC_READ | GENERIC_WRITE, 7, OPEN_EXISTING);
	HANDLE c = op(p, GENERIC_READ | GENERIC_WRITE, 7, OPEN_EXISTING);
	OVERLAPPED at0 = { 0 }, at8 = { .Offset = 8 };
	is("lock bytes 0 to 3", LockFileEx(a, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 4, 0, &at0) ? 0 : GetLastError(), 0);
	is("another handle cannot lock them", LockFileEx(c, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 4, 0, &at0) ? 0 : GetLastError(), ERROR_LOCK_VIOLATION);
	is("nor read them", ReadFile(c, b, 4, &done, NULL) ? 0 : GetLastError(), ERROR_LOCK_VIOLATION);
	SetFilePointer(c, 0, NULL, FILE_BEGIN);
	is("nor write them", WriteFile(c, "x", 1, &done, NULL) ? 0 : GetLastError(), ERROR_LOCK_VIOLATION);
	SetFilePointer(c, 8, NULL, FILE_BEGIN);
	is("the rest it may read", ReadFile(c, b, 2, &done, NULL) ? done : GetLastError(), 2);
	is("the owner reads its own", ReadFile(a, b, 4, &done, NULL) ? 0 : GetLastError(), 0);
	is("a shared lock elsewhere", LockFileEx(c, LOCKFILE_FAIL_IMMEDIATELY, 0, 2, 0, &at8) ? 0 : GetLastError(), 0);
	CloseHandle(a);
	is("closing the owner frees the lock", LockFileEx(c, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 4, 0, &at0) ? 0 : GetLastError(), 0);
	is("unlock", UnlockFile(c, 0, 0, 4, 0) ? 0 : GetLastError(), 0);
	CloseHandle(c);
	is("delete", DeleteFileA(p) ? 0 : GetLastError(), 0);
	printf("%d failed\n", bad);
	return bad != 0;
}
