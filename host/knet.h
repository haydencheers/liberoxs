// SPDX-License-Identifier: GPL-3.0-or-later
// liberoxs: the network behind Windows' adapter (knet.c)
#pragma once
#include <stdint.h>

struct knet_stats { uint64_t sent, received, dropped, empty; };
extern struct knet_stats knet_stats;

int knet_init(void);	/* 0, or -1 if libslirp did not start; LIBEROXS_NET=none: no network */
int64_t knet_call(uint64_t op, uint64_t va, uint64_t size);	/* brk #0x5ecb from the adapter (overlay lxnet.c) */
