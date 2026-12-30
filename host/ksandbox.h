// SPDX-License-Identifier: GPL-3.0-or-later
/* liberoxs: kstart in macOS' sandbox, and the helper outside it (ksandbox.c) */
#ifndef KSANDBOX_H
#define KSANDBOX_H
#include <stdint.h>

/* what the helper starts; its descriptors and numbers are in ksandbox.c, run() */
enum { KHELP_ROOM = 1, KHELP_WINDOW, KHELP_SOUND, KHELP_RENDERER };

int khelper_start(void);	/* before the sandbox and the VM; 0: it did not start */
int khelper_main(void);		/* kstart as that helper */
int khelper_run(uint32_t what, const int *fds, int count, uint32_t a, uint64_t b);	/* 0, or errno */
int khelper_beside(const char *name, int how, char *path, int room);	/* a file beside this program, if access() gives it (how); 0: not */

/* from here on this process reaches only what it needs. NULL, or why not */
const char *ksandbox_enter(const char *build, const char *syms, const char *disk, int keep);
#endif
