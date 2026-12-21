// SPDX-License-Identifier: GPL-3.0-or-later
// The Hypervisor.framework side, kept apart from the NT headers.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
	uint64_t esr, far, elr, x[9];
} vm_event;

int vm_create(void *ram, size_t size);			/* guest RAM at IPA 0 */
int vm_vcpu_init(uint64_t ttbr0, uint64_t ttbr1, uint64_t vbar, uint64_t shim_pc,
		 uint64_t user_pc, uint64_t user_sp, const uint64_t *x, int nx);
int vm_run(vm_event *ev);				/* until the shim's hvc; 0 ok */
void vm_set_ttbr0(uint64_t ttbr0);
void vm_skip_flush(void);			/* return without the shim's TLB flush */
int vm_restart(uint64_t shim_pc, uint64_t user_pc, uint64_t user_sp, const uint64_t *x, int nx);
