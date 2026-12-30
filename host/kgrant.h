// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: which part of the Mac a file that the user gives Windows opens to it (kshare.c), and the
 * right to it, for the sandbox that kstart is in (ksandbox.c). Only a program outside that sandbox can
 * give the right: the window (lxview.m), or a second terminal (kterm.c), as macOS' own open panel does. */
#ifndef KGRANT_H
#define KGRANT_H
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* in libSystem, and in no header */
char *sandbox_extension_issue_file(const char *kind, const char *path, uint32_t flags);
int64_t sandbox_extension_consume(const char *token);
#define KGRANT_KIND "com.apple.app-sandbox.read-write"
#define KGRANT_MARK '\1'	/* in a list of paths: this one is a right (the string sandbox_extension_issue_file made) */

/* a folder too large to give for one file in it */
static inline int kgrant_wide(const char *folder)
{
	static const char *const in_home[] = { "", "/Desktop", "/Documents", "/Downloads", "/Library" };
	static const char *const system[] = { "/", "/Applications", "/Library", "/System", "/Users", "/Volumes", "/private", "/private/tmp", "/private/var", "/opt", "/usr" };
	const char *home = getenv("HOME");
	char p[PATH_MAX];
	for (unsigned i = 0; home && i < sizeof in_home / sizeof *in_home; i++) {
		snprintf(p, sizeof p, "%s%s", home, in_home[i]);
		if (!strcasecmp(folder, p)) return 1;
	}
	for (unsigned i = 0; i < sizeof system / sizeof *system; i++) if (!strcasecmp(folder, system[i])) return 1;
	return !strchr(folder + 1, '/');	/* a folder right at the top */
}

/* what is given: the folder a file is in, so that Windows' program finds what lies beside it; or (narrow) only the
 * file or folder itself. real and folder have room for PATH_MAX. 0: nothing can be */
static inline int kgrant_what(const char *mac, char *real, char *folder, int *narrow)
{
	struct stat st;
	if (!realpath(mac, real)) return 0;
	char *slash = strrchr(real, '/');
	if (!slash || !slash[1]) return 0;
	snprintf(folder, PATH_MAX, "%.*s", slash == real ? 1 : (int)(slash - real), real);
	*narrow = (!stat(real, &st) && S_ISDIR(st.st_mode)) || kgrant_wide(folder);
	return 1;
}

/* the right to that, to free; NULL: none */
static inline char *kgrant_right(const char *mac)
{
	char real[PATH_MAX], folder[PATH_MAX];
	int narrow;
	return kgrant_what(mac, real, folder, &narrow) ? sandbox_extension_issue_file(KGRANT_KIND, narrow ? real : folder, 0) : NULL;
}
#endif
