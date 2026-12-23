// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: the Mac terminal as the Windows console (see kcon.c).
#ifndef KCON_H
#define KCON_H
#include <stdint.h>

#define KCON_BRK 0x5ec8	/* brk #0x5ec8 from a program: a call to the host */

/* keep standard output for the console; the host's own output goes to standard error */
void kcon_init(void);
void kcon_say(const char *text);	/* to the user, also when messages go to the log */
void kcon_log(int terminal);	/* standard error to build/liberoxs.log, if this is a terminal */
/* x is the program's x0-x30; returns 0 when the program asked the host to stop */
int kcon_call(uint64_t *x);
/* the exit code a program gave with operation 5, else -1 */
extern int kcon_exit_code;
/* LIBEROXS_CONSOLE is not "none" */
int kcon_wanted(void);
/* in a SYSTEM hive image: Setup\CmdLine = value, if its cell has room; 1 if done */
int kcon_set_setup_cmdline(void *hive, uint64_t bytes, const char *value);
/* in a SYSTEM hive image: the DWORD Setup\name, read into or set from value; 1 if done */
int kcon_dword(void *hive, uint64_t bytes, const char *path, const char *name, uint32_t *value, int set);	/* a REG_DWORD of the SYSTEM hive */
int kcon_setup_dword(void *hive, uint64_t bytes, const char *name, uint32_t *value, int set);
#endif
