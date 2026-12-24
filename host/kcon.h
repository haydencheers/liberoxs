// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: the Mac terminal as the Windows console (see kcon.c).
#ifndef KCON_H
#define KCON_H
#include <stddef.h>
#include <stdint.h>

#define KCON_BRK 0x5ec8	/* brk #0x5ec8 from a program: a call to the host */

/* keep standard output for the console; the host's own output goes to standard error */
void kcon_init(void);
void kcon_say(const char *text);	/* to the user, also when messages go to the log */
void kcon_log(int terminal);	/* standard error to build/liberoxs.log, if this is a terminal */
/* x is the program's x0-x30; returns 0 when the program asked the host to stop */
int kcon_call(uint64_t *x);
/* for kterm.c */
size_t kcon_utf16(const char *text, uint16_t *w);
int64_t kcon_give_command(const char *c, uint64_t va, uint64_t n);
void kcon_size(uint16_t *columns, uint16_t *rows);
int kcon_is_raw(void);
void kcon_ready(void);
void kcon_tell(const char *text);
int64_t kcon_write(const void *p, size_t n);
int64_t kcon_write_error(const void *p, size_t n);
int kcon_streams(void);
void kcon_stopped(void);
extern int kcon_old;	/* this disk's lxcon is from before there could be several terminals */
extern long kcon_reads, kcon_read_bytes;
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
