/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What Venus takes from Linux and Windows has not: files that stand for a fence. We hand out none. */
#pragma once
static inline int sync_wait(int fd, int timeout) { (void)fd; (void)timeout; return 0; }
static inline int sync_valid_fd(int fd) { (void)fd; return 0; }
