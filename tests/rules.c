// SPDX-License-Identifier: GPL-3.0-or-later
/* tests/rules.py: what a program in Windows may do with the Mac's files, and with the network.
 * rules.exe FOLDER OUT: tries each in FOLDER (which has old.txt, gone.txt, moved.txt, once.txt, two.txt and an empty folder "empty"), and says so in OUT */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <stdio.h>

static FILE *out;
static const char *folder;
static char a[600], b[600];
static const char *in(char *p, const char *name) { snprintf(p, 600, "%s\\%s", folder, name); return p; }
static void say(const char *what, int ok) { DWORD e = GetLastError(); fprintf(out, "%s: %s %lu\n", what, ok ? "yes" : "no", ok ? 0 : e); fflush(out); }
static HANDLE file(const char *name, DWORD access, DWORD how, DWORD flags)
{
	return CreateFileA(in(a, name), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, how, flags, NULL);
}
static int closed(HANDLE h) { return h != INVALID_HANDLE_VALUE && CloseHandle(h); }

int main(int argc, char **argv)
{
	char text[16] = "";
	DWORD n;
	HANDLE h;
	if (argc < 3 || !(out = fopen(argv[2], "w"))) return 2;
	folder = argv[1];
	for (int i = 0; i < 150 && GetFileAttributesA(in(a, "old.txt")) == INVALID_FILE_ATTRIBUTES; i++) Sleep(200);	/* it may be dropped soon */
	h = file("old.txt", GENERIC_READ, OPEN_EXISTING, 0);
	say("read", h != INVALID_HANDLE_VALUE && ReadFile(h, text, 3, &n, NULL) && !strcmp(text, "old"));
	say("copy out", CopyFileA(a, "C:\\rules.txt", FALSE) && !(GetFileAttributesA("C:\\rules.txt") & FILE_ATTRIBUTE_READONLY));
	FILETIME t = { 0, 0x01D00000 };
	FILE_DISPOSITION_INFO gone = { TRUE };
	CloseHandle(h);
	h = file("old.txt", FILE_WRITE_ATTRIBUTES, OPEN_EXISTING, 0);
	say("set the time", SetFileTime(h, NULL, NULL, &t));
	closed(h);
	h = file("old.txt", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, 0);
	say("change", h != INVALID_HANDLE_VALUE && WriteFile(h, "new", 3, &n, NULL));
	closed(h);
	say("add to", closed(file("old.txt", FILE_APPEND_DATA, OPEN_EXISTING, 0)));
	say("empty", closed(file("old.txt", GENERIC_WRITE, TRUNCATE_EXISTING, 0)));
	say("write anew", closed(file("old.txt", GENERIC_WRITE, CREATE_ALWAYS, 0)));
	say("make a file", closed(file("made.txt", GENERIC_WRITE, CREATE_NEW, 0)));
	say("make a folder", CreateDirectoryA(in(a, "made"), NULL));
	say("copy in", CopyFileA("C:\\rules.txt", in(a, "in.txt"), FALSE));
	say("rename", MoveFileA(in(a, "moved.txt"), in(b, "moved2.txt")));
	say("delete", DeleteFileA(in(a, "gone.txt")));
	h = file("once.txt", DELETE, OPEN_EXISTING, 0);
	say("mark for deletion", SetFileInformationByHandle(h, FileDispositionInfo, &gone, sizeof gone));
	closed(h);
	say("delete when closed", closed(file("two.txt", DELETE, OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE)));
	say("remove a folder", RemoveDirectoryA(in(a, "empty")));
	/* the network: the router, which is the host itself */
	char answer[256];
	int good = 0;
	h = IcmpCreateFile();
	for (int i = 0; i < 10 && !good; i++) if (!(good = IcmpSendEcho(h, inet_addr("10.0.2.2"), "x", 1, NULL, answer, sizeof answer, 1000) > 0)) Sleep(1000);
	say("reach the router", good);
	fprintf(out, "end: yes 0\n");
	fclose(out);
	return 0;
}
